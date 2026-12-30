#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace skate3::native_scene {

// Ultrawide: the 2D stream is authored for 16:9 and the replay centers it in
// a pillarboxed band. That is right for HUD, text and art, but a fill whose
// job is to HIDE the frame (the black behind a loading spinner, screen fades,
// menu dims) then leaves the live 3D world visible on both sides. Such a fill
// can span the whole output instead: it has no horizontal detail to distort.
//
// True only for a single quad that
//   - has no picture in it: untextured, or multiplied to pure black,
//   - uses the 2D ortho projection (never an in-world marker), and
//   - covers the entire 16:9 frame.
// Multi-quad batches never match, so text and panels whose combined bounds
// happen to span the screen stay in the band.
//
// verts: the replay's 28-byte layout {float4 pos, float2 uv, u8 rgba[4]}.
// consts: VS c0..c8 (projection rows, world rows, color), used exactly as
// overlay2d.hlsl uses them.
inline bool IsFullscreenFill2d(const uint8_t* verts, uint32_t count,
                               bool triangle_strip, bool untextured,
                               const float consts[36]) {
  constexpr uint32_t kStride = 28;
  if (verts == nullptr || count != (triangle_strip ? 4u : 6u)) {
    return false;
  }
  if (consts[12] != 0.0f || consts[13] != 0.0f || consts[14] != 0.0f ||
      consts[15] != 1.0f) {
    return false;
  }

  const auto row = [&](const float p[4], int r) {
    const float* m = consts + r * 4;
    return p[0] * m[0] + p[1] * m[1] + p[2] * m[2] + p[3] * m[3];
  };
  // One guest pixel in NDC, and the shader's half-pixel shift and edge-snap
  // tolerance. Using the same numbers means every fill accepted here also
  // snaps to the output edges, leaving no sliver.
  const float px = std::fabs(consts[0]);
  const float py = std::fabs(consts[5]);
  const float eps_x = 0.75f * px;
  const float eps_y = 0.75f * py;

  float x[6], y[6];
  bool black = consts[32] == 0.0f && consts[33] == 0.0f && consts[34] == 0.0f;
  bool vertex_black = true;
  for (uint32_t v = 0; v < count; ++v) {
    const uint8_t* src = verts + size_t(v) * kStride;
    float p[4];
    std::memcpy(p, src, sizeof(p));
    const float wp[4] = {row(p, 4), row(p, 5), row(p, 6), row(p, 7)};
    const float w = row(wp, 3);
    if (!(std::fabs(w - 1.0f) < 1.0e-3f)) {
      return false;
    }
    x[v] = row(wp, 0) / w + 0.5f * px;
    y[v] = row(wp, 1) / w - 0.5f * py;
    if (!std::isfinite(x[v]) || !std::isfinite(y[v])) {
      return false;
    }
    vertex_black &= src[24] == 0 && src[25] == 0 && src[26] == 0;
  }
  black |= vertex_black;
  if (!untextured && !black) {
    return false;
  }

  const auto [x0, x1] = std::minmax_element(x, x + count);
  const auto [y0, y1] = std::minmax_element(y, y + count);
  if (!(*x0 < -1.0f + eps_x && *x1 > 1.0f - eps_x && *y0 < -1.0f + eps_y &&
        *y1 > 1.0f - eps_y)) {
    return false;
  }

  // The two triangles must form exactly that rectangle: every vertex on a
  // corner, and each triangle covering a different half (diagonally opposite
  // right angles).
  uint32_t corner[6];
  for (uint32_t v = 0; v < count; ++v) {
    const bool left = std::fabs(x[v] - *x0) < eps_x;
    const bool right = std::fabs(x[v] - *x1) < eps_x;
    const bool bottom = std::fabs(y[v] - *y0) < eps_y;
    const bool top = std::fabs(y[v] - *y1) < eps_y;
    if (left == right || bottom == top) {
      return false;
    }
    corner[v] = (right ? 1u : 0u) | (top ? 2u : 0u);
  }
  // A triangle on three distinct corners omits one; the halves complement
  // each other when the omitted corners are opposite (indices sum to 3).
  const auto omitted = [&](uint32_t a, uint32_t b, uint32_t c) -> int {
    const uint32_t mask = (1u << corner[a]) | (1u << corner[b]) | (1u << corner[c]);
    switch (mask) {
      case 0b1110: return 0;
      case 0b1101: return 1;
      case 0b1011: return 2;
      case 0b0111: return 3;
      default: return -1;
    }
  };
  const int first = omitted(0, 1, 2);
  const int second = triangle_strip ? omitted(1, 2, 3) : omitted(3, 4, 5);
  return first >= 0 && second >= 0 && first + second == 3;
}

}  // namespace skate3::native_scene
