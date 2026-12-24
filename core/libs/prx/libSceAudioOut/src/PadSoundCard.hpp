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

// A DualSense sends its sound card's sound to its headphone jack, plugged or not, until it is told
// to use its speaker. Call Update() now and then: the speaker plays while nothing is in the jack.
class PadSpeakerRoute {
public:
    void Update();
    // Back to the jack, as the controller starts.
    void Close();

private:
    bool Open();
    bool ReadJack(int timeoutMs);
    bool Send(bool speaker);

    SDL_hid_device* m_device = nullptr;
    int m_failedOpens = 0;
    bool m_headphones = false;
    int m_speaker = -1;   // what was last sent; -1 for nothing yet
};

#endif
