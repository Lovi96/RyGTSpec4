#include <cstdlib>
#include <cstdio>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <vector>
#include <prx/libc/include/General.hpp>

#include "SDL.h"
#include "SceTypes.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include "PadSoundCard.hpp"

static constexpr int PORT_TYPE_MAIN = 0;
static constexpr int PORT_TYPE_BGM = 1;
static constexpr int PORT_TYPE_VOICE = 2;
static constexpr int PORT_TYPE_PERSONAL = 3;
static constexpr int PORT_TYPE_PADSPK = 4;
static constexpr int PORT_TYPE_VIBRATION = 10;
static constexpr int PORT_TYPE_AUDIO3D = 126;
static constexpr int PORT_TYPE_AUX = 127;

static constexpr int PORTS_MAX = 32;
static constexpr int DEFAULT_VOLUME = 32768;
static constexpr std::uint32_t FORMAT_MASK = 0xFFu;
static constexpr std::uint64_t TARGET_LATENCY_US = 40000;
static constexpr std::uint64_t DRAIN_TIMEOUT_US = 200000;
static constexpr std::uint64_t DRAIN_SLEEP_US = 1000;

// FEAT-RT-174: the controller speaker port.
static constexpr std::uint64_t PAD_PROBE_INTERVAL_US = 2000000;
static constexpr std::uint32_t PAD_CUSHION_MS = 40;
static constexpr std::uint32_t PAD_MAX_QUEUED_MS = 80;
static constexpr std::uint32_t PAD_SAMPLE_RATE = 48000;   // what OpenPadSoundCard opens
static constexpr Uint16 PAD_DEVICE_SAMPLES = 512;
static constexpr int PAD_VOLUME_MAX = 400;

enum class Format {
    Unknown,
    S16Mono,
    S16Stereo,
    S16_8Ch,
    F32Mono,
    F32Stereo,
    F32_8Ch,
    S16_8ChStd,
    F32_8ChStd,
};

static bool formatIsFloat(Format f) {
    return f == Format::F32Mono || f == Format::F32Stereo ||
           f == Format::F32_8Ch || f == Format::F32_8ChStd;
}

static bool formatIsStd(Format f) {
    return f == Format::S16_8ChStd || f == Format::F32_8ChStd;
}

static int channelsForFormat(Format f) {
    switch (f) {
        case Format::S16Mono:
        case Format::F32Mono:
            return 1;
        case Format::S16Stereo:
        case Format::F32Stereo:
            return 2;
        case Format::S16_8Ch:
        case Format::F32_8Ch:
        case Format::S16_8ChStd:
        case Format::F32_8ChStd:
            return 8;
        default:
            throw std::runtime_error("channelsForFormat: unknown format");
    }
}

static SDL_AudioFormat sdlFormat(Format f) {
    return formatIsFloat(f) ? AUDIO_F32SYS : AUDIO_S16SYS;
}

static std::uint32_t bytesPerSample(Format f) {
    return formatIsFloat(f) ? sizeof(float) : sizeof(std::int16_t);
}

struct Port {
    bool used = false;
    int type = 0;
    std::uint32_t samplesNum = 0;
    std::uint32_t freq = 0;
    Format format = Format::Unknown;
    int channels = 0;
    int volume[8] = {};
    std::uint64_t lastOutputTime = 0;
    SDL_AudioDeviceID device = 0;
    SDL_AudioSpec spec = {};
    float tracePeak = 0.0f;   // APS5_TRACE_AUDIOOUT: loudest sample since the last report
    std::uint32_t traceBlocks = 0;
    PadSoundCard pad;                       // PORT_TYPE_PADSPK: the controller's sound card, when there is one
    std::uint64_t nextPadProbe = 0;
    std::uint64_t nextPadRoute = 0;
    std::vector<float> padFrames;
};

static std::mutex g_mutex;
static Port g_ports[PORTS_MAX];
static bool g_sdlInitialized = false;
static PadSpeakerRoute g_padRoute;

static bool ensureSdlAudio() {
    if (g_sdlInitialized) {
        return true;
    }
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
        return false;
    }
    g_sdlInitialized = true;
    return true;
}

static bool openDevice(Port& port) {
    if (!ensureSdlAudio()) {
        return false;
    }
    SDL_AudioSpec desired{};
    desired.freq = static_cast<int>(port.freq);
    desired.format = sdlFormat(port.format);
    desired.channels = static_cast<Uint8>(port.channels);
    desired.samples = static_cast<Uint16>(port.samplesNum);
    desired.callback = nullptr;
    SDL_AudioSpec obtained{};
    port.device = SDL_OpenAudioDevice(nullptr, 0, &desired, &obtained, SDL_AUDIO_ALLOW_ANY_CHANGE);
    if (port.device == 0) {
        return false;
    }
    port.spec = obtained;
    SDL_PauseAudioDevice(port.device, 0);
    return true;
}

static void closeDevice(Port& port) {
    if (port.device != 0 && SDL_WasInit(SDL_INIT_AUDIO) != 0) {
        SDL_ClearQueuedAudio(port.device);
        SDL_CloseAudioDevice(port.device);
    }
    port.device = 0;
    port.spec = {};
}

// RYGT_PAD_SPEAKER: 0 leaves the controller speaker's sounds in the main output, otherwise their
// volume on the controller in percent (100 when unset).
static int padSpeakerPercent() {
    static const int percent = [] {
        const char* value = std::getenv("RYGT_PAD_SPEAKER");
        return value != nullptr && *value != '\0' ? std::clamp(std::atoi(value), 0, PAD_VOLUME_MAX) : 100;
    }();
    return percent;
}

static void closePadCard(Port& port) {
    if (port.pad.device == 0) return;
    if (SDL_WasInit(SDL_INIT_AUDIO) != 0) {
        SDL_ClearQueuedAudio(port.pad.device);
        SDL_CloseAudioDevice(port.pad.device);
    }
    port.pad = {};
    g_padRoute.Close();
}

// Follows the controller being plugged in and pulled out.
static bool updatePadCard(Port& port) {
    if (port.type != PORT_TYPE_PADSPK || port.channels > 2 || port.freq != PAD_SAMPLE_RATE || padSpeakerPercent() == 0) return false;
    const std::uint64_t now = sceKernelGetProcessTime();
    if (port.pad.device != 0 && SDL_GetAudioDeviceStatus(port.pad.device) == SDL_AUDIO_STOPPED) {
        std::fprintf(stderr, "[audioout] the controller's sound card went away: its speaker's sounds play in the main output\n");
        closePadCard(port);
        port.nextPadProbe = now + PAD_PROBE_INTERVAL_US;
    }
    if (port.pad.device == 0 && now >= port.nextPadProbe && ensureSdlAudio()) {
        port.nextPadProbe = now + PAD_PROBE_INTERVAL_US;
        port.pad = OpenPadSoundCard(PAD_DEVICE_SAMPLES);
        if (port.pad.device != 0) {
            if (port.device != 0) SDL_ClearQueuedAudio(port.device);
            std::fprintf(stderr, "[audioout] FEAT-RT-174 the controller speaker's sounds play on '%s'\n", port.pad.name.c_str());
        }
    }
    if (port.pad.device != 0 && now >= port.nextPadRoute) {
        port.nextPadRoute = now + PAD_PROBE_INTERVAL_US;
        g_padRoute.Update();
    }
    return port.pad.device != 0;
}

// Whether queueAudio waits for this port's sound card, which is what paces the game.
static bool pacedByDevice(const Port& port) {
    return port.device != 0 && port.pad.device == 0;
}

// Never waits: the port plays beside the main output, whose device paces the game, and the two
// sound cards' clocks drift apart.
static void queuePadSpeaker(Port& port, const void* data) {
    const std::uint32_t channels = static_cast<std::uint32_t>(port.channels);
    const float gain = static_cast<float>(padSpeakerPercent()) / 100.0f;
    const float volume[2] = {gain * port.volume[0] / DEFAULT_VOLUME, gain * port.volume[channels - 1] / DEFAULT_VOLUME};
    std::vector<float> mix(static_cast<std::size_t>(port.samplesNum) * AUDIO_OUT2_PAD_CHANNELS, 0.0f);
    for (std::uint32_t frame = 0; frame < port.samplesNum; frame++) {
        float in[2] = {};
        for (std::uint32_t c = 0; c < channels; c++) {
            const std::size_t index = static_cast<std::size_t>(frame) * channels + c;
            in[c] = formatIsFloat(port.format) ? static_cast<const float*>(data)[index]
                                               : static_cast<float>(static_cast<const std::int16_t*>(data)[index]) / 32768.0f;
        }
        AudioOut2AccumulatePadFrame(AudioOut2Route::PadSpeaker, in, channels, volume, &mix[static_cast<std::size_t>(frame) * AUDIO_OUT2_PAD_CHANNELS]);
    }
    AudioOut2FinishPadMix(mix.data(), port.samplesNum);
    port.padFrames.resize(static_cast<std::size_t>(port.samplesNum) * port.pad.layout.channels);
    AudioOut2WritePadFrames(mix.data(), port.pad.layout, port.padFrames.data(), port.samplesNum);

    const std::uint32_t bytesPerMs = PAD_SAMPLE_RATE / 1000 * port.pad.layout.channels * sizeof(float);
    const std::uint32_t queued = SDL_GetQueuedAudioSize(port.pad.device);
    if (queued > PAD_MAX_QUEUED_MS * bytesPerMs) return;
    if (queued == 0) {
        const std::vector<float> silence(PAD_CUSHION_MS * bytesPerMs / sizeof(float), 0.0f);
        SDL_QueueAudio(port.pad.device, silence.data(), PAD_CUSHION_MS * bytesPerMs);
    }
    SDL_QueueAudio(port.pad.device, port.padFrames.data(), static_cast<Uint32>(port.padFrames.size() * sizeof(float)));
}

static constexpr std::uint32_t STD_8CH_MAP[8] = {0, 1, 2, 3, 6, 7, 4, 5};

static const void* prepareBuffer(const Port& port, const void* data, std::vector<std::uint8_t>& buf) {
    const auto frames = port.samplesNum;
    const auto ch = static_cast<std::uint32_t>(port.channels);
    const auto bps = bytesPerSample(port.format);
    const auto size = frames * ch * bps;

    bool volumeChanged = false;
    for (std::uint32_t i = 0; i < ch; i++) {
        if (port.volume[i] != DEFAULT_VOLUME) {
            volumeChanged = true;
            break;
        }
    }

    if (!volumeChanged && !formatIsStd(port.format)) {
        return data;
    }

    buf.resize(size);
    const bool isStd = formatIsStd(port.format) && ch == 8;

    if (formatIsFloat(port.format)) {
        auto* dst = reinterpret_cast<float*>(buf.data());
        const auto* src = static_cast<const float*>(data);
        for (std::uint32_t fr = 0; fr < frames; fr++) {
            for (std::uint32_t c = 0; c < ch; c++) {
                const auto srcCh = isStd ? STD_8CH_MAP[c] : c;
                dst[fr * ch + c] = src[fr * ch + srcCh] *
                    (static_cast<float>(port.volume[c]) / static_cast<float>(DEFAULT_VOLUME));
            }
        }
    } else {
        auto* dst = reinterpret_cast<std::int16_t*>(buf.data());
        const auto* src = static_cast<const std::int16_t*>(data);
        for (std::uint32_t fr = 0; fr < frames; fr++) {
            for (std::uint32_t c = 0; c < ch; c++) {
                const auto srcCh = isStd ? STD_8CH_MAP[c] : c;
                std::int64_t s = static_cast<std::int64_t>(src[fr * ch + srcCh]) *
                    port.volume[c] / DEFAULT_VOLUME;
                s = std::clamp(s,
                    static_cast<std::int64_t>(std::numeric_limits<std::int16_t>::min()),
                    static_cast<std::int64_t>(std::numeric_limits<std::int16_t>::max()));
                dst[fr * ch + c] = static_cast<std::int16_t>(s);
            }
        }
    }
    return buf.data();
}

// APS5_TRACE_AUDIOOUT: how loud each port is, to tell silence from sound without listening.
static void traceLevel(Port& port, const void* data) {
    static const bool trace = std::getenv("APS5_TRACE_AUDIOOUT") != nullptr;
    if (!trace || data == nullptr) {
        return;
    }
    const std::size_t samples = static_cast<std::size_t>(port.samplesNum) * port.channels;
    const bool isFloat = port.format == Format::F32Mono || port.format == Format::F32Stereo ||
                         port.format == Format::F32_8Ch || port.format == Format::F32_8ChStd;
    for (std::size_t i = 0; i < samples; ++i) {
        const float value = isFloat ? static_cast<const float*>(data)[i]
                                    : static_cast<const std::int16_t*>(data)[i] / 32768.0f;
        port.tracePeak = std::max(port.tracePeak, value < 0 ? -value : value);
    }
    if (++port.traceBlocks % 200 == 0) {
        std::fprintf(stderr, "[audioout] port %d (type %d): peak %.4f over the last 200 blocks\n",
                     static_cast<int>(&port - g_ports) + 1, port.type, port.tracePeak);
        port.tracePeak = 0.0f;
    }
}

static void queueAudio(Port& port, const void* data) {
    if (data != nullptr && updatePadCard(port)) {
        queuePadSpeaker(port, data);
        return;
    }
    // Without an SDL device there is nothing to queue: the callers already sleep for the block's
    // duration so the game's timing holds. A null pointer is the documented way to wait until the
    // port's queued audio has been output (sceAudioOutOutput(handle, NULL)); it queues nothing.
    if (port.device == 0) return;
    if (data == nullptr) {
        const std::uint64_t waitStart = sceKernelGetProcessTime();
        while (SDL_GetQueuedAudioSize(port.device) > 0) {
            if (sceKernelGetProcessTime() - waitStart > DRAIN_TIMEOUT_US) {
                SDL_ClearQueuedAudio(port.device);
                break;
            }
            struct timespec req{};
            req.tv_sec = 0;
            req.tv_nsec = static_cast<long>(DRAIN_SLEEP_US * 1000ULL);
            nanosleep(&req, nullptr);
        }
        return;
    }

    std::vector<std::uint8_t> prepareBuf;
    const void* prepared = prepareBuffer(port, data, prepareBuf);
    const std::uint32_t preparedSize = port.samplesNum *
        static_cast<std::uint32_t>(port.channels) * bytesPerSample(port.format);

    SDL_AudioCVT cvt{};
    const int cvtResult = SDL_BuildAudioCVT(
        &cvt,
        sdlFormat(port.format), static_cast<Uint8>(port.channels), static_cast<int>(port.freq),
        port.spec.format, port.spec.channels, port.spec.freq);

    if (cvtResult < 0) {
        throw std::runtime_error(std::string("SDL_BuildAudioCVT: ") + SDL_GetError());
    }

    const void* queueData = prepared;
    std::uint32_t queueSize = preparedSize;
    std::vector<std::uint8_t> convertBuf;

    if (cvtResult > 0) {
        convertBuf.resize(static_cast<std::size_t>(preparedSize) * cvt.len_mult);
        std::memcpy(convertBuf.data(), prepared, preparedSize);
        cvt.buf = convertBuf.data();
        cvt.len = static_cast<int>(preparedSize);
        if (SDL_ConvertAudio(&cvt) < 0) {
            throw std::runtime_error(std::string("SDL_ConvertAudio: ") + SDL_GetError());
        }
        queueData = cvt.buf;
        queueSize = static_cast<std::uint32_t>(cvt.len_cvt);
    }

    const std::uint64_t bufferUs = port.freq != 0
        ? (1000000ULL * port.samplesNum) / port.freq
        : 0;
    const std::uint32_t buffers = bufferUs != 0
        ? static_cast<std::uint32_t>((TARGET_LATENCY_US + bufferUs - 1) / bufferUs)
        : 2u;
    const std::uint32_t minQueued = queueSize * std::clamp(buffers, 2u, 16u);
    const std::uint64_t waitStart = sceKernelGetProcessTime();

    while (SDL_GetQueuedAudioSize(port.device) > minQueued) {
        if (sceKernelGetProcessTime() - waitStart > DRAIN_TIMEOUT_US) {
            SDL_ClearQueuedAudio(port.device);
            break;
        }
        struct timespec req{};
        req.tv_sec = 0;
        req.tv_nsec = static_cast<long>(DRAIN_SLEEP_US * 1000ULL);
        nanosleep(&req, nullptr);
    }

    if (SDL_QueueAudio(port.device, queueData, queueSize) < 0) {
        throw std::runtime_error(std::string("SDL_QueueAudio: ") + SDL_GetError());
    }
    // APS5_LOG_OUT("device=%u type=%d bytes=%u queued=%u", port.device, port.type, queueSize, SDL_GetQueuedAudioSize(port.device));
}

static bool portTypeValid(int type) {
    return (type >= PORT_TYPE_MAIN && type <= PORT_TYPE_PADSPK) ||
           type == PORT_TYPE_VIBRATION ||
           type == PORT_TYPE_AUDIO3D ||
           type == PORT_TYPE_AUX;
}

static Port* getPort(int handle) {
    const int idx = handle - 1;
    if (idx < 0 || idx >= PORTS_MAX || !g_ports[idx].used) {
        return nullptr;
    }
    return &g_ports[idx];
}

extern "C" {

int APS5_VABI sceAudioOutDeviceIdOpen() {
    return 0;
}

int APS5_VABI sceAudioOutInit() {
    return 0;
}

int APS5_VABI sceAudioOutOpen(int userId, int type, int index, std::uint32_t len,
    std::uint32_t freq, std::uint32_t param) {
    (void)userId;
    if (!portTypeValid(type)) {
        return -2144993270;
    }
    if (len == 0) {
        return -2144993274;
    }
    if (freq == 0) {
        return -2144993272;
    }
    if (index != 0) {
        throw std::runtime_error("sceAudioOutOpen: index != 0 not supported");
    }

    Format format = Format::Unknown;
    switch (param & FORMAT_MASK) {
        case 0: format = Format::S16Mono; break;
        case 1: format = Format::S16Stereo; break;
        case 2: format = Format::S16_8Ch; break;
        case 3: format = Format::F32Mono; break;
        case 4: format = Format::F32Stereo; break;
        case 5: format = Format::F32_8Ch; break;
        case 6: format = Format::S16_8ChStd; break;
        case 7: format = Format::F32_8ChStd; break;
        default:
            throw std::runtime_error("sceAudioOutOpen: unknown format param");
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    for (int i = 0; i < PORTS_MAX; i++) {
        if (!g_ports[i].used) {
            Port& port = g_ports[i];
            port.used = true;
            port.type = type;
            port.samplesNum = len;
            port.freq = freq;
            port.format = format;
            port.channels = channelsForFormat(format);
            port.lastOutputTime = 0;
            for (int c = 0; c < port.channels; c++) {
                port.volume[c] = DEFAULT_VOLUME;
            }
            if (type != PORT_TYPE_VIBRATION) {
                openDevice(port);
            }
            static const bool trace = std::getenv("APS5_TRACE_AUDIOOUT") != nullptr;
            if (trace) std::fprintf(stderr, "[audioout] port %d: type %d, %u samples at %u Hz, format %d, device %u\n", i + 1, type, len, freq, static_cast<int>(format), static_cast<unsigned>(port.device));
            return i + 1;
        }
    }
    return -2144993275;
}

int APS5_VABI sceAudioOutClose(int handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Port* port = getPort(handle);
    if (port == nullptr) {
        return -2144993277;
    }
    closePadCard(*port);
    closeDevice(*port);
    *port = Port{};
    return 0;
}

int APS5_VABI sceAudioOutOutput(int handle, const void* ptr) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Port* port = getPort(handle);
    if (port == nullptr) {
        return -2144993277;
    }

    const std::uint64_t blockUs = (1000000ULL * port->samplesNum) / port->freq;
    const std::uint64_t now = sceKernelGetProcessTime();
    const std::uint64_t next = port->lastOutputTime + blockUs;
    if (next > now && !pacedByDevice(*port)) {
        const std::uint64_t waitUs = next - now;
        struct timespec req{};
        req.tv_sec = static_cast<time_t>(waitUs / 1000000ULL);
        req.tv_nsec = static_cast<long>((waitUs % 1000000ULL) * 1000ULL);
        nanosleep(&req, nullptr);
    }

    traceLevel(*port, ptr);
    queueAudio(*port, ptr);
    port->lastOutputTime = sceKernelGetProcessTime();
    return static_cast<int>(port->samplesNum);
}

int APS5_VABI sceAudioOutOutputs(AudioOutOutputParam* param, std::uint32_t num) {
    if (param == nullptr || num == 0) {
        return -2144993276;
    }

    std::lock_guard<std::mutex> lock(g_mutex);

    for (std::uint32_t i = 0; i < num; i++) {
        if (getPort(param[i].handle) == nullptr) {
            return -2144993277;
        }
    }

    Port& first = *getPort(param[0].handle);
    const std::uint64_t blockUs = (1000000ULL * first.samplesNum) / first.freq;
    const std::uint64_t now = sceKernelGetProcessTime();

    std::uint64_t maxWait = 0;
    for (std::uint32_t i = 0; i < num; i++) {
        Port& p = *getPort(param[i].handle);
        const std::uint64_t next = p.lastOutputTime + blockUs;
        const std::uint64_t wait = next > now ? next - now : 0;
        if (wait > maxWait) {
            maxWait = wait;
        }
    }

    bool anyDevice = false;
    for (std::uint32_t i = 0; i < num; i++) {
        if (pacedByDevice(*getPort(param[i].handle))) {
            anyDevice = true;
            break;
        }
    }

    if (maxWait != 0 && !anyDevice) {
        struct timespec req{};
        req.tv_sec = static_cast<time_t>(maxWait / 1000000ULL);
        req.tv_nsec = static_cast<long>((maxWait % 1000000ULL) * 1000ULL);
        nanosleep(&req, nullptr);
    }

    for (std::uint32_t i = 0; i < num; i++) {
        if (auto* port = getPort(param[i].handle)) {
            traceLevel(*port, param[i].ptr);
            queueAudio(*port, param[i].ptr);
        }
    }

    const std::uint64_t done = sceKernelGetProcessTime();
    for (std::uint32_t i = 0; i < num; i++) {
        if (auto* port = getPort(param[i].handle)) port->lastOutputTime = done;
    }

    return static_cast<int>(first.samplesNum);
}

int APS5_VABI sceAudioOutSetVolume(int handle, std::uint32_t flag, int* vol) {
    if (vol == nullptr) {
        return -2144993276;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    Port* port = getPort(handle);
    if (port == nullptr) {
        return -2144993277;
    }
    const bool isStd = formatIsStd(port->format);
    for (int i = 0; i < port->channels; i++, flag >>= 1u) {
        if ((flag & 1u) == 0) {
            continue;
        }
        int srcIdx = i;
        if (isStd) {
            if (i == 4) srcIdx = 6;
            else if (i == 5) srcIdx = 7;
            else if (i == 6) srcIdx = 4;
            else if (i == 7) srcIdx = 5;
        }
        port->volume[i] = vol[srcIdx];
    }
    return 0;
}

int APS5_VABI sceAudioOutGetPortState(int handle, AudioOutPortState* state) {
    if (state == nullptr) {
        return -2144993276;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    Port* port = getPort(handle);
    if (port == nullptr) {
        return -2144993277;
    }
    state->rerouteCounter = 0;
    state->volume = 127;
    state->flag = 0;
    state->activeState = 0;
    state->reserved[0] = 0;
    switch (port->type) {
        case PORT_TYPE_MAIN:
        case PORT_TYPE_BGM:
        case PORT_TYPE_AUDIO3D:
            state->output = 1;
            state->channel = static_cast<std::uint8_t>(port->channels > 2 ? 2 : port->channels);
            break;
        case PORT_TYPE_VOICE:
        case PORT_TYPE_PERSONAL:
            state->output = 0x40;
            state->channel = 1;
            break;
        case PORT_TYPE_PADSPK:
        case PORT_TYPE_VIBRATION:
            state->output = 4;
            state->channel = 1;
            break;
        case PORT_TYPE_AUX:
            state->output = 0x80;
            state->channel = 0;
            break;
        default:
            throw std::runtime_error("sceAudioOutGetPortState: unknown port type");
    }
    return 0;
}

int APS5_VABI sceAudioOutSetMixLevelPadSpk(void) {
 NotImplemented_nid_no_patch(__func__);
 return 0;
}

}
