#ifndef CORE_LIBS_PRX_LIBSCEAUDIOOUT_SRC_PADSOUNDCARD_HPP
#define CORE_LIBS_PRX_LIBSCEAUDIOOUT_SRC_PADSOUNDCARD_HPP

#include <string>
#include "SDL.h"
#include "AudioOut2PadMix.hpp"

struct PadSoundCard {
    SDL_AudioDeviceID device = 0;
    AudioOut2PadLayout layout;
    std::string name;
};

// Opens the first DualSense sound card (USB only: there is none over Bluetooth) for queued 48 kHz
// float frames of layout.channels, already playing. Returns device 0 when there is none, or when it
// cannot be opened (logged). SDL's audio must be initialized.
PadSoundCard OpenPadSoundCard(Uint16 samples);

#endif
