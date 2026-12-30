#include "native/wide_fill.h"

#undef NDEBUG
#include <cassert>
#include <cstring>
#include <iostream>
#include <vector>

using skate3::native_scene::IsFullscreenFill2d;

struct Draw {
  std::vector<uint8_t> verts;
  uint32_t count = 0;
  float consts[36] = {};
};

// The game's 1280x720 ortho, identity element transform.
Draw Quad(float x0, float y0, float x1, float y1, bool strip, float r, float g,
          float b, uint8_t vertex_rgb = 255) {
  Draw d;
  const float corners[4][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
  const std::vector<int> order =
      strip ? std::vector<int>{0, 1, 3, 2} : std::vector<int>{0, 1, 2, 0, 2, 3};
  d.count = uint32_t(order.size());
  d.verts.resize(order.size() * 28);
  for (size_t v = 0; v < order.size(); ++v) {
    const float p[6] = {corners[order[v]][0], corners[order[v]][1], 0, 1, 0, 0};
    std::memcpy(d.verts.data() + v * 28, p, 24);
    const uint8_t c[4] = {vertex_rgb, vertex_rgb, vertex_rgb, 255};
    std::memcpy(d.verts.data() + v * 28 + 24, c, 4);
  }
  const float m[36] = {2.0f / 1280, 0, 0, -1, 0, -2.0f / 720, 0, 1,
                       0, 0, 1, 0, 0, 0, 0, 1,
                       1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1,
                       r, g, b, 1};
  std::memcpy(d.consts, m, sizeof(m));
  return d;
}

bool Test(const Draw& d, bool strip, bool untextured) {
  return IsFullscreenFill2d(d.verts.data(), d.count, strip, untextured, d.consts);
}

int main() {
  for (bool strip : {false, true}) {
    // Black backdrop, textured or not, exact / half-pixel-shifted / oversized.
    for (float o : {0.0f, -0.5f}) {
      Draw d = Quad(o, o, 1280 + o, 720 + o, strip, 0, 0, 0);
      assert(Test(d, strip, true) && Test(d, strip, false));
    }
    assert(Test(Quad(-50, -50, 1400, 800, strip, 0, 0, 0), strip, false));
    // Mirrored winding.
    assert(Test(Quad(1280, 0, 0, 720, strip, 0, 0, 0), strip, false));
    // Colored fade: only when nothing is textured onto it.
    assert(Test(Quad(0, 0, 1280, 720, strip, 1, 1, 1), strip, true));
    assert(!Test(Quad(0, 0, 1280, 720, strip, 1, 1, 1), strip, false));
    // Black through the vertex color.
    assert(Test(Quad(0, 0, 1280, 720, strip, 1, 1, 1, 0), strip, false));
    // The spinner, a panel, letterbox bars and a side curtain stay put.
    assert(!Test(Quad(1115, 600, 1185, 660, strip, 1, 1, 1), strip, false));
    assert(!Test(Quad(100, 100, 1180, 620, strip, 0, 0, 0), strip, true));
    assert(!Test(Quad(0, 0, 1280, 90, strip, 0, 0, 0), strip, true));
    assert(!Test(Quad(0, 0, 640, 720, strip, 0, 0, 0), strip, true));
    assert(!Test(Quad(2, 0, 1280, 720, strip, 0, 0, 0), strip, true));
  }
  // Unit quad sized and placed by the element transform (rows).
  Draw scaled = Quad(0, 0, 1, 1, false, 0, 0, 0);
  scaled.consts[16] = 1280;
  scaled.consts[21] = 720;
  assert(Test(scaled, false, false));
  scaled.consts[19] = 300;  // translated off the left edge
  assert(!Test(scaled, false, false));
  // Perspective marker.
  Draw persp = Quad(0, 0, 1280, 720, false, 0, 0, 0);
  persp.consts[14] = 1;
  assert(!Test(persp, false, true));
  // Two triangles on the corners that overlap instead of tiling.
  Draw overlap = Quad(0, 0, 1280, 720, false, 0, 0, 0);
  std::memcpy(overlap.verts.data() + 84, overlap.verts.data(), 84);
  assert(!Test(overlap, false, true));
  // A sheared quad, a batch, and garbage.
  Draw sheared = Quad(0, 0, 1280, 720, true, 0, 0, 0);
  sheared.consts[17] = 0.2f;
  assert(!Test(sheared, true, true));
  Draw batch = Quad(0, 0, 1280, 720, false, 0, 0, 0);
  batch.verts.insert(batch.verts.end(), batch.verts.begin(), batch.verts.begin() + 168);
  batch.count = 12;
  assert(!Test(batch, false, true));
  Draw nan = Quad(0, 0, 1280, 720, false, 0, 0, 0);
  nan.consts[0] = NAN;
  assert(!Test(nan, false, true));
  std::cout << "wide_fill_test: ok\n";
}
