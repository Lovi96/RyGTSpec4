// Entry for the renderer library (libSceVideoOut.prx, which also exports libSceGnmDriver): opens
// the window on its own thread, then registers shadGT's Gnm driver and video output.

#include <windows.h>
#include <tlhelp32.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iterator>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <nlohmann/json.hpp>

#include "common/diagnostics.h"
#include "common/game_title.h"
#include "common/old_switch_names.h"
#include "ryty_gpu/ryty_rig.h"
#include "ryty_gpu/ryty_upscale.h"
#include "common/guest_clock.h"
#include "common/mapping_writeback_gate.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/perf_monitor.h"
#include "common/scm_rev.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/user_settings.h"
#include "core/libraries/gnmdriver/gnmdriver.h"
#include "core/libraries/ime/ime.h"
#include "core/libraries/ime/ime_dialog.h"
#include "core/libraries/videoout/video_out.h"
#include "core/memory.h"
#include "ryty_gpu/native/job_walker.h"
#include "ryty_gpu/native/cpu_stack_registry.h"
#include "ryty_gpu/fault_xstate_check.h"
#include "common/decoder.h"
#include "core/signals.h"
#include "core/loader/symbols_resolver.h"
#include "input/controller.h"
#include "ryty_gpu/ryty_framegen.h"
#include "video_core/buffer_cache/import_hold.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "ryty_gpu/ryty_input_bridge.h"
#include "ryty_gpu/ryty_camera.h"
#include "ryty_gpu/ryty_library.h"
#include "ryty_gpu/ryty_upscaler_status.h"
#include "ryty_gpu/ryty_vr_cards.h"
#include "ryty_gpu/native/gts_hooks.h"
#include "ryty_gpu/native/image_registry.h"
#include "ryty_gpu/native/job_walker.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#include "core/debug_state.h"
#include "imgui.h"
#if defined(RYTY_GPU) && !defined(ENABLE_DISCORD_RPC)
#error "RyGT renderer builds must include Discord RPC support"
#endif
#ifdef ENABLE_DISCORD_RPC
#include "common/discord_rpc_handler.h"
#include "core/file_format/psf.h"
#endif
#include <chrono>
#include <cmath>

#ifdef RYGT_PGO_TRAIN
// The game deliberately uses TerminateProcess, which skips LLVM's atexit writer.
extern "C" int __llvm_profile_write_file();
extern "C" void __llvm_profile_initialize_file();
#endif

namespace Libraries::SystemService {
void NoteGameDrew(); // ryty_stubs.cpp: the splash screen ends at the game's first drawn frame
}
namespace Vulkan {
bool RytyPrepareStatus(std::string& title, std::string& detail, float& fraction, bool& paused); // FEAT-SGT-315
void RytyPrepareCleanExit(); // FEAT-SGT-332
void RytyWatchWrites(std::uint64_t address, std::uint32_t ms, std::string label); // ryty_write_watch.cpp
}

Frontend::WindowSDL* g_window = nullptr;

namespace {

std::mutex g_window_mutex;
std::condition_variable g_window_cv;
bool g_window_ready = false;
bool g_renderer_ready = false;

// The window's title, by the game the renderer runs (GAME-001): GT Sport's is "GTSport". GT7's is
// the TITLE from app0\sce_sys\param.sfo next to the exe, as ryGT7's DisplayWindow titles it, or
// "Gran Turismo 7": since /app0 is read from the game folders (FEAT-GTS-259) that file is usually
// not next to the exe. -DSHADGT_BRANDING=RyGT7 still gives every game GT7's.
std::string WindowTitle() {
#ifndef SHADGT_BRANDING_RYGT7
    if (!Common::IsGt7()) {
        return "GTSport";
    }
#endif
    {
    const auto sfo = Common::App0Folder(Common::FS::GetUserPath(Common::FS::PathType::UserDir).parent_path()) /
                     "sce_sys" / "param.sfo";
    std::error_code error;
    if (PSF psf; std::filesystem::exists(sfo, error) && psf.Open(sfo)) {
        if (const auto name = psf.GetString("TITLE"); name && !name->empty()) {
            return std::string(name->begin(), name->end());
        }
    }
    }
    return "Gran Turismo 7";
}

// FIX-SGT-037: the window's icon is the game's own sce_sys\icon0.png, found as /app0 is: app0\<serial>
// (or app0) next to the exe, then the update= and game= folders of <serial>.RyGT.ini (FEAT-GTS-259:
// the game is read from those, so the file is usually not next to the exe). Empty when none is found:
// SetIcon then gives the built-in one (GAME-001).
std::vector<u8> GameIconPng() {
    const auto root = Common::FS::GetUserPath(Common::FS::PathType::UserDir).parent_path();
    std::vector<std::filesystem::path> folders{Common::App0Folder(root)};
    std::ifstream ini(Common::RygtIniPath(root));
    std::string game, update, line;
    while (std::getline(ini, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("update=", 0) == 0) update = line.substr(7);
        else if (line.rfind("game=", 0) == 0) game = line.substr(5);
    }
    if (!update.empty()) folders.emplace_back(std::u8string(update.begin(), update.end())); // UTF-8, as the launcher writes it
    if (!game.empty()) folders.emplace_back(std::u8string(game.begin(), game.end()));
    for (const auto& folder : folders) {
        std::error_code error;
        const auto icon = folder / "sce_sys" / "icon0.png";
        if (!std::filesystem::is_regular_file(icon, error)) continue;
        std::ifstream file(icon, std::ios::binary);
        std::vector<u8> png((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (!png.empty()) return png;
    }
    return {};
}

void RunWindowThread() {
    auto* controllers = Common::Singleton<Input::GameControllers>::Instance();
    static const std::string window_title = WindowTitle();
    static Frontend::WindowSDL window(EmulatorSettings.GetWindowWidth(),
                                      EmulatorSettings.GetWindowHeight(), controllers,
                                      window_title);
    // FIX-SGT-037: the game's own icon0.png; without it the built-in one (GAME-001).
    window.SetIcon(GameIconPng());
    {
        std::scoped_lock lock{g_window_mutex};
        g_window = &window;
        g_window_ready = true;
    }
    g_window_cv.notify_all();
    // Events reach ImGui, which the presenter initializes, so they are handled only once it
    // exists. FIX-GTS-474: meanwhile the window's messages are still taken from Windows (SDL
    // queues them for the loop below), or after 5 s Windows calls it "Not Responding" while the
    // renderer starts (the manifest merge, a large driver cache).
    {
        std::unique_lock lock{g_window_mutex};
        while (!g_window_cv.wait_for(lock, std::chrono::milliseconds{50},
                                     [] { return g_renderer_ready; })) {
            lock.unlock();
            SDL_PumpEvents();
            lock.lock();
        }
    }
    window.InitTimers();
    while (window.IsOpen()) {
        window.WaitEvent();
        if (const auto status = Vulkan::RytyUpscalerStatus::Take()) { // FSR-204
            int width = 0, height = 0;
            SDL_GetWindowSizeInPixels(window.GetSDLWindow(), &width, &height);
            // FIX-GTS-439: no upscaler active: the plain title, no status.
            std::string title = status->empty() ? window_title : window_title + " " + *status;
            if (const auto at = title.find("{window}"); at != std::string::npos) {
                title.replace(at, 8, std::to_string(width) + "x" + std::to_string(height));
            }
            SDL_SetWindowTitle(window.GetSDLWindow(), title.c_str());
        }
    }
    // The window was closed: end the game without DLL teardown (see Emulator::Shutdown).
    // Stop trigger effects before the deliberate TerminateProcess skips SDL cleanup.
    Input::TriggerFeedback::stopping = true;
    RytyRig::Stop(); // FEAT-GT7-793
    const auto released = Input::TriggerFeedback::Vibration(0);
    for (int slot = 0; slot < 4; ++slot) {
        (*controllers)[slot]->SetTriggerFeedback(released, released, 0, 0);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // Flush queued HID releases.
    // FIX-SGT-362: libScePad's PadStopWheelForces (FIX-RT-156) closes the wheels, found by its
    // export name like PadSetRaceViewFov. Under Wine a force left playing outlived the game until
    // the launcher closed.
    if (const HMODULE pad = GetModuleHandleA("libScePad.prx")) {
        if (const auto stop = reinterpret_cast<void (*)()>(GetProcAddress(pad, "zQzG7bbLmys"))) stop();
    }
    try {
        if (Vulkan::SaveDriverCacheAtExit())
            LOG_INFO(Render_Vulkan, "CACHE-EXIT: driver pipeline save attempted before process termination");
    } catch (const std::exception& error) {
        LOG_WARNING(Render_Vulkan, "CACHE-EXIT: save failed: {}", error.what());
    }
    Vulkan::RytyPrepareCleanExit(); // FEAT-SGT-332: not a crash
    Common::Log::Flush();
#ifdef RYGT_PGO_TRAIN
    // The runtime's own initializer did not run in this module on 2026-11-12 ("Filename not
    // set"): the file name is set here, from LLVM_PROFILE_FILE or the build's default.
    __llvm_profile_initialize_file();
    const int profile_result = __llvm_profile_write_file();
    std::fprintf(stderr, "[window] PGO profile write result: %d\n", profile_result);
#endif
    std::fprintf(stderr, "[window] closed: the game ends\n");
    std::fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 0);
}

// Signals the named event Ryty's save data library waits on before GT Sport's first save access
// once the game has drawn steadily for half a second (the boot screen is up), so loading cannot
// finish before the boot screen is listening for it. Before the boot screen nothing draws: the
// save access is held before the game decides to create a save, so its "Saving" indicator, which
// would otherwise draw first on a fresh save, has not appeared yet.
void StartFirstDrawWatcher() {
    char name[64];
    std::snprintf(name, sizeof(name), "Local\\RytyFirstDraw-%lu", GetCurrentProcessId());
    HANDLE event = CreateEventA(nullptr, TRUE, FALSE, name);
    if (event == nullptr) {
        return;
    }
    std::thread([event] {
        auto& draws = Common::GetWorkCounters().draws;
        while (draws.load(std::memory_order_relaxed) == 0) {
            Sleep(2);
        }
        Libraries::SystemService::NoteGameDrew(); // ends the splash screen
        u64 last = draws.load(std::memory_order_relaxed);
        for (int drawing = 0; drawing < 5;) {
            Sleep(100);
            const u64 now = draws.load(std::memory_order_relaxed);
            drawing = now != last ? drawing + 1 : 0;
            last = now;
        }
        LOG_INFO(Lib_GnmDriver, "Ryty: the boot screen is drawing; releasing the first save access");
        SetEvent(event);
    }).detach();
}

// PERF-098: the precompile of stored shaders and pipelines, as a translucent blue bar with
// shadowed white text near the bottom of the splash screen (and of the game, if it is still
// going when the game starts drawing).// FEAT-GTS-469: it also counts the manifest pre-translation (PERF-GT7-117), which runs in the
// background; before, nothing showed that it ran.
struct ProgressBarState {
    std::chrono::steady_clock::time_point finished{};
    bool shown = false;
};

// `detail`: a second line, under the bar (FIX-GT7-897).
static void DrawProgressBar(const Vulkan::PrecompileProgress& progress, ProgressBarState& state,
                            const char* doing, const char* done_text, float height_fraction,
                            const char* detail = nullptr) {
    using Clock = std::chrono::steady_clock;
    if (progress.total == 0) {
        return;
    }
    float alpha = 1.0f;
    if (progress.active) {
        state.shown = true;
        state.finished = {};
    } else {
        if (!state.shown) {
            return; // nothing was left to do: no bar at all
        }
        if (state.finished == Clock::time_point{}) {
            state.finished = Clock::now();
        }
        // "Done" stays a moment, then fades out.
        const float since = std::chrono::duration<float>(Clock::now() - state.finished).count();
        alpha = std::clamp(1.0f - (since - 1.5f) / 0.5f, 0.0f, 1.0f);
        if (alpha <= 0.0f) {
            return;
        }
    }
    const auto a = [alpha](float value) { return static_cast<int>(value * alpha); };
    const float fraction =
        progress.total ? float(progress.done) / float(progress.total) : 0.0f;
    char text[128];
    if (progress.active && progress.total <= 1) {
        std::snprintf(text, sizeof(text), "%s", doing); // a step without a count (FEAT-GTS-470)
    } else if (progress.active) {
        std::snprintf(text, sizeof(text), "%s   %llu / %llu   %.0f%%", doing,
                      static_cast<unsigned long long>(progress.done),
                      static_cast<unsigned long long>(progress.total), fraction * 100.0f);
    } else {
        std::snprintf(text, sizeof(text), "%s", done_text);
    }
    auto* draw = ImGui::GetForegroundDrawList();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float width = std::clamp(viewport->Size.x * 0.36f, 240.0f, 720.0f);
    const float bar_height = 6.0f;
    const ImVec2 bar_min{viewport->Pos.x + (viewport->Size.x - width) * 0.5f,
                         viewport->Pos.y + viewport->Size.y * height_fraction};
    const ImVec2 bar_max{bar_min.x + width, bar_min.y + bar_height};
    draw->AddRectFilled(bar_min, bar_max, IM_COL32(25, 80, 190, a(70)), bar_height * 0.5f);
    if (fraction > 0.0f) {
        draw->AddRectFilled(bar_min, {bar_min.x + width * fraction, bar_max.y},
                            IM_COL32(70, 150, 255, a(175)), bar_height * 0.5f);
    }
    const auto line = [&](const char* words, bool under) {
        const ImVec2 size = ImGui::CalcTextSize(words);
        const ImVec2 at{bar_min.x + (width - size.x) * 0.5f,
                        under ? bar_max.y + 6.0f : bar_min.y - size.y - 6.0f};
        for (const ImVec2 offset : {ImVec2{-1, 0}, ImVec2{1, 0}, ImVec2{0, -1}, ImVec2{0, 1},
                                    ImVec2{1, 1}, ImVec2{2, 2}}) {
            draw->AddText({at.x + offset.x, at.y + offset.y}, IM_COL32(0, 0, 0, a(150)), words);
        }
        draw->AddText(at, IM_COL32(255, 255, 255, a(235)), words);
    };
    line(text, false);
    if (detail && *detail) line(detail, true);
}

// FIX-GT7-897: a build of more than 5,000 pipelines can hold the splash screen for half an hour
// (GT7's 216,787: about 38 minutes): why it is made, and how long it still takes at the pace of the
// last 30 s. Null for a shorter one, and with SHADGT_SPLASH_BUILD_TIME=0.
static const char* LongBuildText(const Vulkan::PrecompileProgress& progress) {
    using Clock = std::chrono::steady_clock;
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_SPLASH_BUILD_TIME");
        return !(env && env[0] == '0');
    }();
    if (!on || !progress.active || progress.total <= 5000) {
        return nullptr;
    }
    struct Sample {
        Clock::time_point at;
        u64 done;
    };
    static std::deque<Sample> samples; // one a second
    static char text[192];
    const auto now = Clock::now();
    if (!samples.empty() && now - samples.back().at < std::chrono::seconds{1}) {
        return text;
    }
    samples.push_back({now, progress.done});
    while (samples.size() > 31) {
        samples.pop_front();
    }
    const char* reason = Vulkan::GetPrecompileReason();
    const double seconds = std::chrono::duration<double>(now - samples.front().at).count();
    const u64 built = progress.done - std::min(progress.done, samples.front().done);
    if (seconds < 10.0 || built == 0) { // no pace to go by yet
        std::snprintf(text, sizeof(text), "%s", reason);
        return text;
    }
    const double left = double(progress.total - progress.done) * seconds / double(built);
    const int minutes = static_cast<int>(std::min(left / 60.0, 9999.0) + 0.5);
    const char* between = *reason ? "  -  " : "";
    if (minutes < 1) {
        std::snprintf(text, sizeof(text), "%s%sless than a minute left", reason, between);
    } else {
        std::snprintf(text, sizeof(text), "%s%sabout %d minute%s left", reason, between, minutes,
                      minutes == 1 ? "" : "s");
    }
    return text;
}

void DrawPrecompileProgress() {
    // FEAT-GTS-469: one bar for the manifest translations and then the stored pipelines the
    // precompile compiles (it waits for the translations).
    // FEAT-GTS-470: the second step's count is known only after the translations and the pipeline
    // import, so the steps are counted one after the other, named, and the bar stays up for as
    // long as the game is held on the splash screen: before, it reached 100% and said "Shaders
    // ready" after the translations, while thousands of pipelines were still to be compiled.
    // FEAT-SGT-118: the compute builds that follow the translations have their own count (the
    // translation step is still active while they run, so they come first here).
    const auto compile = Vulkan::GetPrecompileProgress();
    const auto translate = Vulkan::GetPretranslateProgress();
    const auto compute = Vulkan::GetComputeAheadProgress();
    const bool held = Vulkan::PrecompileHoldsGame();
    static bool translated = false; // a translation step ran: the compile step is step 2 of 2
    static ProgressBarState state;
    const char* doing = "Compiling shaders";
    const char* detail = nullptr; // FIX-GT7-897
    Vulkan::PrecompileProgress shown{1, 1, false};
    if (compute.active) {
        translated = translated || held;
        shown = compute;
        doing = "Compiling shaders  -  step 1 of 2: building compute shaders";
    } else if (translate.active) {
        translated = translated || held;
        shown = translate;
        doing = held ? "Compiling shaders  -  step 1 of 2: translating"
                     : "Compiling shaders  -  translating";
    } else if (compile.active) {
        shown = compile;
        detail = held ? LongBuildText(compile) : nullptr;
        doing = translated ? "Compiling shaders  -  step 2 of 2: building pipelines"
                           : "Compiling shaders";
    } else if (held) {
        shown = {1, 0, true}; // between the steps: the pipeline import, the listing
        doing = translated ? "Compiling shaders  -  step 2 of 2: preparing pipelines"
                           : "Compiling shaders  -  preparing";
    }
    DrawProgressBar(shown, state, doing, "Shaders ready", 0.90f, detail);
}

// FEAT-SGT-315: a preparation run's tour, its progress. FEAT-SGT-327: bottom left, one line
// ("Preparing Shaders") and the bar; a detail line only if one is given.
void DrawPrepareProgress() {
    static std::string title, detail;
    static float fraction = -1.0f;
    static bool paused = false;
    if (!Vulkan::RytyPrepareStatus(title, detail, fraction, paused)) {
        return;
    }
    auto* draw = ImGui::GetForegroundDrawList();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImFont* font = ImGui::GetFont();
    // Small: a 72nd of the window's height, 13 to 20 px (a 50th, at least 15 px, was a large
    // panel in a fullscreen 1440p or 4K window).
    const float title_px = std::clamp(viewport->Size.y / 72.0f, 13.0f, 20.0f);
    const float detail_px = title_px * 0.8f;
    const ImVec2 title_size = font->CalcTextSizeA(title_px, FLT_MAX, 0.0f, title.c_str());
    const ImVec2 detail_size = detail.empty() ? ImVec2{0.0f, 0.0f}
                                              : font->CalcTextSizeA(detail_px, FLT_MAX, 0.0f, detail.c_str());
    const float pad = title_px * 0.6f;
    const float bar_height = fraction >= 0.0f ? title_px * 0.25f : 0.0f;
    // The compile notice's spinner (compile_notice_layer.cpp) before the title: a three-quarter
    // ring turning once a second; still and grey while the tour is paused.
    const float spin_radius = title_size.y * 0.45f;
    const float spin_width = spin_radius * 3.0f;
    const float width = std::max(spin_width + title_size.x, detail_size.x) + 2.0f * pad;
    const float height = title_size.y + (detail.empty() ? 0.0f : detail_size.y + pad * 0.3f) + 2.0f * pad +
                         (bar_height > 0.0f ? bar_height + pad * 0.6f : 0.0f);
    // In the bottom-left corner: PERF-100's compile notice it sat above is gone (FIX-SGT-411's
    // notice is bottom right).
    const float margin = 18.0f;
    const ImVec2 box_min{viewport->Pos.x + margin, viewport->Pos.y + viewport->Size.y - margin - height};
    const ImVec2 box_max{box_min.x + width, box_min.y + height};
    draw->AddRectFilled(box_min, box_max, IM_COL32(15, 15, 20, 190), pad * 0.5f);
    float y = box_min.y + pad;
    {
        const ImVec2 center{box_min.x + pad + spin_radius, y + title_size.y * 0.5f};
        const float turn = paused ? 0.0f : static_cast<float>(std::fmod(ImGui::GetTime(), 1.0)) * 6.2831853f;
        draw->PathArcTo(center, spin_radius, turn, turn + 4.7f, 16);
        draw->PathStroke(paused ? IM_COL32(150, 150, 155, 200) : IM_COL32(255, 255, 255, 230), 0,
                         spin_radius * 0.35f);
    }
    draw->AddText(font, title_px, {box_min.x + pad + spin_width, y}, IM_COL32(255, 255, 255, 240),
                  title.c_str());
    y += title_size.y;
    if (!detail.empty()) {
        y += pad * 0.3f;
        draw->AddText(font, detail_px, {box_min.x + pad, y}, IM_COL32(210, 220, 235, 230), detail.c_str());
        y += detail_size.y;
    }
    y += pad * 0.6f;
    if (bar_height > 0.0f) {
        const ImVec2 bar_min{box_min.x + pad, y};
        const ImVec2 bar_max{box_max.x - pad, y + bar_height};
        // FEAT-SGT-330: grey while the tour is paused (GT Auto has its own renderer)
        draw->AddRectFilled(bar_min, bar_max, paused ? IM_COL32(90, 90, 95, 90) : IM_COL32(25, 80, 190, 90),
                            bar_height * 0.5f);
        draw->AddRectFilled(bar_min, {bar_min.x + (bar_max.x - bar_min.x) * fraction, bar_max.y},
                            paused ? IM_COL32(150, 150, 155, 200) : IM_COL32(70, 150, 255, 220),
                            bar_height * 0.5f);
    }
}

// FEAT-SGT-045: the renderer's build type, so a screenshot says whether it shows a Release build
// or one with diagnostics (RelWithDebInfo, slower) or a Debug one.
constexpr const char* BuildType() {
#if defined(_DEBUG)
    return "Debug";
#elif defined(SHADGT_DIAGNOSTICS)
    return "Diagnostics";
#else
    return "Release";
#endif
}

// What the watermark says: the game, this renderer's revision and its build type. Empty in a
// tagged release, or with SHADGT_WATERMARK=0.
std::string BuildWatermark() {
    const char* env = std::getenv("SHADGT_WATERMARK");
    if (Common::g_is_release || (env && env[0] == '0')) {
        return {};
    }
    if (!Common::IsGt7()) {
        return fmt::format("GT Sport | {} | {}", Common::g_scm_desc, BuildType());
    }
    // GT7: the revision, after the prerelease's name when this is that prerelease's renderer
    // (manifest.json beside the exe has its commit; a test renderer copied into a release leaves
    // the release's manifest there).
    const std::string revision = Common::g_scm_desc;
    std::ifstream file{Common::FS::GetUserPath(Common::FS::PathType::UserDir).parent_path() /
                       "manifest.json"};
    const auto manifest = nlohmann::json::parse(file, nullptr, false);
    // The key the ryGT7 package has used so far, then the one a package built from this
    // repository would write.
    for (const char* key : {"/sources/shadGT7/commit", "/sources/shadGT/commit"}) {
        const nlohmann::json::json_pointer commit{key};
        if (manifest.contains("name") && manifest["name"].is_string() &&
            manifest.contains(commit) && manifest.at(commit).is_string() &&
            revision.contains(manifest.at(commit).get<std::string>().substr(0, 7))) {
            return fmt::format("{} | {} | {}", manifest["name"].get<std::string>(), revision,
                               BuildType());
        }
    }
    return fmt::format("GT7 | {} | {}", revision, BuildType());
}

std::string g_watermark;

// Faintly in the window's bottom right corner, so a screenshot says what it shows. Sized by the
// window, to stay readable in a 4K screenshot scaled down to share.
void DrawWatermark() {
    if (g_watermark.empty()) {
        return;
    }
    auto* draw = ImGui::GetForegroundDrawList();
    const auto* viewport = ImGui::GetMainViewport();
    ImFont* font = ImGui::GetFont();
    const float font_size = std::max(viewport->Size.y / 100.0f, 12.0f);
    const ImVec2 size = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, g_watermark.c_str());
    const ImVec2 at{viewport->Pos.x + viewport->Size.x - size.x - 8.0f,
                    viewport->Pos.y + viewport->Size.y - size.y - 6.0f};
    draw->AddText(font, font_size, {at.x + 1.0f, at.y + 1.0f}, IM_COL32(0, 0, 0, 70),
                  g_watermark.c_str());
    draw->AddText(font, font_size, at, IM_COL32(235, 235, 235, 80), g_watermark.c_str());
}

#ifdef RYGT_VR_DEV
/// FEAT-GT7-881: what this start is about, on the monitor as in the headset; test builds only. Its top is given.
void DrawTestTitle(float top) {
    const auto& run = Vulkan::RytyVr::Cards::Test();
    if (run.title.empty()) {
        return;
    }
    auto* draw = ImGui::GetForegroundDrawList();
    const auto* viewport = ImGui::GetMainViewport();
    ImFont* font = ImGui::GetFont();
    const float unit = std::max(viewport->Size.y / 1080.0f, 0.6f), title_size = 24.0f * unit, about_size = 18.0f * unit, wrap = 560.0f * unit;
    const ImVec2 title = font->CalcTextSizeA(title_size, FLT_MAX, wrap, run.title.c_str());
    const ImVec2 about = font->CalcTextSizeA(about_size, FLT_MAX, wrap, run.about.c_str());
    const ImVec2 at{viewport->Pos.x + 12.0f * unit, viewport->Pos.y + top};
    const ImVec2 end{at.x + std::max(title.x, about.x) + 38.0f * unit, at.y + title.y + (run.about.empty() ? 0.0f : about.y + 4.0f * unit) + 20.0f * unit};
    draw->AddRectFilled(at, end, IM_COL32(14, 17, 22, 189), 8.0f * unit);
    draw->AddRectFilled({at.x + 10.0f * unit, at.y + 10.0f * unit}, {at.x + 14.0f * unit, end.y - 10.0f * unit}, IM_COL32(92, 168, 255, 255), 2.0f * unit);
    const ImVec2 text{at.x + 24.0f * unit, at.y + 10.0f * unit};
    draw->AddText(font, title_size, text, IM_COL32(244, 246, 248, 255), run.title.c_str(), nullptr, wrap);
    draw->AddText(font, about_size, {text.x, text.y + title.y + 4.0f * unit}, IM_COL32(206, 212, 220, 255), run.about.c_str(), nullptr, wrap);
}
#endif

// The FPS counter (shadGT's Show FPS Counter setting): the game's frames per second, on a small card
// in the window's top left corner, over the game and the splash screen.
void DrawFpsCounter() {
    DrawWatermark();
    Ryty::DrawControllerOverlay();
    Ryty::Camera::DrawOverlay();
    DrawPrecompileProgress(); // FIX-SGT-411: PERF-100's "Compiling new shaders..." notice is gone
    DrawPrepareProgress();    // FEAT-SGT-315
    if (!EmulatorSettings.IsShowFpsCounter()) {
#ifdef RYGT_VR_DEV
        DrawTestTitle(12.0f * std::max(ImGui::GetMainViewport()->Size.y / 1080.0f, 0.6f));
#endif
        return;
    }
    using Clock = std::chrono::steady_clock;
    static Clock::time_point window_start = Clock::now();
    static u32 window_frames = DebugState.GetFrameNum();
    static u64 window_shown = Vulkan::RytyFrameGen::ShownFrames();
    static double fps = 0.0;
    static double shown_fps = 0.0;
    const auto now = Clock::now();
    const double seconds = std::chrono::duration<double>(now - window_start).count();
    if (seconds >= 0.5) {
        const u32 frames = DebugState.GetFrameNum();
        const u64 shown = Vulkan::RytyFrameGen::ShownFrames();
        fps = (frames - window_frames) / seconds;
        // With frame generation: the frames on screen too (game and generated).
        shown_fps = shown > window_shown ? (shown - window_shown) / seconds : 0.0;
        window_frames = frames;
        window_shown = shown;
        window_start = now;
    }
    char text[192];
    int written = 0;
    if (shown_fps > 0.0) {
        written = std::snprintf(text, sizeof(text), "%.0f FPS (%.0f shown)", fps, shown_fps);
    } else {
        written = std::snprintf(text, sizeof(text), "%.0f FPS", fps);
    }
    // DLSS-GT7-001: what the DLSS pass runs with, and its test keys, with SHADGT_DLSS_TEMPORAL_KEY=1
    // only (DLSS-GT7-004): players see the plain counter.
    if (Vulkan::RytyUpscale::TemporalRequested() && Vulkan::RytyUpscale::TemporalKeys() &&
        written > 0 &&
        written < static_cast<int>(sizeof(text))) {
        const bool wanted = Vulkan::RytyUpscale::TemporalActive();
        const bool used = Vulkan::RytyUpscale::TemporalStatus().load(std::memory_order_relaxed) == 1;
        std::snprintf(
            text + written, sizeof(text) - written,
            " | DLSS %s (Page Up) | menu interface %s (Home), %s (End)",
            !wanted ? "single frames" : used ? "TEMPORAL" : "temporal, waiting",
            Vulkan::RytyUpscale::TemporalUiJitter().load(std::memory_order_relaxed) ? "shifted"
                                                                                   : "in place",
            Vulkan::RytyUpscale::TemporalUiMask().load(std::memory_order_relaxed)
                ? "no motion"
                : "the scene's motion");
    }
    auto* draw = ImGui::GetForegroundDrawList();
    // FEAT-GT7-881: sized by the window, as the watermark: the plain 13 pixels were hard to read in a large one.
    const auto* viewport = ImGui::GetMainViewport();
    ImFont* font = ImGui::GetFont();
    const float unit = std::max(viewport->Size.y / 1080.0f, 0.6f), text_size = 22.0f * unit;
    const ImVec2 size = font->CalcTextSizeA(text_size, FLT_MAX, 0.0f, text);
    const ImVec2 at{viewport->Pos.x + 12.0f * unit, viewport->Pos.y + 12.0f * unit};
    const ImVec2 end{at.x + size.x + 24.0f * unit, at.y + size.y + 12.0f * unit};
    draw->AddRectFilled(at, end, IM_COL32(14, 17, 22, 189), 8.0f * unit);
    draw->AddText(font, text_size, {at.x + 12.0f * unit, at.y + 6.0f * unit}, IM_COL32(244, 246, 248, 255), text);
#ifdef RYGT_VR_DEV
    DrawTestTitle(end.y - viewport->Pos.y + 6.0f * unit);
#endif
}

#ifndef NDEBUG
// DIAG-047 (SHADGT_HEAP_REPORT=1): every 20 s, the largest heap's busy blocks by size, with the
// first bytes of one block of each size. The walk holds the heap's lock, so nothing it does may
// allocate: the table is allocated before.
void StartHeapReport() {
    const char* env = Common::DiagEnv("SHADGT_HEAP_REPORT");
    if (env == nullptr) {
        return;
    }
    // "1": every 20 s; a larger number: every that many seconds.
    const int seconds = std::atoi(env);
    const DWORD interval_ms = DWORD(seconds > 1 ? seconds : 20) * 1000;
    std::thread([interval_ms] {
        struct Slot {
            u64 size;
            u64 count;
            u8 sample[128];
        };
        constexpr size_t TableSize = 1 << 16;
        std::vector<Slot> table(TableSize);
        std::vector<HANDLE> heaps(256);
        for (;;) {
            Sleep(interval_ms);
            const DWORD number = GetProcessHeaps(static_cast<DWORD>(heaps.size()), heaps.data());
            HANDLE largest = nullptr;
            u64 largest_bytes = 0;
            for (DWORD h = 0; h < std::min<DWORD>(number, heaps.size()); ++h) {
                std::fill(table.begin(), table.end(), Slot{});
                u64 bytes = 0, blocks = 0, dropped = 0;
                if (!HeapLock(heaps[h])) {
                    continue;
                }
                PROCESS_HEAP_ENTRY entry{};
                while (HeapWalk(heaps[h], &entry)) {
                    if (!(entry.wFlags & PROCESS_HEAP_ENTRY_BUSY)) {
                        continue;
                    }
                    bytes += entry.cbData;
                    ++blocks;
                    size_t i = (entry.cbData * 0x9E3779B97F4A7C15ull) >> 48;
                    size_t probes = 0;
                    while (table[i].count != 0 && table[i].size != entry.cbData &&
                           probes++ < 64) {
                        i = (i + 1) % TableSize;
                    }
                    if (table[i].count == 0) {
                        table[i].size = entry.cbData;
                        std::memcpy(table[i].sample, entry.lpData,
                                    std::min<size_t>(entry.cbData, sizeof(table[i].sample)));
                    } else if (table[i].size != entry.cbData) {
                        ++dropped;
                        continue;
                    }
                    ++table[i].count;
                }
                HeapUnlock(heaps[h]);
                if (bytes < (64ull << 20)) {
                    continue;
                }
                std::vector<Slot> top;
                for (const auto& slot : table) {
                    if (slot.count != 0) {
                        top.push_back(slot);
                    }
                }
                std::ranges::sort(top, [](const Slot& a, const Slot& b) {
                    return a.size * a.count > b.size * b.count;
                });
                std::string lines;
                for (size_t t = 0; t < std::min<size_t>(top.size(), 10); ++t) {
                    lines += fmt::format("\n  {} x {} bytes ({} MB):", top[t].count, top[t].size,
                                         top[t].size * top[t].count >> 20);
                    for (size_t b = 0; b < std::min<size_t>(top[t].size, 128); ++b) {
                        lines += fmt::format("{}{:02x}", b % 8 ? "" : " ", top[t].sample[b]);
                    }
                    // Qwords pointing into a module (vtables, code), as module+offset.
                    for (size_t q = 0; q + 8 <= std::min<size_t>(top[t].size, 128); q += 8) {
                        u64 value;
                        std::memcpy(&value, top[t].sample + q, 8);
                        HMODULE module = nullptr;
                        char name[MAX_PATH];
                        if (value > 0x10000 &&
                            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               reinterpret_cast<LPCSTR>(value), &module) &&
                            GetModuleFileNameA(module, name, sizeof(name))) {
                            const char* base = std::strrchr(name, '\\');
                            lines += fmt::format(" [+{}: {}+{:#x}]", q, base ? base + 1 : name,
                                                 value - reinterpret_cast<u64>(module));
                        }
                    }
                }
                LOG_WARNING(Lib_GnmDriver,
                            "DIAG-047: heap {} ({} of {}): {} MB in {} busy blocks{}{}",
                            fmt::ptr(heaps[h]), h, number, bytes >> 20, blocks,
                            dropped ? fmt::format(" ({} not counted by size)", dropped) : "",
                            lines);
            }
        }
    }).detach();
}

#endif
} // namespace

static bool SerializedMapProtocolAvailable();

#ifdef RYGT_VR_DEV
namespace {
/// DIAG-GT7-903 (test builds): GT7 now and then crashes in its own script engine while a race loads (thread ADTsk, 8 of some 2,300 starts), each time
/// with other damage. The crash report has that thread only; this writes crash.dmp beside the log: all threads, and the memory their stacks point to.
EXCEPTION_POINTERS* g_script_crash{};
DWORD g_script_thread{};
HANDLE g_script_crashed{}, g_script_dumped{};

LONG CALLBACK OnScriptCrash(EXCEPTION_POINTERS* info) {
    const auto* const record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION at{};
    if (VirtualQuery(reinterpret_cast<const void*>(record->ExceptionInformation[1]), &at, sizeof(at)) && at.State == MEM_COMMIT) return EXCEPTION_CONTINUE_SEARCH;
    PWSTR name = nullptr;
    const bool script = SUCCEEDED(GetThreadDescription(GetCurrentThread(), &name)) && name && std::wcscmp(name, L"ADTsk") == 0;
    if (name) LocalFree(name);
    static std::atomic<bool> once{false};
    if (!script || once.exchange(true)) return EXCEPTION_CONTINUE_SEARCH;
    g_script_crash = info, g_script_thread = GetCurrentThreadId();
    SetEvent(g_script_crashed);
    WaitForSingleObject(g_script_dumped, 30000);
    return EXCEPTION_CONTINUE_SEARCH;
}

void WatchScriptCrash() {
    const char* const folder = std::getenv("RYGT_LOG_DIRECTORY");
    if (!folder || !*folder) return;
    g_script_crashed = CreateEventW(nullptr, FALSE, FALSE, nullptr), g_script_dumped = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread([path = std::string(folder) + "\\crash.dmp"] {
        // Ahead of the crash reporter, which ends the process; the runtime's handlers are all in by now.
        AddVectoredExceptionHandler(1, OnScriptCrash);
        WaitForSingleObject(g_script_crashed, INFINITE);
        struct Exception { // MINIDUMP_EXCEPTION_INFORMATION (packed)
#pragma pack(push, 4)
            struct Info { DWORD thread; EXCEPTION_POINTERS* at; BOOL client; };
#pragma pack(pop)
        };
        using Write = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
        const HMODULE help = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto write = help ? reinterpret_cast<Write>(GetProcAddress(help, "MiniDumpWriteDump")) : nullptr;
        const HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (write && file != INVALID_HANDLE_VALUE) {
            Exception::Info info{g_script_thread, g_script_crash, FALSE};
            // WithDataSegs, WithIndirectlyReferencedMemory, WithProcessThreadData, WithThreadInfo
            const BOOL done = write(GetCurrentProcess(), GetCurrentProcessId(), file, 0x1 | 0x40 | 0x100 | 0x1000, &info, nullptr, nullptr);
            std::fprintf(stderr, "[crash] DIAG-GT7-903: %s %s\n", path.c_str(), done ? "written" : "could not be written");
            CloseHandle(file);
        }
        SetEvent(g_script_dumped);
    }).detach();
}
} // namespace
#endif

void Ryty::RytyLibraryInitialize() {
#ifdef RYGT_VR_DEV
    WatchScriptCrash();
#endif
    Common::GuestMappingWritebackGate().FreezeProtocol(SerializedMapProtocolAvailable());
    InitializeCommon("shadgt_ryty.log");
    // Camera file I/O, executable validation and hook setup belong to library startup,
    // before the game runs camera callbacks, never to the per-frame overlay draw.
    Camera::InitializeRuntime();
    LOG_INFO(Lib_GnmDriver, "Ryty: starting shadGT renderer");
    // shadGT's main() loads the player list (user/users.json, created with defaults when
    // missing); a gamepad is only assigned to a player that exists ("User 1 not found").
    UserSettings.Load();
    InstallControllerPorts(); // before the window thread opens the controllers
#ifndef NDEBUG
    if (std::getenv("RYTY_SELFTEST_GUARD") != nullptr) {
        // A guarded read of an inaccessible page must come back false, not end the process.
        void* page = VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
        u8 byte = 0;
        const bool copied = Core::RytyMemory::GuardedCopy(&byte, page, 1);
        LOG_WARNING(Lib_GnmDriver, "Ryty: guarded read self-test: {}",
                    copied ? "read an inaccessible page?" : "fault caught");
        VirtualFree(page, 0, MEM_RELEASE);
    }

#endif
    std::thread(RunWindowThread).detach();
    {
        std::unique_lock lock{g_window_mutex};
        g_window_cv.wait(lock, [] { return g_window_ready; });
    }

    Core::Loader::SymbolsResolver resolver;
    Libraries::GnmDriver::RegisterLib(&resolver);
    Libraries::VideoOut::RegisterLib(&resolver);
    // ryGT: shadGT's on-screen keyboard (inline keyboard and keyboard dialog).
    Libraries::Ime::RegisterLib(&resolver);
    Libraries::ImeDialog::RegisterLib(&resolver);
    BindExports();
    StartInputBridge();
    StartFirstDrawWatcher();
#ifndef NDEBUG
    StartHeapReport();
    // DIAG-078: SHADGT_LOG_EXCEPTIONS=1 counts every exception raised in GTSport.exe code (first
    // chance, any handler) by code and exe offset, and logs the counts every 5 seconds.
    if (const char* env = std::getenv("SHADGT_LOG_EXCEPTIONS"); env && env[0] == '1') {
        static PVECTORED_EXCEPTION_HANDLER handler = [](EXCEPTION_POINTERS* pointers) -> LONG {
            static std::mutex mutex;
            static std::unordered_map<u64, u64> counts;
            static auto last = std::chrono::steady_clock::now();
            static const u64 base = reinterpret_cast<u64>(GetModuleHandleA(nullptr));
            const u64 rip = pointers->ContextRecord->Rip;
            const u64 code = pointers->ExceptionRecord->ExceptionCode;
            // SHADGT_LOG_EXCEPTIONS_AT=<from>-<to> (exe offsets): log each exception there.
            static const std::pair<u64, u64> range = [] {
                const char* at = std::getenv("SHADGT_LOG_EXCEPTIONS_AT");
                if (!at || !*at) {
                    return std::pair<u64, u64>{0, 0};
                }
                const std::string text{at};
                const auto dash = text.find('-');
                return std::pair<u64, u64>{std::stoull(text.substr(0, dash), nullptr, 16),
                                           std::stoull(text.substr(dash + 1), nullptr, 16)};
            }();
            if (rip - base >= range.first && rip - base < range.second) {
                std::fprintf(stderr, "[exc] DIAG-078: exception %llx at exe+%llx thread %lu rsp %llx\n",
                             static_cast<unsigned long long>(code),
                             static_cast<unsigned long long>(rip - base), GetCurrentThreadId(),
                             static_cast<unsigned long long>(pointers->ContextRecord->Rsp));
                std::fflush(stderr);
            }
            if (rip < base || rip >= base + 0x4000000) {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            std::scoped_lock lock{mutex};
            ++counts[(code << 32) | (rip - base)];
            const auto now = std::chrono::steady_clock::now();
            if (now - last >= std::chrono::seconds(5)) {
                last = now;
                std::vector<std::pair<u64, u64>> top(counts.begin(), counts.end());
                std::ranges::sort(top,
                                  [](const auto& a, const auto& b) { return a.second > b.second; });
                std::string line;
                for (std::size_t i = 0; i < std::min<std::size_t>(top.size(), 2000); ++i) {
                    line += fmt::format(" {:x}@{:#x}={}", top[i].first >> 32,
                                        top[i].first & 0xffffffff, top[i].second);
                }
                std::fprintf(stderr, "[exc] DIAG-078: exceptions in GTSport.exe (%zu sites):%s\n",
                             top.size(), line.c_str());
                std::fflush(stderr);
            }
            return EXCEPTION_CONTINUE_SEARCH;
        };
        // Registered again every few seconds so it stays ahead of handlers added later.
        std::thread([] {
            PVOID registered = nullptr;
            for (;;) {
                PVOID next = AddVectoredExceptionHandler(1, handler);
                if (registered) {
                    RemoveVectoredExceptionHandler(registered);
                }
                registered = next;
                std::this_thread::sleep_for(std::chrono::seconds(5));
            }
        }).detach();
    }
    // DIAG-075: SHADGT_WATCH_WRITE=<hex address>:<seconds>:<ms>[;...] logs the writes to a guest
    // address (thread, code address, value) for ms milliseconds, seconds after the renderer
    // starts; several watches run one after another.
    if (const char* watch = Common::DiagEnv("SHADGT_WATCH_WRITE"); watch != nullptr && *watch != 0) {
        std::thread([list = std::string(watch)] {
            const auto start = std::chrono::steady_clock::now();
            for (std::size_t pos = 0; pos < list.size();) {
                const std::size_t end = std::min(list.find(';', pos), list.size());
                const std::string item = list.substr(pos, end - pos);
                pos = end + 1;
                const auto c1 = item.find(':');
                const auto c2 = item.find(':', c1 + 1);
                if (c1 == std::string::npos || c2 == std::string::npos) {
                    continue;
                }
                // "x<offset>": an instruction breakpoint at that offset in GTSport.exe;
                // "r<address>": reads of the address trap too (FIX-153 diagnosis).
                const bool execute = item[0] == 'x';
                const bool reads = item[0] == 'r';
                const size_t skip = execute || reads ? 1 : 0;
                u64 address = std::stoull(item.substr(skip, c1 - skip), nullptr, 16);
                if (execute) {
                    address += reinterpret_cast<u64>(GetModuleHandleA(nullptr));
                }
                const double at = std::stod(item.substr(c1 + 1, c2 - c1 - 1));
                const u32 ms = static_cast<u32>(std::stoul(item.substr(c2 + 1)));
                std::this_thread::sleep_until(start + std::chrono::milliseconds(
                                                          static_cast<long long>(at * 1000)));
                Vulkan::RytyWatchWrites(address, ms,
                                        fmt::format("{} {:#x}",
                                                    execute ? "exec" : reads ? "rw" : "watch",
                                                    address));
                std::this_thread::sleep_for(std::chrono::milliseconds(ms + 200));
            }
        }).detach();
    }
#endif
    g_watermark = BuildWatermark();
    LOG_WARNING(Render_Vulkan, "GAME-001: renderer for {}", Common::IsGt7() ? "GT7" : "GT Sport");
    // DIAG-SGT-256: the RyGT commit this renderer was built from, so a player's log tells it apart
    // from the folder's name (the updater installs over the folder a package was first unpacked to).
    // Once at start, in every build.
    LOG_WARNING(Render_Vulkan, "DIAG-SGT-256: renderer built from RyGT commit {} ({}, branch {}, {})",
                Common::g_scm_rev, Common::g_scm_desc, Common::g_scm_branch, Common::g_scm_date);
    if (const auto& old_names = Common::OldSwitchNamesTaken(); !old_names.empty()) {
        LOG_WARNING(Render_Vulkan,
                    "SWITCH-001: old switch names read as SHADGT_/SHARED_ (rename them): {}",
                    old_names);
    }
    Ryty::SetOverlayDraw(&DrawFpsCounter);
#ifdef ENABLE_DISCORD_RPC
    if (EmulatorSettings.IsDiscordRPCEnabled()) {
        // The game's title and id from app0\sce_sys\param.sfo next to the exe (GT7's runtime
        // has one; GT Sport's when there is none), so GT7 shows as GT7.
        // GAME-001 decides which game; param.sfo, when there, gives its exact title and region.
        std::string title = Common::IsGt7() ? "Gran Turismo 7" : "Gran Turismo Sport";
        std::string serial{Common::CurrentGameSerial()}; // GAME-005
        const auto sfo = Common::App0Folder(Common::FS::GetUserPath(Common::FS::PathType::UserDir).parent_path()) /
                         "sce_sys" / "param.sfo";
        std::error_code error;
        if (PSF psf; std::filesystem::exists(sfo, error) && psf.Open(sfo)) {
            if (const auto name = psf.GetString("TITLE")) {
                title.assign(name->begin(), name->end());
                // "Gran Turismo® 7": without the mark.
                for (const std::string_view mark : {"\xC2\xAE", "\xE2\x84\xA2"}) {
                    for (size_t at; (at = title.find(mark)) != std::string::npos;) {
                        title.erase(at, mark.size());
                    }
                }
            }
            if (const auto id = psf.GetString("TITLE_ID")) {
                serial.assign(id->begin(), id->end());
            }
        }
        LOG_INFO(Render_Vulkan, "Discord presence: {} ({})", title, serial);
        auto* rpc = Common::Singleton<DiscordRPCHandler::RPC>::Instance();
        rpc->init(title, serial);
        rpc->setStatusPlaying(title, serial);
        LOG_INFO(Render_Vulkan, "DISCORD-RPC: compiled in; {} presence initialized", title);
    } else {
        LOG_INFO(Render_Vulkan, "DISCORD-RPC: compiled in; disabled by saved game setting");
    }
#endif
    {
        std::scoped_lock lock{g_window_mutex};
        g_renderer_ready = true;
    }
    g_window_cv.notify_all();
    // FIX-SGT-134: the game's first call into the renderer (and any other, behind the library's
    // initialization) returns once the splash precompile is done. The window, the splash screen
    // and the precompile run on their own threads meanwhile.
    const auto gate_start = std::chrono::steady_clock::now();
    // FIX-SGT-440: as long as the precompile holds the game (no limit unless set).
    if (Common::GuestClock::WaitStartGate(Common::GuestClock::PrecompileHoldMax())) {
        LOG_WARNING(Lib_GnmDriver, "FIX-SGT-134: the game goes on after the splash precompile ({:.1f} s at "
                    "the start gate)",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - gate_start).count());
    }
}

// Ryty's libkernel maps and unmaps guest memory, so it reports those changes here; shadGT's own
// memory manager would otherwise do this. Without them the renderer keeps cached GPU copies and
// page tracking for memory the game has freed and reused, and its watcher counts go wrong.
static bool SerializedMapProtocolAvailable() {
    const auto module = GetModuleHandleA("libkernel.prx");
    using Version = unsigned (*)();
    const auto version = module ? reinterpret_cast<Version>(GetProcAddress(module, "RytySerializedMapProtocolVersion")) : nullptr;
    return version && version() >= 1;
}

extern "C" __declspec(dllexport) void RytyGpuUnmapMemory(u64 address, u64 size) {
    auto& gate = Common::GuestMappingWritebackGate();
    if (gate.ProtocolAvailable()) gate.BeginUnmap(address, size);
#ifndef NDEBUG
    if (Native::WatchedTexture(address, address + size)) {
        LOG_WARNING(Render_Vulkan, "FIX-153 watch: Ryty unmaps {:#x}+{:#x}", address, size);
    }
#endif
    Core::RytyMemory::NoteMappingChange(address, size);
    if (auto* rasterizer = Core::Memory::Instance()->GetRasterizer()) {
        rasterizer->UnmapMemory(address, size);
    }
}

// FIX-GT7-085: the recorder's cache of readable 64 KB granules (NAT-147) forgets the range at each
// report that follows a change. Ryty reports an unmap before it unmaps, and the recorder could
// read the old pages in between and note their granules readable again; memory mapped there next
// without CPU access (or protected by the game) then passed Native::Readable, and quad index
// expansion read it.
static void ForgetReadableAfterChange(u64 address, u64 size) {
    Native::ForgetReadable(address, size);
}

// Ryty calls this after any change to guest mappings or protections (after an unmap completes,
// for example), so lookups cached in between are not kept.
extern "C" __declspec(dllexport) void RytyGpuMappingChanged(u64 address, u64 size) {
    Native::ForgetReadable(address, size);
    Core::RytyMemory::NoteMappingChange(address, size);
    ForgetReadableAfterChange(address, size); // FIX-GT7-085
}

// Ryty calls this after the game changed the protection of guest memory (sceKernelMprotect),
// which replaced the protections the renderer's page tracking had set there.
extern "C" __declspec(dllexport) void RytyGpuProtectionChanged(u64 address, u64 size) {
    Native::ForgetReadable(address, size);
#ifndef NDEBUG
    if (Native::WatchedTexture(address, address + size)) {
        LOG_WARNING(Render_Vulkan, "FIX-153 watch: game protection change {:#x}+{:#x}", address,
                    size);
    }
#endif
    Core::RytyMemory::NoteMappingChange(address, size);
    ForgetReadableAfterChange(address, size); // FIX-GT7-085
    if (auto* rasterizer = Core::Memory::Instance()->GetRasterizer()) {
        rasterizer->GetPageManager().ReapplyProtection(address, size);
    }
}

extern "C" __declspec(dllexport) void RytyGpuMapMemory(u64 address, u64 size) {
    auto& gate = Common::GuestMappingWritebackGate();
    Native::ForgetReadable(address, size);
#ifndef NDEBUG
    if (Native::WatchedTexture(address, address + size)) {
        LOG_WARNING(Render_Vulkan, "FIX-153 watch: map {:#x}+{:#x}", address, size);
    }
#endif
    Core::RytyMemory::NoteMappingChange(address, size);
    ForgetReadableAfterChange(address, size); // FIX-GT7-085
    if (auto* rasterizer = Core::Memory::Instance()->GetRasterizer()) {
        rasterizer->OnNewMapping(address, size); // FIX-GT7-077
        rasterizer->MapMemory(address, size);
        rasterizer->RegisterMemory(address, size);
        // FIX-153: new memory comes writable. Pages the renderer still tracks there (tracked
        // between Ryty's unmap report and this map, or never released at the unmap) get their
        // protection back, or writes to them would go unseen while they count as tracked.
        rasterizer->GetPageManager().ReapplyProtection(address, size);
    }
    if (gate.ProtocolAvailable()) gate.PublishMap(address, size);
}

void RytyProtectGuestRedZones(); // ryty_red_zone.cpp
void RytyApplyGamePatches();     // ryty_game_patch.cpp (GTS-001)

// Whether the process is a game converted by Ryty (its code has Ryty's guest-TLS section), and
// not a tool or test harness that loaded this library (NAT-012).
static bool HostIsConvertedGame() {
    const auto* base = reinterpret_cast<const u8*>(GetModuleHandleA(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(sections[i].Name, ".gtcode", 8) == 0) {
            return true;
        }
    }
    return false;
}

// Ryty loads this library before the game's code starts, so the game code can still be patched
// safely here (FIX-074).
extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        // ryGT: overlay layers (OBS, Steam) hook Vulkan and have hung the game on exit. The
        // Vulkan loader reads this when the renderer creates its instance, later.
        if (GetEnvironmentVariableW(L"VK_LOADER_LAYERS_DISABLE", nullptr, 0) == 0) {
            SetEnvironmentVariableW(L"VK_LOADER_LAYERS_DISABLE", L"~implicit~");
            // FIX-SGT-361: Steam's overlay is the implicit layer VK_LAYER_VALVE_steam_overlay, so
            // the line above kept it out and Shift+Tab never showed the overlay in GT7 or GT Sport
            // started from Steam (as a non-Steam game, directly or through the launcher). The allow
            // filter exempts that one layer from the disable filter; the layer still loads only when
            // Steam started the game (its manifest needs ENABLE_VK_LAYER_VALVE_steam_overlay_1=1,
            // which Steam sets). The game now ends with TerminateProcess, without a Vulkan teardown.
            // A loader without the allow filter ignores it and leaves the layer out, as before.
            // DISABLE_VK_LAYER_VALVE_steam_overlay_1=1 keeps it out.
            // FIX-SGT-504: the same for RivaTuner Statistics Server's layer (RTSS in its name), which was
            // kept out too, so its overlay did not show at a native render resolution.
            // DISABLE_RTSS_LAYER=1 keeps it out, as DLSS does (ryty_dlss.cpp, ryty_dlssg.cpp).
            if (GetEnvironmentVariableW(L"VK_LOADER_LAYERS_ALLOW", nullptr, 0) == 0) {
                SetEnvironmentVariableW(L"VK_LOADER_LAYERS_ALLOW", L"VK_LAYER_VALVE_steam_overlay,*RTSS*");
            }
        }
        if (HostIsConvertedGame()) {
            RytyProtectGuestRedZones();
            RytyApplyGamePatches();
            // NAT-002: hook points for the native renderer (SHADGT_NATIVE_HOOKS=1).
            Native::InstallGtsHooks(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
        }
    }
    return TRUE;
}

// The renderer write-protects guest pages it caches on the GPU. Ryty's exception handler offers
// each guest write fault here first; true means the renderer owned the page, dropped its cached
// copy and unprotected it, so the write can be retried. FIX-SGT-121: exported as
// RytyGpuHandleWriteFault by ryty_fault_xstate.cpp, which keeps the guest's AVX state around it.
extern "C" int RytyGpuHandleWriteFaultBody(void* exception_pointers) {
    auto* pointers = static_cast<EXCEPTION_POINTERS*>(exception_pointers);
    if (pointers == nullptr || pointers->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        pointers->ExceptionRecord->NumberParameters < 2) {
        return 0;
    }
    const auto address = reinterpret_cast<void*>(pointers->ExceptionRecord->ExceptionInformation[1]);
    if (pointers->ExceptionRecord->ExceptionInformation[0] == 1 && VideoCore::ImportHold::Awaited(reinterpret_cast<VAddr>(address))) return 1; // FIX-GT7-905
    if (Core::Memory::Instance()->GetRasterizer() == nullptr) {
        return Core::RytyMemory::InGuardedRead() ? 2 : 0;
    }
    // 2: a guarded read hit memory the game released or protected; its structured handler
    // takes it and the read falls back to the safe copy (Ryty then does not treat it as fatal).
    if (Core::RytyMemory::InGuardedRead() &&
        !Core::RytyMemory::TrackingMadeUnreadable(reinterpret_cast<VAddr>(address))) {
        return 2;
    }
    if (Core::Signals::Instance()->DispatchAccessViolation(pointers, address)) {
#ifndef NDEBUG
        // DIAG-077: SHADGT_LOG_FAULTS=1 counts the write faults the renderer handled by the
        // code address in GTSport.exe that wrote, and logs the most frequent every 5 seconds.
        static const bool log_faults = [] {
            const char* env = std::getenv("SHADGT_LOG_FAULTS");
            return env && env[0] == '1';
        }();
        if (log_faults) {
            static std::mutex mutex;
            static std::unordered_map<u64, u64> counts;
            static auto last = std::chrono::steady_clock::now();
            const u64 base = reinterpret_cast<u64>(GetModuleHandleA(nullptr));
            const u64 rip = pointers->ContextRecord->Rip;
            std::scoped_lock lock{mutex};
            ++counts[rip - base];
            const auto now = std::chrono::steady_clock::now();
            if (now - last >= std::chrono::seconds(5)) {
                last = now;
                std::vector<std::pair<u64, u64>> top(counts.begin(), counts.end());
                std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
                std::string line;
                for (std::size_t i = 0; i < std::min<std::size_t>(top.size(), 25); ++i) {
                    line += fmt::format(" {:#x}={}", top[i].first, top[i].second);
                }
                LOG_WARNING(Lib_GnmDriver, "DIAG-077: write faults by exe offset ({} sites):{}",
                            top.size(), line);
            }
        }
#endif
        return 1;
    }
    return Core::RytyMemory::InGuardedRead() ? 2 : 0;
}

#ifdef SHADGT_DIAGNOSTICS
// DIAG-SGT-195 (SHADGT_DIAG_FAULT_STORES=1, diagnostics builds): every access fault Ryty offers
// the renderer whose store is 16 bytes or wider or crosses a page, logged on stderr by
// ryty_fault_xstate.cpp's shim (FIX-SGT-194) after the handler ran: fault and store addresses,
// the instruction's bytes, both pages, which handler took it, and the AVX state the exception's
// context named (FIX-SGT-194). The first 4000 and then every 1000th.
extern "C" void RytyGpuLogFaultStore(void* exception_pointers, int result,
                                     const RytyFaultXState::CheckResult* check,
                                     unsigned long long in_use) {
    auto* pointers = static_cast<EXCEPTION_POINTERS*>(exception_pointers);
    if (pointers == nullptr || pointers->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        pointers->ExceptionRecord->NumberParameters < 2) {
        return;
    }
    const auto* record = pointers->ExceptionRecord;
    const auto* ctx = pointers->ContextRecord;
    const bool write = record->ExceptionInformation[0] == 1;
    const u64 fault = record->ExceptionInformation[1];
    std::array<u8, 15> bytes{};
    SIZE_T got = 0;
    ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(ctx->Rip), bytes.data(),
                      bytes.size(), &got);
    ZydisDecodedInstruction instruction{};
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT]{};
    u64 store = 0, store_size = 0;
    bool vector = false;
    if (got != 0 && ZYAN_SUCCESS(Common::Decoder::Instance()->decodeInstruction(
                        instruction, operands, bytes.data(), got))) {
        ZydisRegisterContext regs{};
        const std::pair<ZydisRegister, u64> gprs[] = {
            {ZYDIS_REGISTER_RAX, ctx->Rax}, {ZYDIS_REGISTER_RBX, ctx->Rbx},
            {ZYDIS_REGISTER_RCX, ctx->Rcx}, {ZYDIS_REGISTER_RDX, ctx->Rdx},
            {ZYDIS_REGISTER_RSI, ctx->Rsi}, {ZYDIS_REGISTER_RDI, ctx->Rdi},
            {ZYDIS_REGISTER_RBP, ctx->Rbp}, {ZYDIS_REGISTER_RSP, ctx->Rsp},
            {ZYDIS_REGISTER_R8, ctx->R8},   {ZYDIS_REGISTER_R9, ctx->R9},
            {ZYDIS_REGISTER_R10, ctx->R10}, {ZYDIS_REGISTER_R11, ctx->R11},
            {ZYDIS_REGISTER_R12, ctx->R12}, {ZYDIS_REGISTER_R13, ctx->R13},
            {ZYDIS_REGISTER_R14, ctx->R14}, {ZYDIS_REGISTER_R15, ctx->R15},
            {ZYDIS_REGISTER_RIP, ctx->Rip}};
        for (const auto& [reg, value] : gprs) {
            regs.values[reg] = value;
        }
        for (u32 i = 0; i < instruction.operand_count_visible; ++i) {
            const auto& operand = operands[i];
            if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY ||
                (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) == 0) {
                continue;
            }
            ZyanU64 address = 0;
            if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddressEx(&instruction, &operand, ctx->Rip, &regs,
                                                        &address))) {
                store = address;
                store_size = operand.size / 8;
            }
        }
        for (u32 i = 0; i < instruction.operand_count_visible; ++i) {
            if (operands[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                operands[i].reg.value >= ZYDIS_REGISTER_XMM0 &&
                operands[i].reg.value <= ZYDIS_REGISTER_ZMM31) {
                vector = true;
            }
        }
    }
    const bool crosses = store_size != 0 && (store & 0xFFF) + store_size > 0x1000;
    if (!write || (!crosses && store_size < 16)) {
        return;
    }
    static std::atomic<u64> count{0};
    const u64 n = ++count;
    if (n > 4000 && n % 1000 != 0) {
        return;
    }
    std::string hex;
    for (SIZE_T i = 0; i < std::min<SIZE_T>(got, instruction.length ? instruction.length : got); ++i) {
        hex += fmt::format("{:02x}", bytes[i]);
    }
    const u64 base = reinterpret_cast<u64>(GetModuleHandleA(nullptr));
    const char* handler = result == 1   ? "renderer (page tracking, resumed)"
                          : result == 2 ? "renderer's guarded read (passed on)"
                                        : "not the renderer's (Ryty's handlers next)";
    const char* outcome[] = {"complete", "AVX STATE LEFT OUT (Windows bug)", "no XSTATE in context"};
    std::fprintf(stderr,
                 "[fault] DIAG-SGT-195 #%llu: write fault at %#llx, rip %#llx (exe+%#llx) bytes %s "
                 "(%s%s, %llu bytes at %#llx, pages %#llx and %#llx%s); handler: %s; AVX state in "
                 "use at the handler %#llx, context XSTATE_BV %#llx XCOMP_BV %#llx flags %#lx rsp %#llx: %s\n",
                 static_cast<unsigned long long>(n), static_cast<unsigned long long>(fault),
                 static_cast<unsigned long long>(ctx->Rip),
                 static_cast<unsigned long long>(ctx->Rip - base), hex.c_str(),
                 ZydisMnemonicGetString(instruction.mnemonic), vector ? ", vector" : "",
                 static_cast<unsigned long long>(store_size), static_cast<unsigned long long>(store),
                 static_cast<unsigned long long>(store & ~0xFFFull),
                 static_cast<unsigned long long>((store + std::max<u64>(store_size, 1) - 1) & ~0xFFFull),
                 crosses ? ", crosses" : "", handler,
                 in_use, static_cast<unsigned long long>(check->named),
                 static_cast<unsigned long long>(check->compacted), ctx->ContextFlags,
                 static_cast<unsigned long long>(ctx->Rsp), outcome[check->outcome]);
}
#endif

// FIX-044 for Ryty: the guest's TSC, which stands still while the GPU command thread compiles
// shaders or pipelines (common/guest_clock.h). Ryty's libkernel derives the game's monotonic clocks
// from it, so a compile stall does not look like hundreds of milliseconds of game time (GT Sport's
// car thumbnail shot then breaks: "file_size > 10 * 1024" when a new car is bought).
extern "C" __declspec(dllexport) u64 RytyGpuGuestTsc() {
    return Common::GuestClock::ReadTsc();
}

// Host ABI used by Ryty's fiber module. A successful registration publishes the
// range and queues mirror retirement before the fiber can write its context.
extern "C" __declspec(dllexport) int RytyGpuRegisterCpuStack(u64 address, u64 size) noexcept {
    try {
        return Native::CpuStacks().Register(address, size, [&] {
            if (auto* rasterizer = Core::Memory::Instance()->GetRasterizer()) {
                rasterizer->OnCpuStack(address, size);
            }
        }) ? 1 : 0;
    } catch (...) { return 0; }
}

extern "C" __declspec(dllexport) void RytyGpuUnregisterCpuStack(u64 address, u64 size) noexcept {
    try { Native::CpuStacks().Unregister(address, size); } catch (...) {}
}
// NEO-GT7-015: this renderer draws the PS4 Pro mode (NEO-GT7-001 to 014). Ryty's libkernel asks
// for it before SHADGT_NEO=1 answers sceKernelIsNeoMode with 1: a renderer without the Pro mode
// (an older package) keeps the base PS4 mode instead of a black screen and a lost GPU.
extern "C" __declspec(dllexport) int RytyGpuNeoSupported() {
    return 1;
}

// Ryty calls this before the kernel writes guest memory directly (a file read into a guest
// buffer), which would fail on a write-protected page instead of faulting.
extern "C" __declspec(dllexport) void RytyGpuInvalidateMemory(u64 address, u64 size) {
#ifndef NDEBUG
    if (Native::WatchedTexture(address, address + size)) {
        LOG_WARNING(Render_Vulkan, "FIX-153 watch: Ryty invalidates {:#x}+{:#x} (a file read)",
                    address, size);
    }
#endif
    if (auto* rasterizer = Core::Memory::Instance()->GetRasterizer()) {
        rasterizer->InvalidateMemory(address, size);
    }
}
