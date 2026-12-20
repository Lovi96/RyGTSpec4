#include "ryty_gpu/ryty_camera_settings.h"
#include <atomic>
#include <cstdio>
#include <fstream>
#include <thread>
#include <limits>
using namespace Ryty::Camera;
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::filesystem::path path = argv[1];
    std::filesystem::remove(path); std::filesystem::remove(path.string() + ".tmp");
    int errors = 0; auto check = [&](bool ok, const char* name) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", name); errors += !ok; };
    Store store(path); std::string error;
    check(Settings{}.sensitivity==0 && Sanitize(Settings{}).sensitivity==0,"new and sanitized defaults center sensitivity at zero");
    Store defaults_store(path.string()+".defaults");
    Settings defaults_test;defaults_test.sensitivity=-15;defaults_store.SetGlobal(View::Chase,defaults_test);defaults_store.RestoreDefaults(0,View::Chase);
    check(defaults_store.ReadGlobal(View::Chase).sensitivity==0,"Restore Defaults returns Chase sensitivity to zero");
    for(float value:{-15.f,0.f,1.f,15.f}) {
        defaults_test.sensitivity=value;defaults_store.SetGlobal(View::Chase,defaults_test);defaults_store.SetCar(234,View::Chase,defaults_test);
        Document decoded;std::string message;
        check(Decode(Encode(defaults_store.Read()),decoded,message) && decoded.global[1].sensitivity==value && decoded.cars.at(234).views[1].sensitivity==value,
              "negative/zero/positive sensitivity survives global and per-car persistence");
    }
    auto old_sensitivity=Encode(defaults_store.Read());old_sensitivity.erase("sensitivity_scale");
    old_sensitivity["global"]["Chase"]["sensitivity"]=1;old_sensitivity["cars"]["234"]["Chase"]["sensitivity"]=1;
    Document migrated;std::string migration_error;
    check(Decode(old_sensitivity,migrated,migration_error) && migrated.global[1].sensitivity==0 && migrated.cars.at(234).views[1].sensitivity==0,
          "old saved default one migrates to centered default zero for global and custom presets");
    check(store.Load(error) && !store.Dirty() && store.Effective(2148, View::Cockpit).fov == 0, "missing file retains car-specific native FOV");
    Settings global; global.fov = 80; global.height = 0.2f;
    store.SetGlobal(View::Roof, global);
    check(store.Effective(2148, View::Roof) == global && store.Effective(999, View::Roof) == global, "global settings apply across different cars");
    Settings custom = global; custom.distance = 0.8f;
    store.SetCar(2148, View::Roof, custom);
    check(store.Effective(2148, View::Roof) == custom && store.Effective(999, View::Roof) == global, "override belongs only to its own stable car ID");
    check(store.Effective(2148, View::Cockpit) == Settings{}, "override belongs only to selected camera");
    store.RestoreDefaults(2148, View::Roof);
    check(store.Effective(2148, View::Roof) == Settings{} && store.Effective(999, View::Roof) == global, "car Restore Defaults uses original defaults even when global is customized");
    store.UseGlobal(2148, View::Roof);
    check(store.Effective(2148, View::Roof) == global && store.Read().cars.empty(), "Use Global removes override and follows future changes");
    store.SetCar(2148, View::Roof, custom);
    auto appearance = store.Read().appearance; appearance.scale = 1.5f; appearance.font_size = 24; appearance.opacity = 0.6f; appearance.accent = {0.2f, 0.4f, 0.8f}; store.SetAppearance(appearance);
    check(store.Save(error) && !store.Dirty(), "explicit Save writes clean settings atomically");
    Store reloaded(path);
    check(reloaded.Load(error) && reloaded.Read() == store.Read(), "all camera presets and appearance survive restart");
    global.fov = 65; store.SetGlobal(View::Chase, global);
    check(store.Save(error) && reloaded.Load(error) && reloaded.Effective(0, View::Chase).fov == 65, "Save replaces an existing file successfully");
    Document unchanged = reloaded.Read(), output = unchanged;
    auto legacy = Encode(unchanged); legacy["appearance"].erase("theme_version");
    legacy["appearance"]["background"] = {.055f,.06f,.075f};
    legacy["appearance"]["accent"] = {.9f,.12f,.19f}; legacy["appearance"]["opacity"] = .94f;
    check(Decode(legacy, output, error) && output.appearance.background == Document::Appearance{}.background &&
          output.appearance.accent == Document::Appearance{}.accent && output.appearance.opacity == .97f &&
          output.cars == unchanged.cars && output.global == unchanged.global,
          "legacy default colors migrate to exact Controllers palette without changing presets");
    output = unchanged;
    auto invalid = Encode(unchanged); invalid["cars"]["2148"]["Roof"]["height"] = "bad";
    check(!Decode(invalid, output, error) && output == unchanged, "malformed preset rejects transaction without partial changes");
    invalid = Encode(unchanged); invalid["version"] = 99;
    check(!Decode(invalid, output, error) && output == unchanged, "future format version rejected without data loss");
    invalid = Encode(unchanged); invalid["cars"]["4294967296"] = nlohmann::json::object();
    check(!Decode(invalid, output, error), "overflowing car ID rejected");
    invalid = Encode(unchanged); invalid["global"]["Chase"]["sensitivity"] = -99; invalid["global"]["Chase"]["return_seconds"] = 2000;
    check(Decode(invalid, output, error) && output.global[1].sensitivity == -15 && output.global[1].return_seconds == 10, "hand-edited values bounded to supported ranges");
    Settings extreme; extreme.height = 5; extreme.distance = -5; extreme.return_seconds = 999;
    const float highs[]{.6f,1.f,.55f,.35f}, lows[]{-.6f,-1.f,-5.f,-.35f}, distances[]{.6f,3.f,0.f,1.f};
    for (unsigned i=0;i<4;++i) {
        const auto view=static_cast<View>(i);
        store.SetGlobal(view, extreme); store.SetCar(123, view, extreme);
        auto v=store.ReadGlobal(view);
        check(v.height==highs[i] && v.distance==-distances[i] && v.return_seconds==10 && store.Effective(123,view)==v,
              "global/custom high limits enforced on publication");
        auto negative=extreme;negative.height=-5;negative.distance=5;store.SetGlobal(view,negative);
        v=store.ReadGlobal(view);
        check(v.height==lows[i] && v.distance==distances[i],"camera-specific low height and distance limits enforced");
    }
    auto old_roof=Encode(unchanged);old_roof["global"]["Roof"]["height"]=.2f;
    check(Decode(old_roof,output,error) && output.global[3].height==.2f && std::string(Names[3])=="Roof" && Encode(output)["global"].contains("Roof"),
          "Roof display name retains existing preset key and values");
    Settings nan; nan.height = std::numeric_limits<float>::quiet_NaN(); nan.fov = nan.height;
    check(Sanitize(nan).height == 0 && Sanitize(nan).fov == 0, "non-finite settings cannot enter camera callbacks");
    { std::ofstream corrupt(path); corrupt << "{broken"; }
    check(!reloaded.Load(error) && reloaded.Read() == unchanged, "corrupt file retains current live document");
    std::atomic<bool> good{true};
    std::thread writer([&] { for (int i = 0; i < 5000; ++i) { auto v = global; v.fov = i % 2 ? 50 : 90; v.height = v.fov / 1000; store.SetCar(2148, View::Roof, v); } });
    std::thread reader([&] { for (int i = 0; i < 10000; ++i) { auto v = store.Effective(2148, View::Roof); if (v.fov != custom.fov && v.height != v.fov / 1000) good = false; } });
    writer.join(); reader.join(); check(good, "UI publication and camera callback reads are consistent under concurrency");
    store.RestoreDefaults(0, View::Roof);
    check(store.Effective(999, View::Roof) == Settings{}, "global Restore Defaults preserves native FOV and zero offsets");
    // FEAT-SGT-316: GT7's race view field of view shares the file with GT Sport's presets.
    Store race(path.string()+".race");
    check(race.ReadRaceFov() == RaceFov::Game && Document{}.race_fov == 100, "GT7 field of view starts at the game's own view");
    race.SetGlobal(View::Chase, global); race.SetCar(2148, View::Roof, custom); race.SetRaceFov(125);
    check(race.Dirty() && race.ReadRaceFov() == 125, "GT7 field of view is published and marks unsaved changes");
    Store race_reloaded(path.string()+".race");
    check(race.Save(error) && race_reloaded.Load(error) && race_reloaded.Read() == race.Read() && race_reloaded.ReadRaceFov() == 125 &&
          race_reloaded.Effective(2148, View::Roof) == race.Effective(2148, View::Roof),
          "GT7 field of view survives restart beside GT Sport presets");
    race.SetRaceFov(10); const float low = race.ReadRaceFov(); race.SetRaceFov(900); const float high = race.ReadRaceFov();
    race.SetRaceFov(std::numeric_limits<float>::quiet_NaN());
    check(low == RaceFov::Min && high == RaceFov::Max && race.ReadRaceFov() == RaceFov::Game, "GT7 field of view bounded; not-a-number is the game's view");
    auto before_gt7 = Encode(race_reloaded.Read()); before_gt7.erase("gt7");
    Document without_gt7; without_gt7.race_fov = 70;
    check(Decode(before_gt7, without_gt7, error) && without_gt7.race_fov == RaceFov::Game && without_gt7.cars == race_reloaded.Read().cars,
          "a file saved before GT7's field of view loads with the game's view");
    auto edited_gt7 = Encode(race_reloaded.Read()); edited_gt7["gt7"]["fov_percent"] = 400;
    check(Decode(edited_gt7, without_gt7, error) && without_gt7.race_fov == RaceFov::Max, "hand-edited GT7 field of view bounded");
    Document kept = race_reloaded.Read(), rejected = kept;
    edited_gt7["gt7"]["fov_percent"] = "wide";
    check(!Decode(edited_gt7, rejected, error) && rejected == kept, "malformed GT7 field of view rejects the file without partial changes");
    edited_gt7["gt7"] = 3;
    check(!Decode(edited_gt7, rejected, error) && rejected == kept, "malformed GT7 object rejects the file without partial changes");
    // FEAT-GT7-259: GT7's driving cameras keep their own presets in the same file as GT Sport's.
    const auto shared = path.string() + ".shared";
    Store gts(shared), gt7(shared, Game::Gt7);
    check(gts.ActiveGame() == Game::Gts && gt7.ActiveGame() == Game::Gt7 && std::string(ViewNames(Game::Gt7)[3]) == "Bonnet" &&
          std::string(ViewNames(Game::Gts)[3]) == "Roof", "GT7 names its fourth view Bonnet; GT Sport keeps Roof");
    Settings gts_chase; gts_chase.fov = 70; gts_chase.distance = 1; gts.SetGlobal(View::Chase, gts_chase);
    gts.SetCar(2148, View::Chase, custom);
    check(gts.Save(error) && gt7.Load(error) && gt7.ReadGlobal(View::Chase) == Settings{} && gt7.Effective(2148, View::Chase) == Settings{},
          "GT7 does not take GT Sport's global or per-car presets");
    Settings gt7_chase; gt7_chase.fov = 60; gt7_chase.height = .4f; gt7_chase.distance = -1;
    gt7.SetGlobal(View::Chase, gt7_chase); gt7.SetCar(2148, View::Chase, custom);
    check(gt7.Dirty() && gt7.ReadGlobal(View::Chase) == gt7_chase && gt7.Effective(0, View::Chase) == gt7_chase &&
          gt7.Effective(2148, View::Chase) == gt7_chase && gt7.ReadCar(2148) == gts.ReadCar(2148) &&
          gts.ReadGlobal(View::Chase) == gts_chase,
          "GT7 applies its global presets to every car and keeps GT Sport's, per-car ones included, untouched");
    Store gts_again(shared), gt7_again(shared, Game::Gt7);
    check(gt7.Save(error) && gts_again.Load(error) && gt7_again.Load(error) && gt7_again.ReadGlobal(View::Chase) == gt7_chase &&
          gts_again.ReadGlobal(View::Chase) == gts_chase && gts_again.Effective(2148, View::Chase) == gts.Effective(2148, View::Chase) &&
          Encode(gt7_again.Read())["gt7"]["global"].contains("Roof"),
          "GT7 and GT Sport presets survive restart side by side under the stable view keys");
    for (unsigned i = 0; i < Keys.size(); ++i) {
        const auto view = static_cast<View>(i); const auto limit = Limits(view, Game::Gt7);
        Settings v; v.height = 9; v.distance = -9; gt7.SetGlobal(view, v); const auto high = gt7.ReadGlobal(view);
        v.height = -9; v.distance = 9; gt7.SetGlobal(view, v); const auto low = gt7.ReadGlobal(view);
        check(high.height == limit.height_max && high.distance == limit.distance_min && low.height == limit.height_min &&
              low.distance == limit.distance_max, "GT7 camera height and distance bounded by GT7's limits");
    }
    check(Limits(View::Bumper, Game::Gt7).height_min > Limits(View::Bumper).height_min &&
          Limits(View::Bumper, Game::Gt7).distance_max == 0, "GT7's bumper view stays near the road and does not move along the car");
    auto hand_gt7 = Encode(gt7_again.Read()); hand_gt7["gt7"]["global"]["Bumper"]["height"] = -4;
    hand_gt7["gt7"]["global"].erase("Cockpit");
    Document hand_doc;
    check(Decode(hand_gt7, hand_doc, error) && hand_doc.gt7_global[2].height == Limits(View::Bumper, Game::Gt7).height_min &&
          hand_doc.gt7_global[0] == Settings{} && hand_doc.global[1] == gts_chase,
          "hand-edited GT7 presets bounded by GT7's limits; a missing view keeps the game's camera");
    auto older = Encode(gt7_again.Read()); older["gt7"].erase("global");
    check(Decode(older, hand_doc, error) && hand_doc.gt7_global == std::array<Settings, 4>{} && hand_doc.race_fov == gt7_again.ReadRaceFov(),
          "a file saved before GT7's driving cameras loads with the game's cameras");
    Document gt7_kept = gt7_again.Read(), gt7_rejected = gt7_kept;
    older["gt7"]["global"] = "wide";
    check(!Decode(older, gt7_rejected, error) && gt7_rejected == gt7_kept, "malformed GT7 driving cameras reject the file without partial changes");
    std::filesystem::remove(shared);
    return errors ? 1 : 0;
}
