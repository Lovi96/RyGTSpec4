#include "PadSoundCard.hpp"

#include <cstdint>
#include <cstdio>

#include "prx/libc/include/General.hpp"
#include "AudioOut2Internal.hpp"

PadSoundCard OpenPadSoundCard(Uint16 samples) {
    PadSoundCard card;
    const int count = SDL_GetNumAudioDevices(0);
    for (int index = 0; index < count; index++) {
        const char* listed = SDL_GetAudioDeviceName(index, 0);
        if (!AudioOut2IsPadAudioDevice(listed)) continue;
        card.name = listed;
        SDL_AudioSpec native{};
        if (SDL_GetAudioDeviceSpec(index, 0, &native) == 0 && native.channels != 0 && native.channels != AUDIO_OUT2_PAD_CHANNELS) continue;
        card.layout = AudioOut2PadLayoutForDriver(SDL_GetCurrentAudioDriver());
        SDL_AudioSpec desired{};
        desired.freq = static_cast<int>(AUDIO_OUT2_SAMPLE_RATE);
        desired.format = AUDIO_F32SYS;
        desired.channels = static_cast<Uint8>(card.layout.channels);
        desired.samples = samples;
        desired.callback = nullptr;
        SDL_AudioSpec obtained{};
        card.device = SDL_OpenAudioDevice(card.name.c_str(), 0, &desired, &obtained, 0);
        if (card.device == 0) {
            APS5_LOG_ERR("AudioOut: could not open the controller sound card '%s': %s", card.name.c_str(), SDL_GetError());
        } else {
            SDL_PauseAudioDevice(card.device, 0);
        }
        return card;
    }
    return card;
}

// The DualSense's USB reports, as in Linux's hid-playstation.
static constexpr unsigned short SONY_VENDOR = 0x054c;
static constexpr unsigned short DUALSENSE_PRODUCTS[] = {0x0ce6, 0x0df2};   // DualSense, DualSense Edge
static constexpr int USB_REPORT_BYTES = 64;
static constexpr std::uint8_t USB_INPUT_REPORT = 0x01;
static constexpr int INPUT_JACK_STATUS = 54;
static constexpr std::uint8_t JACK_HEADPHONES = 0x01;
static constexpr int FIRST_REPORT_TIMEOUT_MS = 50;
static constexpr int MAX_BUFFERED_REPORTS = 1024;
// Looking for the controller holds up the sound: give up after a few tries, until it is plugged in again.
static constexpr int MAX_FAILED_OPENS = 5;

bool PadSpeakerRoute::ReadJack(int timeoutMs) {
    std::uint8_t report[USB_REPORT_BYTES + 16];
    bool read = false;
    // The oldest buffered report comes first; the last one says what is plugged in now.
    for (int count = 0; count < MAX_BUFFERED_REPORTS; count++) {
        const int size = SDL_hid_read_timeout(m_device, report, sizeof(report), read ? 0 : timeoutMs);
        if (size < 0) return false;
        if (size == 0) break;
        // Over Bluetooth the reports are other ones, and there is no sound card.
        if (size != USB_REPORT_BYTES || report[0] != USB_INPUT_REPORT) return false;
        m_headphones = (report[INPUT_JACK_STATUS] & JACK_HEADPHONES) != 0;
        read = true;
    }
    return read || timeoutMs == 0;
}

bool PadSpeakerRoute::Open() {
    for (const auto product : DUALSENSE_PRODUCTS) {
        SDL_hid_device_info* const list = SDL_hid_enumerate(SONY_VENDOR, product);
        for (const auto* info = list; info != nullptr && m_device == nullptr; info = info->next) {
            m_device = SDL_hid_open_path(info->path, 0);
            if (m_device != nullptr && !ReadJack(FIRST_REPORT_TIMEOUT_MS)) {
                SDL_hid_close(m_device);
                m_device = nullptr;
            }
        }
        SDL_hid_free_enumeration(list);
        if (m_device != nullptr) return true;
    }
    return false;
}

bool PadSpeakerRoute::Send(bool speaker) {
    // Only the fields the two flag bytes name are taken: rumble, triggers and lights stay as they are.
    std::uint8_t report[48] = {};
    report[0] = 0x02;
    report[1] = 0x80 | 0x20;          // sound path, speaker volume
    report[2] = 0x80;                 // speaker amplifier
    if (speaker) {
        report[6] = 0x64;             // full speaker volume
        report[8] = 0x30;             // right channel to the speaker, headphones off
        report[38] = 0x02;            // +6 dB
    }
    return SDL_hid_write(m_device, report, sizeof(report)) >= 0;
}

void PadSpeakerRoute::Update() {
    if (m_device == nullptr) {
        if (m_failedOpens >= MAX_FAILED_OPENS) return;
        if (!Open()) {
            if (++m_failedOpens == MAX_FAILED_OPENS) std::fprintf(stderr, "[audioout] could not switch the DualSense's speaker on: no USB controller answered\n");
            return;
        }
        m_failedOpens = 0;
    } else if (!ReadJack(0)) {
        SDL_hid_close(m_device);
        m_device = nullptr;
        m_speaker = -1;
        return;
    }
    const int speaker = m_headphones ? 0 : 1;
    if (speaker == m_speaker) return;
    if (!Send(speaker != 0)) {
        std::fprintf(stderr, "[audioout] the DualSense did not take the sound path: %s\n", SDL_GetError());
        return;
    }
    m_speaker = speaker;
    std::fprintf(stderr, "[audioout] the DualSense plays through its %s\n", speaker != 0 ? "speaker" : "headphone jack");
}

void PadSpeakerRoute::Close() {
    m_failedOpens = 0;
    if (m_device == nullptr) return;
    if (m_speaker == 1) Send(false);
    SDL_hid_close(m_device);
    m_device = nullptr;
    m_speaker = -1;
}
