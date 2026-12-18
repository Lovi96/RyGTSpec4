// REFACTOR-SGT-308: Rasterizer's draw history, image dependencies and draw sets (diagnostics), moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


// DIAG-044: a history of the images each draw and dispatch read and wrote, to find what a picture
// was made from (GT Sport's car thumbnail comes out as a black silhouette).
namespace {
enum class DiagRole : u8 { Sampled, Target, Storage, Depth };

struct DiagImageRef {
    u64 uid;
    u32 slot;
    VAddr address;
    u32 width;
    u32 height;
    vk::Format format;
    u64 version;
    VideoCore::ImageFlagBits flags;
    DiagRole role;
};

struct DiagDrawRecord {
    u64 seq;
    u64 vs;
    u64 fs;
    bool compute;
    u32 count;
    boost::container::small_vector<DiagImageRef, 6> images;
    struct BufferRef {
        VAddr address;
        u32 size;
        bool written;
    };
    boost::container::small_vector<BufferRef, 4> buffers;
    std::string empty;
};

std::mutex g_diag_history_mutex;
std::deque<DiagDrawRecord> g_diag_history;
u64 g_diag_seq = 0;
constexpr size_t DiagHistorySize = 150000;

const char* RoleName(DiagRole role) {
    switch (role) {
    case DiagRole::Sampled:
        return "reads";
    case DiagRole::Target:
        return "renders to";
    case DiagRole::Storage:
        return "writes storage";
    case DiagRole::Depth:
        return "depth";
    }
    return "?";
}
} // namespace

void Rasterizer::RecordDiagHistory(const Pipeline* pipeline, bool compute, u32 count) {
    if (!DiagHistoryEnabled()) {
        return;
    }
    DiagDrawRecord record{};
    record.compute = compute;
    record.count = count;
    for (const auto* info : pipeline->GetStages()) {
        if (!info) {
            continue;
        }
        if (info->sw_stage == Shader::SwStage::Fragment) {
            record.fs = info->pgm_hash;
        } else if (record.vs == 0) {
            record.vs = info->pgm_hash;
        }
    }
    const auto add = [&](VideoCore::ImageId id, DiagRole role) {
        if (!id) {
            return;
        }
        const auto& image = texture_cache.GetImage(id);
        for (const auto& existing : record.images) {
            if (existing.uid == image.image_uid && existing.role == role) {
                return;
            }
        }
        record.images.push_back({image.image_uid, id.index, image.info.guest_address,
                                 image.info.size.width, image.info.size.height,
                                 image.info.pixel_format, image.contents_version, image.flags,
                                 role});
    };
    if (!compute) {
        const auto& key = static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey();
        for (u32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
            add(ctx->cb_descs[cb].image_id, DiagRole::Target);
        }
        add(ctx->db_desc.first, DiagRole::Depth);
    }
    for (const auto id : ctx->bound_images) {
        const auto& image = texture_cache.GetImage(id);
        if (image.binding.is_target) {
            continue;
        }
        const bool storage =
            image.binding.force_general ||
            std::ranges::find(ctx->diag_storage_images, id) != ctx->diag_storage_images.end();
        add(id, storage ? DiagRole::Storage : DiagRole::Sampled);
    }
    for (const auto& bound : ctx->bound_buffers) {
        if (bound.guest_address != 0) {
            record.buffers.push_back({bound.guest_address, bound.size, bound.is_written});
        }
    }
    record.empty = ctx->diag_empty_bindings;
    std::scoped_lock lk{g_diag_history_mutex};
    record.seq = ++g_diag_seq;
    g_diag_history.push_back(std::move(record));
    if (g_diag_history.size() > DiagHistorySize) {
        g_diag_history.pop_front();
    }
}

void Rasterizer::TraceImageDependencies(VideoCore::ImageId source_id) {
    std::scoped_lock lk{g_diag_history_mutex};
    const auto& source = texture_cache.GetImage(source_id);
    struct Pending {
        u64 uid;
        size_t before;
        u32 depth;
    };
    std::vector<Pending> queue{{source.image_uid, g_diag_history.size(), 0}};
    std::unordered_set<u64> visited{source.image_uid};
    std::vector<size_t> producers;
    std::unordered_set<size_t> producer_set;
    std::unordered_map<u64, DiagImageRef> images;
    std::unordered_map<u64, u32> image_depth{{source.image_uid, 0}};
    constexpr size_t MaxProducersPerImage = 400;
    constexpr size_t MaxProducers = 12000;
    for (size_t q = 0; q < queue.size() && producers.size() < MaxProducers; ++q) {
        const auto [uid, before, depth] = queue[q];
        size_t found = 0;
        for (size_t i = before; i-- > 0 && found < (depth == 0 ? size_t{3000} : MaxProducersPerImage);) {
            const auto& record = g_diag_history[i];
            const bool writes = std::ranges::any_of(record.images, [&](const DiagImageRef& ref) {
                return ref.uid == uid && ref.role != DiagRole::Sampled;
            });
            if (!writes) {
                continue;
            }
            ++found;
            if (!producer_set.insert(i).second) {
                continue;
            }
            producers.push_back(i);
            for (const auto& ref : record.images) {
                images.try_emplace(ref.uid, ref);
                if (ref.role == DiagRole::Sampled && depth < 12 && visited.insert(ref.uid).second) {
                    image_depth[ref.uid] = depth + 1;
                    queue.push_back({ref.uid, i, depth + 1});
                }
            }
        }
    }
    std::ranges::sort(producers);
    LOG_WARNING(Render_Vulkan,
                "DIAG-044: [{}] image {} at {:#x} ({}x{} {}) was made by {} draws and dispatches "
                "from {} images; history holds {} records",
                diag_trace_tag, source_id.index, source.info.guest_address, source.info.size.width,
                source.info.size.height, vk::to_string(source.info.pixel_format), producers.size(),
                visited.size(), g_diag_history.size());
    for (const size_t i : producers) {
        const auto& record = g_diag_history[i];
        std::string text;
        for (const auto& ref : record.images) {
            text += fmt::format(" | {} uid {} {:#x} {}x{} {} ver {} flags {:#x}",
                                RoleName(ref.role), ref.uid, ref.address, ref.width, ref.height,
                                vk::to_string(ref.format), ref.version, u32(ref.flags));
        }
        for (const auto& buffer : record.buffers) {
            text += fmt::format(" | buf {:#x}+{:#x}{}", buffer.address, buffer.size,
                                buffer.written ? " written" : "");
        }
        LOG_WARNING(Render_Vulkan, "DIAG-044: [{}] #{} {} vs {:#x} fs {:#x} count {}{}{}",
                    diag_trace_tag, record.seq, record.compute ? "dispatch" : "draw", record.vs,
                    record.fs, record.count, text, record.empty);
    }
    // How each image got its contents (uploads from guest memory, draws, copies).
    for (const u64 uid : visited) {
        std::string text;
        for (const auto& mod : VideoCore::RecentImageModifications(uid, 24)) {
            std::string_view file = mod.file ? mod.file : "?";
            if (const auto slash = file.find_last_of("/\\"); slash != std::string_view::npos) {
                file.remove_prefix(slash + 1);
            }
            text += fmt::format(" | ver {} by {}:{}", mod.version, file, mod.line);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-044: [{}] uid {} depth {} modifications:{}",
                    diag_trace_tag, uid, image_depth[uid], text);
    }
    // The current pictures of every image still alive, nearest to the thumbnail first.
    std::vector<std::pair<u32, u64>> order;
    for (const u64 uid : visited) {
        order.emplace_back(image_depth[uid], uid);
    }
    std::ranges::sort(order);
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
    u32 dumped = 0;
    for (const auto& [depth, uid] : order) {
        const auto it = images.find(uid);
        const VideoCore::ImageId id =
            uid == source.image_uid
                ? source_id
                : (it != images.end() ? VideoCore::ImageId{it->second.slot} : VideoCore::ImageId{});
        if (!texture_cache.IsImageAlive(id, uid) || dumped >= 200) {
            continue;
        }
        const auto& image = texture_cache.GetImage(id);
        if (u64(image.info.size.width) * image.info.size.height > 4096ULL * 4096) {
            continue;
        }
        if (texture_cache.DumpImage(
                id, dir / fmt::format("dep{}_d{:02}_uid{}_{:#x}_{}x{}_{}.bin", diag_trace_tag,
                                      depth, uid, image.info.guest_address, image.info.size.width,
                                      image.info.size.height,
                                      vk::to_string(image.info.pixel_format)))) {
            ++dumped;
        }
    }
    LOG_WARNING(Render_Vulkan, "DIAG-044: dumped {} of those images to {}", dumped, dir.string());
}


} // namespace Vulkan
