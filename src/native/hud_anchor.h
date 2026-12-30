#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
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

inline std::vector<HudAnchor> AssignHudAnchors(const std::vector<HudBounds>& draws) {
  constexpr float kGapX = 24.0f;
  constexpr float kGapY = 8.0f;
  constexpr size_t kMaxDraws = 1024;  // pairwise below; the HUD is ~100 draws
  const size_t n = draws.size();
  std::vector<HudAnchor> out(n, HudAnchor::kCenter);
  if (n > kMaxDraws) {
    return out;
  }
  // Full-screen tints must not glue every group together, and parked
  // off-screen elements must not drag a visible group along.
  const auto grouped = [&](const HudBounds& b) {
    const bool full_frame = b.x1 - b.x0 >= 0.9f * kHudFrameW &&
                            b.y1 - b.y0 >= 0.9f * kHudFrameH;
    return b.movable && !full_frame && b.x1 > 0.0f && b.x0 < kHudFrameW;
  };
  std::vector<uint32_t> parent(n);
  std::iota(parent.begin(), parent.end(), 0u);
  const auto find = [&](uint32_t i) {
    while (parent[i] != i) {
      i = parent[i] = parent[parent[i]];
    }
    return i;
  };
  for (uint32_t i = 0; i < n; ++i) {
    if (!grouped(draws[i])) {
      continue;
    }
    for (uint32_t j = 0; j < i; ++j) {
      const HudBounds& a = draws[i];
      const HudBounds& b = draws[j];
      if (grouped(b) && a.x0 <= b.x1 + kGapX && b.x0 <= a.x1 + kGapX &&
          a.y0 <= b.y1 + kGapY && b.y0 <= a.y1 + kGapY) {
        parent[find(i)] = find(j);
      }
    }
  }
  std::vector<float> lo(n, 1.0e9f), hi(n, -1.0e9f);
  for (uint32_t i = 0; i < n; ++i) {
    if (grouped(draws[i])) {
      const uint32_t r = find(i);
      lo[r] = std::min(lo[r], draws[i].x0);
      hi[r] = std::max(hi[r], draws[i].x1);
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    const HudBounds& b = draws[i];
    if (grouped(b)) {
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

}  // namespace skate3::native_scene
