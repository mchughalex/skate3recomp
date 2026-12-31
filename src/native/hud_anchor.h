#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <unordered_map>
#include <vector>

namespace skate3::native_scene {

// Ultrawide "HUD at screen edges": the HUD is authored for 16:9 and every
// element arrives as its own 2D draw with final screen coordinates. The guest
// carries no usable "belongs to the left/right" tag at the draw level, so the
// side is derived from geometry: draws that touch form one group (panel +
// icon + text), and a whole group moves or stays together.
enum class HudAnchor : int8_t { kCenter = 0, kLeft = -1, kRight = 1 };

inline constexpr float kHudFrameW = 1280.0f;
inline constexpr float kHudFrameH = 720.0f;

struct HudBounds {
  float x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // 1280x720 frame pixels, y down
  bool movable = false;
};

// verts: the replay's 28-byte layout {float4 pos, float2 uv, u8 rgba[4]}.
// consts: VS c0..c8 (projection rows, world rows, color), applied exactly as
// overlay2d.hlsl does. movable stays false for in-world (perspective) markers
// and invisible draws; those keep the centered placement.
inline HudBounds MeasureHudDraw(const uint8_t* verts, uint32_t count,
                                const float consts[36]) {
  constexpr size_t kStride = 28;
  HudBounds b;
  if (verts == nullptr || count == 0 || !(consts[35] > 0.0f) ||
      consts[12] != 0.0f || consts[13] != 0.0f || consts[14] != 0.0f ||
      consts[15] != 1.0f) {
    return b;
  }
  const auto row = [&](const float p[4], int r) {
    const float* m = consts + r * 4;
    return p[0] * m[0] + p[1] * m[1] + p[2] * m[2] + p[3] * m[3];
  };
  b.x0 = b.y0 = 1.0e9f;
  b.x1 = b.y1 = -1.0e9f;
  bool visible = false;
  for (uint32_t v = 0; v < count; ++v) {
    const uint8_t* src = verts + size_t(v) * kStride;
    float p[4];
    std::memcpy(p, src, sizeof(p));
    const float wp[4] = {row(p, 4), row(p, 5), row(p, 6), row(p, 7)};
    const float x = (row(wp, 0) * 0.5f + 0.5f) * kHudFrameW;
    const float y = (0.5f - row(wp, 1) * 0.5f) * kHudFrameH;
    if (!(std::fabs(wp[3] - 1.0f) < 1.0e-3f) || !std::isfinite(x) || !std::isfinite(y)) {
      return b;
    }
    b.x0 = std::min(b.x0, x);
    b.x1 = std::max(b.x1, x);
    b.y0 = std::min(b.y0, y);
    b.y1 = std::max(b.y1, y);
    visible |= src[27] != 0;
  }
  b.movable = visible;
  return b;
}

// Side of one group. Compares its left and right margins rather than testing
// whether it fits in one half, so a trick line that grows past the middle
// keeps its side, and anything roughly symmetric stays centered.
inline HudAnchor AnchorForSpan(float x0, float x1) {
  constexpr float kEdgeZone = 0.30f * kHudFrameW;
  constexpr float kMinAsymmetry = 0.15f * kHudFrameW;
  const float left = x0;
  const float right = kHudFrameW - x1;
  if (left < kEdgeZone && right - left > kMinAsymmetry) {
    return HudAnchor::kLeft;
  }
  if (right < kEdgeZone && left - right > kMinAsymmetry) {
    return HudAnchor::kRight;
  }
  return HudAnchor::kCenter;
}

// Geometry pass for one frame.
inline std::vector<HudAnchor> AssignHudAnchors(const std::vector<HudBounds>& draws) {
  constexpr size_t kMaxDraws = 1024;  // pairwise below; the HUD is ~100 draws
  const size_t n = draws.size();
  std::vector<HudAnchor> out(n, HudAnchor::kCenter);
  if (n > kMaxDraws) {
    return out;
  }
  // Full-screen tints must not glue every group together, and parked
  // off-screen elements must not drag a visible group along.
  std::vector<uint8_t> grouped(n);
  for (size_t i = 0; i < n; ++i) {
    const HudBounds& b = draws[i];
    const bool full_frame = b.x1 - b.x0 >= 0.9f * kHudFrameW &&
                            b.y1 - b.y0 >= 0.9f * kHudFrameH;
    grouped[i] = b.movable && !full_frame && b.x1 > 0.0f && b.x0 < kHudFrameW;
  }
  std::vector<uint32_t> parent(n);
  std::iota(parent.begin(), parent.end(), 0u);
  const auto find = [&](uint32_t i) {
    while (parent[i] != i) {
      i = parent[i] = parent[parent[i]];
    }
    return i;
  };
  const auto join = [&](float gap_x, float gap_y) {
    for (uint32_t i = 0; i < n; ++i) {
      for (uint32_t j = 0; grouped[i] && j < i; ++j) {
        const HudBounds& a = draws[i];
        const HudBounds& b = draws[j];
        if (grouped[j] && a.x0 <= b.x1 + gap_x && b.x0 <= a.x1 + gap_x &&
            a.y0 <= b.y1 + gap_y && b.y0 <= a.y1 + gap_y) {
          parent[find(i)] = find(j);
        }
      }
    }
  };
  std::vector<float> lo, hi;
  const auto measure = [&] {
    lo.assign(n, 1.0e9f);
    hi.assign(n, -1.0e9f);
    for (uint32_t i = 0; i < n; ++i) {
      if (grouped[i]) {
        const uint32_t r = find(i);
        lo[r] = std::min(lo[r], draws[i].x0);
        hi[r] = std::max(hi[r], draws[i].x1);
      }
    }
  };
  // Pass 1, pieces that actually touch. A wide, symmetric one is a centered
  // panel: it stays, and it must not join HUD that merely sits next to it.
  join(2.0f, 2.0f);
  measure();
  std::vector<uint8_t> panel(n);
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t r = find(i);
    panel[i] = grouped[i] && hi[r] - lo[r] >= 0.3f * kHudFrameW &&
               std::fabs(lo[r] - (kHudFrameW - hi[r])) < 0.05f * kHudFrameW;
  }
  for (uint32_t i = 0; i < n; ++i) {
    grouped[i] = grouped[i] && !panel[i];
  }
  // Pass 2, the remaining pieces with their near neighbors (icon + label).
  join(24.0f, 8.0f);
  measure();
  for (uint32_t i = 0; i < n; ++i) {
    const HudBounds& b = draws[i];
    if (grouped[i]) {
      const uint32_t r = find(i);
      out[i] = AnchorForSpan(lo[r], hi[r]);
    } else if (b.movable && b.x1 <= 0.0f) {
      out[i] = HudAnchor::kLeft;  // parked outside: keep it outside
    } else if (b.movable && b.x0 >= kHudFrameW) {
      out[i] = HudAnchor::kRight;
    }
  }
  return out;
}

// Keeps a resting element where it is. Something large passing over the HUD
// joins its group for a few frames and would pull it to the middle and back.
// Elements are recognized by unchanged bounds from frame to frame.
class HudAnchorTracker {
 public:
  void Reset() { seen_.clear(); }

  // gameplay = false (menu or popup on top): everything new is centered, only
  // HUD already resting at an edge stays there while it fades out behind it.
  std::vector<HudAnchor> Update(const std::vector<HudBounds>& draws, int64_t now_ns,
                                bool gameplay = true) {
    constexpr int64_t kGapNs = 250'000'000;       // absent longer = a new element
    constexpr int64_t kDebounceNs = 500'000'000;  // a new side must last this long
    constexpr int64_t kSettledNs = 1'000'000'000;
    std::erase_if(seen_, [&](const auto& e) { return now_ns - e.second.last_ns > kGapNs; });
    std::vector<HudAnchor> out =
        gameplay ? AssignHudAnchors(draws)
                 : std::vector<HudAnchor>(draws.size(), HudAnchor::kCenter);
    std::vector<const HudBounds*> held;  // resting elements overriding geometry
    std::vector<size_t> fresh;
    for (size_t i = 0; i < draws.size(); ++i) {
      if (!draws[i].movable) {
        continue;
      }
      const auto it = seen_.find(Key(draws[i]));
      if (it == seen_.end()) {
        fresh.push_back(i);
        continue;
      }
      State& s = it->second;
      if (s.last_ns != now_ns) {  // layers with equal bounds share one state
        s.last_ns = now_ns;
        // At an edge for a while: it stays there until it disappears.
        const bool settled =
            s.shown != HudAnchor::kCenter && now_ns - s.shown_ns >= kSettledNs;
        if (out[i] == s.shown || settled) {
          s.pending = s.shown;
        } else if (s.pending != out[i]) {
          s.pending = out[i];
          s.pending_ns = now_ns;
        } else if (now_ns - s.pending_ns >= kDebounceNs) {
          s.shown = out[i];
          s.shown_ns = now_ns;
        }
      }
      if (out[i] != s.shown) {
        held.push_back(&draws[i]);
        out[i] = s.shown;
      }
    }
    // Moving parts (a needle, changing digits) have no history of their own;
    // on top of a held element they go with it.
    const size_t pinned = held.size();
    for (const size_t i : fresh) {
      const HudBounds& d = draws[i];
      State s{out[i], out[i], now_ns, now_ns, now_ns};
      float best = 1.0e9f;
      for (size_t h = 0; h < pinned; ++h) {
        const HudBounds& p = *held[h];
        const float area = (p.x1 - p.x0) * (p.y1 - p.y0);
        if (area < best && d.x0 >= p.x0 - 4 && d.x1 <= p.x1 + 4 && d.y0 >= p.y0 - 4 &&
            d.y1 <= p.y1 + 4) {
          best = area;
          s = seen_.at(Key(p));
        }
      }
      out[i] = s.shown;
      s.last_ns = now_ns;
      if (!gameplay && s.shown == HudAnchor::kCenter) {
        continue;  // no history from menus: judged afresh once skating resumes
      }
      seen_.insert_or_assign(Key(d), s);
    }
    return out;
  }

 private:
  struct State {
    HudAnchor shown, pending;
    int64_t shown_ns, pending_ns, last_ns;
  };
  static uint64_t Key(const HudBounds& b) {
    uint64_t key = 0;
    for (const float v : {b.x0, b.y0, b.x1, b.y1}) {
      key = key << 16 | uint16_t(int16_t(std::lround(std::clamp(v, -16000.0f, 16000.0f))));
    }
    return key;
  }
  std::unordered_map<uint64_t, State> seen_;
};

}  // namespace skate3::native_scene
