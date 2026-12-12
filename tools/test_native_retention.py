"""Exercise the off-screen retention policy (src/native/skate3_native_retention.h) without the game.

The native frame renders the smoothed camera, ~42 ms behind the game's. Static items the game stops
drawing are kept or dropped by this policy: frustum-culled ones stay for the time-to-live; ones the game
hid inside its own view (occlusion volumes, screen-size test) stay until the rendered camera reaches the
frame without them (the edge flash on fast turns); moved and replaced (LOD) ones drop at once.
Usage (repository root): python tools/test_native_retention.py
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

FIXTURE = r'''
#include <cassert>
#include <cstdio>
#include "native/skate3_native_retention.h"
using namespace skate3::native_scene;

static RetainShape At(uint32_t mesh, float x, float y, float z, float half) {
  const float lo[3] = {-half, -half, -half}, hi[3] = {half, half, half};
  const float world[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1};
  return RetainShape::FromBounds(mesh, lo, hi, world);
}

static RetainVerdict Decide(RetainFacts f, const RetainShape& s, const std::vector<RetainShape>& arrivals) {
  int64_t budget = 200000;
  return DecideRetained(f, [&] { return RetainMoved(s, arrivals); },
                        [&] { return RetainReplaced(s, arrivals, budget); });
}

int main() {
  // Shape: centre from mesh-local bounds through a scaled, translated world.
  {
    const float lo[3] = {0, 0, 0}, hi[3] = {2, 2, 2};
    const float world[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 2, 0, 10, 0, 0, 1};
    const RetainShape s = RetainShape::FromBounds(7, lo, hi, world);
    assert(s.c[0] == 12.0f && s.c[1] == 2.0f && s.c[2] == 2.0f);
    assert(s.r > 3.46f && s.r < 3.47f);  // sqrt(3) * 2
  }
  const RetainShape wall = At(100, 0, 0, 0, 2.0f);  // radius ~3.46 m
  RetainFacts hidden;
  hidden.first_missing = true;
  hidden.frames_missing = 1;
  hidden.in_guest_view = true;
  hidden.retimed = true;
  hidden.play = 10.000;
  hidden.gone_tick = 10.040;  // the rendered camera is 40 ms before the frame without it

  // Hidden by the game inside its own view (occlusion / size test): kept until the rendered camera
  // reaches that frame, then dropped; never longer than the cap.
  assert(Decide(hidden, wall, {}) == RetainVerdict::kKeep);
  RetainFacts later = hidden;
  later.first_missing = false;
  later.frames_missing = 2;
  later.play = 10.039;
  assert(Decide(later, wall, {}) == RetainVerdict::kKeep);
  later.play = 10.040;
  assert(Decide(later, wall, {}) == RetainVerdict::kHiddenCaughtUp);
  later.play = 10.0;
  later.frames_missing = kRetimeMaxFrames + 1;
  assert(Decide(later, wall, {}) == RetainVerdict::kHiddenCap);
  RetainFacts off = hidden;
  off.retimed = false;  // retimed drop off or camera not smoothed: the pre-367 drop
  assert(Decide(off, wall, {}) == RetainVerdict::kHiddenUnretimed);

  // LOD switch: a different mesh of a similar size over the same spot replaces it at once.
  std::vector<RetainShape> lod = {At(101, 0.2f, 0, 0, 1.8f)};
  SortRetainArrivals(lod);
  assert(Decide(hidden, wall, lod) == RetainVerdict::kReplaced);
  // A much smaller or much larger mesh nearby, or a similar one far away, is not a replacement.
  std::vector<RetainShape> other = {At(102, 0.2f, 0, 0, 0.5f), At(103, 0, 0, 0, 6.0f), At(104, 5, 0, 0, 2.0f)};
  SortRetainArrivals(other);
  assert(Decide(hidden, wall, other) == RetainVerdict::kKeep);
  // Out of scan budget: counts as replaced (the pre-367 drop), never kept by mistake.
  {
    int64_t budget = 0;
    assert(RetainReplaced(wall, other, budget));
  }

  // Moving rigid item (a watch, a prop): the same mesh re-submitted within 1 m under a new key. Its old
  // copy drops at once, also outside the game's view where the frustum rule used to keep it.
  const RetainShape watch = At(200, 1.0f, 1.0f, 1.0f, 0.05f);
  std::vector<RetainShape> moved = {At(300, 9, 9, 9, 1), At(200, 1.1f, 1.05f, 1.0f, 0.05f)};
  SortRetainArrivals(moved);
  assert(RetainMoved(watch, moved));
  assert(Decide(hidden, watch, moved) == RetainVerdict::kMoved);
  RetainFacts edge;
  edge.first_missing = true;
  edge.frames_missing = 1;
  edge.in_guest_view = false;
  assert(Decide(edge, watch, moved) == RetainVerdict::kMoved);
  // Only on the first frame without it (the new key arrives then).
  RetainFacts edge_later = edge;
  edge_later.first_missing = false;
  edge_later.frames_missing = 2;
  assert(Decide(edge_later, watch, moved) == RetainVerdict::kKeep);
  // An instance of the same mesh 2 m away is a sibling, not the item moving.
  std::vector<RetainShape> sibling = {At(200, 3.0f, 1.0f, 1.0f, 0.05f)};
  assert(!RetainMoved(watch, sibling));

  // Frustum-culled (outside the game's view): kept for the time-to-live whatever the camera clock.
  RetainFacts culled = edge;
  culled.first_missing = false;
  culled.frames_missing = kRetainTtlFrames;
  culled.play = 99.0;
  culled.gone_tick = 1.0;
  assert(Decide(culled, wall, lod) == RetainVerdict::kKeep);
  culled.frames_missing = kRetainTtlFrames + 1;
  assert(Decide(culled, wall, lod) == RetainVerdict::kExpired);
  std::puts("PASS hidden-in-view kept until the rendered camera catches up (cap, off switch), LOD "
            "replacement, scan budget, moved items and their edge copies, siblings, frustum time-to-live");
}
'''


class NativeRetention(unittest.TestCase):
    def test_retention_policy(self):
        compiler = (os.environ.get('CXX') or shutil.which('clang++-20')
                    or shutil.which('clang++') or shutil.which('c++'))
        self.assertIsNotNone(compiler, 'A C++ compiler is required for the retention fixture')
        with tempfile.TemporaryDirectory(prefix='skate3_retention_') as tmp:
            work = Path(tmp)
            source = work / 'retention.cpp'
            source.write_text(FIXTURE)
            binary = work / ('retention.exe' if os.name == 'nt' else 'retention')
            subprocess.run([compiler, '-std=c++20', '-O2', '-I', str(ROOT / 'src'), str(source), '-o',
                            str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            print(result.stdout.strip())


if __name__ == '__main__':
    unittest.main()
