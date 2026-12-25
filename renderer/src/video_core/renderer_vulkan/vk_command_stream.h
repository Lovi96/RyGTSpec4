// SPDX-FileCopyrightText: Copyright 2026 shadGT
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include "ryty_gpu/ryty_vr_ab.h"
#include <source_location>
#include <stop_token>
#include <type_traits>
#include <utility>

#if (defined(_M_X64) || defined(__x86_64__)) && !defined(_M_ARM64EC) && !defined(__arm64ec__)
#include <xmmintrin.h>
#endif

#include "common/assert.h"
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Scheduler;

/// PERF-084: which of a session's command buffers a command goes to (PERF-GT7-018: Slot, the
/// command buffer the command carries).
enum class CmdTarget : u8 { Primary, Upload, Slot };

/// PERF-084: the command buffer a replayed command goes to (the scheduler's command thread).
vk::CommandBuffer ReplayCommandBuffer(Scheduler& scheduler, CmdTarget target);

#if !defined(NDEBUG)
/// DIAG-GTS-460: counts each barrier recorded through a CmdBuf by the source line that asked for
/// it, and each dispatch (compute work after graphics work forces the GPU to drain). Defined in
/// vk_rasterizer_native.cpp; NativeRenderer::Report prints and clears the counts every 10 s.
void DiagNoteCmdBarrier(std::source_location where);
void DiagNoteDispatch();
void DiagNotePassEnd(std::source_location where);
#endif

/// PERF-084: Vulkan commands recorded on the GPU thread and replayed in order on the scheduler's
/// command thread, which makes the Vulkan calls. In races about 12% of the recorder's time was
/// spent in the driver recording commands; that now runs beside the caches instead of after them.
/// The caches still run on one thread in order, so nothing about what is recorded changes.
/// One thread records at a time (the same rule as for a command buffer); one thread replays.
class CommandRing {
public:
    using ExecFn = void (*)(Scheduler& scheduler, void* fn);

    struct Header {
        ExecFn exec; ///< nullptr: the rest of the ring is unused; continue at its start.
        u32 size;    ///< Bytes to the next command.
        u32 fn_offset;
    };
    static_assert(sizeof(Header) == 16);

    /// Data a command's Vulkan call points at, copied after the command.
    class Extra {
    public:
        Extra(u8* cursor_, u8* limit_) : cursor{cursor_}, limit{limit_} {}

        template <typename T>
        T* Copy(const T* source, size_t count) {
            if (count == 0 || source == nullptr) {
                return nullptr;
            }
            T* dest = Alloc<T>(count);
            std::memcpy(static_cast<void*>(dest), source, count * sizeof(T));
            return dest;
        }

        template <typename T>
        T* Alloc(size_t count) {
            cursor = AlignPtr(cursor, alignof(T));
            T* dest = reinterpret_cast<T*>(cursor);
            cursor += count * sizeof(T);
            ASSERT_MSG(cursor <= limit, "PERF-084: command data larger than reserved");
            return dest;
        }

        u8* Cursor() const noexcept {
            return cursor;
        }

    private:
        u8* cursor;
        u8* limit;
    };

    /// The most bytes Extra::Copy<T> takes for count elements.
    template <typename T>
    static constexpr size_t Bytes(size_t count) noexcept {
        return count * sizeof(T) + alignof(T);
    }

    static constexpr size_t Capacity = size_t{32} << 20;

    enum class Publication { PerCommand, AtJobEnd };

    explicit CommandRing(Publication mode = Publication::PerCommand)
        : storage{new (std::align_val_t{64}) u8[Capacity]}, publication{mode} {}
    ~CommandRing() {
        ::operator delete[](storage, std::align_val_t{64});
    }
    CommandRing(const CommandRing&) = delete;
    CommandRing& operator=(const CommandRing&) = delete;

    /// Records a command for the target command buffer. build(Extra&) copies the data the
    /// command needs and returns a callable taking the vk::CommandBuffer.
    template <CmdTarget target, typename Build>
    void Record(size_t extra_bytes, Build&& build) {
        using F = std::invoke_result_t<Build&, Extra&>;
        Emit<F>(extra_bytes, build, &ExecCommand<F, target>);
    }

    /// Records a function the command thread runs with the scheduler (sessions, submits).
    template <typename F>
    void RecordControl(F&& fn) {
        using G = std::decay_t<F>;
        auto build = [&](Extra&) -> G { return G(std::forward<F>(fn)); };
        Emit<G>(0, build, &ExecControl<G>);
        PublishHeld(); // PERF-SGT-463: control commands are waited for
    }

    /// PERF-GT7-305: one nobody waits for by itself. While held it is published with the draw's other
    /// commands (Release, and anything that waits for the command thread, publishes it).
    template <typename F>
    void RecordControlHeld(F&& fn) {
        using G = std::decay_t<F>;
        auto build = [&](Extra&) -> G { return G(std::forward<F>(fn)); };
        Emit<G>(0, build, &ExecControl<G>);
    }

    /// Bytes recorded so far (a position the command thread reaches).
    u64 Recorded() const noexcept {
        return head_local;
    }

    /// PERF-SGT-463: while held, recorded commands are published together: at Release(), and
    /// before anything that waits for the command thread (PublishHeld). Recorder side only.
    void Hold() noexcept {
        ++hold_depth;
        held_here = this;
    }
    void Release() noexcept {
        if (--hold_depth == 0) {
            // PERF-GT7-414: several draws are handed over together. Each publication is a full fence and
            // takes the line back from the command thread, which looks at it all the time. Nobody waits for
            // a draw by itself: what is waited for is a control command, and those publish (as do the waits).
            // PERF-GT7-714: a draw that the next one may be put into stays here a little longer.
            const bool more = std::exchange(expects_more, false);
            kept_for_more = more;
            if (++releases_held < DrawsTogether() + (more ? 4u : 0u)) {
                return; // held_here stays: a wait on this thread publishes them
            }
            held_here = nullptr;
            PublishHeld();
        }
    }
    /// PERF-GT7-714: the command just recorded may still be changed: the next Release keeps it.
    void ExpectMore() noexcept {
        expects_more = true;
    }
    /// For waits other threads make too (the presenter's): only the thread that holds the ring
    /// knows what it recorded, and only it may publish.
    void PublishHeldHere() noexcept {
        if (held_here == this) {
            PublishHeld();
        }
    }
    /// SHADGT_DRAWS_TOGETHER: draws handed to the command thread at once (8; 1 = each by itself).
    static u32 DrawsTogether() noexcept {
        static const u32 count = [] {
            const char* env = std::getenv("SHADGT_DRAWS_TOGETHER");
            const unsigned long value = env && *env ? std::strtoul(env, nullptr, 10) : 8;
            return u32(value < 1 ? 1 : value > 64 ? 64 : value);
        }();
        return count;
    }
    /// PERF-GT7-714: the last draw of this thread may still take the next one in.
    static bool ThreadExpectsMore() noexcept {
        return held_here && held_here->kept_for_more;
    }
    /// The thread has no more to record for now: what it still holds is handed over.
    static void PublishThread() noexcept {
        if (CommandRing* const ring = std::exchange(held_here, nullptr)) {
            ring->PublishHeld();
        }
    }
    void PublishHeld() noexcept {
        releases_held = 0;
        if (!PublishesAtJobEnd() && head.load(std::memory_order_relaxed) != head_local) {
            head.store(head_local, std::memory_order_seq_cst);
            if (sleeping.load(std::memory_order_seq_cst)) {
                Wake();
            }
        }
    }

    bool PublishesAtJobEnd() const noexcept {
        return publication == Publication::AtJobEnd;
    }

    u64 FinishJob() noexcept {
        if (PublishesAtJobEnd()) {
#if (defined(_M_X64) || defined(__x86_64__)) && !defined(_M_ARM64EC) && !defined(__arm64ec__)
            // FIX-SGT-285: order earlier host stores before the batched release publication.
            _mm_sfence();
#endif
            head.store(head_local, std::memory_order_release);
        }
        return head_local;
    }

    /// Bytes the command thread replayed so far.
    u64 Replayed() const noexcept {
        return tail.load(std::memory_order_acquire);
    }

    /// Command thread: the published end.
    u64 Published() const noexcept {
        return head.load(std::memory_order_acquire);
    }

    /// Command thread: the command at a position.
    Header* At(u64 position) const noexcept {
        return reinterpret_cast<Header*>(storage + (position & (Capacity - 1)));
    }

    /// Command thread: reports progress.
    void SetReplayed(u64 position) noexcept {
        tail.store(position, std::memory_order_release);
    }

    /// Command thread: waits for commands past `seen` (or a wake).
    void WaitForWork(u64 seen, const std::stop_token& stoken);

    /// Wakes the command thread (to stop it).
    void Wake() noexcept {
        sleeping.store(false, std::memory_order_relaxed);
        wake.fetch_add(1, std::memory_order_release);
        wake.notify_one();
    }

    u64 full_waits{}; ///< Times the recorder waited for space.

    /// PERF-SGT-448: runs once before the next command is recorded (then cleared), so a
    /// recorder can put off a command until something else is recorded after it.
    using PreRecordFn = void (*)(void* context);
    void SetPreRecord(PreRecordFn fn, void* context) noexcept {
        pre_record = fn;
        pre_record_context = context;
    }

private:
    PreRecordFn pre_record = nullptr;
    void* pre_record_context = nullptr;

    template <typename T>
    static T* AlignPtr(T* ptr, size_t align) noexcept {
        const auto value = reinterpret_cast<uintptr_t>(ptr);
        return reinterpret_cast<T*>((value + align - 1) & ~(uintptr_t(align) - 1));
    }

    template <typename F, CmdTarget target>
    static void ExecCommand(Scheduler& scheduler, void* fn) {
        F& f = *static_cast<F*>(fn);
        if constexpr (target == CmdTarget::Slot) {
            f(vk::CommandBuffer{});
        } else {
            f(ReplayCommandBuffer(scheduler, target));
        }
        f.~F();
    }

    template <typename F>
    static void ExecControl(Scheduler& scheduler, void* fn) {
        F& f = *static_cast<F*>(fn);
        f(scheduler);
        f.~F();
    }

    /// Layout: [Header][F][extra data]. F is built in place, after which it copies its data.
    template <typename F, typename Build>
    void Emit(size_t extra_bytes, Build& build, ExecFn exec) {
        static_assert(alignof(F) <= 16);
        if (pre_record) [[unlikely]] { // PERF-SGT-448 (cleared first: it records a command)
            const PreRecordFn fn = std::exchange(pre_record, nullptr);
            fn(pre_record_context);
        }
        const size_t reserve = sizeof(Header) + sizeof(F) + extra_bytes + 32;
        u8* const base = Reserve(reserve);
        u8* const fn_at = base + sizeof(Header);
        Extra extra{fn_at + sizeof(F), base + reserve};
        new (fn_at) F(build(extra));
        auto* header = reinterpret_cast<Header*>(base);
        header->exec = exec;
        header->fn_offset = static_cast<u32>(fn_at - base);
        header->size = static_cast<u32>(AlignPtr(extra.Cursor(), 16) - base);
        Publish(header->size);
    }

    u8* Reserve(size_t bytes) {
        ASSERT_MSG(bytes <= Capacity / 4, "PERF-084: command of {} bytes", bytes);
        size_t offset = head_local & (Capacity - 1);
        const bool wrap = offset + bytes > Capacity;
        const size_t needed = wrap ? bytes + (Capacity - offset) : bytes;
        // PERF-GT7-420: the command thread writes `tail` all the time; it is read again only when the
        // space seen last isn't enough.
        if (head_local + needed - tail_seen > Capacity) {
            tail_seen = tail.load(std::memory_order_acquire);
            if (head_local + needed - tail_seen > Capacity) {
                WaitForSpace(needed);
            }
        }
        if (wrap) {
            auto* header = reinterpret_cast<Header*>(storage + offset);
            header->exec = nullptr;
            header->size = static_cast<u32>(Capacity - offset);
            header->fn_offset = 0;
            head_local += Capacity - offset;
            offset = 0;
        }
#if defined(_M_X64) || defined(__x86_64__)
        {
            // PERF-GT7-423: the command thread read these lines a round ago; the ones due soon, to be written.
            _m_prefetchw(storage + ((offset + 640) & (Capacity - 1)));
            _m_prefetchw(storage + ((offset + 704) & (Capacity - 1)));
        }
#endif
        return storage + offset;
    }

    void WaitForSpace(size_t needed);

    void Publish(u32 bytes) noexcept {
        head_local += bytes;
        if (PublishesAtJobEnd() || hold_depth != 0) {
            return;
        }
        head.store(head_local, std::memory_order_seq_cst);
        if (sleeping.load(std::memory_order_seq_cst)) {
            Wake();
        }
    }

    u8* storage;
    const Publication publication;
    u64 head_local{}; ///< Recorder side.
    u64 tail_seen{};  ///< Recorder side (PERF-GT7-420).
    u32 hold_depth{}; ///< Recorder side (PERF-SGT-463).
    static inline thread_local CommandRing* held_here = nullptr;
    u32 releases_held{}; ///< Recorder side (PERF-GT7-414).
    bool expects_more = false; ///< Recorder side (PERF-GT7-714).
    bool kept_for_more = false; ///< Recorder side (PERF-GT7-714).
    alignas(64) std::atomic<u64> head{};
    alignas(64) std::atomic<u64> tail{};
    alignas(64) std::atomic<u32> wake{};
    std::atomic<bool> sleeping{};
};

class CmdBuf;

/// DIAG-GT7-300: SHADGT_GPU_MARKERS=1 also marks the copies, clears, fills, blits and dispatches
/// recorded through CmdBuf (a GPU fault in one of them left no draw or dispatch unfinished). Null
/// when the markers are off.
struct CommandMarkHooks {
    u32 (*begin)(const CmdBuf& cmd, const char* what, const std::source_location& where,
                 const std::array<u64, 5>& values){};
    void (*end)(const CmdBuf& cmd, u32 id){};
};
inline CommandMarkHooks g_command_marks{};

class CommandMark {
public:
    CommandMark(const CmdBuf& cmd_, const char* what, const std::source_location& where,
                const std::array<u64, 5>& values)
        : cmd{cmd_}, id{g_command_marks.begin ? g_command_marks.begin(cmd_, what, where, values)
                                              : 0} {}
    ~CommandMark() {
        if (id) g_command_marks.end(cmd, id);
    }
    CommandMark(const CommandMark&) = delete;
    CommandMark& operator=(const CommandMark&) = delete;

private:
    const CmdBuf& cmd;
    const u32 id;
};

/// PERF-084: what Scheduler::CommandBuffer() returns. Records into the scheduler's command ring
/// when it has a command thread, else calls the command buffer directly. The methods are the
/// vk::CommandBuffer calls the renderer makes, with the same arguments; data they point at is
/// copied when recorded.
class CmdBuf {
public:
    CmdBuf() noexcept = default;
    explicit CmdBuf(vk::CommandBuffer direct_) noexcept : direct{direct_} {}
    CmdBuf(CommandRing* ring_, CmdTarget target_) noexcept : ring{ring_}, target{target_} {}
    /// PERF-GT7-018: records into the ring for the command buffer at *slot_, which the thread
    /// replaying the ring fills in (a list it makes itself) and reads when it replays.
    CmdBuf(CommandRing* ring_, const vk::CommandBuffer* slot_) noexcept
        : ring{ring_}, slot{slot_} {}

    /// The command buffer of a direct handle (nullptr handle when recording into a ring).
    vk::CommandBuffer Direct() const noexcept {
        return direct;
    }

    /// Whether anything is recorded through this (a direct handle or a ring).
    explicit operator bool() const noexcept {
        return ring != nullptr || direct;
    }

    /// FEAT-SGT-022: the ring this records into (nullptr for a direct handle).
    CommandRing* Ring() const noexcept {
        return ring;
    }

    /// FEAT-SGT-022: the same command buffer (target or list slot), recorded into another ring
    /// whose commands are replayed at a point of this one (a binder thread's ring).
    CmdBuf OnRing(CommandRing* other) const noexcept {
        CmdBuf copy = *this;
        copy.ring = other;
        return copy;
    }

    /// FEAT-SGT-022: a function the replaying thread runs at this point, with the scheduler.
    template <typename F>
    void Control(F&& fn) const {
        ASSERT_MSG(ring, "FEAT-SGT-022: a control command needs a ring");
        ring->RecordControl(std::forward<F>(fn));
    }

    /// PERF-GT7-305: as Control, published with the commands around it.
    template <typename F>
    void ControlHeld(F&& fn) const {
        ASSERT_MSG(ring, "PERF-GT7-305: a control command needs a ring");
        ring->RecordControlHeld(std::forward<F>(fn));
    }

    /// SO-001: commands recorded by a function of the command buffer (shader object binds).
    template <typename F>
    void Run(F&& fn) const {
        Call(std::forward<F>(fn));
    }

    void bindPipeline(vk::PipelineBindPoint bind_point, vk::Pipeline pipeline) const {
        Call([=](vk::CommandBuffer cmd) { cmd.bindPipeline(bind_point, pipeline); });
    }

    void draw(u32 vertex_count, u32 instance_count, u32 first_vertex, u32 first_instance,
              const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "draw", where, {vertex_count, instance_count}};
        Call([=](vk::CommandBuffer cmd) {
            cmd.draw(vertex_count, instance_count, first_vertex, first_instance);
        });
    }

    void drawIndexed(u32 index_count, u32 instance_count, u32 first_index, s32 vertex_offset,
                     u32 first_instance) const {
        Call([=](vk::CommandBuffer cmd) {
            cmd.drawIndexed(index_count, instance_count, first_index, vertex_offset,
                            first_instance);
        });
    }

    /// PERF-GT7-714: a draw whose numbers can be changed until the command thread is given it.
    struct DrawNumbers {
        u32 count, instances, first_instance;
        s32 vertex_offset;
        bool indexed;
    };
    DrawNumbers* drawKept(const DrawNumbers& numbers, u64& at) const {
        if (!ring) {
            if (numbers.indexed) direct.drawIndexed(numbers.count, numbers.instances, 0, numbers.vertex_offset, numbers.first_instance);
            else direct.draw(numbers.count, numbers.instances, u32(numbers.vertex_offset), numbers.first_instance);
            return nullptr;
        }
        at = ring->Recorded();
        DrawNumbers* kept = nullptr;
        Record(CommandRing::Bytes<DrawNumbers>(1), [&](CommandRing::Extra& extra) {
            kept = extra.Copy(&numbers, 1);
            return [kept](vk::CommandBuffer cmd) {
                if (kept->indexed) cmd.drawIndexed(kept->count, kept->instances, 0, kept->vertex_offset, kept->first_instance);
                else cmd.draw(kept->count, kept->instances, u32(kept->vertex_offset), kept->first_instance);
            };
        });
        return kept;
    }

#ifdef RYGT_VR_DEV
    /// DIAG-GT7-887: as drawKept, for a draw whose numbers the card reads.
    struct IndirectNumbers {
        vk::Buffer buffer;
        u64 offset;
        u32 draws, stride;
    };
    IndirectNumbers* drawIndexedIndirectKept(const IndirectNumbers& numbers, u64& at) const {
        if (!ring) {
            direct.drawIndexedIndirect(numbers.buffer, numbers.offset, numbers.draws, numbers.stride);
            return nullptr;
        }
        at = ring->Recorded();
        IndirectNumbers* kept = nullptr;
        Record(CommandRing::Bytes<IndirectNumbers>(1), [&](CommandRing::Extra& extra) {
            kept = extra.Copy(&numbers, 1);
            return [kept](vk::CommandBuffer cmd) { cmd.drawIndexedIndirect(kept->buffer, kept->offset, kept->draws, kept->stride); };
        });
        return kept;
    }
#endif

    void drawIndirect(vk::Buffer buffer, vk::DeviceSize offset, u32 draw_count,
                      u32 stride) const {
        Call([=](vk::CommandBuffer cmd) { cmd.drawIndirect(buffer, offset, draw_count, stride); });
    }

    void drawIndexedIndirect(vk::Buffer buffer, vk::DeviceSize offset, u32 draw_count,
                             u32 stride) const {
        Call([=](vk::CommandBuffer cmd) {
            cmd.drawIndexedIndirect(buffer, offset, draw_count, stride);
        });
    }

    void drawIndirectCount(vk::Buffer buffer, vk::DeviceSize offset, vk::Buffer count_buffer,
                           vk::DeviceSize count_offset, u32 max_draw_count, u32 stride) const {
        Call([=](vk::CommandBuffer cmd) {
            cmd.drawIndirectCount(buffer, offset, count_buffer, count_offset, max_draw_count,
                                  stride);
        });
    }

    void drawIndexedIndirectCount(vk::Buffer buffer, vk::DeviceSize offset,
                                  vk::Buffer count_buffer, vk::DeviceSize count_offset,
                                  u32 max_draw_count, u32 stride) const {
        Call([=](vk::CommandBuffer cmd) {
            cmd.drawIndexedIndirectCount(buffer, offset, count_buffer, count_offset,
                                         max_draw_count, stride);
        });
    }

    void dispatch(u32 x, u32 y, u32 z,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "dispatch", where, {x, y, z}};
#if !defined(NDEBUG)
        DiagNoteDispatch();
#endif
        Call([=](vk::CommandBuffer cmd) { cmd.dispatch(x, y, z); });
    }

    /// NAT-100: runs a recorded secondary command buffer here.
    void executeCommands(vk::CommandBuffer secondary) const {
        Call([=](vk::CommandBuffer cmd) { cmd.executeCommands(secondary); });
    }

    /// PERF-GT7-018: runs a secondary command buffer recorded through `secondary` here; one
    /// recorded into the ring is read from its slot when replayed (the same ring: it was ended
    /// before this is replayed).
    void executeCommands(const CmdBuf& secondary) const {
        if (!secondary.slot) {
            executeCommands(secondary.direct);
            return;
        }
        ASSERT_MSG(ring == secondary.ring, "PERF-GT7-018: a list run from another ring");
        const vk::CommandBuffer* at = secondary.slot;
        Call([at](vk::CommandBuffer cmd) { cmd.executeCommands(*at); });
    }

    /// PERF-GT7-018: ends the command buffer (the ring's lists end where they are replayed).
    void end() const {
        Call([](vk::CommandBuffer cmd) { static_cast<void>(cmd.end()); });
    }

    void resetQueryPool(vk::QueryPool pool, u32 first, u32 count) const {
        Call([=](vk::CommandBuffer cmd) { cmd.resetQueryPool(pool, first, count); });
    }

    /// FIX-SGT-314: the guest's occlusion queries and predication.
    void beginQuery(vk::QueryPool pool, u32 query) const {
        Call([=](vk::CommandBuffer cmd) { cmd.beginQuery(pool, query, {}); });
    }

    void endQuery(vk::QueryPool pool, u32 query) const {
        Call([=](vk::CommandBuffer cmd) { cmd.endQuery(pool, query); });
    }

    void copyQueryPoolResults(vk::QueryPool pool, u32 first, u32 count, vk::Buffer dst,
                              vk::DeviceSize offset, vk::DeviceSize stride,
                              vk::QueryResultFlags flags) const {
        Call([=](vk::CommandBuffer cmd) {
            cmd.copyQueryPoolResults(pool, first, count, dst, offset, stride, flags);
        });
    }

    void beginConditionalRenderingEXT(vk::Buffer buffer, vk::DeviceSize offset,
                                      vk::ConditionalRenderingFlagsEXT flags) const {
        Call([=](vk::CommandBuffer cmd) {
            cmd.beginConditionalRenderingEXT(vk::ConditionalRenderingBeginInfoEXT{
                .buffer = buffer, .offset = offset, .flags = flags});
        });
    }

    void endConditionalRenderingEXT() const {
        Call([](vk::CommandBuffer cmd) { cmd.endConditionalRenderingEXT(); });
    }

    void writeTimestamp2(vk::PipelineStageFlags2 stage, vk::QueryPool pool, u32 query) const {
        Call([=](vk::CommandBuffer cmd) { cmd.writeTimestamp2(stage, pool, query); });
    }

    void writeTimestamp(vk::PipelineStageFlagBits stage, vk::QueryPool pool, u32 query) const {
        Call([=](vk::CommandBuffer cmd) { cmd.writeTimestamp(stage, pool, query); });
    }

    void blitImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                   vk::ImageLayout dst_layout, vk::ImageBlit region, vk::Filter filter,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "blitImage", where, {reinterpret_cast<u64>(static_cast<VkImage>(src)), reinterpret_cast<u64>(static_cast<VkImage>(dst))}};
        Call([=](vk::CommandBuffer cmd) { cmd.blitImage(src, src_layout, dst, dst_layout, region, filter); });
    }

    template <typename F>
    void Invoke(F&& fn) const { Call(std::forward<F>(fn)); }

    void dispatchIndirect(vk::Buffer buffer, vk::DeviceSize offset,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "dispatchIndirect", where, {reinterpret_cast<u64>(static_cast<VkBuffer>(buffer)), offset}};
#if !defined(NDEBUG)
        DiagNoteDispatch();
#endif
        Call([=](vk::CommandBuffer cmd) { cmd.dispatchIndirect(buffer, offset); });
    }

    void bindIndexBuffer(vk::Buffer buffer, vk::DeviceSize offset, vk::IndexType type) const {
        Call([=](vk::CommandBuffer cmd) { cmd.bindIndexBuffer(buffer, offset, type); });
    }

    void bindVertexBuffers(u32 first_binding, u32 binding_count, const vk::Buffer* buffers,
                           const vk::DeviceSize* offsets) const {
        if (!ring) {
            direct.bindVertexBuffers(first_binding, binding_count, buffers, offsets);
            return;
        }
        Record(CommandRing::Bytes<vk::Buffer>(binding_count) +
                   CommandRing::Bytes<vk::DeviceSize>(binding_count),
               [&](CommandRing::Extra& extra) {
                   const auto* b = extra.Copy(buffers, binding_count);
                   const auto* o = extra.Copy(offsets, binding_count);
                   return [=](vk::CommandBuffer cmd) {
                       cmd.bindVertexBuffers(first_binding, binding_count, b, o);
                   };
               });
    }

    void bindVertexBuffers2(u32 first_binding, u32 binding_count, const vk::Buffer* buffers,
                            const vk::DeviceSize* offsets, const vk::DeviceSize* sizes,
                            const vk::DeviceSize* strides) const {
        if (!ring) {
            direct.bindVertexBuffers2(first_binding, binding_count, buffers, offsets, sizes,
                                      strides);
            return;
        }
        Record(CommandRing::Bytes<vk::Buffer>(binding_count) +
                   3 * CommandRing::Bytes<vk::DeviceSize>(binding_count),
               [&](CommandRing::Extra& extra) {
                   const auto* b = extra.Copy(buffers, binding_count);
                   const auto* o = extra.Copy(offsets, binding_count);
                   const auto* sz = extra.Copy(sizes, binding_count);
                   const auto* st = extra.Copy(strides, binding_count);
                   return [=](vk::CommandBuffer cmd) {
                       cmd.bindVertexBuffers2(first_binding, binding_count, b, o, sz, st);
                   };
               });
    }

    void setVertexInputEXT(
        vk::ArrayProxy<const vk::VertexInputBindingDescription2EXT> const& bindings,
        vk::ArrayProxy<const vk::VertexInputAttributeDescription2EXT> const& attributes) const {
        if (!ring) {
            direct.setVertexInputEXT(bindings, attributes);
            return;
        }
        const u32 num_bindings = bindings.size();
        const u32 num_attributes = attributes.size();
        Record(CommandRing::Bytes<vk::VertexInputBindingDescription2EXT>(num_bindings) +
                   CommandRing::Bytes<vk::VertexInputAttributeDescription2EXT>(num_attributes),
               [&](CommandRing::Extra& extra) {
                   const auto* b = extra.Copy(bindings.data(), num_bindings);
                   const auto* a = extra.Copy(attributes.data(), num_attributes);
                   return [=](vk::CommandBuffer cmd) {
                       cmd.setVertexInputEXT(num_bindings, b, num_attributes, a);
                   };
               });
    }

    void pushConstants(vk::PipelineLayout layout, vk::ShaderStageFlags stages, u32 offset,
                       u32 size, const void* values) const {
        if (!ring) {
            direct.pushConstants(layout, stages, offset, size, values);
            return;
        }
        Record(CommandRing::Bytes<u8>(size) + 16, [&](CommandRing::Extra& extra) {
            const auto* data = extra.Copy(static_cast<const u8*>(values), size);
            return [=](vk::CommandBuffer cmd) {
                cmd.pushConstants(layout, stages, offset, size, data);
            };
        });
    }

    void pushDescriptorSetKHR(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout, u32 set,
                              vk::ArrayProxy<const vk::WriteDescriptorSet> const& writes) const {
        if (!ring) {
            direct.pushDescriptorSetKHR(bind_point, layout, set, writes);
            return;
        }
        Record(DescriptorWriteBytes(writes), [&](CommandRing::Extra& extra) {
            const auto* copied = CopyDescriptorWrites(extra, writes);
            const u32 count = writes.size();
            return [=](vk::CommandBuffer cmd) {
                cmd.pushDescriptorSetKHR(bind_point, layout, set, count, copied);
            };
        });
    }

    /// PERF-GTS-371: writes to descriptor sets not bound yet, made where the commands that bind
    /// them are replayed (in order, so before those binds) instead of on the recording thread.
    /// False when there is no ring or a write cannot be copied: the caller writes them itself.
    bool updateDescriptorSets(vk::Device device,
                              vk::ArrayProxy<const vk::WriteDescriptorSet> const& writes) const {
        if (!ring) {
            return false;
        }
        for (const auto& write : writes) {
            if (write.pNext != nullptr) {
                return false;
            }
        }
        Record(DescriptorWriteBytes(writes), [&](CommandRing::Extra& extra) {
            const auto* copied = CopyDescriptorWrites(extra, writes);
            const u32 count = writes.size();
            return [=](vk::CommandBuffer) {
                device.updateDescriptorSets(count, copied, 0, nullptr);
            };
        });
        return true;
    }

    void bindDescriptorSets(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
                            u32 first_set, vk::ArrayProxy<const vk::DescriptorSet> const& sets,
                            vk::ArrayProxy<const u32> const& dynamic_offsets) const {
        if (!ring) {
            direct.bindDescriptorSets(bind_point, layout, first_set, sets, dynamic_offsets);
            return;
        }
        const u32 num_sets = sets.size();
        const u32 num_offsets = dynamic_offsets.size();
        Record(CommandRing::Bytes<vk::DescriptorSet>(num_sets) +
                   CommandRing::Bytes<u32>(num_offsets),
               [&](CommandRing::Extra& extra) {
                   const auto* s = extra.Copy(sets.data(), num_sets);
                   const auto* o = extra.Copy(dynamic_offsets.data(), num_offsets);
                   return [=](vk::CommandBuffer cmd) {
                       cmd.bindDescriptorSets(bind_point, layout, first_set, num_sets, s,
                                              num_offsets, o);
                   };
               });
    }

    void pipelineBarrier2(const vk::DependencyInfo& info,
                          [[maybe_unused]] std::source_location where =
                              std::source_location::current()) const {
#if !defined(NDEBUG)
        DiagNoteCmdBarrier(where);
#endif
        if (!ring) {
            direct.pipelineBarrier2(info);
            return;
        }
        ASSERT(info.pNext == nullptr);
        Record(CommandRing::Bytes<vk::MemoryBarrier2>(info.memoryBarrierCount) +
                   CommandRing::Bytes<vk::BufferMemoryBarrier2>(info.bufferMemoryBarrierCount) +
                   CommandRing::Bytes<vk::ImageMemoryBarrier2>(info.imageMemoryBarrierCount),
               [&](CommandRing::Extra& extra) {
                   vk::DependencyInfo copy = info;
                   copy.pMemoryBarriers =
                       extra.Copy(info.pMemoryBarriers, info.memoryBarrierCount);
                   copy.pBufferMemoryBarriers =
                       extra.Copy(info.pBufferMemoryBarriers, info.bufferMemoryBarrierCount);
                   copy.pImageMemoryBarriers =
                       extra.Copy(info.pImageMemoryBarriers, info.imageMemoryBarrierCount);
                   return [copy](vk::CommandBuffer cmd) { cmd.pipelineBarrier2(copy); };
               });
    }

    void beginRendering(const vk::RenderingInfo& info) const {
        if (!ring) {
            direct.beginRendering(info);
            return;
        }
        // FEAT-GT7-300: the one structure a pass may chain is its shading rates.
        using Rates = vk::RenderingFragmentShadingRateAttachmentInfoKHR;
        const auto* const rates = static_cast<const Rates*>(info.pNext);
        ASSERT(!rates || (rates->sType == Rates::structureType && !rates->pNext));
        Record(CommandRing::Bytes<vk::RenderingAttachmentInfo>(info.colorAttachmentCount + 2) +
                   CommandRing::Bytes<Rates>(rates ? 1 : 0),
               [&](CommandRing::Extra& extra) {
                   vk::RenderingInfo copy = info;
                   copy.pNext = rates ? extra.Copy(rates, 1) : nullptr;
                   copy.pColorAttachments =
                       extra.Copy(info.pColorAttachments, info.colorAttachmentCount);
                   copy.pDepthAttachment = extra.Copy(info.pDepthAttachment, 1);
                   copy.pStencilAttachment = extra.Copy(info.pStencilAttachment, 1);
                   return [copy](vk::CommandBuffer cmd) { cmd.beginRendering(copy); };
               });
    }

    void endRendering() const {
        Call([](vk::CommandBuffer cmd) { cmd.endRendering(); });
    }

    void copyBuffer(vk::Buffer src, vk::Buffer dst,
                    vk::ArrayProxy<const vk::BufferCopy> const& regions,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "copyBuffer", where, {reinterpret_cast<u64>(static_cast<VkBuffer>(src)), reinterpret_cast<u64>(static_cast<VkBuffer>(dst)), regions.empty() ? 0 : u64(regions.front().srcOffset), regions.empty() ? 0 : u64(regions.front().dstOffset), regions.empty() ? 0 : u64(regions.front().size)}};
        if (!ring) {
            direct.copyBuffer(src, dst, regions);
            return;
        }
        RecordRegions(regions, [=](vk::CommandBuffer cmd, u32 count, const vk::BufferCopy* r) {
            cmd.copyBuffer(src, dst, count, r);
        });
    }

    void copyBufferToImage(vk::Buffer src, vk::Image dst, vk::ImageLayout layout,
                           vk::ArrayProxy<const vk::BufferImageCopy> const& regions,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "copyBufferToImage", where, {reinterpret_cast<u64>(static_cast<VkBuffer>(src)), reinterpret_cast<u64>(static_cast<VkImage>(dst)), regions.empty() ? 0 : u64(regions.front().bufferOffset), regions.empty() ? 0 : u64(regions.front().imageExtent.width) << 32 | regions.front().imageExtent.height, regions.size()}};
        if (!ring) {
            direct.copyBufferToImage(src, dst, layout, regions);
            return;
        }
        RecordRegions(regions,
                      [=](vk::CommandBuffer cmd, u32 count, const vk::BufferImageCopy* r) {
                          cmd.copyBufferToImage(src, dst, layout, count, r);
                      });
    }

    void copyImageToBuffer(vk::Image src, vk::ImageLayout layout, vk::Buffer dst,
                           vk::ArrayProxy<const vk::BufferImageCopy> const& regions,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "copyImageToBuffer", where, {reinterpret_cast<u64>(static_cast<VkImage>(src)), reinterpret_cast<u64>(static_cast<VkBuffer>(dst)), regions.empty() ? 0 : u64(regions.front().bufferOffset), regions.empty() ? 0 : u64(regions.front().imageExtent.width) << 32 | regions.front().imageExtent.height, regions.size()}};
        if (!ring) {
            direct.copyImageToBuffer(src, layout, dst, regions);
            return;
        }
        RecordRegions(regions,
                      [=](vk::CommandBuffer cmd, u32 count, const vk::BufferImageCopy* r) {
                          cmd.copyImageToBuffer(src, layout, dst, count, r);
                      });
    }

    void copyImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                   vk::ImageLayout dst_layout,
                   vk::ArrayProxy<const vk::ImageCopy> const& regions,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "copyImage", where, {reinterpret_cast<u64>(static_cast<VkImage>(src)), reinterpret_cast<u64>(static_cast<VkImage>(dst)), regions.empty() ? 0 : u64(regions.front().extent.width) << 32 | regions.front().extent.height, regions.size()}};
        if (!ring) {
            direct.copyImage(src, src_layout, dst, dst_layout, regions);
            return;
        }
        RecordRegions(regions, [=](vk::CommandBuffer cmd, u32 count, const vk::ImageCopy* r) {
            cmd.copyImage(src, src_layout, dst, dst_layout, count, r);
        });
    }

    void resolveImage(vk::Image src, vk::ImageLayout src_layout, vk::Image dst,
                      vk::ImageLayout dst_layout,
                      vk::ArrayProxy<const vk::ImageResolve> const& regions,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "resolveImage", where, {reinterpret_cast<u64>(static_cast<VkImage>(src)), reinterpret_cast<u64>(static_cast<VkImage>(dst))}};
        if (!ring) {
            direct.resolveImage(src, src_layout, dst, dst_layout, regions);
            return;
        }
        RecordRegions(regions, [=](vk::CommandBuffer cmd, u32 count, const vk::ImageResolve* r) {
            cmd.resolveImage(src, src_layout, dst, dst_layout, count, r);
        });
    }

    void clearColorImage(vk::Image image, vk::ImageLayout layout,
                         const vk::ClearColorValue& color,
                         vk::ArrayProxy<const vk::ImageSubresourceRange> const& ranges,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "clearColorImage", where, {reinterpret_cast<u64>(static_cast<VkImage>(image))}};
        if (!ring) {
            direct.clearColorImage(image, layout, color, ranges);
            return;
        }
        RecordRegions(ranges,
                      [=](vk::CommandBuffer cmd, u32 count, const vk::ImageSubresourceRange* r) {
                          cmd.clearColorImage(image, layout, &color, count, r);
                      });
    }

    void clearDepthStencilImage(vk::Image image, vk::ImageLayout layout,
                                const vk::ClearDepthStencilValue& value,
                                vk::ArrayProxy<const vk::ImageSubresourceRange> const& ranges,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "clearDepthStencilImage", where, {reinterpret_cast<u64>(static_cast<VkImage>(image))}};
        if (!ring) {
            direct.clearDepthStencilImage(image, layout, value, ranges);
            return;
        }
        RecordRegions(ranges,
                      [=](vk::CommandBuffer cmd, u32 count, const vk::ImageSubresourceRange* r) {
                          cmd.clearDepthStencilImage(image, layout, &value, count, r);
                      });
    }

    void fillBuffer(vk::Buffer dst, vk::DeviceSize offset, vk::DeviceSize size, u32 data,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "fillBuffer", where, {reinterpret_cast<u64>(static_cast<VkBuffer>(dst)), offset, size, data}};
        Call([=](vk::CommandBuffer cmd) { cmd.fillBuffer(dst, offset, size, data); });
    }

    void updateBuffer(vk::Buffer dst, vk::DeviceSize offset, vk::DeviceSize size,
                      const void* data,
        const std::source_location& where = std::source_location::current()) const {
        const CommandMark mark{*this, "updateBuffer", where, {reinterpret_cast<u64>(static_cast<VkBuffer>(dst)), offset, size}};
        if (!ring) {
            direct.updateBuffer(dst, offset, size, data);
            return;
        }
        Record(CommandRing::Bytes<u8>(size) + 16, [&](CommandRing::Extra& extra) {
            const auto* copied = extra.Copy(static_cast<const u8*>(data), size);
            return [=](vk::CommandBuffer cmd) { cmd.updateBuffer(dst, offset, size, copied); };
        });
    }

    void setViewport(u32 first, vk::ArrayProxy<const vk::Viewport> const& viewports) const {
        if (!ring) {
            direct.setViewport(first, viewports);
            return;
        }
        RecordRegions(viewports, [=](vk::CommandBuffer cmd, u32 count, const vk::Viewport* v) {
            cmd.setViewport(first, count, v);
        });
    }

    void setScissor(u32 first, vk::ArrayProxy<const vk::Rect2D> const& scissors) const {
        if (!ring) {
            direct.setScissor(first, scissors);
            return;
        }
        RecordRegions(scissors, [=](vk::CommandBuffer cmd, u32 count, const vk::Rect2D* s) {
            cmd.setScissor(first, count, s);
        });
    }

    void setViewportWithCount(vk::ArrayProxy<const vk::Viewport> const& viewports) const {
        if (!ring) {
            direct.setViewportWithCount(viewports);
            return;
        }
        RecordRegions(viewports, [](vk::CommandBuffer cmd, u32 count, const vk::Viewport* v) {
            cmd.setViewportWithCount(count, v);
        });
    }

    void setScissorWithCount(vk::ArrayProxy<const vk::Rect2D> const& scissors) const {
        if (!ring) {
            direct.setScissorWithCount(scissors);
            return;
        }
        RecordRegions(scissors, [](vk::CommandBuffer cmd, u32 count, const vk::Rect2D* s) {
            cmd.setScissorWithCount(count, s);
        });
    }

    void setColorWriteMaskEXT(u32 first_attachment,
                              vk::ArrayProxy<const vk::ColorComponentFlags> const& masks) const {
        if (!ring) {
            direct.setColorWriteMaskEXT(first_attachment, masks);
            return;
        }
        RecordRegions(masks,
                      [=](vk::CommandBuffer cmd, u32 count, const vk::ColorComponentFlags* m) {
                          cmd.setColorWriteMaskEXT(first_attachment, count, m);
                      });
    }

    void setBlendConstants(const float constants[4]) const {
        const std::array<float, 4> values{constants[0], constants[1], constants[2], constants[3]};
        Call([=](vk::CommandBuffer cmd) { cmd.setBlendConstants(values.data()); });
    }

    void setDepthTestEnable(bool enable) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setDepthTestEnable(enable); });
    }
    void setDepthWriteEnable(bool enable) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setDepthWriteEnable(enable); });
    }
    void setDepthCompareOp(vk::CompareOp op) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setDepthCompareOp(op); });
    }
    void setDepthBoundsTestEnable(bool enable) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setDepthBoundsTestEnable(enable); });
    }
    void setDepthBounds(float min, float max) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setDepthBounds(min, max); });
    }
    void setDepthBiasEnable(bool enable) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setDepthBiasEnable(enable); });
    }
    void setDepthBias(float constant, float clamp, float slope) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setDepthBias(constant, clamp, slope); });
    }
    void setStencilTestEnable(bool enable) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setStencilTestEnable(enable); });
    }
    void setStencilOp(vk::StencilFaceFlags faces, vk::StencilOp fail, vk::StencilOp pass,
                      vk::StencilOp depth_fail, vk::CompareOp compare) const {
        Call([=](vk::CommandBuffer cmd) {
            cmd.setStencilOp(faces, fail, pass, depth_fail, compare);
        });
    }
    void setStencilReference(vk::StencilFaceFlags faces, u32 reference) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setStencilReference(faces, reference); });
    }
    void setStencilWriteMask(vk::StencilFaceFlags faces, u32 mask) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setStencilWriteMask(faces, mask); });
    }
    void setStencilCompareMask(vk::StencilFaceFlags faces, u32 mask) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setStencilCompareMask(faces, mask); });
    }
    void setPrimitiveRestartEnable(bool enable) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setPrimitiveRestartEnable(enable); });
    }
    void setRasterizerDiscardEnable(bool enable) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setRasterizerDiscardEnable(enable); });
    }
    void setCullMode(vk::CullModeFlags mode) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setCullMode(mode); });
    }
    void setFrontFace(vk::FrontFace face) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setFrontFace(face); });
    }
    void setLineWidth(float width) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setLineWidth(width); });
    }
    void setAttachmentFeedbackLoopEnableEXT(vk::ImageAspectFlags aspects) const {
        Call([=](vk::CommandBuffer cmd) { cmd.setAttachmentFeedbackLoopEnableEXT(aspects); });
    }
    /// NEO-GTS-508: the locations are copied with the command.
    void setSampleLocationsEXT(const vk::SampleLocationsInfoEXT& info) const {
        if (!ring) {
            direct.setSampleLocationsEXT(info);
            return;
        }
        ASSERT(info.pNext == nullptr);
        const u32 count = info.sampleLocationsCount;
        Record(CommandRing::Bytes<vk::SampleLocationEXT>(count), [&](CommandRing::Extra& extra) {
            vk::SampleLocationsInfoEXT copy = info;
            copy.pSampleLocations = extra.Copy(info.pSampleLocations, count);
            return [copy](vk::CommandBuffer cmd) { cmd.setSampleLocationsEXT(copy); };
        });
    }

    void beginDebugUtilsLabelEXT(const vk::DebugUtilsLabelEXT& label) const {
        if (!ring) {
            direct.beginDebugUtilsLabelEXT(label);
            return;
        }
        RecordLabel(label, false);
    }
    void insertDebugUtilsLabelEXT(const vk::DebugUtilsLabelEXT& label) const {
        if (!ring) {
            direct.insertDebugUtilsLabelEXT(label);
            return;
        }
        RecordLabel(label, true);
    }
    void endDebugUtilsLabelEXT() const {
        Call([](vk::CommandBuffer cmd) { cmd.endDebugUtilsLabelEXT(); });
    }

private:
    /// A command without data to copy.
    template <typename F>
    void Call(F&& fn) const {
        if (!ring) {
            fn(direct);
            return;
        }
        Record(0, [&](CommandRing::Extra&) { return std::forward<F>(fn); });
    }

    template <typename Build>
    void Record(size_t extra_bytes, Build&& build) const {
        if (slot) {
            // PERF-GT7-018: the command goes to the list at the slot, not the session's.
            ring->Record<CmdTarget::Slot>(extra_bytes, [&](CommandRing::Extra& extra) {
                return [at = slot, fn = build(extra)](vk::CommandBuffer) mutable { fn(*at); };
            });
            return;
        }
        if (target == CmdTarget::Primary) {
            ring->Record<CmdTarget::Primary>(extra_bytes, build);
        } else {
            ring->Record<CmdTarget::Upload>(extra_bytes, build);
        }
    }

    template <typename T, typename F>
    void RecordRegions(vk::ArrayProxy<const T> const& regions, F fn) const {
        const u32 count = regions.size();
        Record(CommandRing::Bytes<T>(count), [&](CommandRing::Extra& extra) {
            const T* copied = extra.Copy(regions.data(), count);
            return [=](vk::CommandBuffer cmd) { fn(cmd, count, copied); };
        });
    }

    void RecordLabel(const vk::DebugUtilsLabelEXT& label, bool insert) const {
        const size_t length = label.pLabelName ? std::strlen(label.pLabelName) : 0;
        Record(length + 1, [&](CommandRing::Extra& extra) {
            char* name = extra.Alloc<char>(length + 1);
            if (length != 0) {
                std::memcpy(name, label.pLabelName, length);
            }
            name[length] = '\0';
            vk::DebugUtilsLabelEXT copy = label;
            copy.pLabelName = name;
            return [copy, insert](vk::CommandBuffer cmd) {
                if (insert) {
                    cmd.insertDebugUtilsLabelEXT(copy);
                } else {
                    cmd.beginDebugUtilsLabelEXT(copy);
                }
            };
        });
    }

    static bool UsesImageInfo(vk::DescriptorType type) noexcept {
        switch (type) {
        case vk::DescriptorType::eSampler:
        case vk::DescriptorType::eCombinedImageSampler:
        case vk::DescriptorType::eSampledImage:
        case vk::DescriptorType::eStorageImage:
        case vk::DescriptorType::eInputAttachment:
            return true;
        default:
            return false;
        }
    }

    static bool UsesTexelBuffer(vk::DescriptorType type) noexcept {
        return type == vk::DescriptorType::eUniformTexelBuffer ||
               type == vk::DescriptorType::eStorageTexelBuffer;
    }

    static size_t DescriptorWriteBytes(vk::ArrayProxy<const vk::WriteDescriptorSet> const& writes) {
        size_t bytes = CommandRing::Bytes<vk::WriteDescriptorSet>(writes.size());
        for (const auto& write : writes) {
            if (UsesImageInfo(write.descriptorType)) {
                bytes += CommandRing::Bytes<vk::DescriptorImageInfo>(write.descriptorCount);
            } else if (UsesTexelBuffer(write.descriptorType)) {
                bytes += CommandRing::Bytes<vk::BufferView>(write.descriptorCount);
            } else {
                bytes += CommandRing::Bytes<vk::DescriptorBufferInfo>(write.descriptorCount);
            }
        }
        return bytes;
    }

    static const vk::WriteDescriptorSet* CopyDescriptorWrites(
        CommandRing::Extra& extra, vk::ArrayProxy<const vk::WriteDescriptorSet> const& writes) {
        auto* copied = extra.Copy(writes.data(), writes.size());
        for (u32 i = 0; i < writes.size(); ++i) {
            auto& write = copied[i];
            ASSERT(write.pNext == nullptr);
            if (UsesImageInfo(write.descriptorType)) {
                write.pImageInfo = extra.Copy(write.pImageInfo, write.descriptorCount);
                write.pBufferInfo = nullptr;
                write.pTexelBufferView = nullptr;
            } else if (UsesTexelBuffer(write.descriptorType)) {
                write.pTexelBufferView = extra.Copy(write.pTexelBufferView, write.descriptorCount);
                write.pImageInfo = nullptr;
                write.pBufferInfo = nullptr;
            } else {
                write.pBufferInfo = extra.Copy(write.pBufferInfo, write.descriptorCount);
                write.pImageInfo = nullptr;
                write.pTexelBufferView = nullptr;
            }
        }
        return copied;
    }

    vk::CommandBuffer direct{};
    CommandRing* ring{};
    CmdTarget target{CmdTarget::Primary};
    const vk::CommandBuffer* slot{}; ///< PERF-GT7-018
};

} // namespace Vulkan
