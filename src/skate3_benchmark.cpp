#include "skate3_benchmark.h"

#include "skate3_native_scene.h"
#include "skate3_screenshot.h"
#include <skate3_version.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

#include <imgui.h>
#include <toml++/toml.hpp>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/graphics/native_guest_renderer.h>
#include <rex/kernel/guest_presence.h>
#include <rex/kernel/xam/input_injection.h>
#include <rex/logging.h>
#include <rex/ui/presenter.h>

// Benchmark CVars
REXCVAR_DEFINE_BOOL(skate3_benchmark, false, "Skate 3",
                    "Run the deterministic graphical & performance benchmark tour. "
                    "When passed at boot, automatically skips menus via demo path "
                    "into University District and starts once gameplay settles.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(skate3_benchmark_script, "", "Skate 3",
                      "Optional path to a TOML benchmark script file (empty = built-in "
                      "University District graphical tour)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(skate3_benchmark_output_dir, "benchmarks", "Skate 3",
                      "Output directory where timestamped benchmark run folders "
                      "(summary.json, summary.txt, frames.csv, screenshots) are written")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(skate3_benchmark_label, "", "Skate 3",
                      "Optional label appended to the benchmark run folder name and "
                      "recorded in summary.json (e.g. 'baseline', 'after_shadow_fix')")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(skate3_benchmark_screenshots, false, "Skate 3",
                    "Capture clean guest-output PNG screenshots at each scene checkpoint "
                    "(off by default to avoid mid-scene capture pauses)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(skate3_benchmark_parity, false, "Skate 3",
                    "A/B parity mode: at each scene checkpoint, capture BOTH native and "
                    "emulated screenshots from the exact same camera matrix")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(skate3_benchmark_exit, false, "Skate 3",
                    "Cleanly exit the game when the benchmark run finishes")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_DOUBLE(skate3_benchmark_time_scale, 1.0, "Skate 3",
                      "Time scale multiplier for benchmark scene durations (e.g. 2.0 = "
                      "twice as fast for quick smoke checks)")
    .range(0.1, 10.0)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(skate3_benchmark_loop, false, "Skate 3",
                    "Loop the benchmark continuously until stopped (soak/thermal testing)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(skate3_benchmark_hud, true, "Skate 3",
                    "Show compact corner progress HUD during benchmark runs and scene "
                    "previews (never included in captured screenshots)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

// Existing graphics/renderer CVars captured into summary.json for easy run comparison.
REXCVAR_DECLARE(bool, skate3_native_render);
REXCVAR_DECLARE(bool, skate3_native_render_scene);
REXCVAR_DECLARE(int32_t, skate3_native_render_scene_msaa);
REXCVAR_DECLARE(bool, skate3_native_render_scene_hdr);
REXCVAR_DECLARE(bool, skate3_native_render_scene_ssao);
REXCVAR_DECLARE(bool, skate3_native_render_scene_ssao_full_res);
REXCVAR_DECLARE(bool, skate3_native_render_scene_bloom);
REXCVAR_DECLARE(bool, skate3_native_render_scene_shafts);
REXCVAR_DECLARE(bool, skate3_native_render_scene_haze);
REXCVAR_DECLARE(bool, skate3_native_render_scene_shadows);
REXCVAR_DECLARE(bool, skate3_native_render_scene_shadow_static_casters);
REXCVAR_DECLARE(bool, skate3_native_render_scene_shadow_pcss);
REXCVAR_DECLARE(bool, skate3_native_render_scene_ssr);
REXCVAR_DECLARE(bool, skate3_native_render_scene_sun_override);
REXCVAR_DECLARE(double, skate3_native_render_scene_sun_azimuth);
REXCVAR_DECLARE(double, skate3_native_render_scene_sun_elevation);
REXCVAR_DECLARE(bool, skate3_native_render_scene_freecam);
REXCVAR_DECLARE(double, skate3_draw_distance_scale);
REXCVAR_DECLARE(double, skate3_lod_distance_scale);
REXCVAR_DECLARE(double, skate3_draw_distance_stream_probe);
REXCVAR_DECLARE(double, skate3_field_of_view);
REXCVAR_DECLARE(bool, skate3_ultrawide);
REXCVAR_DECLARE(double, skate3_guest_fps_cap);

namespace skate3::benchmark {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;

using Clock = std::chrono::steady_clock;

enum class Easing { kLinear, kSmoothstep, kCatmullRom };

struct Keyframe {
  double pos[3] = {0.0, 0.0, 0.0};
  double yaw_deg = 0.0;
  double pitch_deg = 0.0;
  double zoom = 1.0;
};

struct KnownWorld {
  const char* id;
  const char* label;
  uint64_t world_key;
  const char* default_locator;
};

constexpr KnownWorld kKnownWorlds[] = {
    {"university", "University District", 0xCB473E68A2EAFABAull,
     "ftl_univ_02_challengelocator_01"},
    {"downtown", "Downtown District", 0x4773016A41B2E05Eull,
     "ftl_dwtn_01_challengeLocator_01"},
    {"industrial", "Industrial District", 0xA8B1F47090679026ull,
     "ftl_indu_01_challengelocator_01"},
    {"megapark", "Stadium (Mega-Park)", 0xA4F349111C442BC4ull,
     "tele_world_to_stadium_dest_locator_01"},
    {"startpark", "Carverton Memorial / Start Park", 0x70366B8AEE681F34ull,
     "tele_world_to_prog_park_dest_locator_01"},
    {"skateschool", "Coach Frank's Skate School", 0x2DC7AD2CB158A3D8ull,
     "tele_world_to_school_dest_locator_01"},
    {"downtown_park", "Downtown Skate Park", 0x82C3CE61708BD17Dull,
     "freeskate_downtownpark_locator"},
    {"industrial_park", "Industrial Team HQ Park", 0xE48733A6BD7EF386ull,
     "freeskate_industrialpark_locator"},
};

std::string ToLowerAscii(std::string s) {
  for (char& ch : s) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = char(ch - 'A' + 'a');
    }
  }
  return s;
}

const KnownWorld* FindKnownWorldByKey(uint64_t key) {
  for (const KnownWorld& w : kKnownWorlds) {
    if (w.world_key == key) {
      return &w;
    }
  }
  return nullptr;
}

std::string WorldIdForKey(uint64_t key) {
  if (key == 0 || key == ~uint64_t(0)) {
    return "";
  }
  if (const KnownWorld* w = FindKnownWorldByKey(key)) {
    return w->id;
  }
  char buf[24];
  std::snprintf(buf, sizeof(buf), "0x%016llX",
                static_cast<unsigned long long>(key));
  return buf;
}

std::string WorldLabelForKey(uint64_t key) {
  if (key == 0 || key == ~uint64_t(0)) {
    return "Unknown";
  }
  if (const KnownWorld* w = FindKnownWorldByKey(key)) {
    return w->label;
  }
  return WorldIdForKey(key);
}

bool ResolveWorldSpec(const std::string& raw, uint64_t& out_key,
                      std::string& out_id, std::string& out_locator) {
  if (raw.empty()) {
    return false;
  }
  const std::string low = ToLowerAscii(raw);
  // Match known world ids and common aliases.
  auto match = [&](const char* id) -> const KnownWorld* {
    for (const KnownWorld& w : kKnownWorlds) {
      if (std::strcmp(w.id, id) == 0) return &w;
    }
    return nullptr;
  };
  const KnownWorld* kw = nullptr;
  if (low == "university" || low == "dist_university" || low == "pcu" ||
      low == "univ") {
    kw = match("university");
  } else if (low == "downtown" || low == "dist_downtown" || low == "dwtn") {
    kw = match("downtown");
  } else if (low == "industrial" || low == "dist_industrial" || low == "indu") {
    kw = match("industrial");
  } else if (low == "megapark" || low == "dist_megapark" || low == "stadium") {
    kw = match("megapark");
  } else if (low == "startpark" || low == "dist_startpark" ||
             low == "memorial") {
    kw = match("startpark");
  } else if (low == "skateschool" || low == "dist_skateschool" ||
             low == "school") {
    kw = match("skateschool");
  } else if (low == "downtown_park" || low == "dist_downtownskatepark" ||
             low == "dwtnskpk") {
    kw = match("downtown_park");
  } else if (low == "industrial_park" || low == "dist_industrialskatepark" ||
             low == "teamhq") {
    kw = match("industrial_park");
  }
  if (kw != nullptr) {
    out_key = kw->world_key;
    out_id = kw->id;
    if (out_locator.empty()) {
      out_locator = kw->default_locator;
    }
    return true;
  }
  // Support explicit hex 64-bit world keys ("0x...").
  if (low.size() > 2 && low[0] == '0' && low[1] == 'x') {
    char* endp = nullptr;
    const unsigned long long parsed =
        std::strtoull(low.c_str() + 2, &endp, 16);
    if (endp != nullptr && *endp == '\0' && parsed != 0) {
      out_key = uint64_t(parsed);
      out_id = WorldIdForKey(out_key);
      if (const KnownWorld* known = FindKnownWorldByKey(out_key)) {
        if (out_locator.empty()) {
          out_locator = known->default_locator;
        }
      }
      return true;
    }
  }
  return false;
}

struct SceneDef {
  std::string name;
  std::string description;
  std::string world_name;      // e.g. "university", "downtown", "industrial"
  uint64_t world_key = 0;      // 0 = stay in current loaded district
  std::string spawn_location;  // optional destination locator for world load
  double duration_s = 4.0;
  bool relative_to_spawn = false;
  Easing easing = Easing::kSmoothstep;
  bool has_sun_override = false;
  double sun_azimuth = 180.0;
  double sun_elevation = 45.0;
  std::vector<double> capture_at;
  std::vector<Keyframe> keyframes;
};

struct BenchmarkScript {
  std::string name;
  std::string description;
  std::string source_path;  // empty for built-in
  double stream_wait_min_s = 0.5;
  double stream_wait_max_s = 8.0;
  double settle_s = 0.75;
  std::vector<SceneDef> scenes;
};

struct ScreenshotRecord {
  double checkpoint_t = 0.0;
  std::string mode;  // "native" or "emulated"
  std::string filename;
};

struct FrameSample {
  size_t scene_index = 0;
  uint32_t frame_in_scene = 0;
  double t = 0.0;
  double dt_ms = 0.0;
  double render_ms = 0.0;
  double items_ms = 0.0;
  double shadow_ms = 0.0;
  uint32_t scene_items = 0;
  uint32_t drawn_items = 0;
  uint32_t shadow_draws = 0;
  float cam_x = 0.0f;
  float cam_y = 0.0f;
  float cam_z = 0.0f;
};

struct SceneStats {
  std::string name;
  std::string description;
  uint64_t frames = 0;
  double duration_s = 0.0;
  double avg_fps = 0.0;
  double avg_frame_ms = 0.0;
  double min_frame_ms = 0.0;
  double max_frame_ms = 0.0;
  double p50_ms = 0.0;
  double p95_ms = 0.0;
  double p99_ms = 0.0;
  double low_1pct_fps = 0.0;
  double low_01pct_fps = 0.0;
  double avg_render_ms = 0.0;
  double avg_items_ms = 0.0;
  double avg_shadow_ms = 0.0;
  double avg_scene_items = 0.0;
  double avg_draws = 0.0;
  uint32_t peak_draws = 0;
  double avg_shadow_draws = 0.0;
  float start_pos[3] = {};
  std::vector<ScreenshotRecord> screenshots;
};

enum class Phase {
  kIdle,
  kWaitGameplay,
  kSwitchingWorld,
  kStreaming,
  kSettling,
  kRunning,
  kCaptureHold,
  kParityToEmulated,
  kParityBackToNative,
  kPreview,
};

struct CameraPose {
  double pos[3] = {0.0, 0.0, 0.0};
  double yaw_rad = 0.0;
  double pitch_rad = 0.0;
  double zoom = 1.0;
  bool valid = false;
};

struct StreamFocusInfo {
  uint32_t desc_total = 0;
  uint32_t desc_loaded = 0;
  float fx = 0.0f;
  float fy = 0.0f;
  float fz = 0.0f;
  uint64_t updates = 0;
};

// Built-in University District graphical & performance debug tour.
// Signed-out boot (--skate3_demo_path --no-skate3_demo_path_signed_in, or
// --skate3_benchmark) spawns deterministically at PCU Library
// (300.91, 74.84, -434.89). All 6 scenes use fixed absolute world coordinates
// calibrated live in Port Carverton University so every run frames identical
// landmarks down to the bit.
BenchmarkScript BuildDefaultUniversityScript() {
  BenchmarkScript s;
  s.name = "University District Graphical Tour";
  s.description =
      "Fixed 6-scene tour across Port Carverton University covering skater "
      "shading and dynamic shadows, reflective glass facades, Chan Center "
      "foliage and PCSS shadows, Landsharks MegaPark tunnel and rock cliffs, "
      "lower campus and bay overlook, and high panoramic draw-distance vista.";
  s.stream_wait_min_s = 0.5;
  s.stream_wait_max_s = 8.0;
  s.settle_s = 0.75;

  // Scene 1: Skater & PCU Library Spawn (CAC lighting, Ropa cloth, hair,
  // dynamic CSM shadow, plaza ground, glass buildings).
  {
    SceneDef sc;
    sc.name = "skater_spawn";
    sc.description =
        "Hero shot at PCU Library spawn: skater CAC lighting, Ropa cloth, "
        "hair, dynamic CSM shadow, and glass plaza";
    sc.duration_s = 4.0;
    sc.relative_to_spawn = false;
    sc.easing = Easing::kSmoothstep;
    sc.capture_at = {0.0, 0.5};
    sc.keyframes = {
        {{300.91, 74.84, -434.89}, -68.6, 0.4, 1.0},
        {{303.41, 75.44, -436.39}, -82.6, -3.6, 1.0},
    };
    s.scenes.push_back(std::move(sc));
  }

  // Scene 2: PCU Glass Plaza (reflective env fam 5/6/13, cubemap reflections,
  // bridge overhang shadows, vending machines, rails, SSAO, lightmaps).
  {
    SceneDef sc;
    sc.name = "glass_plaza";
    sc.description =
        "Elevated sweep across PCU Library glass facades, bridge overhang, "
        "rails, props, and SSAO contact shading";
    sc.duration_s = 5.0;
    sc.relative_to_spawn = false;
    sc.easing = Easing::kSmoothstep;
    sc.capture_at = {0.5};
    sc.keyframes = {
        {{265.91, 82.34, -452.89}, -8.6, -11.6, 1.0},
        {{280.91, 81.34, -469.89}, -38.6, -9.6, 1.0},
    };
    s.scenes.push_back(std::move(sc));
  }

  // Scene 3: Chan Center Foliage & Shadows (trees, grass hillside, reflective
  // building band, long PCSS static sun shadows, LivingWorld peds).
  {
    SceneDef sc;
    sc.name = "chan_center_foliage";
    sc.description =
        "Flythrough across Chan Center courtyard: trees, foliage, long PCSS "
        "static sun shadows, and pedestrians";
    sc.duration_s = 5.0;
    sc.relative_to_spawn = false;
    sc.easing = Easing::kCatmullRom;
    sc.capture_at = {0.5};
    sc.keyframes = {
        {{324.91, 80.84, -422.89}, -33.6, -7.6, 1.0},
        {{336.91, 82.84, -402.89}, -53.6, -9.6, 1.0},
        {{322.91, 81.84, -379.89}, -93.6, -8.6, 1.0},
    };
    s.scenes.push_back(std::move(sc));
  }

  // Scene 4: Landsharks MegaPark Entrance & Plaza (tunnel shadow contrast,
  // red desert rock formations, decals, trees, plaza tiles).
  {
    SceneDef sc;
    sc.name = "megapark_entrance";
    sc.description =
        "Sweep past Landsharks MegaPark tunnel entrance, desert rock cliffs, "
        "trees, and sunlit plaza";
    sc.duration_s = 5.0;
    sc.relative_to_spawn = false;
    sc.easing = Easing::kSmoothstep;
    sc.capture_at = {0.5};
    sc.keyframes = {
        {{315.0, 96.0, -455.0}, -108.0, -14.0, 1.0},
        {{336.0, 102.0, -445.0}, -116.0, -17.0, 1.0},
    };
    s.scenes.push_back(std::move(sc));
  }

  // Scene 5: Lower Campus, Stadium & Bay Overlook (streaming traversal across
  // PCU bridge toward the Stadium, Clock Tower, campus streets, and bay water).
  {
    SceneDef sc;
    sc.name = "campus_overlook";
    sc.description =
        "Traversal past PCU Library toward the Stadium, Clock Tower, campus "
        "courtyard, and bay horizon";
    sc.duration_s = 5.0;
    sc.relative_to_spawn = false;
    sc.easing = Easing::kSmoothstep;
    sc.capture_at = {0.5};
    sc.keyframes = {
        {{225.0, 88.0, -405.0}, -58.0, -11.0, 1.0},
        {{175.0, 84.0, -375.0}, -40.0, -12.0, 1.0},
    };
    s.scenes.push_back(std::move(sc));
  }

  // Scene 6: High Panoramic Vista (extended draw distance, LOD bands,
  // proxyworld, sky dome, distance fog, ocean horizon, downtown skyline).
  {
    SceneDef sc;
    sc.name = "vista_panoramic";
    sc.description =
        "High panoramic sweep over Port Carverton University, Stadium, Bay, "
        "and Downtown skyline (draw distance, LODs, fog, sky)";
    sc.duration_s = 6.0;
    sc.relative_to_spawn = false;
    sc.easing = Easing::kCatmullRom;
    sc.capture_at = {0.0, 0.5, 1.0};
    sc.keyframes = {
        {{275.91, 102.84, -459.89}, -53.6, -17.6, 1.0},
        {{300.91, 108.84, -419.89}, -23.6, -15.6, 1.0},
        {{255.00, 105.00, -405.00}, -62.0, -14.0, 1.0},
    };
    s.scenes.push_back(std::move(sc));
  }

  for (SceneDef& sc : s.scenes) {
    sc.world_name = "university";
    sc.world_key = 0xCB473E68A2EAFABAull;
    sc.spawn_location = "ftl_univ_02_challengelocator_01";
  }

  return s;
}

double WrapAngleDeg(double deg) {
  while (deg > 180.0) deg -= 360.0;
  while (deg < -180.0) deg += 360.0;
  return deg;
}

double CatmullRom(double p0, double p1, double p2, double p3, double t) {
  const double t2 = t * t;
  const double t3 = t2 * t;
  return 0.5 * ((2.0 * p1) + (-p0 + p2) * t +
                (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t2 +
                (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * t3);
}

Keyframe EvaluateScenePose(const SceneDef& scene, double t,
                           const CameraPose& spawn_anchor) {
  Keyframe out{};
  if (scene.keyframes.empty()) {
    return out;
  }
  t = std::clamp(t, 0.0, 1.0);
  if (scene.keyframes.size() == 1) {
    out = scene.keyframes[0];
  } else if (scene.keyframes.size() == 2 || scene.easing != Easing::kCatmullRom) {
    const size_t segs = scene.keyframes.size() - 1;
    const double scaled = t * double(segs);
    const size_t i0 = std::min(size_t(scaled), segs - 1);
    const size_t i1 = i0 + 1;
    double u = scaled - double(i0);
    if (scene.easing == Easing::kSmoothstep) {
      u = u * u * (3.0 - 2.0 * u);
    }
    const Keyframe& a = scene.keyframes[i0];
    const Keyframe& b = scene.keyframes[i1];
    for (int k = 0; k < 3; ++k) {
      out.pos[k] = a.pos[k] + (b.pos[k] - a.pos[k]) * u;
    }
    out.yaw_deg = a.yaw_deg + WrapAngleDeg(b.yaw_deg - a.yaw_deg) * u;
    out.pitch_deg = a.pitch_deg + (b.pitch_deg - a.pitch_deg) * u;
    out.zoom = a.zoom + (b.zoom - a.zoom) * u;
  } else {
    // Catmull-Rom across 3+ keyframes with unwrapped yaw so spline tangents
    // never snap across +/-180 deg.
    const size_t n = scene.keyframes.size();
    std::vector<double> yaws(n);
    yaws[0] = scene.keyframes[0].yaw_deg;
    for (size_t i = 1; i < n; ++i) {
      yaws[i] = yaws[i - 1] + WrapAngleDeg(scene.keyframes[i].yaw_deg - yaws[i - 1]);
    }
    const double scaled = t * double(n - 1);
    const size_t i1 = std::min(size_t(scaled), n - 2);
    const size_t i0 = i1 > 0 ? i1 - 1 : 0;
    const size_t i2 = i1 + 1;
    const size_t i3 = std::min(i1 + 2, n - 1);
    const double u = scaled - double(i1);
    const Keyframe& k0 = scene.keyframes[i0];
    const Keyframe& k1 = scene.keyframes[i1];
    const Keyframe& k2 = scene.keyframes[i2];
    const Keyframe& k3 = scene.keyframes[i3];
    for (int c = 0; c < 3; ++c) {
      out.pos[c] = CatmullRom(k0.pos[c], k1.pos[c], k2.pos[c], k3.pos[c], u);
    }
    out.yaw_deg = CatmullRom(yaws[i0], yaws[i1], yaws[i2], yaws[i3], u);
    out.pitch_deg = CatmullRom(k0.pitch_deg, k1.pitch_deg, k2.pitch_deg, k3.pitch_deg, u);
    out.zoom = CatmullRom(k0.zoom, k1.zoom, k2.zoom, k3.zoom, u);
  }

  if (scene.relative_to_spawn && spawn_anchor.valid) {
    // Interpret pos as world-space offset from spawn camera, and yaw/pitch as
    // delta from spawn camera orientation.
    out.pos[0] += spawn_anchor.pos[0];
    out.pos[1] += spawn_anchor.pos[1];
    out.pos[2] += spawn_anchor.pos[2];
    out.yaw_deg += spawn_anchor.yaw_rad * kRadToDeg;
    out.pitch_deg += spawn_anchor.pitch_rad * kRadToDeg;
  }
  out.pitch_deg = std::clamp(out.pitch_deg, -89.0, 89.0);
  out.zoom = std::clamp(out.zoom, 1.0, 4.0);
  return out;
}

std::string SanitizeFilename(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (char ch : raw) {
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-') {
      out.push_back(ch);
    } else if (ch == ' ' || ch == '.' || ch == '/') {
      out.push_back('_');
    }
  }
  if (out.empty()) {
    out = "scene";
  }
  return out;
}

std::string JsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", unsigned(c));
          out += buf;
        } else {
          out.push_back(c);
        }
        break;
    }
  }
  return out;
}

std::string CurrentTimestampCompact() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                tm.tm_min, tm.tm_sec);
  return buf;
}

std::string CurrentTimestampIso() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                tm.tm_min, tm.tm_sec);
  return buf;
}

const char* PlatformName() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

bool LoadScriptFromToml(const std::string& path, BenchmarkScript& out,
                        std::string& error_out) {
  try {
    const std::filesystem::path file_path = rex::to_path(path);
    std::ifstream file(file_path, std::ios::binary);
    if (!file.is_open()) {
      error_out = "Could not open TOML script: " + path;
      return false;
    }
    toml::table tbl = toml::parse(file, path);
    BenchmarkScript s;
    s.source_path = path;
    s.name = tbl["name"].value_or(rex::path_to_utf8(file_path.stem()));
    s.description = tbl["description"].value_or(std::string{});
    s.stream_wait_min_s =
        std::clamp(tbl["stream_wait_min_s"].value_or(0.5), 0.0, 10.0);
    s.stream_wait_max_s =
        std::clamp(tbl["stream_wait_max_s"].value_or(8.0), 0.5, 60.0);
    s.settle_s = std::clamp(tbl["settle_s"].value_or(0.75), 0.0, 15.0);
    const std::string default_world_raw =
        tbl["default_world"].value_or(std::string{});

    const auto* scenes_arr = tbl["scene"].as_array();
    if (!scenes_arr || scenes_arr->empty()) {
      error_out = "TOML script has no [[scene]] entries";
      return false;
    }
    size_t idx = 0;
    for (const toml::node& node : *scenes_arr) {
      const auto* sc_tbl = node.as_table();
      if (!sc_tbl) {
        continue;
      }
      SceneDef sc;
      char default_name[32];
      std::snprintf(default_name, sizeof(default_name), "%02zu_scene", idx + 1);
      sc.name = (*sc_tbl)["name"].value_or(std::string(default_name));
      sc.description = (*sc_tbl)["description"].value_or(std::string{});
      sc.spawn_location = (*sc_tbl)["spawn_location"].value_or(std::string{});
      const std::string world_raw =
          (*sc_tbl)["world"].value_or(default_world_raw);
      if (!world_raw.empty()) {
        if (!ResolveWorldSpec(world_raw, sc.world_key, sc.world_name,
                              sc.spawn_location)) {
          REXLOG_WARN(
              "benchmark: scene '{}' has unknown world '{}' (staying in "
              "current district)",
              sc.name, world_raw);
        }
      }
      sc.duration_s =
          std::clamp((*sc_tbl)["duration_s"].value_or(4.0), 0.25, 300.0);
      sc.relative_to_spawn = (*sc_tbl)["relative_to_spawn"].value_or(false);

      if (auto az = (*sc_tbl)["sun_azimuth"].value<double>()) {
        sc.has_sun_override = true;
        sc.sun_azimuth = *az;
        sc.sun_elevation = (*sc_tbl)["sun_elevation"].value_or(45.0);
      } else if (auto el = (*sc_tbl)["sun_elevation"].value<double>()) {
        sc.has_sun_override = true;
        sc.sun_azimuth = 180.0;
        sc.sun_elevation = *el;
      }

      if (const auto* caps = (*sc_tbl)["capture_at"].as_array()) {
        for (const toml::node& cnode : *caps) {
          if (auto v = cnode.value<double>()) {
            sc.capture_at.push_back(std::clamp(*v, 0.0, 1.0));
          }
        }
        std::sort(sc.capture_at.begin(), sc.capture_at.end());
      }

      if (const auto* kfs = (*sc_tbl)["keyframe"].as_array()) {
        for (const toml::node& knode : *kfs) {
          const auto* ktbl = knode.as_table();
          if (!ktbl) continue;
          Keyframe kf;
          if (const auto* parr = (*ktbl)["pos"].as_array();
              parr && parr->size() >= 3) {
            kf.pos[0] = (*parr)[0].value_or(0.0);
            kf.pos[1] = (*parr)[1].value_or(0.0);
            kf.pos[2] = (*parr)[2].value_or(0.0);
          }
          kf.yaw_deg = (*ktbl)["yaw"].value_or(0.0);
          kf.pitch_deg = (*ktbl)["pitch"].value_or(0.0);
          kf.zoom = std::clamp((*ktbl)["zoom"].value_or(1.0), 1.0, 4.0);
          sc.keyframes.push_back(kf);
        }
      }
      if (sc.keyframes.empty()) {
        error_out = "Scene '" + sc.name + "' has no [[scene.keyframe]] entries";
        return false;
      }

      const std::string easing_str =
          (*sc_tbl)["easing"].value_or(std::string{});
      if (easing_str == "linear") {
        sc.easing = Easing::kLinear;
      } else if (easing_str == "smoothstep") {
        sc.easing = Easing::kSmoothstep;
      } else if (easing_str == "catmull_rom") {
        sc.easing = Easing::kCatmullRom;
      } else {
        sc.easing = sc.keyframes.size() >= 3 ? Easing::kCatmullRom
                                             : Easing::kSmoothstep;
      }
      if (sc.capture_at.empty()) {
        sc.capture_at.push_back(0.5);
      }
      s.scenes.push_back(std::move(sc));
      ++idx;
    }
    if (s.scenes.empty()) {
      error_out = "TOML script contained no valid scenes";
      return false;
    }
    out = std::move(s);
    return true;
  } catch (const toml::parse_error& err) {
    error_out = std::string("TOML parse error: ") + std::string(err.description());
    return false;
  } catch (const std::exception& ex) {
    error_out = std::string("Failed to load benchmark script: ") + ex.what();
    return false;
  }
}

bool SaveScriptToToml(const BenchmarkScript& script,
                      const std::filesystem::path& path,
                      std::string& error_out) {
  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream f(path, std::ios::trunc);
  if (!f.is_open()) {
    error_out = "Could not open file for writing: " + path.string();
    return false;
  }
  f << std::fixed << std::setprecision(3);
  f << "name = \"" << JsonEscape(script.name) << "\"\n";
  f << "description = \"" << JsonEscape(script.description) << "\"\n";
  f << "stream_wait_min_s = " << script.stream_wait_min_s << "\n";
  f << "stream_wait_max_s = " << script.stream_wait_max_s << "\n";
  f << "settle_s = " << script.settle_s << "\n\n";
  for (const SceneDef& sc : script.scenes) {
    f << "[[scene]]\n";
    f << "name = \"" << JsonEscape(sc.name) << "\"\n";
    if (!sc.description.empty()) {
      f << "description = \"" << JsonEscape(sc.description) << "\"\n";
    }
    if (!sc.world_name.empty()) {
      f << "world = \"" << JsonEscape(sc.world_name) << "\"\n";
    }
    if (!sc.spawn_location.empty()) {
      const KnownWorld* kw = FindKnownWorldByKey(sc.world_key);
      if (!kw || sc.spawn_location != kw->default_locator) {
        f << "spawn_location = \"" << JsonEscape(sc.spawn_location) << "\"\n";
      }
    }
    f << "duration_s = " << sc.duration_s << "\n";
    if (sc.relative_to_spawn) {
      f << "relative_to_spawn = true\n";
    }
    const char* easing = sc.easing == Easing::kLinear
                             ? "linear"
                             : (sc.easing == Easing::kCatmullRom ? "catmull_rom"
                                                                 : "smoothstep");
    f << "easing = \"" << easing << "\"\n";
    f << "capture_at = [";
    for (size_t i = 0; i < sc.capture_at.size(); ++i) {
      if (i > 0) f << ", ";
      f << sc.capture_at[i];
    }
    f << "]\n";
    if (sc.has_sun_override) {
      f << "sun_azimuth = " << sc.sun_azimuth << "\n";
      f << "sun_elevation = " << sc.sun_elevation << "\n";
    }
    for (const Keyframe& kf : sc.keyframes) {
      f << "  [[scene.keyframe]]\n";
      f << "  pos = [" << kf.pos[0] << ", " << kf.pos[1] << ", " << kf.pos[2]
        << "]\n";
      f << "  yaw = " << kf.yaw_deg << "\n";
      f << "  pitch = " << kf.pitch_deg << "\n";
      f << "  zoom = " << kf.zoom << "\n";
    }
    f << "\n";
  }
  return f.good();
}

double PercentileSorted(const std::vector<double>& sorted, double p) {
  if (sorted.empty()) return 0.0;
  const double idx = std::clamp(p, 0.0, 1.0) * double(sorted.size() - 1);
  const size_t lo = size_t(std::floor(idx));
  const size_t hi = std::min(lo + 1, sorted.size() - 1);
  const double frac = idx - double(lo);
  return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

// Compute 1% low / 0.1% low FPS as 1000 / mean(slowest fraction of frames).
double TailLowFps(const std::vector<double>& sorted_asc, double worst_fraction) {
  if (sorted_asc.empty()) return 0.0;
  const size_t count = std::max<size_t>(
      1, size_t(std::ceil(double(sorted_asc.size()) * worst_fraction)));
  double sum = 0.0;
  for (size_t i = sorted_asc.size() - count; i < sorted_asc.size(); ++i) {
    sum += sorted_asc[i];
  }
  const double avg_ms = sum / double(count);
  return avg_ms > 0.0 ? 1000.0 / avg_ms : 0.0;
}

SceneStats ComputeStats(const std::string& name, const std::string& desc,
                        const std::vector<FrameSample>& samples,
                        const float start_pos[3],
                        const std::vector<ScreenshotRecord>& shots) {
  SceneStats st;
  st.name = name;
  st.description = desc;
  std::memcpy(st.start_pos, start_pos, sizeof(st.start_pos));
  st.screenshots = shots;
  if (samples.empty()) {
    return st;
  }
  st.frames = samples.size();
  std::vector<double> dts;
  dts.reserve(samples.size());
  double sum_dt = 0.0;
  double sum_render = 0.0, sum_items = 0.0, sum_shadow = 0.0;
  double sum_scene_items = 0.0, sum_draws = 0.0, sum_shadow_draws = 0.0;
  uint32_t peak_draws = 0;
  for (const FrameSample& fs : samples) {
    dts.push_back(fs.dt_ms);
    sum_dt += fs.dt_ms;
    sum_render += fs.render_ms;
    sum_items += fs.items_ms;
    sum_shadow += fs.shadow_ms;
    sum_scene_items += double(fs.scene_items);
    sum_draws += double(fs.drawn_items);
    sum_shadow_draws += double(fs.shadow_draws);
    if (fs.drawn_items > peak_draws) {
      peak_draws = fs.drawn_items;
    }
  }
  std::sort(dts.begin(), dts.end());
  const double n = double(samples.size());
  st.duration_s = sum_dt / 1000.0;
  st.avg_frame_ms = sum_dt / n;
  st.avg_fps = st.avg_frame_ms > 0.0 ? 1000.0 / st.avg_frame_ms : 0.0;
  st.min_frame_ms = dts.front();
  st.max_frame_ms = dts.back();
  st.p50_ms = PercentileSorted(dts, 0.50);
  st.p95_ms = PercentileSorted(dts, 0.95);
  st.p99_ms = PercentileSorted(dts, 0.99);
  st.low_1pct_fps = TailLowFps(dts, 0.01);
  st.low_01pct_fps = TailLowFps(dts, 0.001);
  st.avg_render_ms = sum_render / n;
  st.avg_items_ms = sum_items / n;
  st.avg_shadow_ms = sum_shadow / n;
  st.avg_scene_items = sum_scene_items / n;
  st.avg_draws = sum_draws / n;
  st.peak_draws = peak_draws;
  st.avg_shadow_draws = sum_shadow_draws / n;
  return st;
}

struct BenchmarkState {
  std::mutex mutex;

  // Boot/app wiring
  std::atomic<bool> auto_boot_requested{false};
  std::function<void()> exit_callback;

  // Loaded script (built-in or TOML) + authored draft script
  BenchmarkScript script = BuildDefaultUniversityScript();
  std::string loaded_script_path;
  std::string last_status_msg;
  std::string last_run_dir;

  BenchmarkScript draft_script;

  // Live camera & basis captured from guest ViewCamera
  CameraPose live_pose;
  CameraPose spawn_anchor;
  bool basis_initialized = false;
  float sign_right = 1.0f;
  float sign_up = 1.0f;
  float proj0[16] = {};

  // Active camera override matrices (published under mutex + atomic flag)
  std::atomic<bool> camera_override_active{false};
  float override_view[16] = {};
  float override_world[16] = {};
  float override_pos[3] = {};
  double override_zoom = 1.0;

  // Latest render-thread metrics (written by GPU thread, read by guest thread)
  RenderFrameMetrics last_render_metrics;
  uint32_t observed_out_w = 0;
  uint32_t observed_out_h = 0;

  // Streaming focus status (written from streaming hooks)
  StreamFocusInfo stream_world;
  StreamFocusInfo stream_detail;

  // Current loaded world/district (updated from GameModule::DoGameUpdate)
  // and cross-district teleport state machine.
  uint64_t current_world_key = 0;
  std::string current_world_loc;
  bool has_pending_world_switch = false;
  WorldSwitchRequest pending_world_switch;
  uint64_t world_switch_target_key = 0;
  uint32_t world_switch_stable_frames = 0;
  double world_switch_ready_s = 0.0;
  bool world_switch_seen_load = false;
  bool world_switch_for_preview = false;

  // State machine
  Phase phase = Phase::kIdle;
  bool cvar_was_on = false;
  uint32_t gameplay_stable_frames = 0;

  size_t scene_idx = 0;
  float preview_t = 0.0f;
  size_t capture_idx = 0;
  double current_t = 0.0;
  double scene_elapsed_s = 0.0;
  double phase_elapsed_s = 0.0;
  uint32_t resident_streak = 0;
  uint32_t hold_frames_remaining = 0;
  uint32_t frames_in_scene = 0;
  double live_fps_ema = 0.0;
  double live_dt_ms = 0.0;

  // Sun override saved/restored across scenes
  bool sun_saved = false;
  bool saved_sun_override = false;
  double saved_sun_az = 180.0;
  double saved_sun_el = 45.0;

  // Parity mode restoration guard
  bool parity_toggled_to_emulated = false;
  bool run_started_native = true;
  bool boot_synthetic_cleared = false;
  bool saved_mnk_mode = false;
  bool temporarily_enabled_mnk = false;

  // Current run outputs & collected data
  std::string run_id;
  std::string run_label;
  std::filesystem::path run_dir;
  Clock::time_point last_tick_tp{};
  Clock::time_point last_measured_tp{};
  std::vector<FrameSample> current_scene_samples;
  std::vector<ScreenshotRecord> current_scene_shots;
  std::vector<FrameSample> all_samples;
  std::vector<SceneStats> completed_scene_stats;
  float current_scene_start_pos[3] = {};
};

BenchmarkState g_bm;

void InitCameraBasisFromViewProjLocked(const float cam_view[16],
                                       const float cam_proj[16]) {
  const float f0[3] = {cam_view[2], cam_view[6], cam_view[10]};
  const float flen = std::sqrt(f0[0] * f0[0] + f0[1] * f0[1] + f0[2] * f0[2]);
  if (flen < 0.5f || std::fabs(cam_proj[0]) < 1e-4f ||
      std::fabs(cam_proj[5]) < 1e-4f) {
    return;
  }
  const double yaw = std::atan2(double(f0[0]), double(f0[2]));
  const double pitch = std::asin(std::clamp(double(f0[1] / flen), -1.0, 1.0));
  double pos[3];
  for (int j = 0; j < 3; ++j) {
    pos[j] = -(cam_view[12] * cam_view[j * 4 + 0] +
               cam_view[13] * cam_view[j * 4 + 1] +
               cam_view[14] * cam_view[j * 4 + 2]);
  }
  g_bm.live_pose.pos[0] = pos[0];
  g_bm.live_pose.pos[1] = pos[1];
  g_bm.live_pose.pos[2] = pos[2];
  g_bm.live_pose.yaw_rad = yaw;
  g_bm.live_pose.pitch_rad = pitch;
  g_bm.live_pose.zoom = 1.0;
  g_bm.live_pose.valid = true;

  if (!g_bm.basis_initialized) {
    g_bm.sign_right =
        (f0[2] * cam_view[0] - f0[0] * cam_view[8] >= 0.0f) ? 1.0f : -1.0f;
    const float r0[3] = {f0[2] * g_bm.sign_right, 0.0f,
                         -f0[0] * g_bm.sign_right};
    const float u0[3] = {f0[1] * r0[2] - f0[2] * r0[1],
                         f0[2] * r0[0] - f0[0] * r0[2],
                         f0[0] * r0[1] - f0[1] * r0[0]};
    g_bm.sign_up = (u0[0] * cam_view[1] + u0[1] * cam_view[5] +
                    u0[2] * cam_view[9] >= 0.0f)
                       ? 1.0f
                       : -1.0f;
    std::memcpy(g_bm.proj0, cam_proj, sizeof(g_bm.proj0));
    g_bm.basis_initialized = true;
  }
}

void ComposeOverrideMatricesLocked(const Keyframe& kf) {
  const double yaw = kf.yaw_deg * kDegToRad;
  const double pitch = std::clamp(kf.pitch_deg, -89.0, 89.0) * kDegToRad;
  const double cy = std::cos(yaw), sy = std::sin(yaw);
  const double cp = std::cos(pitch), sp = std::sin(pitch);
  const float fwd[3] = {float(sy * cp), float(sp), float(cy * cp)};
  const float right[3] = {float(cy) * g_bm.sign_right, 0.0f,
                          float(-sy) * g_bm.sign_right};
  const float up[3] = {float(-sp * sy) * g_bm.sign_right * g_bm.sign_up,
                       float(cp) * g_bm.sign_right * g_bm.sign_up,
                       float(-sp * cy) * g_bm.sign_right * g_bm.sign_up};
  float view[16] = {};
  for (int i = 0; i < 3; ++i) {
    view[i * 4 + 0] = right[i];
    view[i * 4 + 1] = up[i];
    view[i * 4 + 2] = fwd[i];
  }
  const float posf[3] = {float(kf.pos[0]), float(kf.pos[1]), float(kf.pos[2])};
  for (int k = 0; k < 3; ++k) {
    view[12 + k] = -(posf[0] * view[0 * 4 + k] + posf[1] * view[1 * 4 + k] +
                     posf[2] * view[2 * 4 + k]);
  }
  view[15] = 1.0f;
  // Camera-to-world Matrix44Affine = Inverse(view): rows 0..2 are the
  // orthonormal basis (right, up, fwd), row 3 is the world position.
  float world[16] = {};
  world[0] = right[0];  world[1] = right[1];  world[2] = right[2];  world[3] = 0.0f;
  world[4] = up[0];     world[5] = up[1];     world[6] = up[2];     world[7] = 0.0f;
  world[8] = fwd[0];    world[9] = fwd[1];    world[10] = fwd[2];   world[11] = 0.0f;
  world[12] = posf[0];  world[13] = posf[1];  world[14] = posf[2];  world[15] = 1.0f;
  std::memcpy(g_bm.override_view, view, sizeof(view));
  std::memcpy(g_bm.override_world, world, sizeof(world));
  std::memcpy(g_bm.override_pos, posf, sizeof(posf));
  g_bm.override_zoom = std::clamp(kf.zoom, 1.0, 4.0);
  g_bm.camera_override_active.store(true, std::memory_order_release);
}

void RestoreSunLocked() {
  if (g_bm.sun_saved) {
    REXCVAR_SET(skate3_native_render_scene_sun_override,
                g_bm.saved_sun_override);
    REXCVAR_SET(skate3_native_render_scene_sun_azimuth, g_bm.saved_sun_az);
    REXCVAR_SET(skate3_native_render_scene_sun_elevation, g_bm.saved_sun_el);
    g_bm.sun_saved = false;
  }
}

void ApplySceneSunLocked(const SceneDef& sc) {
  if (sc.has_sun_override) {
    if (!g_bm.sun_saved) {
      g_bm.saved_sun_override =
          REXCVAR_GET(skate3_native_render_scene_sun_override);
      g_bm.saved_sun_az = REXCVAR_GET(skate3_native_render_scene_sun_azimuth);
      g_bm.saved_sun_el = REXCVAR_GET(skate3_native_render_scene_sun_elevation);
      g_bm.sun_saved = true;
    }
    REXCVAR_SET(skate3_native_render_scene_sun_override, true);
    REXCVAR_SET(skate3_native_render_scene_sun_azimuth, sc.sun_azimuth);
    REXCVAR_SET(skate3_native_render_scene_sun_elevation, sc.sun_elevation);
  } else {
    RestoreSunLocked();
  }
}

void EnsureScriptLoadedLocked(bool force_reload = false) {
  const std::string desired = REXCVAR_GET(skate3_benchmark_script);
  if (!force_reload && desired == g_bm.loaded_script_path &&
      !g_bm.script.scenes.empty()) {
    return;
  }
  if (desired.empty()) {
    g_bm.script = BuildDefaultUniversityScript();
    g_bm.loaded_script_path.clear();
    g_bm.last_status_msg = "Loaded built-in University District tour";
    return;
  }
  BenchmarkScript loaded;
  std::string err;
  if (LoadScriptFromToml(desired, loaded, err)) {
    g_bm.script = std::move(loaded);
    g_bm.loaded_script_path = desired;
    g_bm.last_status_msg = "Loaded script: " + g_bm.script.name;
    REXLOG_INFO("benchmark: loaded script '{}' ({} scenes) from {}",
                g_bm.script.name, g_bm.script.scenes.size(), desired);
  } else {
    g_bm.last_status_msg = "Script load failed: " + err;
    REXLOG_WARN("benchmark: {} (falling back to built-in University tour)", err);
    g_bm.script = BuildDefaultUniversityScript();
    g_bm.loaded_script_path = desired;
  }
}

void QueueWorldSwitchLocked(uint64_t world_key, const std::string& locator,
                            const float pos[3], bool for_preview) {
  // Release camera takeover and sun overrides BEFORE triggering the map load
  // so the game's loading screen, NSM cache purge, and stream-probe teardown
  // run cleanly with zero stale-world leakage.
  g_bm.camera_override_active.store(false, std::memory_order_release);
  g_bm.basis_initialized = false;
  RestoreSunLocked();

  g_bm.pending_world_switch.world_key = world_key;
  g_bm.pending_world_switch.locator = locator;
  g_bm.pending_world_switch.pos[0] = pos[0];
  g_bm.pending_world_switch.pos[1] = pos[1];
  g_bm.pending_world_switch.pos[2] = pos[2];
  g_bm.has_pending_world_switch = true;
  g_bm.world_switch_target_key = world_key;
  g_bm.world_switch_stable_frames = 0;
  g_bm.world_switch_ready_s = 0.0;
  g_bm.world_switch_seen_load = false;
  g_bm.world_switch_for_preview = for_preview;
  g_bm.phase_elapsed_s = 0.0;
  g_bm.phase = Phase::kSwitchingWorld;
}

void BeginSceneLocked(size_t idx) {
  g_bm.scene_idx = idx;
  g_bm.capture_idx = 0;
  g_bm.current_t = 0.0;
  g_bm.scene_elapsed_s = 0.0;
  g_bm.phase_elapsed_s = 0.0;
  g_bm.resident_streak = 0;
  g_bm.frames_in_scene = 0;
  g_bm.current_scene_samples.clear();
  g_bm.current_scene_shots.clear();
  g_bm.last_measured_tp = {};

  const SceneDef& sc = g_bm.script.scenes[idx];
  const Keyframe start_kf = EvaluateScenePose(sc, 0.0, g_bm.spawn_anchor);
  g_bm.current_scene_start_pos[0] = float(start_kf.pos[0]);
  g_bm.current_scene_start_pos[1] = float(start_kf.pos[1]);
  g_bm.current_scene_start_pos[2] = float(start_kf.pos[2]);

  // If this scene targets a different world/district than the one currently
  // loaded, trigger a clean cTeleportManager map switch first.
  if (sc.world_key != 0 && g_bm.current_world_key != 0 &&
      g_bm.current_world_key != ~uint64_t(0) &&
      g_bm.current_world_key != sc.world_key) {
    REXLOG_INFO(
        "benchmark: [{}/{}] '{}' switching world: {} (0x{:016X}) -> {} "
        "(0x{:016X})",
        idx + 1, g_bm.script.scenes.size(), sc.name,
        WorldLabelForKey(g_bm.current_world_key), g_bm.current_world_key,
        WorldLabelForKey(sc.world_key), sc.world_key);
    QueueWorldSwitchLocked(sc.world_key, sc.spawn_location,
                           g_bm.current_scene_start_pos, false);
    return;
  }

  ApplySceneSunLocked(sc);
  ComposeOverrideMatricesLocked(start_kf);

  g_bm.phase = Phase::kStreaming;
  REXLOG_INFO(
      "benchmark: [{}/{}] '{}' [{}] starting at ({:.1f}, {:.1f}, {:.1f}) "
      "yaw={:.1f} pitch={:.1f} (duration={:.1f}s)",
      idx + 1, g_bm.script.scenes.size(), sc.name,
      sc.world_name.empty() ? WorldIdForKey(g_bm.current_world_key)
                            : sc.world_name,
      start_kf.pos[0], start_kf.pos[1], start_kf.pos[2], start_kf.yaw_deg,
      start_kf.pitch_deg, sc.duration_s);
}

std::string MakeScreenshotFilename(size_t scene_idx, const std::string& name,
                                   size_t capture_idx, size_t capture_count,
                                   const char* mode_tag) {
  char buf[160];
  const std::string clean = SanitizeFilename(name);
  const bool has_num_prefix = clean.size() >= 3 && clean[0] >= '0' &&
                              clean[0] <= '9' && clean[1] >= '0' &&
                              clean[1] <= '9' && clean[2] == '_';
  if (has_num_prefix) {
    if (capture_count > 1) {
      std::snprintf(buf, sizeof(buf), "%s_cp%zu_%s.png", clean.c_str(),
                    capture_idx + 1, mode_tag);
    } else {
      std::snprintf(buf, sizeof(buf), "%s_%s.png", clean.c_str(), mode_tag);
    }
  } else {
    if (capture_count > 1) {
      std::snprintf(buf, sizeof(buf), "%02zu_%s_cp%zu_%s.png", scene_idx + 1,
                    clean.c_str(), capture_idx + 1, mode_tag);
    } else {
      std::snprintf(buf, sizeof(buf), "%02zu_%s_%s.png", scene_idx + 1,
                    clean.c_str(), mode_tag);
    }
  }
  return buf;
}

void WriteRunOutputs(const BenchmarkScript& script, const std::string& run_id,
                     const std::string& label,
                     const std::filesystem::path& run_dir,
                     bool started_native, uint32_t out_w, uint32_t out_h,
                     const std::vector<SceneStats>& scene_stats,
                     const std::vector<FrameSample>& all_samples) {
  std::error_code ec;
  std::filesystem::create_directories(run_dir, ec);

  float zero_pos[3] = {};
  std::vector<ScreenshotRecord> no_shots;
  const SceneStats overall =
      ComputeStats("overall", script.description, all_samples, zero_pos, no_shots);

  const char* renderer_name = started_native ? "native" : "emulated";
  const std::string api_name =
      rex::cvar::Query<std::string>("graphics_backend").empty()
          ? (PlatformName() == std::string("windows") ? "d3d12" : "vulkan")
          : rex::cvar::Query<std::string>("graphics_backend");

  // 1. Human-readable summary.txt
  std::ostringstream txt;
  txt << std::fixed;
  txt << "==============================================================================\n";
  txt << "Skate 3 Recomp Benchmark Summary\n";
  txt << "==============================================================================\n";
  txt << "Run ID      : " << run_id << "\n";
  if (!label.empty()) {
    txt << "Label       : " << label << "\n";
  }
  txt << "Script      : " << script.name
      << (script.source_path.empty() ? " (built-in)" : (" (" + script.source_path + ")"))
      << "\n";
  txt << "Build       : " << SKATE3_BUILD_TITLE << " (" << SKATE3_BUILD_STAMP
      << ", " << PlatformName() << ")\n";
  txt << "Renderer    : " << renderer_name << " (" << api_name << ") " << out_w
      << "x" << out_h << "\n";
  txt << "Settings    : MSAA=" << REXCVAR_GET(skate3_native_render_scene_msaa)
      << "x HDR=" << (REXCVAR_GET(skate3_native_render_scene_hdr) ? "on" : "off")
      << " SSAO=" << (REXCVAR_GET(skate3_native_render_scene_ssao) ? "on" : "off")
      << " Bloom=" << (REXCVAR_GET(skate3_native_render_scene_bloom) ? "on" : "off")
      << " Shafts=" << (REXCVAR_GET(skate3_native_render_scene_shafts) ? "on" : "off")
      << " StaticSh=" << (REXCVAR_GET(skate3_native_render_scene_shadow_static_casters) ? "on" : "off")
      << " PCSS=" << (REXCVAR_GET(skate3_native_render_scene_shadow_pcss) ? "on" : "off")
      << " DrawDist=" << std::setprecision(1) << REXCVAR_GET(skate3_draw_distance_scale) << "x"
      << " LOD=" << REXCVAR_GET(skate3_lod_distance_scale) << "x"
      << " Ultrawide=" << (REXCVAR_GET(skate3_ultrawide) ? "on" : "off") << "\n";
  txt << "------------------------------------------------------------------------------\n";
  txt << "Scene                     Frames   AvgFPS  1%Low   AvgMs   P99Ms  RenMs  Draws\n";
  txt << "------------------------------------------------------------------------------\n";
  for (const SceneStats& st : scene_stats) {
    char row[160];
    std::snprintf(row, sizeof(row),
                  "%-24.24s %6llu %8.1f %6.1f %7.2f %7.2f %6.2f %6.0f\n",
                  st.name.c_str(), static_cast<unsigned long long>(st.frames),
                  st.avg_fps, st.low_1pct_fps, st.avg_frame_ms, st.p99_ms,
                  st.avg_render_ms, st.avg_draws);
    txt << row;
  }
  txt << "------------------------------------------------------------------------------\n";
  {
    char row[160];
    std::snprintf(row, sizeof(row),
                  "%-24.24s %6llu %8.1f %6.1f %7.2f %7.2f %6.2f %6.0f\n",
                  "OVERALL", static_cast<unsigned long long>(overall.frames),
                  overall.avg_fps, overall.low_1pct_fps, overall.avg_frame_ms,
                  overall.p99_ms, overall.avg_render_ms, overall.avg_draws);
    txt << row;
  }
  txt << "==============================================================================\n";

  const std::string txt_str = txt.str();
  {
    std::ofstream f(run_dir / "summary.txt", std::ios::trunc);
    if (f.is_open()) {
      f << txt_str;
    }
  }
  REXLOG_INFO("\n{}", txt_str);

  // 2. Machine-readable summary.json
  {
    std::ofstream j(run_dir / "summary.json", std::ios::trunc);
    if (j.is_open()) {
      j << std::fixed << std::setprecision(4);
      j << "{\n";
      j << "  \"schema_version\": 1,\n";
      j << "  \"run_id\": \"" << JsonEscape(run_id) << "\",\n";
      j << "  \"label\": \"" << JsonEscape(label) << "\",\n";
      j << "  \"timestamp\": \"" << CurrentTimestampIso() << "\",\n";
      j << "  \"build_title\": \"" << JsonEscape(SKATE3_BUILD_TITLE) << "\",\n";
      j << "  \"build_stamp\": \"" << JsonEscape(SKATE3_BUILD_STAMP) << "\",\n";
      j << "  \"platform\": \"" << PlatformName() << "\",\n";
      j << "  \"script_name\": \"" << JsonEscape(script.name) << "\",\n";
      j << "  \"script_description\": \"" << JsonEscape(script.description) << "\",\n";
      j << "  \"script_path\": \"" << JsonEscape(script.source_path) << "\",\n";
      j << "  \"renderer\": \"" << renderer_name << "\",\n";
      j << "  \"graphics_api\": \"" << JsonEscape(api_name) << "\",\n";
      j << "  \"output_width\": " << out_w << ",\n";
      j << "  \"output_height\": " << out_h << ",\n";
      j << "  \"settings\": {\n";
      j << "    \"msaa\": " << REXCVAR_GET(skate3_native_render_scene_msaa) << ",\n";
      j << "    \"hdr\": " << (REXCVAR_GET(skate3_native_render_scene_hdr) ? "true" : "false") << ",\n";
      j << "    \"ssao\": " << (REXCVAR_GET(skate3_native_render_scene_ssao) ? "true" : "false") << ",\n";
      j << "    \"ssao_full_res\": " << (REXCVAR_GET(skate3_native_render_scene_ssao_full_res) ? "true" : "false") << ",\n";
      j << "    \"bloom\": " << (REXCVAR_GET(skate3_native_render_scene_bloom) ? "true" : "false") << ",\n";
      j << "    \"shafts\": " << (REXCVAR_GET(skate3_native_render_scene_shafts) ? "true" : "false") << ",\n";
      j << "    \"haze\": " << (REXCVAR_GET(skate3_native_render_scene_haze) ? "true" : "false") << ",\n";
      j << "    \"shadows\": " << (REXCVAR_GET(skate3_native_render_scene_shadows) ? "true" : "false") << ",\n";
      j << "    \"static_shadows\": " << (REXCVAR_GET(skate3_native_render_scene_shadow_static_casters) ? "true" : "false") << ",\n";
      j << "    \"pcss\": " << (REXCVAR_GET(skate3_native_render_scene_shadow_pcss) ? "true" : "false") << ",\n";
      j << "    \"ssr\": " << (REXCVAR_GET(skate3_native_render_scene_ssr) ? "true" : "false") << ",\n";
      j << "    \"draw_distance_scale\": " << REXCVAR_GET(skate3_draw_distance_scale) << ",\n";
      j << "    \"lod_distance_scale\": " << REXCVAR_GET(skate3_lod_distance_scale) << ",\n";
      j << "    \"stream_probe\": " << REXCVAR_GET(skate3_draw_distance_stream_probe) << ",\n";
      j << "    \"field_of_view\": " << REXCVAR_GET(skate3_field_of_view) << ",\n";
      j << "    \"ultrawide\": " << (REXCVAR_GET(skate3_ultrawide) ? "true" : "false") << ",\n";
      j << "    \"guest_fps_cap\": " << REXCVAR_GET(skate3_guest_fps_cap) << "\n";
      j << "  },\n";

      auto write_stats_fields = [&](const SceneStats& st, const char* ind) {
        j << ind << "\"frames\": " << st.frames << ",\n";
        j << ind << "\"duration_s\": " << st.duration_s << ",\n";
        j << ind << "\"avg_fps\": " << st.avg_fps << ",\n";
        j << ind << "\"avg_frame_ms\": " << st.avg_frame_ms << ",\n";
        j << ind << "\"min_frame_ms\": " << st.min_frame_ms << ",\n";
        j << ind << "\"max_frame_ms\": " << st.max_frame_ms << ",\n";
        j << ind << "\"p50_ms\": " << st.p50_ms << ",\n";
        j << ind << "\"p95_ms\": " << st.p95_ms << ",\n";
        j << ind << "\"p99_ms\": " << st.p99_ms << ",\n";
        j << ind << "\"low_1pct_fps\": " << st.low_1pct_fps << ",\n";
        j << ind << "\"low_01pct_fps\": " << st.low_01pct_fps << ",\n";
        j << ind << "\"avg_render_ms\": " << st.avg_render_ms << ",\n";
        j << ind << "\"avg_items_ms\": " << st.avg_items_ms << ",\n";
        j << ind << "\"avg_shadow_ms\": " << st.avg_shadow_ms << ",\n";
        j << ind << "\"avg_scene_items\": " << st.avg_scene_items << ",\n";
        j << ind << "\"avg_draws\": " << st.avg_draws << ",\n";
        j << ind << "\"peak_draws\": " << st.peak_draws << ",\n";
        j << ind << "\"avg_shadow_draws\": " << st.avg_shadow_draws;
      };

      j << "  \"overall\": {\n";
      write_stats_fields(overall, "    ");
      j << "\n  },\n";
      j << "  \"scenes\": [\n";
      for (size_t i = 0; i < scene_stats.size(); ++i) {
        const SceneStats& st = scene_stats[i];
        j << "    {\n";
        j << "      \"index\": " << (i + 1) << ",\n";
        j << "      \"name\": \"" << JsonEscape(st.name) << "\",\n";
        j << "      \"description\": \"" << JsonEscape(st.description) << "\",\n";
        j << "      \"start_pos\": [" << st.start_pos[0] << ", "
          << st.start_pos[1] << ", " << st.start_pos[2] << "],\n";
        write_stats_fields(st, "      ");
        j << ",\n      \"screenshots\": [";
        for (size_t s = 0; s < st.screenshots.size(); ++s) {
          if (s > 0) j << ", ";
          j << "{\"checkpoint_t\": " << st.screenshots[s].checkpoint_t
            << ", \"mode\": \"" << JsonEscape(st.screenshots[s].mode)
            << "\", \"file\": \"" << JsonEscape(st.screenshots[s].filename)
            << "\"}";
        }
        j << "]\n";
        j << "    }" << (i + 1 < scene_stats.size() ? "," : "") << "\n";
      }
      j << "  ]\n";
      j << "}\n";
    }
  }

  // 3. Raw per-frame CSV
  {
    std::ofstream c(run_dir / "frames.csv", std::ios::trunc);
    if (c.is_open()) {
      c << "scene_index,scene_name,frame_in_scene,t,frame_dt_ms,render_ms,"
           "items_ms,shadow_ms,scene_items,draws,shadow_draws,cam_x,cam_y,cam_z\n";
      c << std::fixed << std::setprecision(4);
      for (const FrameSample& fs : all_samples) {
        const std::string& sname =
            fs.scene_index < script.scenes.size()
                ? script.scenes[fs.scene_index].name
                : "";
        c << (fs.scene_index + 1) << "," << sname << "," << fs.frame_in_scene
          << "," << fs.t << "," << fs.dt_ms << "," << fs.render_ms << ","
          << fs.items_ms << "," << fs.shadow_ms << "," << fs.scene_items << ","
          << fs.drawn_items << "," << fs.shadow_draws << "," << fs.cam_x << ","
          << fs.cam_y << "," << fs.cam_z << "\n";
      }
    }
  }

  REXLOG_INFO("benchmark: results saved to {}",
              std::filesystem::absolute(run_dir).string());
}

void BeginRunLocked() {
  EnsureScriptLoadedLocked();
  if (g_bm.script.scenes.empty()) {
    g_bm.last_status_msg = "No benchmark scenes configured";
    g_bm.phase = Phase::kIdle;
    REXCVAR_SET(skate3_benchmark, false);
    return;
  }
  // Turn off interactive freecam so benchmark owns camera cleanly.
  if (REXCVAR_GET(skate3_native_render_scene_freecam)) {
    REXCVAR_SET(skate3_native_render_scene_freecam, false);
  }
  g_bm.spawn_anchor = g_bm.live_pose;
  g_bm.run_started_native = skate3::native_scene::Enabled();
  g_bm.parity_toggled_to_emulated = false;
  g_bm.run_id = CurrentTimestampCompact();
  g_bm.run_label = REXCVAR_GET(skate3_benchmark_label);
  std::string folder = "run_" + g_bm.run_id;
  if (!g_bm.run_label.empty()) {
    folder += "_" + SanitizeFilename(g_bm.run_label);
  }
  const std::string out_root = REXCVAR_GET(skate3_benchmark_output_dir);
  g_bm.run_dir = std::filesystem::path(out_root.empty() ? "benchmarks" : out_root) /
                 folder;
  g_bm.all_samples.clear();
  g_bm.completed_scene_stats.clear();
  g_bm.live_fps_ema = 0.0;
  g_bm.live_dt_ms = 0.0;
  g_bm.last_tick_tp = Clock::now();
  g_bm.last_measured_tp = {};

  REXLOG_INFO("benchmark: starting '{}' ({} scenes, output={}, screenshots={}, parity={})",
              g_bm.script.name, g_bm.script.scenes.size(),
              std::filesystem::absolute(g_bm.run_dir).string(),
              REXCVAR_GET(skate3_benchmark_screenshots) ? "on" : "off",
              REXCVAR_GET(skate3_benchmark_parity) ? "on" : "off");
  BeginSceneLocked(0);
}

void StopInternalLocked(bool restore_cvar, const char* reason) {
  const bool was_active = g_bm.phase != Phase::kIdle;
  if (g_bm.parity_toggled_to_emulated) {
    g_bm.parity_toggled_to_emulated = false;
    if (!skate3::native_scene::Enabled()) {
      skate3::native_scene::ToggleSceneEnabled();
    }
  }
  if (g_bm.temporarily_enabled_mnk) {
    rex::kernel::xam::ClearSyntheticInput();
    rex::cvar::SetFlagByName("mnk_mode", g_bm.saved_mnk_mode ? "true" : "false");
    g_bm.temporarily_enabled_mnk = false;
  }
  RestoreSunLocked();
  g_bm.has_pending_world_switch = false;
  g_bm.world_switch_target_key = 0;
  g_bm.world_switch_for_preview = false;
  g_bm.phase = Phase::kIdle;
  g_bm.camera_override_active.store(false, std::memory_order_release);
  if (restore_cvar) {
    REXCVAR_SET(skate3_benchmark, false);
    g_bm.cvar_was_on = false;
  }
  if (was_active && reason != nullptr) {
    g_bm.last_status_msg = reason;
    REXLOG_INFO("benchmark: {}", reason);
  }
}

const char* PhaseName(Phase p) {
  switch (p) {
    case Phase::kIdle: return "IDLE";
    case Phase::kWaitGameplay: return "WAIT GAMEPLAY";
    case Phase::kSwitchingWorld: return "SWITCHING WORLD";
    case Phase::kStreaming: return "STREAMING";
    case Phase::kSettling: return "SETTLING";
    case Phase::kRunning: return "RUNNING";
    case Phase::kCaptureHold: return "CAPTURING";
    case Phase::kParityToEmulated: return "PARITY (EMULATED)";
    case Phase::kParityBackToNative: return "PARITY (NATIVE)";
    case Phase::kPreview: return "PREVIEW LOCK";
  }
  return "UNKNOWN";
}

}  // namespace

void LatchBootState() {
  const bool on = REXCVAR_GET(skate3_benchmark);
  g_bm.auto_boot_requested.store(on, std::memory_order_relaxed);
  if (on) {
    // Enable skate3_demo_path so rexglue-sdk's one-shot XGI dialog auto-tap
    // (xgi_app.cpp) also advances boot-flow prompts into gameplay without
    // requiring --skate3_demo_path on the CLI.
    if (!rex::cvar::Query<bool>("skate3_demo_path")) {
      rex::cvar::SetFlagByName("skate3_demo_path", "true");
    }
    REXLOG_INFO("benchmark: --skate3_benchmark=true latched at boot (auto-boot enabled)");
  }
}

bool AutoBootRequested() {
  return g_bm.auto_boot_requested.load(std::memory_order_relaxed);
}

void SetExitCallback(std::function<void()> callback) {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  g_bm.exit_callback = std::move(callback);
}

bool CameraOverrideActive() {
  return g_bm.camera_override_active.load(std::memory_order_acquire);
}

bool IsRunning() {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  if (g_bm.phase == Phase::kIdle || g_bm.phase == Phase::kPreview) {
    return false;
  }
  if (g_bm.phase == Phase::kSwitchingWorld && g_bm.world_switch_for_preview) {
    return false;
  }
  return true;
}

void ReportCurrentWorld(uint64_t world_key, const char* loc_name) {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  if (world_key != 0 && world_key != ~uint64_t(0)) {
    if (g_bm.current_world_key != world_key) {
      REXLOG_INFO("benchmark: active world -> {} (0x{:016X}, loc='{}')",
                  WorldLabelForKey(world_key), world_key,
                  loc_name ? loc_name : "");
    }
    g_bm.current_world_key = world_key;
  }
  if (loc_name != nullptr && loc_name[0] != '\0') {
    g_bm.current_world_loc = loc_name;
  }
}

bool ConsumeWorldSwitchRequest(WorldSwitchRequest& out) {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  if (!g_bm.has_pending_world_switch) {
    return false;
  }
  out = g_bm.pending_world_switch;
  g_bm.has_pending_world_switch = false;
  return true;
}

void RequestWorldSwitch(const std::string& world_id) {
  uint64_t key = 0;
  std::string norm_id;
  std::string loc;
  if (!ResolveWorldSpec(world_id, key, norm_id, loc)) {
    std::lock_guard<std::mutex> lock(g_bm.mutex);
    g_bm.last_status_msg = "Unknown district: " + world_id;
    return;
  }
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  if (g_bm.current_world_key == key) {
    g_bm.last_status_msg = "Already in " + WorldLabelForKey(key);
    return;
  }
  if (g_bm.phase != Phase::kIdle) {
    StopInternalLocked(true, "Stopped for manual district warp");
  }
  g_bm.pending_world_switch.world_key = key;
  g_bm.pending_world_switch.locator = loc;
  g_bm.pending_world_switch.pos[0] = 0.0f;
  g_bm.pending_world_switch.pos[1] = 100.0f;
  g_bm.pending_world_switch.pos[2] = 0.0f;
  g_bm.has_pending_world_switch = true;
  g_bm.last_status_msg = "Warping to " + WorldLabelForKey(key) + "...";
}

bool GetCameraOverridePos(float out_pos[3]) {
  if (!g_bm.camera_override_active.load(std::memory_order_acquire)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  std::memcpy(out_pos, g_bm.override_pos, 3 * sizeof(float));
  return true;
}

bool GetCameraOverrideView(float out_view[16], float out_pos[3]) {
  if (!g_bm.camera_override_active.load(std::memory_order_acquire)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  std::memcpy(out_view, g_bm.override_view, 16 * sizeof(float));
  std::memcpy(out_pos, g_bm.override_pos, 3 * sizeof(float));
  return true;
}

bool GetCameraOverrideWorld(float out_world[16]) {
  if (!g_bm.camera_override_active.load(std::memory_order_acquire)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  if (!g_bm.basis_initialized) {
    return false;
  }
  std::memcpy(out_world, g_bm.override_world, 16 * sizeof(float));
  return true;
}

void ReportStreamFocusStatus(uint32_t focus_type, uint32_t desc_total,
                             uint32_t desc_loaded, float fx, float fy,
                             float fz) {
  if (focus_type != 0 && focus_type != 2) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  StreamFocusInfo& info =
      focus_type == 0 ? g_bm.stream_world : g_bm.stream_detail;
  info.desc_total = desc_total;
  info.desc_loaded = desc_loaded;
  info.fx = fx;
  info.fy = fy;
  info.fz = fz;
  ++info.updates;
}

void RecordRenderMetrics(const RenderFrameMetrics& metrics) {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  g_bm.last_render_metrics = metrics;
  if (metrics.output_width > 0 && metrics.output_height > 0) {
    g_bm.observed_out_w = metrics.output_width;
    g_bm.observed_out_h = metrics.output_height;
  }
}

void ObserveLivePose(const float pos[3], double yaw_rad, double pitch_rad,
                     double zoom) {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  g_bm.live_pose.pos[0] = pos[0];
  g_bm.live_pose.pos[1] = pos[1];
  g_bm.live_pose.pos[2] = pos[2];
  g_bm.live_pose.yaw_rad = yaw_rad;
  g_bm.live_pose.pitch_rad = pitch_rad;
  g_bm.live_pose.zoom = zoom;
  g_bm.live_pose.valid = true;
}

void ObserveGuestViewCamera(const float cam_view[16], const float cam_proj[16]) {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  if (!g_bm.camera_override_active.load(std::memory_order_relaxed)) {
    InitCameraBasisFromViewProjLocked(cam_view, cam_proj);
  }
}

bool UpdateSceneCamera(skate3::native_scene::FrameScene& scene,
                       const float cam_view[16], double /*now_s*/) {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  if (!g_bm.camera_override_active.load(std::memory_order_relaxed)) {
    InitCameraBasisFromViewProjLocked(cam_view, scene.proj);
    return false;
  }
  if (!g_bm.basis_initialized) {
    InitCameraBasisFromViewProjLocked(cam_view, scene.proj);
    if (!g_bm.basis_initialized) {
      return false;
    }
  }
  float pr[16];
  std::memcpy(pr, g_bm.proj0, sizeof(pr));
  pr[0] *= float(g_bm.override_zoom);
  pr[5] *= float(g_bm.override_zoom);
  std::memcpy(scene.proj, pr, sizeof(pr));
  for (int r = 0; r < 4; ++r) {
    for (int col = 0; col < 4; ++col) {
      float sum = 0.0f;
      for (int k = 0; k < 4; ++k) {
        sum += g_bm.override_view[r * 4 + k] * pr[k * 4 + col];
      }
      scene.view_proj[r * 4 + col] = sum;
    }
  }
  std::memcpy(scene.cam_pos, g_bm.override_pos, sizeof(scene.cam_pos));
  return true;
}

void OnGuestFrame(uint64_t /*frame_index*/, size_t mesh_count, bool shadow_ready) {
  const auto now = Clock::now();
  const bool cvar_on = REXCVAR_GET(skate3_benchmark);

  // Actions performed outside the lock (screenshot readback, file I/O, exit).
  bool do_capture = false;
  std::filesystem::path capture_path;
  bool do_toggle_renderer = false;
  bool do_write_outputs = false;
  bool do_exit = false;

  BenchmarkScript out_script;
  std::string out_run_id;
  std::string out_label;
  std::filesystem::path out_dir;
  bool out_native = true;
  uint32_t out_w = 0, out_h = 0;
  std::vector<SceneStats> out_scene_stats;
  std::vector<FrameSample> out_all_samples;
  std::function<void()> exit_cb;

  {
    std::lock_guard<std::mutex> lock(g_bm.mutex);

    double dt_s = 0.0;
    if (g_bm.last_tick_tp.time_since_epoch().count() != 0) {
      dt_s = std::clamp(
          std::chrono::duration<double>(now - g_bm.last_tick_tp).count(), 0.0,
          0.25);
    }
    g_bm.last_tick_tp = now;

    // React to cvar toggles (CLI boot or F12 / console toggle).
    if (cvar_on && !g_bm.cvar_was_on) {
      g_bm.cvar_was_on = true;
      if (g_bm.phase == Phase::kIdle || g_bm.phase == Phase::kPreview) {
        g_bm.camera_override_active.store(false, std::memory_order_release);
        g_bm.phase = Phase::kWaitGameplay;
        g_bm.gameplay_stable_frames = 0;
        g_bm.phase_elapsed_s = 0.0;
        REXLOG_INFO("benchmark: armed, waiting for gameplay to stabilize");
      }
    } else if (!cvar_on && g_bm.cvar_was_on) {
      g_bm.cvar_was_on = false;
      if (g_bm.phase != Phase::kIdle && g_bm.phase != Phase::kPreview) {
        StopInternalLocked(false, "Stopped by user");
      }
    }

    if (g_bm.phase == Phase::kIdle) {
      return;
    }

    if (g_bm.phase == Phase::kPreview) {
      if (g_bm.scene_idx < g_bm.script.scenes.size() && g_bm.basis_initialized) {
        const SceneDef& sc = g_bm.script.scenes[g_bm.scene_idx];
        const Keyframe kf =
            EvaluateScenePose(sc, double(g_bm.preview_t), g_bm.spawn_anchor);
        ComposeOverrideMatricesLocked(kf);
      }
      return;
    }

    if (g_bm.phase == Phase::kWaitGameplay) {
      // Synthetic boot inputs (Press Start auto-tap) only inject when slot 0
      // reports a connected pad. Temporarily enable mnk_mode during auto-boot
      // if off, then restore it and clear synthetic auto-tap once gameplay
      // begins so unattended benchmark runs work with no gamepad plugged in.
      if (g_bm.auto_boot_requested.load(std::memory_order_relaxed) &&
          !g_bm.boot_synthetic_cleared) {
        if (!g_bm.temporarily_enabled_mnk && !rex::cvar::Query<bool>("mnk_mode")) {
          g_bm.saved_mnk_mode = false;
          rex::cvar::SetFlagByName("mnk_mode", "true");
          g_bm.temporarily_enabled_mnk = true;
          REXLOG_INFO("benchmark: temporarily enabled mnk_mode for unattended boot input");
        }
      }
      const bool in_gameplay =
          rex::kernel::guest_presence::GameplayContextValue() == 1;
      if (in_gameplay && !g_bm.boot_synthetic_cleared &&
          g_bm.auto_boot_requested.load(std::memory_order_relaxed)) {
        rex::kernel::xam::ClearSyntheticInput();
        if (g_bm.temporarily_enabled_mnk) {
          rex::cvar::SetFlagByName("mnk_mode", g_bm.saved_mnk_mode ? "true" : "false");
          g_bm.temporarily_enabled_mnk = false;
        }
        g_bm.boot_synthetic_cleared = true;
        REXLOG_INFO("benchmark: gameplay reached, cleared boot synthetic input");
      }
      const bool scene_ready =
          g_bm.basis_initialized && g_bm.live_pose.valid &&
          (!skate3::native_scene::Enabled() ||
           (mesh_count >= 150 && shadow_ready));
      if (in_gameplay && scene_ready) {
        ++g_bm.gameplay_stable_frames;
      } else {
        g_bm.gameplay_stable_frames = 0;
      }
      // ~90 frames (~1.5s at 60fps, ~0.5s at 180fps) of stable gameplay before
      // seizing the camera so initial spawn/fade finishes cleanly.
      const uint32_t needed = g_bm.auto_boot_requested.load() ? 120u : 15u;
      if (g_bm.gameplay_stable_frames >= needed) {
        BeginRunLocked();
      }
      return;
    }

    // Active run phases below.
    if (g_bm.scene_idx >= g_bm.script.scenes.size()) {
      StopInternalLocked(true, "Invalid scene index");
      return;
    }
    const SceneDef& sc = g_bm.script.scenes[g_bm.scene_idx];

    switch (g_bm.phase) {
      case Phase::kSwitchingWorld: {
        g_bm.phase_elapsed_s += dt_s;
        const bool in_gameplay =
            rex::kernel::guest_presence::GameplayContextValue() == 1 &&
            !skate3::native_scene::LoadingOrFrontendActive();
        if (!in_gameplay) {
          g_bm.world_switch_seen_load = true;
        }
        const bool world_matches =
            g_bm.current_world_key == g_bm.world_switch_target_key;
        const bool scene_ready =
            in_gameplay && !g_bm.has_pending_world_switch && world_matches &&
            g_bm.basis_initialized && g_bm.live_pose.valid &&
            (!skate3::native_scene::Enabled() ||
             (mesh_count >= 80 && shadow_ready));
        if (scene_ready) {
          ++g_bm.world_switch_stable_frames;
          g_bm.world_switch_ready_s += dt_s;
        } else {
          g_bm.world_switch_stable_frames = 0;
          g_bm.world_switch_ready_s = 0.0;
        }
        // Wait for the district arrival banner and loading clock to fade out
        // on automated runs (preview mode switches immediately).
        const double required_ready_s =
            g_bm.world_switch_for_preview ? 0.5 : 3.5;
        if (g_bm.world_switch_stable_frames >= 30 &&
            g_bm.world_switch_ready_s >= required_ready_s) {
          g_bm.spawn_anchor = g_bm.live_pose;
          REXLOG_INFO(
              "benchmark: world switch complete -> {} (0x{:016X}) in {:.1f}s "
              "(spawn=({:.1f}, {:.1f}, {:.1f}))",
              WorldLabelForKey(g_bm.current_world_key), g_bm.current_world_key,
              g_bm.phase_elapsed_s, g_bm.spawn_anchor.pos[0],
              g_bm.spawn_anchor.pos[1], g_bm.spawn_anchor.pos[2]);
          if (g_bm.world_switch_for_preview) {
            g_bm.world_switch_for_preview = false;
            ApplySceneSunLocked(sc);
            const Keyframe kf =
                EvaluateScenePose(sc, double(g_bm.preview_t), g_bm.spawn_anchor);
            ComposeOverrideMatricesLocked(kf);
            g_bm.phase = Phase::kPreview;
            g_bm.last_status_msg = "Previewing " + sc.name;
          } else {
            BeginSceneLocked(g_bm.scene_idx);
          }
        } else if (g_bm.phase_elapsed_s >= 35.0) {
          REXLOG_WARN(
              "benchmark: world switch to 0x{:016X} timed out after {:.1f}s "
              "(current=0x{:016X}, in_gameplay={}, basis={}, meshes={})",
              g_bm.world_switch_target_key, g_bm.phase_elapsed_s,
              g_bm.current_world_key, in_gameplay, g_bm.basis_initialized,
              mesh_count);
          if (g_bm.world_switch_for_preview) {
            StopInternalLocked(false, "World switch timed out");
          } else if (in_gameplay && g_bm.basis_initialized) {
            // Proceed anyway rather than hanging an automated run.
            g_bm.spawn_anchor = g_bm.live_pose;
            ApplySceneSunLocked(sc);
            const Keyframe kf = EvaluateScenePose(sc, 0.0, g_bm.spawn_anchor);
            ComposeOverrideMatricesLocked(kf);
            g_bm.phase = Phase::kStreaming;
            g_bm.phase_elapsed_s = 0.0;
          } else {
            StopInternalLocked(true, "World switch timed out");
          }
        }
        break;
      }

      case Phase::kStreaming: {
        g_bm.phase_elapsed_s += dt_s;
        const Keyframe kf = EvaluateScenePose(sc, 0.0, g_bm.spawn_anchor);
        ComposeOverrideMatricesLocked(kf);

        auto focus_ready = [&](const StreamFocusInfo& info) {
          if (info.updates == 0) return false;
          const float dx = info.fx - float(kf.pos[0]);
          const float dz = info.fz - float(kf.pos[2]);
          const bool near_target = (dx * dx + dz * dz) < (32.0f * 32.0f);
          const bool loaded =
              info.desc_total == 0 || info.desc_loaded >= info.desc_total;
          return near_target && loaded;
        };
        const bool world_ok = focus_ready(g_bm.stream_world);
        const bool detail_ok =
            g_bm.stream_detail.updates == 0 || focus_ready(g_bm.stream_detail);
        if (g_bm.phase_elapsed_s >= g_bm.script.stream_wait_min_s && world_ok &&
            detail_ok) {
          ++g_bm.resident_streak;
        } else {
          g_bm.resident_streak = 0;
        }
        const bool timed_out =
            g_bm.phase_elapsed_s >= g_bm.script.stream_wait_max_s;
        if (g_bm.resident_streak >= 10 || timed_out) {
          if (timed_out) {
            REXLOG_INFO(
                "benchmark: '{}' stream wait reached timeout ({:.1f}s; "
                "world={}/{} detail={}/{})",
                sc.name, g_bm.phase_elapsed_s, g_bm.stream_world.desc_loaded,
                g_bm.stream_world.desc_total, g_bm.stream_detail.desc_loaded,
                g_bm.stream_detail.desc_total);
          }
          g_bm.phase = Phase::kSettling;
          g_bm.phase_elapsed_s = 0.0;
        }
        break;
      }

      case Phase::kSettling: {
        g_bm.phase_elapsed_s += dt_s;
        const Keyframe kf = EvaluateScenePose(sc, 0.0, g_bm.spawn_anchor);
        ComposeOverrideMatricesLocked(kf);
        if (g_bm.phase_elapsed_s >= g_bm.script.settle_s) {
          g_bm.phase = Phase::kRunning;
          g_bm.phase_elapsed_s = 0.0;
          g_bm.scene_elapsed_s = 0.0;
          g_bm.current_t = 0.0;
          g_bm.last_measured_tp = {};
        }
        break;
      }

      case Phase::kRunning: {
        // Record pure frame timing (never during capture/parity stalls).
        if (g_bm.last_measured_tp.time_since_epoch().count() != 0) {
          const double frame_ms =
              std::chrono::duration<double, std::milli>(now - g_bm.last_measured_tp)
                  .count();
          if (frame_ms > 0.01 && frame_ms < 5000.0) {
            FrameSample fs;
            fs.scene_index = g_bm.scene_idx;
            fs.frame_in_scene = g_bm.frames_in_scene++;
            fs.t = g_bm.current_t;
            fs.dt_ms = frame_ms;
            fs.render_ms = g_bm.last_render_metrics.render_ms;
            fs.items_ms = g_bm.last_render_metrics.items_ms;
            fs.shadow_ms = g_bm.last_render_metrics.shadow_ms;
            fs.scene_items = g_bm.last_render_metrics.scene_items;
            fs.drawn_items = g_bm.last_render_metrics.drawn_items;
            fs.shadow_draws = g_bm.last_render_metrics.shadow_draws;
            fs.cam_x = g_bm.override_pos[0];
            fs.cam_y = g_bm.override_pos[1];
            fs.cam_z = g_bm.override_pos[2];
            g_bm.current_scene_samples.push_back(fs);
            g_bm.all_samples.push_back(fs);

            const double inst_fps = 1000.0 / frame_ms;
            g_bm.live_dt_ms = frame_ms;
            g_bm.live_fps_ema = g_bm.live_fps_ema <= 0.0
                                    ? inst_fps
                                    : (g_bm.live_fps_ema * 0.9 + inst_fps * 0.1);
          }
        }
        g_bm.last_measured_tp = now;

        const double time_scale =
            std::clamp(REXCVAR_GET(skate3_benchmark_time_scale), 0.1, 10.0);
        g_bm.scene_elapsed_s += dt_s * time_scale;
        const double t =
            sc.duration_s > 0.0
                ? std::clamp(g_bm.scene_elapsed_s / sc.duration_s, 0.0, 1.0)
                : 1.0;

        // Check if we reached a deterministic screenshot checkpoint.
        const bool take_shots = REXCVAR_GET(skate3_benchmark_screenshots) ||
                                REXCVAR_GET(skate3_benchmark_parity);
        if (take_shots && g_bm.capture_idx < sc.capture_at.size() &&
            t >= sc.capture_at[g_bm.capture_idx]) {
          // Snap to the EXACT mathematical checkpoint t so every run captures
          // the bit-identical camera pose regardless of FPS.
          g_bm.current_t = sc.capture_at[g_bm.capture_idx];
          const Keyframe snap =
              EvaluateScenePose(sc, g_bm.current_t, g_bm.spawn_anchor);
          ComposeOverrideMatricesLocked(snap);
          g_bm.last_measured_tp = {};  // Pause frame-time measurement during capture
          g_bm.hold_frames_remaining = 10;
          g_bm.phase = Phase::kCaptureHold;
          break;
        }

        g_bm.current_t = t;
        const Keyframe kf = EvaluateScenePose(sc, t, g_bm.spawn_anchor);
        ComposeOverrideMatricesLocked(kf);

        if (g_bm.scene_elapsed_s >= sc.duration_s &&
            (!take_shots || g_bm.capture_idx >= sc.capture_at.size())) {
          // Scene complete!
          const SceneStats st =
              ComputeStats(sc.name, sc.description, g_bm.current_scene_samples,
                           g_bm.current_scene_start_pos, g_bm.current_scene_shots);
          REXLOG_INFO(
              "benchmark: [{}/{}] '{}' done: {} frames, avg={:.1f} fps "
              "(1%low={:.1f}, p99={:.2f}ms, draws={:.0f})",
              g_bm.scene_idx + 1, g_bm.script.scenes.size(), st.name, st.frames,
              st.avg_fps, st.low_1pct_fps, st.p99_ms, st.avg_draws);
          g_bm.completed_scene_stats.push_back(st);

          if (g_bm.scene_idx + 1 < g_bm.script.scenes.size()) {
            BeginSceneLocked(g_bm.scene_idx + 1);
          } else {
            // Full benchmark complete! Snapshot outputs to write outside mutex.
            out_script = g_bm.script;
            out_run_id = g_bm.run_id;
            out_label = g_bm.run_label;
            out_dir = g_bm.run_dir;
            out_native = g_bm.run_started_native;
            out_w = g_bm.observed_out_w;
            out_h = g_bm.observed_out_h;
            out_scene_stats = g_bm.completed_scene_stats;
            out_all_samples = g_bm.all_samples;
            do_write_outputs = true;
            g_bm.last_run_dir = std::filesystem::absolute(g_bm.run_dir).string();

            if (REXCVAR_GET(skate3_benchmark_loop)) {
              REXLOG_INFO("benchmark: loop enabled, starting next pass");
              BeginRunLocked();
            } else {
              do_exit = REXCVAR_GET(skate3_benchmark_exit);
              exit_cb = g_bm.exit_callback;
              StopInternalLocked(true, "Benchmark run complete");
            }
          }
        }
        break;
      }

      case Phase::kCaptureHold: {
        const Keyframe snap =
            EvaluateScenePose(sc, g_bm.current_t, g_bm.spawn_anchor);
        ComposeOverrideMatricesLocked(snap);
        if (g_bm.hold_frames_remaining > 0) {
          --g_bm.hold_frames_remaining;
          break;
        }
        const bool is_native = skate3::native_scene::Enabled();
        const char* mode_tag = is_native ? "native" : "emulated";
        const std::string fname = MakeScreenshotFilename(
            g_bm.scene_idx, sc.name, g_bm.capture_idx, sc.capture_at.size(),
            mode_tag);
        capture_path = g_bm.run_dir / fname;
        do_capture = true;
        g_bm.current_scene_shots.push_back(
            {g_bm.current_t, mode_tag, fname});

        if (REXCVAR_GET(skate3_benchmark_parity) && is_native &&
            REXCVAR_GET(skate3_native_render)) {
          do_toggle_renderer = true;
          g_bm.parity_toggled_to_emulated = true;
          g_bm.hold_frames_remaining = 48;
          g_bm.phase = Phase::kParityToEmulated;
        } else {
          ++g_bm.capture_idx;
          g_bm.last_measured_tp = {};
          g_bm.phase = Phase::kRunning;
        }
        break;
      }

      case Phase::kParityToEmulated: {
        const Keyframe snap =
            EvaluateScenePose(sc, g_bm.current_t, g_bm.spawn_anchor);
        ComposeOverrideMatricesLocked(snap);
        if (g_bm.hold_frames_remaining > 0) {
          --g_bm.hold_frames_remaining;
          break;
        }
        const std::string fname = MakeScreenshotFilename(
            g_bm.scene_idx, sc.name, g_bm.capture_idx, sc.capture_at.size(),
            "emulated");
        capture_path = g_bm.run_dir / fname;
        do_capture = true;
        g_bm.current_scene_shots.push_back(
            {g_bm.current_t, "emulated", fname});

        do_toggle_renderer = true;
        g_bm.parity_toggled_to_emulated = false;
        g_bm.hold_frames_remaining = 18;
        g_bm.phase = Phase::kParityBackToNative;
        break;
      }

      case Phase::kParityBackToNative: {
        const Keyframe snap =
            EvaluateScenePose(sc, g_bm.current_t, g_bm.spawn_anchor);
        ComposeOverrideMatricesLocked(snap);
        if (g_bm.hold_frames_remaining > 0) {
          --g_bm.hold_frames_remaining;
          break;
        }
        ++g_bm.capture_idx;
        g_bm.last_measured_tp = {};
        g_bm.phase = Phase::kRunning;
        break;
      }

      case Phase::kIdle:
      case Phase::kWaitGameplay:
      case Phase::kPreview:
        break;
    }
  }  // unlock mutex

  // Perform I/O and renderer switches outside the mutex.
  if (do_capture) {
    // Sync when auto-exiting so the final PNG finishes flushing before exit.
    const bool sync_write = REXCVAR_GET(skate3_benchmark_exit);
    if (!skate3::screenshot::CaptureGuestOutputToPath(capture_path, sync_write)) {
      REXLOG_WARN("benchmark: failed to capture screenshot {}",
                  capture_path.string());
    }
  }
  if (do_toggle_renderer) {
    skate3::native_scene::ToggleSceneEnabled();
  }
  if (do_write_outputs) {
    WriteRunOutputs(out_script, out_run_id, out_label, out_dir, out_native,
                    out_w, out_h, out_scene_stats, out_all_samples);
  }
  if (do_exit && exit_cb) {
    REXLOG_INFO("benchmark: --skate3_benchmark_exit=true -> requesting clean exit");
    exit_cb();
  }
}

void Start() {
  REXCVAR_SET(skate3_benchmark, true);
}

void Stop() {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  StopInternalLocked(true, "Stopped");
}

void Toggle() {
  if (IsRunning()) {
    Stop();
  } else {
    Start();
  }
}

void StartPreview(size_t scene_index, float t) {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  EnsureScriptLoadedLocked();
  if (scene_index >= g_bm.script.scenes.size()) {
    return;
  }
  if (!g_bm.basis_initialized) {
    g_bm.last_status_msg = "Wait until gameplay starts before previewing";
    return;
  }
  if (REXCVAR_GET(skate3_benchmark)) {
    StopInternalLocked(true, "Switched to scene preview");
  }
  if (REXCVAR_GET(skate3_native_render_scene_freecam)) {
    REXCVAR_SET(skate3_native_render_scene_freecam, false);
  }
  if (!g_bm.spawn_anchor.valid && g_bm.live_pose.valid) {
    g_bm.spawn_anchor = g_bm.live_pose;
  }
  g_bm.scene_idx = scene_index;
  g_bm.preview_t = std::clamp(t, 0.0f, 1.0f);
  const SceneDef& sc = g_bm.script.scenes[scene_index];
  if (sc.world_key != 0 && g_bm.current_world_key != 0 &&
      g_bm.current_world_key != ~uint64_t(0) &&
      g_bm.current_world_key != sc.world_key) {
    const Keyframe kf =
        EvaluateScenePose(sc, double(g_bm.preview_t), g_bm.spawn_anchor);
    const float p[3] = {float(kf.pos[0]), float(kf.pos[1]), float(kf.pos[2])};
    QueueWorldSwitchLocked(sc.world_key, sc.spawn_location, p, true);
    g_bm.last_status_msg =
        "Switching to " + WorldLabelForKey(sc.world_key) + " for " + sc.name;
    return;
  }
  ApplySceneSunLocked(sc);
  const Keyframe kf =
      EvaluateScenePose(sc, double(g_bm.preview_t), g_bm.spawn_anchor);
  ComposeOverrideMatricesLocked(kf);
  g_bm.phase = Phase::kPreview;
  g_bm.last_status_msg = "Previewing " + sc.name;
}

void StopPreview() {
  std::lock_guard<std::mutex> lock(g_bm.mutex);
  if (g_bm.phase == Phase::kPreview ||
      (g_bm.phase == Phase::kSwitchingWorld && g_bm.world_switch_for_preview)) {
    StopInternalLocked(false, "Preview released");
  }
}

void DrawDebugDialogSection() {
  static char s_label_buf[128] = {};
  static char s_script_buf[512] = {};
  static bool s_buffers_init = false;
  if (!s_buffers_init) {
    std::snprintf(s_label_buf, sizeof(s_label_buf), "%s",
                  REXCVAR_GET(skate3_benchmark_label).c_str());
    std::snprintf(s_script_buf, sizeof(s_script_buf), "%s",
                  REXCVAR_GET(skate3_benchmark_script).c_str());
    s_buffers_init = true;
  }

  Phase phase = Phase::kIdle;
  size_t cur_scene_idx = 0;
  float preview_t = 0.0f;
  double live_fps = 0.0;
  double current_t = 0.0;
  CameraPose live_pose;
  StreamFocusInfo sw, sd;
  std::string script_name, status_msg, last_dir;
  uint64_t cur_world_key = 0;
  std::vector<std::string> scene_names;
  std::vector<std::string> scene_worlds;
  size_t draft_count = 0;

  {
    std::lock_guard<std::mutex> lock(g_bm.mutex);
    EnsureScriptLoadedLocked();
    phase = g_bm.phase;
    cur_scene_idx = g_bm.scene_idx;
    preview_t = g_bm.preview_t;
    live_fps = g_bm.live_fps_ema;
    current_t = g_bm.current_t;
    live_pose = g_bm.live_pose;
    sw = g_bm.stream_world;
    sd = g_bm.stream_detail;
    script_name = g_bm.script.name;
    status_msg = g_bm.last_status_msg;
    last_dir = g_bm.last_run_dir;
    cur_world_key = g_bm.current_world_key;
    for (const SceneDef& sc : g_bm.script.scenes) {
      scene_names.push_back(sc.name);
      scene_worlds.push_back(sc.world_name);
    }
    draft_count = g_bm.draft_script.scenes.size();
  }

  const bool running = phase != Phase::kIdle && phase != Phase::kPreview;
  if (ImGui::Button(running ? "Stop Benchmark (Ctrl+Shift+M)"
                            : "Start Benchmark (Ctrl+Shift+M)",
                    ImVec2(-1.0f, 0.0f))) {
    Toggle();
  }

  if (running) {
    ImGui::TextColored(ImVec4(0.4f, 0.95f, 0.55f, 1.0f),
                       "Active: [%zu/%zu] %s (%s, %.0f%%, %.1f fps)",
                       cur_scene_idx + 1, scene_names.size(),
                       cur_scene_idx < scene_names.size()
                           ? scene_names[cur_scene_idx].c_str()
                           : "",
                       PhaseName(phase), current_t * 100.0, live_fps);
  } else if (phase == Phase::kPreview) {
    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.35f, 1.0f),
                       "Preview locked: %s (t=%.2f)",
                       cur_scene_idx < scene_names.size()
                           ? scene_names[cur_scene_idx].c_str()
                           : "",
                       preview_t);
    ImGui::SameLine();
    if (ImGui::SmallButton("Release")) {
      StopPreview();
    }
    if (ImGui::SliderFloat("Preview t", &preview_t, 0.0f, 1.0f, "%.2f")) {
      std::lock_guard<std::mutex> lock(g_bm.mutex);
      g_bm.preview_t = preview_t;
    }
  }

  // Options
  bool shots = REXCVAR_GET(skate3_benchmark_screenshots);
  if (ImGui::Checkbox("Save PNG screenshots", &shots)) {
    REXCVAR_SET(skate3_benchmark_screenshots, shots);
  }
  ImGui::SameLine();
  bool parity = REXCVAR_GET(skate3_benchmark_parity);
  if (ImGui::Checkbox("A/B Native+Emulated", &parity)) {
    REXCVAR_SET(skate3_benchmark_parity, parity);
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "At each scene checkpoint, capture both a Native and an Emulated\n"
        "screenshot from the exact same camera matrix.");
  }

  bool hud = REXCVAR_GET(skate3_benchmark_hud);
  if (ImGui::Checkbox("Show progress HUD", &hud)) {
    REXCVAR_SET(skate3_benchmark_hud, hud);
  }
  ImGui::SameLine();
  bool loop = REXCVAR_GET(skate3_benchmark_loop);
  if (ImGui::Checkbox("Loop", &loop)) {
    REXCVAR_SET(skate3_benchmark_loop, loop);
  }
  ImGui::SameLine();
  bool auto_exit = REXCVAR_GET(skate3_benchmark_exit);
  if (ImGui::Checkbox("Exit when done", &auto_exit)) {
    REXCVAR_SET(skate3_benchmark_exit, auto_exit);
  }

  float tscale = float(REXCVAR_GET(skate3_benchmark_time_scale));
  if (ImGui::SliderFloat("Time scale", &tscale, 0.25f, 4.0f, "%.2fx")) {
    REXCVAR_SET(skate3_benchmark_time_scale, double(tscale));
  }

  if (ImGui::InputText("Run label", s_label_buf, sizeof(s_label_buf))) {
    REXCVAR_SET(skate3_benchmark_label, std::string(s_label_buf));
  }
  if (ImGui::InputText("TOML script", s_script_buf, sizeof(s_script_buf))) {
    REXCVAR_SET(skate3_benchmark_script, std::string(s_script_buf));
  }
  ImGui::SameLine();
  if (ImGui::SmallButton("Reload")) {
    std::lock_guard<std::mutex> lock(g_bm.mutex);
    EnsureScriptLoadedLocked(true);
  }

  ImGui::TextDisabled("Active tour: %s (%zu scenes)", script_name.c_str(),
                      scene_names.size());
  ImGui::TextDisabled("Loaded district: %s (0x%016llX)",
                      WorldLabelForKey(cur_world_key).c_str(),
                      static_cast<unsigned long long>(cur_world_key));

  // Saved scripts browser (lists custom_*.toml in output dir + config examples)
  if (ImGui::TreeNode("Saved scripts (click to load)")) {
    auto select_script = [&](const std::string& path_str) {
      std::snprintf(s_script_buf, sizeof(s_script_buf), "%s", path_str.c_str());
      REXCVAR_SET(skate3_benchmark_script, path_str);
      std::lock_guard<std::mutex> lock(g_bm.mutex);
      EnsureScriptLoadedLocked(true);
    };
    const std::string active_path = REXCVAR_GET(skate3_benchmark_script);
    if (ImGui::Selectable("Built-in University District Tour",
                          active_path.empty())) {
      select_script("");
    }
    struct FoundScript {
      std::string display;
      std::string path;
      std::filesystem::file_time_type mtime{};
    };
    std::vector<FoundScript> found;
    auto scan_dir = [&](const std::filesystem::path& dir,
                        const std::string& prefix_filter) {
      std::error_code ec;
      if (!std::filesystem::exists(dir, ec) ||
          !std::filesystem::is_directory(dir, ec)) {
        return;
      }
      for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const auto& p = entry.path();
        if (p.extension() != ".toml") continue;
        const std::string fname = p.filename().string();
        if (!prefix_filter.empty() && fname.rfind(prefix_filter, 0) != 0) {
          continue;
        }
        FoundScript fs;
        fs.display = p.generic_string();
        fs.path = p.generic_string();
        fs.mtime = entry.last_write_time(ec);
        found.push_back(std::move(fs));
      }
    };
    const std::string out_root = REXCVAR_GET(skate3_benchmark_output_dir);
    scan_dir(std::filesystem::path(out_root.empty() ? "benchmarks" : out_root),
             "");
    scan_dir(std::filesystem::path("config"), "benchmark_");
    std::sort(found.begin(), found.end(),
              [](const FoundScript& a, const FoundScript& b) {
                return a.mtime > b.mtime;
              });
    if (found.empty()) {
      ImGui::TextDisabled("No saved .toml scripts found yet.");
    } else {
      for (size_t i = 0; i < found.size(); ++i) {
        ImGui::PushID(int(i));
        const bool selected = (active_path == found[i].path);
        if (ImGui::Selectable(found[i].display.c_str(), selected)) {
          select_script(found[i].path);
        }
        ImGui::PopID();
      }
    }
    ImGui::TreePop();
  }

  // Quick district warp buttons (great for authoring multi-district tours)
  if (ImGui::TreeNode("Warp to district")) {
    int col = 0;
    for (const KnownWorld& kw : kKnownWorlds) {
      if (col > 0 && (col % 2) != 0) {
        ImGui::SameLine();
      }
      if (ImGui::SmallButton(kw.label)) {
        RequestWorldSwitch(kw.id);
      }
      ++col;
    }
    ImGui::TreePop();
  }

  // Jump-to-scene preview list (great for inspecting a specific scene live!)
  if (ImGui::TreeNode("Scenes (click View to lock camera for live debugging)")) {
    for (size_t i = 0; i < scene_names.size(); ++i) {
      ImGui::PushID(int(i));
      const bool is_previewing = (phase == Phase::kPreview && cur_scene_idx == i);
      if (ImGui::SmallButton(is_previewing ? "Release" : "View")) {
        if (is_previewing) {
          StopPreview();
        } else {
          StartPreview(i, 0.0f);
        }
      }
      ImGui::SameLine();
      if (!scene_worlds[i].empty()) {
        ImGui::Text("%zu. %s [%s]", i + 1, scene_names[i].c_str(),
                    scene_worlds[i].c_str());
      } else {
        ImGui::Text("%zu. %s", i + 1, scene_names[i].c_str());
      }
      ImGui::PopID();
    }
    ImGui::TreePop();
  }

  // Scene authoring helper (works with gameplay camera OR End-key drone freecam)
  if (ImGui::TreeNode("Author custom scenes (pose capture)")) {
    if (live_pose.valid) {
      ImGui::Text("Pose: pos=(%.2f, %.2f, %.2f)", live_pose.pos[0],
                  live_pose.pos[1], live_pose.pos[2]);
      ImGui::Text("      yaw=%.1f deg  pitch=%.1f deg  zoom=%.2f",
                  live_pose.yaw_rad * kRadToDeg,
                  live_pose.pitch_rad * kRadToDeg, live_pose.zoom);
    } else {
      ImGui::TextDisabled("Pose: waiting for gameplay camera...");
    }
    ImGui::TextDisabled("Stream residency: world=%u/%u  detail=%u/%u",
                        sw.desc_loaded, sw.desc_total, sd.desc_loaded,
                        sd.desc_total);

    if (ImGui::Button("Log pose snippet") && live_pose.valid) {
      REXLOG_INFO(
          "benchmark pose:\n"
          "  [[scene.keyframe]]\n"
          "  pos = [{:.3f}, {:.3f}, {:.3f}]\n"
          "  yaw = {:.2f}\n"
          "  pitch = {:.2f}\n"
          "  zoom = {:.2f}",
          live_pose.pos[0], live_pose.pos[1], live_pose.pos[2],
          live_pose.yaw_rad * kRadToDeg, live_pose.pitch_rad * kRadToDeg,
          live_pose.zoom);
      std::lock_guard<std::mutex> lock(g_bm.mutex);
      g_bm.last_status_msg = "Logged TOML keyframe snippet";
    }
    ImGui::SameLine();
    if (ImGui::Button("Add as Scene") && live_pose.valid) {
      std::lock_guard<std::mutex> lock(g_bm.mutex);
      if (g_bm.draft_script.scenes.empty()) {
        g_bm.draft_script.name = "Custom Benchmark Tour";
        g_bm.draft_script.description = "Authored in-game from F12 Benchmark panel";
      }
      SceneDef sc;
      char nm[32];
      std::snprintf(nm, sizeof(nm), "%02zu_custom",
                    g_bm.draft_script.scenes.size() + 1);
      sc.name = nm;
      if (g_bm.current_world_key != 0 &&
          g_bm.current_world_key != ~uint64_t(0)) {
        sc.world_key = g_bm.current_world_key;
        sc.world_name = WorldIdForKey(g_bm.current_world_key);
        if (const KnownWorld* kw = FindKnownWorldByKey(g_bm.current_world_key)) {
          sc.spawn_location = kw->default_locator;
        } else if (!g_bm.current_world_loc.empty()) {
          sc.spawn_location = g_bm.current_world_loc;
        }
      }
      sc.duration_s = 4.0;
      sc.capture_at = {0.5};
      sc.keyframes.push_back({{live_pose.pos[0], live_pose.pos[1], live_pose.pos[2]},
                              live_pose.yaw_rad * kRadToDeg,
                              live_pose.pitch_rad * kRadToDeg, live_pose.zoom});
      g_bm.draft_script.scenes.push_back(std::move(sc));
      g_bm.last_status_msg =
          "Added draft scene #" + std::to_string(g_bm.draft_script.scenes.size());
    }
    ImGui::SameLine();
    if (ImGui::Button("Append Keyframe") && live_pose.valid && draft_count > 0) {
      std::lock_guard<std::mutex> lock(g_bm.mutex);
      if (!g_bm.draft_script.scenes.empty()) {
        SceneDef& sc = g_bm.draft_script.scenes.back();
        sc.keyframes.push_back(
            {{live_pose.pos[0], live_pose.pos[1], live_pose.pos[2]},
             live_pose.yaw_rad * kRadToDeg, live_pose.pitch_rad * kRadToDeg,
             live_pose.zoom});
        sc.easing = sc.keyframes.size() >= 3 ? Easing::kCatmullRom
                                             : Easing::kSmoothstep;
        g_bm.last_status_msg =
            "Appended keyframe to " + sc.name + " (" +
            std::to_string(sc.keyframes.size()) + " keyframes)";
      }
    }

    if (draft_count > 0) {
      ImGui::Text("Draft scenes: %zu", draft_count);
      if (ImGui::Button("Save draft TOML")) {
        std::lock_guard<std::mutex> lock(g_bm.mutex);
        const std::string out_root = REXCVAR_GET(skate3_benchmark_output_dir);
        const std::filesystem::path p =
            std::filesystem::path(out_root.empty() ? "benchmarks" : out_root) /
            ("custom_" + CurrentTimestampCompact() + ".toml");
        std::string err;
        if (SaveScriptToToml(g_bm.draft_script, p, err)) {
          const std::string pstr = p.generic_string();
          std::snprintf(s_script_buf, sizeof(s_script_buf), "%s", pstr.c_str());
          REXCVAR_SET(skate3_benchmark_script, pstr);
          EnsureScriptLoadedLocked(true);
          g_bm.last_status_msg = "Saved & loaded " + pstr;
          REXLOG_INFO("benchmark: saved custom script to {}",
                      std::filesystem::absolute(p).string());
        } else {
          g_bm.last_status_msg = err;
        }
      }
      ImGui::SameLine();
      if (ImGui::Button("Clear draft")) {
        std::lock_guard<std::mutex> lock(g_bm.mutex);
        g_bm.draft_script = {};
        g_bm.last_status_msg = "Draft cleared";
      }
    }
    ImGui::TreePop();
  }

  if (!status_msg.empty()) {
    ImGui::TextWrapped("Status: %s", status_msg.c_str());
  }
  if (!last_dir.empty()) {
    ImGui::TextDisabled("Last output: %s", last_dir.c_str());
  }
}

void BenchmarkHudOverlay::OnDraw(ImGuiIO& /*io*/) {
  if (!REXCVAR_GET(skate3_benchmark_hud)) {
    return;
  }
  Phase phase = Phase::kIdle;
  size_t idx = 0, total = 0;
  std::string scene_name;
  double t = 0.0, elapsed = 0.0, duration = 0.0;
  double fps = 0.0, dt_ms = 0.0;
  uint32_t draws = 0;
  {
    std::lock_guard<std::mutex> lock(g_bm.mutex);
    phase = g_bm.phase;
    if (phase == Phase::kIdle) {
      return;
    }
    idx = g_bm.scene_idx;
    total = g_bm.script.scenes.size();
    if (idx < total) {
      scene_name = g_bm.script.scenes[idx].name;
      duration = g_bm.script.scenes[idx].duration_s;
    }
    t = phase == Phase::kPreview ? double(g_bm.preview_t) : g_bm.current_t;
    elapsed = g_bm.scene_elapsed_s;
    fps = g_bm.live_fps_ema;
    dt_ms = g_bm.live_dt_ms;
    draws = g_bm.last_render_metrics.drawn_items;
  }

  ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always,
                          ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowBgAlpha(0.55f);
  ImGui::Begin("##skate3_benchmark_hud", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                   ImGuiWindowFlags_AlwaysAutoResize |
                   ImGuiWindowFlags_NoSavedSettings |
                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
  const bool native = rex::graphics::IsNativeGuestOutputActive();
  ImGui::TextColored(ImVec4(0.45f, 0.9f, 1.0f, 1.0f),
                     "BENCHMARK [%zu/%zu] %s", idx + 1, total,
                     scene_name.c_str());
  ImGui::Text("%s  |  %s  |  %.1f FPS (%.2f ms)  |  %u draws", PhaseName(phase),
              native ? "NATIVE" : "EMULATED", fps, dt_ms, draws);
  if (phase == Phase::kRunning || phase == Phase::kCaptureHold ||
      phase == Phase::kParityToEmulated || phase == Phase::kParityBackToNative) {
    char overlay_txt[48];
    std::snprintf(overlay_txt, sizeof(overlay_txt), "%.1f / %.1f s",
                  std::min(elapsed, duration), duration);
    ImGui::ProgressBar(float(t), ImVec2(280.0f, 14.0f), overlay_txt);
  }
  ImGui::End();
}

}  // namespace skate3::benchmark
