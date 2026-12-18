#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>

namespace Ryty::Camera {
enum class View : unsigned { Cockpit, Chase, Bumper, Roof, Count };
// FEAT-GT7-259: the game whose cameras the presets are for. The two games keep separate presets
// in the same file (a GT Sport and a GT7 install may share it), with their own limits.
enum class Game : unsigned { Gts, Gt7 };
inline constexpr std::array<const char*, 4> Names{"Cockpit", "Chase", "Bumper", "Roof"};
// GT7's fourth driving view is its bonnet view. It is saved under GT Sport's "Roof" key.
inline constexpr std::array<const char*, 4> Gt7Names{"Cockpit", "Chase", "Bumper", "Bonnet"};
constexpr const std::array<const char*, 4>& ViewNames(Game game) {
    return game == Game::Gt7 ? Gt7Names : Names;
}
// Serialized keys remain stable for existing camera presets.
inline constexpr std::array<const char*, 4> Keys{"Cockpit", "Chase", "Bumper", "Roof"};
struct PositionLimits { float height_min, height_max, distance_min, distance_max; };
constexpr PositionLimits Limits(View view, Game game = Game::Gts) {
    if (game == Game::Gt7) {
        // FEAT-GT7-259: GT7's cameras are moved without a ground check, so the views near the road
        // go down less far than GT Sport's (whose bumper and roof views look for the road).
        switch (view) {
        case View::Cockpit: return {-.6f, .6f, -.6f, .6f};
        case View::Chase: return {-.5f, 1.f, -3.f, 3.f};
        case View::Bumper: return {-.2f, .55f, 0.f, 0.f};
        case View::Roof: return {-.3f, .35f, -1.f, 1.f};
        default: return {};
        }
    }
    switch (view) {
    case View::Cockpit: return {-.6f, .6f, -.6f, .6f};
    case View::Chase: return {-1.f, 1.f, -3.f, 3.f};
    case View::Bumper: return {-5.f, .55f, 0.f, 0.f};
    case View::Roof: return {-.35f, .35f, -1.f, 1.f};
    default: return {};
    }
}
struct Settings {
    // Zero means the original, car-specific FOV. Never invent a default angle.
    float fov = 0, height = 0, distance = 0;
    bool orbit = false, auto_return = true, invert_x = false, invert_y = false;
    float sensitivity = 0, smoothing_ms = 100, return_seconds = 2;
    bool operator==(const Settings&) const = default;
};
inline float OrbitDegreesPerSecond(float sensitivity) {
    const float value = std::isfinite(sensitivity) ? std::clamp(sensitivity, -15.f, 15.f) : 0.f;
    return 120.f * (value < 0 ? 1.f + value / 20.f : 1.f + value / 15.f);
}
// FEAT-SGT-316: GT7's race view field of view, in percent of the game's own. The runtime's race
// view scale takes it (FEAT-GT7-258; libScePad's RaceViewScale.hpp bounds it the same way).
struct RaceFov {
    static constexpr float Game = 100, Min = 50, Max = 150;
};
float SanitizeRaceFov(float percent);
struct CarPreset {
    std::array<bool, 4> enabled{};
    std::array<Settings, 4> views{};
    bool operator==(const CarPreset&) const = default;
};
struct Document {
    struct Appearance {
        float scale = 1, font_size = 17, opacity = 0.97f;
        std::array<float, 3> background{30/255.0f, 30/255.0f, 30/255.0f};
        std::array<float, 3> accent{178/255.0f, 24/255.0f, 36/255.0f};
        // Relative to the usable viewport; independent of resolution and DPI.
        float x = 0.10f, y = 0.04f, width = 0.80f, height = 0.34f;
        bool operator==(const Appearance&) const = default;
    } appearance;
    std::array<Settings, 4> global{};
    std::map<std::uint32_t, CarPreset> cars;
    float race_fov = RaceFov::Game; // GT7 (FEAT-SGT-316)
    std::array<Settings, 4> gt7_global{}; // GT7's driving cameras (FEAT-GT7-259), without car presets
    bool operator==(const Document&) const = default;
};
Settings Sanitize(Settings value);
Settings Sanitize(Settings value, View view, Game game = Game::Gts);
nlohmann::json Encode(const Document& document);
bool Decode(const nlohmann::json& json, Document& result, std::string& error);
// A single mutex protects document publication between the UI and guest camera callbacks.
class Store {
public:
    explicit Store(std::filesystem::path file, Game for_game = Game::Gts)
        : path(std::move(file)), game(for_game) {}
    Game ActiveGame() const { return game; }
    bool Load(std::string& error);
    bool Save(std::string& error);
    Document Read() const;
    Document::Appearance ReadAppearance() const;
    Settings ReadGlobal(View view) const;
    CarPreset ReadCar(std::uint32_t car) const;
    Settings Effective(std::uint32_t car, View view) const;
    float ReadRaceFov() const;
    void SetRaceFov(float percent);
    void SetGlobal(View view, Settings settings);
    void SetAppearance(Document::Appearance appearance);
    void SetCar(std::uint32_t car, View view, Settings settings);
    void UseGlobal(std::uint32_t car, View view);
    void RestoreDefaults(std::uint32_t car, View view);
    bool Dirty() const;
private:
    // The game's global presets (the caller holds the mutex).
    std::array<Settings, 4>& Global() { return game == Game::Gt7 ? document.gt7_global : document.global; }
    const std::array<Settings, 4>& Global() const {
        return game == Game::Gt7 ? document.gt7_global : document.global;
    }
    std::filesystem::path path;
    Game game;
    mutable std::mutex mutex;
    Document document;
    std::uint64_t revision = 0, saved_revision = 0;
};
} // namespace Ryty::Camera
