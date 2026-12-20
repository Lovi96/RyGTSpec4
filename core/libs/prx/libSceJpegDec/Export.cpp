// libSceJpegDec, the PS4 JPEG decoder (FEAT-RT-145: the module GT7 decodes its car
// photos with). GT7's Used Car Dealership, Brand Central and garage pictures all
// come out of this library; while it was only a stub the game drew its grey
// "no picture" placeholder everywhere a photo belonged and its thumbnail tasks
// never finished.
//
// The entry points, their validation and the memory size follow shadps4's
// jpegdec.cpp; the decoding itself is the runtime's own Decoder::Jpeg.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "Decoder/Jpeg.hpp"
#include "SceTypes.hpp"

namespace {

constexpr std::int32_t kOk = 0;
constexpr std::int32_t kInvalidAddr = static_cast<std::int32_t>(0x80640101);
constexpr std::int32_t kInvalidSize = static_cast<std::int32_t>(0x80640102);
constexpr std::int32_t kInvalidParam = static_cast<std::int32_t>(0x80640103);
constexpr std::int32_t kInvalidHandle = static_cast<std::int32_t>(0x80640104);
constexpr std::int32_t kInvalidData = static_cast<std::int32_t>(0x80640105);
constexpr std::int32_t kDecodeError = static_cast<std::int32_t>(0x80640106);
constexpr std::int32_t kInvalidWorkMemory = static_cast<std::int32_t>(0x80640107);

constexpr std::uint32_t kDecodeModeNormal = 0;
constexpr std::uint32_t kDecodeModeMjpeg = 1;
constexpr std::uint32_t kMaxWidth = 0xFFFF;

constexpr std::uint32_t kPixelFormatRgba = 0;
constexpr std::uint32_t kPixelFormatBgra = 1;
constexpr std::uint32_t kPixelFormatY8 = 11;

constexpr std::uint32_t kColorSpaceUnknown = 0;
constexpr std::uint32_t kColorSpaceYcc = 1;
constexpr std::uint32_t kColorSpaceGrayscale = 2;

struct DecHandle {
    DecHandle* handle;
    std::uint32_t handle_size;
    std::uint32_t decode_mode;
    std::uint32_t max_width;
    std::uint32_t stride_or_aux;
};

struct DecCreateParam {
    std::uint32_t size;
    std::uint32_t decode_mode;
    std::uint32_t max_width;
};

struct DecParseParam {
    const void* jpeg_addr;
    std::uint32_t jpeg_size;
    std::uint16_t decode_mode;
    std::uint16_t downscale_ratio;
};
static_assert(sizeof(DecParseParam) == 0x10);

struct DecImageInfo {
    std::uint32_t image_width;
    std::uint32_t image_height;
    std::uint16_t color_space;
    std::uint16_t num_components;
    std::uint8_t component_id[4];
    std::uint8_t sampling_factor[4];
    std::uint32_t decode_mode;
    std::uint32_t required_decode_mode;
    std::uint32_t output_width;
    std::uint32_t output_height;
};
static_assert(sizeof(DecImageInfo) == 0x24);

struct DecDecodeParam {
    const void* jpeg_addr;
    void* image_addr;
    void* aux_addr;
    std::uint32_t jpeg_size;
    std::uint32_t image_size;
    std::uint32_t aux_size;
    std::uint16_t decode_mode;
    std::uint16_t downscale_ratio;
    std::uint16_t pixel_format;
    std::uint16_t alpha_value;
    std::uint32_t image_pitch;
};
static_assert(sizeof(DecDecodeParam) == 0x30);

inline bool IsRatio(std::uint32_t ratio) {
    return ratio == 1 || ratio == 2 || ratio == 4 || ratio == 8;
}

inline std::uint32_t AlignUp(std::uint32_t value, std::uint32_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

// A handle the game handed back has to be ours, at the alignment we place it at.
bool ValidHandle(const DecHandle* handle) {
    return handle != nullptr && (reinterpret_cast<std::uintptr_t>(handle) % 0x20) == 0 &&
           handle->handle == handle && handle->handle_size == sizeof(DecCreateParam);
}

std::int32_t QueryMemorySize(const DecCreateParam* param) {
    if (param == nullptr) {
        return kInvalidAddr;
    }
    if (param->size != sizeof(DecCreateParam)) {
        return kInvalidSize;
    }
    // FEAT-RT-145: GT7 passes its own decode mode (0x10000 for the Used Cars photos) and
    // max_width 1, and refusing either made Create impossible: the game asked for the size,
    // got 0x80640103 back and never decoded a single photo. The mode only picks which formula
    // below is used, and the width is only a hint; our decoder never writes to the caller's
    // work buffer, so neither value can make the request invalid.
    std::uint32_t width = param->max_width;
    if (width == 0 || width > kMaxWidth) {
        width = 1200; // what GT7's car photos measure; only sizes the scratch buffer
    }
    // Room for the coefficients of one row, the pixels it produces and the state
    // a decode keeps between calls.
    std::uint32_t aligned = AlignUp(width, 0x20) | 0x10;
    std::uint32_t size = param->decode_mode == kDecodeModeMjpeg ? (aligned << 5) * 5
                                                                : (aligned << 4) * 3;
    size += aligned * 6;
    size += 0x7360;
    return static_cast<std::int32_t>(size);
}

struct SofInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t components = 0;
    std::uint8_t ids[4] = {};
    std::uint8_t factors[4] = {};
};

std::optional<SofInfo> ReadSof(const std::uint8_t* data, std::uint32_t size) {
    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8) {
        return std::nullopt;
    }
    std::uint32_t at = 2;
    while (at + 4 <= size) {
        if (data[at] != 0xFF) {
            ++at;
            continue;
        }
        const std::uint8_t marker = data[at + 1];
        if (marker == 0xFF) {
            ++at;
            continue;
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            at += 2;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) {
            return std::nullopt;
        }
        const std::uint32_t length = (std::uint32_t{data[at + 2]} << 8) | data[at + 3];
        if (length < 2 || at + 2 + length > size) {
            return std::nullopt;
        }
        const bool is_sof = (marker >= 0xC0 && marker <= 0xC2) || (marker >= 0xC5 && marker <= 0xC7) ||
                            (marker >= 0xC9 && marker <= 0xCB) || (marker >= 0xCD && marker <= 0xCF);
        if (is_sof) {
            if (length < 8) {
                return std::nullopt;
            }
            const std::uint8_t* const sof = data + at + 4;
            SofInfo info{};
            info.height = (std::uint32_t{sof[1]} << 8) | sof[2];
            info.width = (std::uint32_t{sof[3]} << 8) | sof[4];
            info.components = sof[5];
            if (info.width == 0 || info.height == 0 || info.components == 0 || info.components > 4) {
                return std::nullopt;
            }
            if (length < 8u + info.components * 3u) {
                return std::nullopt;
            }
            for (std::uint32_t i = 0; i < info.components; ++i) {
                info.ids[i] = sof[6 + i * 3];
                info.factors[i] = sof[7 + i * 3];
            }
            return info;
        }
        at += 2 + length;
    }
    return std::nullopt;
}

void FillImageInfo(DecImageInfo* info, std::uint32_t width, std::uint32_t height,
                   std::uint32_t components, std::uint32_t ratio, std::uint32_t decode_mode) {
    if (info == nullptr) {
        return;
    }
    std::memset(info, 0, sizeof(*info));
    info->image_width = width;
    info->image_height = height;
    info->color_space = components == 1 ? kColorSpaceGrayscale : kColorSpaceYcc;
    info->num_components = static_cast<std::uint16_t>(components);
    info->component_id[0] = 1;
    info->component_id[1] = 2;
    info->component_id[2] = 3;
    info->sampling_factor[0] = 0x22;
    info->sampling_factor[1] = 0x11;
    info->sampling_factor[2] = 0x11;
    info->decode_mode = decode_mode;
    info->required_decode_mode = 1;
    info->output_width = (width + ratio - 1) / ratio;
    info->output_height = (height + ratio - 1) / ratio;
}

} // namespace

extern "C" {

std::int32_t APS5_VABI sceJpegDecQueryMemorySize(const DecCreateParam* param) {
    return QueryMemorySize(param);
}

std::int32_t APS5_VABI sceJpegDecCreate(const DecCreateParam* param, void* memory,
                                        std::uint32_t memory_size, DecHandle** handle) {
    if (param == nullptr || memory == nullptr) {
        return kInvalidAddr;
    }
    const std::int32_t required = QueryMemorySize(param);
    if (required < 0) {
        return required;
    }
    if (handle == nullptr) {
        return kInvalidAddr;
    }
    // FEAT-RT-145: a buffer smaller than the formula asks for is not a failure either. Our
    // decode keeps its pixels in its own memory and never reads or writes `memory`.
    auto* const dec = reinterpret_cast<DecHandle*>(
        (reinterpret_cast<std::uintptr_t>(memory) + 0x1F) & ~std::uintptr_t{0x1F});
    dec->handle = dec;
    dec->handle_size = sizeof(DecCreateParam);
    dec->decode_mode = param->decode_mode;
    dec->max_width = param->max_width <= 1 ? 0 : AlignUp(param->max_width, 0x20);
    dec->stride_or_aux = 0;
    *handle = dec;
    return kOk;
}

std::int32_t APS5_VABI sceJpegDecDelete(DecHandle* handle) {
    if (!ValidHandle(handle)) {
        return kInvalidHandle;
    }
    handle->handle = nullptr;
    return kOk;
}

std::int32_t APS5_VABI sceJpegDecParseHeader(const DecParseParam* param, DecImageInfo* image_info) {
    if (param == nullptr || param->jpeg_addr == nullptr) {
        return kInvalidAddr;
    }
    if (param->jpeg_size == 0) {
        return kInvalidSize;
    }
    // The game passes its own values here, and neither is an error: the picture's real size
    // comes from its own header, and a downscale factor outside 1/2/4/8 is taken as full size.
    // Refusing them made ParseHeader fail on every call, which left GT7's car photos with no
    // image info at all (that was the grey card).
    const std::uint32_t ratio = IsRatio(param->downscale_ratio) ? param->downscale_ratio : 1;
    if (image_info == nullptr) {
        return kInvalidAddr;
    }
    const auto* const data = static_cast<const std::uint8_t*>(param->jpeg_addr);
    if (param->jpeg_size < 2 || data[0] != 0xFF || data[1] != 0xD8) {
        return kInvalidData;
    }
    const auto sof = ReadSof(data, param->jpeg_size);
    if (!sof) {
        return kDecodeError;
    }
    std::uint32_t max_h = 0;
    std::uint32_t density = 0;
    for (std::uint32_t i = 0; i < sof->components; ++i) {
        const std::uint32_t h = sof->factors[i] >> 4;
        const std::uint32_t v = sof->factors[i] & 0xF;
        max_h = std::max(max_h, h);
        density += h * v;
    }
    const std::uint32_t scale = max_h != 0 ? 96 / (max_h * 8) : 12;
    FillImageInfo(image_info, sof->width, sof->height, sof->components, ratio,
                  param->decode_mode);
    for (std::uint32_t i = 0; i < sof->components && i < 4; ++i) {
        image_info->component_id[i] = sof->ids[i];
        image_info->sampling_factor[i] = sof->factors[i];
    }
    image_info->required_decode_mode =
        sof->components == 1 ? 1 : (density * scale < 0x25 ? 1 : 2);
    return kOk;
}

std::int32_t APS5_VABI sceJpegDecDecode(DecHandle* handle, const DecDecodeParam* param,
                                        DecImageInfo* image_info) {
    if (!ValidHandle(handle)) {
        return kInvalidHandle;
    }
    if (param == nullptr || param->jpeg_addr == nullptr || param->image_addr == nullptr) {
        return kInvalidAddr;
    }
    if (param->jpeg_size == 0 || param->image_size == 0) {
        return kInvalidSize;
    }
    // Same as ParseHeader: the game's own values here are not errors, an unknown downscale
    // factor is taken as full size.
    const std::uint32_t ratio = IsRatio(param->downscale_ratio) ? param->downscale_ratio : 1;
    if (param->pixel_format != kPixelFormatRgba && param->pixel_format != kPixelFormatBgra &&
        param->pixel_format != kPixelFormatY8) {
        return kInvalidParam;
    }
    if (param->alpha_value > 0xFF) {
        return kInvalidParam;
    }
    const auto* const jpeg = static_cast<const std::uint8_t*>(param->jpeg_addr);
    const auto decoded = Decoder::Jpeg::Decode(std::span<const std::uint8_t>(jpeg, param->jpeg_size));
    if (!decoded) {
        return kDecodeError;
    }
    const std::uint32_t width = decoded->width;
    const std::uint32_t height = decoded->height;
    const std::uint32_t channels = decoded->channels;
    if (width == 0 || height == 0 || channels == 0 || decoded->pixels.empty()) {
        return kDecodeError;
    }
    if (handle->max_width != 0 && width > handle->max_width) {
        return kInvalidWorkMemory;
    }
    const std::uint32_t out_w = (width + ratio - 1) / ratio;
    const std::uint32_t out_h = (height + ratio - 1) / ratio;
    const bool y8 = param->pixel_format == kPixelFormatY8;
    const std::uint32_t bpp = y8 ? 1 : 4;
    const std::uint32_t min_pitch = out_w * bpp;
    std::uint32_t pitch = min_pitch;
    if (param->image_pitch != 0) {
        if (!y8 && (param->image_pitch % 4) != 0) {
            return kInvalidParam;
        }
        if (param->image_pitch < min_pitch) {
            return kInvalidParam;
        }
        if (static_cast<std::uint64_t>(param->image_pitch) * out_h > param->image_size) {
            return kInvalidParam;
        }
        pitch = param->image_pitch;
    } else if (static_cast<std::uint64_t>(min_pitch) * out_h > param->image_size) {
        return kInvalidSize;
    }
    auto* const out = static_cast<std::uint8_t*>(param->image_addr);
    const std::uint8_t alpha = param->alpha_value != 0 ? static_cast<std::uint8_t>(param->alpha_value)
                                                       : 0xFF;
    for (std::uint32_t y = 0; y < out_h; ++y) {
        const std::uint32_t sy = std::min(y * ratio, height - 1);
        const std::uint8_t* const src = decoded->pixels.data() + sy * width * channels;
        std::uint8_t* const row = out + static_cast<std::size_t>(y) * pitch;
        for (std::uint32_t x = 0; x < out_w; ++x) {
            const std::uint32_t sx = std::min(x * ratio, width - 1);
            const std::uint8_t* const px = src + static_cast<std::size_t>(sx) * channels;
            const std::uint8_t r = channels >= 3 ? px[0] : px[0];
            const std::uint8_t g = channels >= 3 ? px[1] : px[0];
            const std::uint8_t b = channels >= 3 ? px[2] : px[0];
            if (y8) {
                row[x] = static_cast<std::uint8_t>((r * 77 + g * 150 + b * 29) >> 8);
                continue;
            }
            std::uint8_t* const dst = row + static_cast<std::size_t>(x) * 4;
            const std::uint8_t out_alpha =
                param->alpha_value != 0 ? alpha : (channels >= 4 ? px[3] : alpha);
            if (param->pixel_format == kPixelFormatBgra) {
                dst[0] = b;
                dst[1] = g;
                dst[2] = r;
            } else {
                dst[0] = r;
                dst[1] = g;
                dst[2] = b;
            }
            dst[3] = out_alpha;
        }
    }
    FillImageInfo(image_info, width, height, channels, ratio, param->decode_mode);
    if (image_info != nullptr) {
        image_info->required_decode_mode = 1;
        image_info->output_width = out_w;
        image_info->output_height = out_h;
    }
    return static_cast<std::int32_t>((out_w << 16) | (out_h & 0xFFFF));
}

std::int32_t APS5_VABI sceJpegDecDecodeWithInputControl(DecHandle* handle,
                                                        const DecDecodeParam* param,
                                                        DecImageInfo* image_info) {
    return sceJpegDecDecode(handle, param, image_info);
}

} // extern "C"
