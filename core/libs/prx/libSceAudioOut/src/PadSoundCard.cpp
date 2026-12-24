#include "PadSoundCard.hpp"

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
