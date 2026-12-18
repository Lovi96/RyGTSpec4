#pragma once
#include <cstdint>
#include <string>
#include "ryty_gpu/ryty_camera_settings.h"
namespace Ryty::Camera {
void DrawOverlay();
void ToggleOverlay();
void ResetOverlayLayout();
void CloseOverlay();
bool OverlayOpen();
void PublishStick(float x, float y, bool focused);
void RequestView(View view);
Store& Presets();
void InitializeRuntime();
std::uint32_t CurrentCar();
View CurrentView();
std::string CarName(std::uint32_t id);
std::string RuntimeStatus();
std::string RuntimeDiagnostics();
float NativeFov(View view);
// Whether the game's camera hooks are installed (GT Sport's, or GT7's driving cameras:
// FEAT-GT7-259); RuntimeStatus says why not.
bool CameraHooksReady();
// FEAT-SGT-316: GT7's race view field of view, for every race camera, which the runtime's race view
// scale applies (FEAT-GT7-258). RaceFovMode() is true in GT7.
enum class RaceFovStatus : int {
    Waiting = 0,     // the game has not set up its pad yet
    Active = 1,      // the race view follows the setting
    Unavailable = 2, // RYGT_GT7_FOV=0, or a GT7 version the runtime does not know
    NoRuntime = 3,   // libScePad.prx is older than this renderer
};
bool RaceFovMode();
// Hands the stored value to the runtime until it has answered, and returns where that stands.
RaceFovStatus SyncRaceFov();
// Stores a new value and hands it to the runtime.
void SetRaceFov(float percent);
float MinimumHeight(View view);
} // namespace Ryty::Camera
