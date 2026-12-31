#include "native/hud_anchor.h"

#undef NDEBUG
#include <cassert>
#include <iostream>

using namespace skate3::native_scene;

static HudBounds B(float x0, float y0, float x1, float y1) { return {x0, y0, x1, y1, true}; }

int main() {
  constexpr auto L = HudAnchor::kLeft, C = HudAnchor::kCenter, R = HudAnchor::kRight;
  // Measured bounds: the game's 1280x720 ortho with an element translation.
  float c[36] = {2.0f / 1280, 0, 0, -1, 0, -2.0f / 720, 0, 1, 0, 0, 1, 0, 0, 0, 0, 1,
                 1, 0, 0, 100, 0, 1, 0, 50, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1};
  uint8_t v[84] = {};
  const float p[3][4] = {{0, 0, 0, 1}, {200, 0, 0, 1}, {0, 30, 0, 1}};
  for (int i = 0; i < 3; ++i) {
    std::memcpy(v + i * 28, p[i], 16);
    v[i * 28 + 27] = 255;
  }
  HudBounds m = MeasureHudDraw(v, 3, c);
  assert(m.movable && std::fabs(m.x0 - 100) < .01f && std::fabs(m.x1 - 300) < .01f &&
         std::fabs(m.y0 - 50) < .01f && std::fabs(m.y1 - 80) < .01f);
  c[14] = 1;  // perspective marker
  assert(!MeasureHudDraw(v, 3, c).movable);
  c[14] = 0;
  c[35] = 0;  // invisible
  assert(!MeasureHudDraw(v, 3, c).movable);

  // Corners, a centered prompt, a full-screen tint, an in-world marker.
  HudBounds marker = B(50, 300, 90, 340);
  marker.movable = false;
  auto a = AssignHudAnchors({B(0, 0, 1280, 720), B(64, 560, 220, 680), B(1000, 600, 1210, 650),
                             B(440, 600, 840, 660), marker});
  assert((a == std::vector<HudAnchor>{C, L, R, C, C}));
  // Panel, icon and text move as one, also when the text alone looks centered.
  a = AssignHudAnchors({B(60, 40, 700, 120), B(70, 50, 130, 110), B(560, 60, 690, 100)});
  assert((a == std::vector<HudAnchor>{L, L, L}));
  // The corners of a centered dialog do not get pulled off it.
  a = AssignHudAnchors({B(200, 100, 1080, 600), B(210, 110, 300, 150), B(980, 560, 1070, 590)});
  assert((a == std::vector<HudAnchor>{C, C, C}));
  // A line growing from one edge keeps its side.
  for (float x1 = 100; x1 < 1000; x1 += 25) {
    assert(AnchorForSpan(60, x1) == L && AnchorForSpan(1280 - x1, 1220) == R);
  }
  assert(AnchorForSpan(0, 1280) == C && AnchorForSpan(600, 680) == C);
  // Parked off-screen.
  a = AssignHudAnchors({B(-300, 0, -10, 50), B(1290, 0, 1500, 50)});
  assert((a == std::vector<HudAnchor>{L, R}));
  assert(AssignHudAnchors({}).empty());

  // From a play session: a centered panel opening 17 px from the clock.
  const HudBounds clock = B(74, 514, 254, 694), panel = B(271, 152, 1001, 566);
  assert((AssignHudAnchors({clock, panel}) == std::vector<HudAnchor>{L, C}));
  // The same panel as a cap/middle/cap strip.
  a = AssignHudAnchors({clock, B(271, 152, 303, 566), B(303, 152, 969, 566), B(969, 152, 1001, 566)});
  assert((a == std::vector<HudAnchor>{L, C, C, C}));

  // A shape sweeping over resting HUD leaves it and its moving needle alone.
  constexpr int64_t ms = 1'000'000;
  const HudBounds map = B(1063, 46, 1191, 174), shape = B(100, 60, 1180, 600);
  HudAnchorTracker t;
  for (int f = 0; f < 200; ++f) {
    const float w = float(f % 30);
    const auto r = t.Update({map, B(1100 + w, 90, 1120 + w, 130)}, f * 16 * ms);
    assert(r[0] == R && r[1] == R);
  }
  for (int f = 200; f < 400; ++f) {
    const float w = float(f % 30);
    const auto r = t.Update({map, B(1100 + w, 90, 1120 + w, 130), shape}, f * 16 * ms);
    assert(r[0] == R && r[1] == R && r[2] == C);
  }
  // A popup opens: the HUD behind it stays, the popup's own parts are centered
  // and leave no history behind.
  for (int f = 400; f < 600; ++f) {
    const auto r = t.Update({map, B(60, 100, 90, 130)}, f * 16 * ms, false);
    assert(r[0] == R && r[1] == C);
  }
  assert(t.Update({map, B(60, 100, 90, 130)}, 600 * 16 * ms)[1] == L);
  // Once gone for a while it is placed afresh.
  assert(t.Update({map, shape}, 10'000 * ms)[0] == C);
  // A wrong first guess is corrected after the debounce.
  t.Reset();
  assert(t.Update({B(271, 152, 303, 566)}, 0)[0] == L);
  std::vector<HudAnchor> r;
  for (int f = 1; f < 60; ++f) {
    r = t.Update({B(271, 152, 303, 566), B(303, 152, 1001, 566)}, f * 16 * ms);
  }
  assert(r[0] == C && r[1] == C);
  std::cout << "hud_anchor_test: ok\n";
}
