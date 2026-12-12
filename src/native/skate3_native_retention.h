#pragma once
// Off-screen retention policy (skate3_native_scene.cpp, g_retained_items): what happens to a static item
// the game did not submit this frame. The native frame renders the smoothed camera, which trails the
// game's by ~42 ms (2.5 frames at 60), so the set the game drew at the rendered moment can still hold
// items the game has since stopped drawing:
//   - outside the game's view (its frustum cull): kept until the time-to-live runs out, drawn while the
//     rendered view still sees it;
//   - inside the game's view (its occlusion volumes and screen-size test, run from its newer
//     camera): kept until the rendered camera reaches the first frame without it (the edge flash
//     on fast turns);
//   - moved (the same mesh re-submitted within 1 m under a new key) or replaced (a new mesh of a similar
//     size over the same spot: a LOD switch): dropped at once.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace skate3::native_scene {

inline constexpr uint64_t kRetainTtlFrames = 90;  // ~0.6-1.5 s across fps caps
inline constexpr uint64_t kRetimeMaxFrames = 6;   // hidden-in-view cap, in case the clocks disagree

// World bounds centre, bounding radius and mesh of a static (bbox is mesh-local, row-vector world).
struct RetainShape {
  uint32_t mesh = 0;
  float c[3] = {};
  float r = 0.0f;
  static RetainShape FromBounds(uint32_t mesh, const float bbox_min[3], const float bbox_max[3],
                                const float world[16]) {
    RetainShape s;
    s.mesh = mesh;
    const float l[3] = {0.5f * (bbox_min[0] + bbox_max[0]), 0.5f * (bbox_min[1] + bbox_max[1]),
                        0.5f * (bbox_min[2] + bbox_max[2])};
    float scale = 0.0f;
    for (int k = 0; k < 3; ++k) {
      s.c[k] = l[0] * world[0 * 4 + k] + l[1] * world[1 * 4 + k] + l[2] * world[2 * 4 + k] + world[3 * 4 + k];
      const float* row = world + k * 4;
      scale = std::max(scale, row[0] * row[0] + row[1] * row[1] + row[2] * row[2]);
    }
    const float h[3] = {0.5f * (bbox_max[0] - bbox_min[0]), 0.5f * (bbox_max[1] - bbox_min[1]),
                        0.5f * (bbox_max[2] - bbox_min[2])};
    s.r = std::sqrt((h[0] * h[0] + h[1] * h[1] + h[2] * h[2]) * scale);
    return s;
  }
  float Dist2(const RetainShape& o) const {
    const float dx = c[0] - o.c[0], dy = c[1] - o.c[1], dz = c[2] - o.c[2];
    return dx * dx + dy * dy + dz * dz;
  }
};

inline void SortRetainArrivals(std::vector<RetainShape>& arrivals) {
  std::sort(arrivals.begin(), arrivals.end(),
            [](const RetainShape& a, const RetainShape& b) { return a.mesh < b.mesh; });
}

// Moved: the same mesh started drawing this frame within 1 m (a moving rigid item re-keys every frame:
// the key hashes the world translation). `arrivals` is sorted by mesh.
inline bool RetainMoved(const RetainShape& s, const std::vector<RetainShape>& arrivals) {
  auto it = std::lower_bound(arrivals.begin(), arrivals.end(), s.mesh,
                             [](const RetainShape& a, uint32_t mesh) { return a.mesh < mesh; });
  for (; it != arrivals.end() && it->mesh == s.mesh; ++it) {
    if (it->Dist2(s) < 1.0f) return true;
  }
  return false;
}

// Replaced: another mesh of a similar size (half to twice the radius) started drawing this frame with
// its centre within half the radius (0.3-3 m). `budget` bounds the scan; once it runs out the item
// counts as replaced, which is the pre-367 drop.
inline bool RetainReplaced(const RetainShape& s, const std::vector<RetainShape>& arrivals, int64_t& budget) {
  const float reach = std::min(std::max(0.3f, 0.5f * s.r), 3.0f);
  budget -= int64_t(arrivals.size());
  if (budget < 0) return true;
  for (const RetainShape& a : arrivals) {
    if (a.mesh != s.mesh && a.r >= 0.5f * s.r && a.r <= 2.0f * s.r && a.Dist2(s) <= reach * reach) {
      return true;
    }
  }
  return false;
}

enum class RetainVerdict {
  kKeep,             // draw it while the rendered view sees it
  kExpired,          // time-to-live ran out
  kMoved,            // the same mesh is drawn again nearby
  kHiddenUnretimed,  // hidden inside the game's view, retimed drop off or the camera not smoothed
  kHiddenCap,        // hidden inside the game's view for more than kRetimeMaxFrames
  kHiddenCaughtUp,   // hidden inside the game's view and the rendered camera reached that frame
  kReplaced,         // a new mesh over the same spot
};

struct RetainFacts {
  uint64_t frames_missing = 0;  // guest frames since its last submission
  bool first_missing = false;   // first frame without it
  bool in_guest_view = false;   // inside the game's own view (shrunk 0.97)
  bool retimed = false;         // retimed drop on and the camera smoothed this frame
  double play = 0.0;            // rendered camera time (g_smooth_play)
  double gone_tick = 0.0;       // camera time of the first frame without it
};

// `moved` and `replaced` are callables, evaluated only when the verdict depends on them.
template <class Moved, class Replaced>
RetainVerdict DecideRetained(const RetainFacts& f, Moved&& moved, Replaced&& replaced) {
  if (f.frames_missing > kRetainTtlFrames) return RetainVerdict::kExpired;
  if (f.first_missing && moved()) return RetainVerdict::kMoved;
  if (f.in_guest_view) {
    if (!f.retimed) return RetainVerdict::kHiddenUnretimed;
    if (f.frames_missing > kRetimeMaxFrames) return RetainVerdict::kHiddenCap;
    if (f.play >= f.gone_tick) return RetainVerdict::kHiddenCaughtUp;
    if (replaced()) return RetainVerdict::kReplaced;
  }
  return RetainVerdict::kKeep;
}

}  // namespace skate3::native_scene
