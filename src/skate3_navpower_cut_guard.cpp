// NavPower runtime cut: guards against a world freeze.
//
// Symptom: the picture stops while sound, the engine and the ImGui overlay run
// on. Guest dumps taken during the freeze show the NavPower worker thread
// spinning inside an obstacle cut (sub_8292A5B0) while it holds the NavPower
// lock, and the main thread waiting on that lock in a pedestrian NavPower query
// (sub_82C460E0).
//
// An obstacle cut carves a character's or object's footprint out of the
// navigation mesh: it builds the new polygons' half-edges in a workspace (list
// [r3+4] linked through +0; edge +12 twin, +20 next, +24 prev, +44 origin
// vertex record, position at +4), gives twin-less edges boundary twins, collapses
// tiny edges, bridges holes to their outer rings and triangulates. Every one of
// those steps walks the half-edges until it is back at its start or reaches a
// twin-less edge, so a cut whose links have gone wrong walks for ever.
//
// Two ways it went wrong were found in the dumps, and each has a repair below:
//  - a cut edge paired with a twin that already belongs to another edge (twin
//    fill, RepairNavCutTwins);
//  - a footprint hole collapsed to two edges that were each other's twin, both
//    freed, while the hole bridge's pair list still named one of them (hole
//    bridge, DropCollapsedNavHoles).
// On top of that, every phase that walks the workspace first checks that its
// walks must end (NavCutPhaseSound); a cut that fails is abandoned through
// NavPower's own failure return, so that obstacle stays uncut and the mesh
// keeps its whole polygons. Both freezes seen so far came from footprints on
// Skate 2 navigation meshes loaded into Skate 3 (Skate 3 Recompiled+), but the
// cut code is the game's own and runs on every map; the checks cost a few
// microseconds per cut on the NavPower worker and nothing on the main thread.

#include "generated/skate3_init.h"
#include "native/skate3_native_guest_read.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>

namespace {

bool GuestU32(uint8_t* base, uint32_t address, uint32_t& value) {
  if (address < 0x10000 || address > 0xfffffffb ||
      !skate3::native_scene::GuestTryCopy(&value, base + address, sizeof(value))) {
    return false;
  }
  value = __builtin_bswap32(value);
  return true;
}

void StoreGuestU32(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(base + address, &value, sizeof(value));
}

}  // namespace

// Twin fill. sub_829401D0 gives every twin-less edge a boundary twin, walking
// around each end vertex (next(twin(x))) to the next twin-less edge. That walk
// ends whenever twins pair both ways and next/prev agree. In one dump the cut of
// a convex 17 m pentagon around a 0.9 m footprint split it along X->P->C and
// slit in one footprint edge P-Q', but paired P->C with X->P's twin P->X
// (already P->X's partner) instead of its reverse C->P: the walk around P
// cycled for ever. Before the fill, a twin that does not point back is
// re-paired with the workspace edge that runs exactly the other way (twin-less
// or itself broken), or cleared to a boundary edge when there is none.
namespace {
bool NavEdgeEnds(uint8_t* base, uint32_t edge, std::array<uint32_t, 6>& ends) {
  uint32_t next = 0, from = 0, to = 0;
  if (!GuestU32(base, edge + 20, next) || !GuestU32(base, edge + 44, from) || next < 0x10000 ||
      !GuestU32(base, next + 44, to))
    return false;
  for (int i = 0; i < 3; ++i)
    if (!GuestU32(base, from + 4 + 4 * i, ends[i]) || !GuestU32(base, to + 4 + 4 * i, ends[3 + i])) return false;
  return true;
}

bool NavSamePoint(const uint32_t* a, const uint32_t* b) {
  for (int i = 0; i < 3; ++i) {
    float x, y;
    std::memcpy(&x, a + i, 4);
    std::memcpy(&y, b + i, 4);
    if (!(std::fabs(x - y) <= 1e-3f)) return false;
  }
  return true;
}

void RepairNavCutTwins(uint8_t* base, uint32_t workspace) {
  std::vector<uint32_t> edges;
  uint32_t edge = 0;
  GuestU32(base, workspace + 4, edge);
  while (edge >= 0x10000 && edges.size() < 65536) {
    edges.push_back(edge);
    if (!GuestU32(base, edge, edge)) break;
  }
  const auto twin_of = [&](uint32_t e) {
    uint32_t t = 0;
    GuestU32(base, e + 12, t);
    return t;
  };
  const auto broken = [&](uint32_t e) {
    const uint32_t t = twin_of(e);
    return t != 0 && twin_of(t) != e;
  };
  static std::atomic<int> logged{0};
  for (const uint32_t e : edges) {
    if (!broken(e)) continue;
    const uint32_t old_twin = twin_of(e);
    std::array<uint32_t, 6> mine{};
    uint32_t partner = 0;
    if (NavEdgeEnds(base, e, mine)) {
      for (const uint32_t r : edges) {
        std::array<uint32_t, 6> theirs{};
        if (r == e || (twin_of(r) != 0 && !broken(r)) || !NavEdgeEnds(base, r, theirs)) continue;
        if (NavSamePoint(theirs.data(), mine.data() + 3) && NavSamePoint(theirs.data() + 3, mine.data())) {
          partner = r;
          break;
        }
      }
    }
    StoreGuestU32(base, e + 12, partner);
    if (partner) StoreGuestU32(base, partner + 12, e);
    if (logged.fetch_add(1) < 16) {
      float p[6];
      std::memcpy(p, mine.data(), sizeof(p));
      REXLOG_WARN("navpower: cut edge {:08X} ({:.2f}, {:.2f}, {:.2f}) -> ({:.2f}, {:.2f}, {:.2f}) had twin {:08X} "
                  "that pairs elsewhere; {} ({} edges in the cut)",
                  e, p[0], p[1], p[2], p[3], p[4], p[5], old_twin,
                  partner ? fmt::format("re-paired with its reverse {:08X}", partner)
                          : std::string("made a boundary edge"),
                  edges.size());
    }
  }
}
}  // namespace

// Termination guard for every phase. Both freezes found were one phase of a
// cut walking the cut's half-edges for ever after the links had gone wrong;
// each repair mends the one way it went wrong. Every walk in the cut follows next (+20), prev
// (+24) or twin (+12) until it is back at its start or reaches a twin-less edge. When next and prev each map the live
// edges (list [r3+4] through +0) one-to-one onto live edges and every twin is a live edge that pairs back, those walks
// are permutations of a finite set (and a twin-less edge's successor is outside the image of next-after-twin), so
// every one of them ends. Each phase that walks the workspace now checks exactly that first. A cut that fails is
// abandoned through NavPower's own failure return 2 (what it does for a cut of more than 5000 edges): the cut frees
// its workspace and that obstacle stays uncut, so the navmesh keeps its whole polygons. The repairs above still run
// first, so the cases they mend keep their cut. The check runs on the NavPower worker (no main-thread cost; a few
// microseconds per cut of a few hundred edges).
namespace {
thread_local bool nav_cut_abandoned = false;
std::atomic<int> nav_cut_abandon_logged{0};
std::atomic<uint32_t> nav_cut_abandon_total{0};

enum : uint32_t { kNavLinks = 1, kNavTwins = 2, kNavAllTwinned = 4 };

bool NavWorkspaceSound(uint8_t* base, uint32_t workspace, uint32_t checks, std::string& why, size_t& count) {
  std::vector<uint32_t> live;
  std::unordered_set<uint32_t> seen;
  uint32_t last = 0, edge = 0;
  GuestU32(base, workspace + 4, edge);
  while (edge != 0) {
    if (!seen.insert(edge).second) {
      // The original's own walks of this list (edge count, free) would never end either: close it where it loops.
      if (last) StoreGuestU32(base, last, 0);
      why = fmt::format("live edge list loops back to {:08X} (closed there)", edge);
      count = live.size();
      return false;
    }
    live.push_back(edge);
    last = edge;
    if (!GuestU32(base, edge, edge)) {
      why = fmt::format("live edge list runs into unreadable {:08X}", last);
      count = live.size();
      return false;
    }
  }
  count = live.size();
  std::sort(live.begin(), live.end());
  const auto is_live = [&](uint32_t e) { return std::binary_search(live.begin(), live.end(), e); };
  std::vector<uint32_t> nexts, prevs;
  if (checks & kNavLinks) {
    nexts.reserve(live.size());
    prevs.reserve(live.size());
  }
  for (const uint32_t e : live) {
    if (checks & kNavLinks) {
      uint32_t next = 0, prev = 0;
      GuestU32(base, e + 20, next);
      GuestU32(base, e + 24, prev);
      if (!is_live(next) || !is_live(prev)) {
        why = fmt::format("edge {:08X} links to next {:08X} / prev {:08X}, not both live edges", e, next, prev);
        return false;
      }
      nexts.push_back(next);
      prevs.push_back(prev);
    }
    if (checks & (kNavTwins | kNavAllTwinned)) {
      uint32_t twin = 0, back = 0;
      GuestU32(base, e + 12, twin);
      if (twin == 0) {
        if (checks & kNavAllTwinned) {
          why = fmt::format("edge {:08X} has no twin after the twin fill", e);
          return false;
        }
        continue;
      }
      if (twin == e || !is_live(twin) || !GuestU32(base, twin + 12, back) || back != e) {
        why = fmt::format("edge {:08X} has twin {:08X} that is not a live edge pairing back (it names {:08X})", e,
                          twin, back);
        return false;
      }
    }
  }
  for (auto* targets : {&nexts, &prevs}) {
    std::sort(targets->begin(), targets->end());
    const auto twice = std::adjacent_find(targets->begin(), targets->end());
    if (twice != targets->end()) {
      why = fmt::format("two edges share the {} edge {:08X}", targets == &nexts ? "next" : "prev", *twice);
      return false;
    }
  }
  return true;
}

// Checks the workspace before a phase; false = the cut is (now) abandoned.
bool NavCutPhaseSound(uint8_t* base, uint32_t workspace, uint32_t checks, const char* phase) {
  if (nav_cut_abandoned) return false;
  std::string why;
  size_t count = 0;
  if (NavWorkspaceSound(base, workspace, checks, why, count)) return true;
  nav_cut_abandoned = true;
  const uint32_t total = nav_cut_abandon_total.fetch_add(1) + 1;
  if (nav_cut_abandon_logged.fetch_add(1) < 16)
    REXLOG_WARN("navpower: cut abandoned before {} ({} live edges): {}; the obstacle stays uncut ({} so far)",
                phase, count, why, total);
  return false;
}
}  // namespace

extern "C" REX_FUNC(sub_8292A5B0) {
  nav_cut_abandoned = false;
  __imp__sub_8292A5B0(ctx, base);
  nav_cut_abandoned = false;
}

extern "C" REX_FUNC(sub_829401D0) {
  RepairNavCutTwins(base, ctx.r3.u32);
  // Its only caller, sub_829404F0, then walks next-after-twin around each new boundary vertex until it is back at
  // the start (82940684..829406F8) over the list it passed at r4 - 16 (count at r4 - 12); an abandoned cut skips
  // that walk by emptying the count.
  const bool from_cut = ctx.lr == 0x82940668;
  if (!NavCutPhaseSound(base, ctx.r3.u32, kNavLinks | kNavTwins, "the twin fill")) {
    if (from_cut) StoreGuestU32(base, ctx.r4.u32 - 12, 0);
    return;
  }
  const uint32_t workspace = ctx.r3.u32, list = ctx.r4.u32;
  __imp__sub_829401D0(ctx, base);
  if (!NavCutPhaseSound(base, workspace, kNavLinks | kNavAllTwinned, "the boundary walk") && from_cut)
    StoreGuestU32(base, list - 12, 0);
}

// The two ways on from the twin fill (sub_8292A5B0 returns their nonzero result after freeing the workspace).
extern "C" REX_FUNC(sub_82941278) {
  if (!NavCutPhaseSound(base, ctx.r3.u32, kNavLinks | kNavTwins, "the edge collapse")) {
    ctx.r3.u64 = 2;
    return;
  }
  __imp__sub_82941278(ctx, base);
}

extern "C" REX_FUNC(sub_82944960) {
  if (!NavCutPhaseSound(base, ctx.r3.u32, kNavLinks | kNavTwins, "the hole merge")) {
    ctx.r3.u64 = 2;
    return;
  }
  __imp__sub_82944960(ctx, base);
}

// Triangulation of the bridged rings: both callers take a nonzero result as a failed cut.
extern "C" REX_FUNC(sub_8294A668) {
  if (nav_cut_abandoned) {
    ctx.r3.u64 = 2;
    return;
  }
  __imp__sub_8294A668(ctx, base);
}

extern "C" REX_FUNC(sub_8294AE20) {
  if (nav_cut_abandoned) {
    ctx.r3.u64 = 2;
    return;
  }
  __imp__sub_8294AE20(ctx, base);
}

// Ring walks the hole merge runs between its bridges (results unused by every caller).
extern "C" REX_FUNC(sub_829446D0) {
  if (nav_cut_abandoned) return;
  __imp__sub_829446D0(ctx, base);
}

// Per-ring setup walk (next until back at the start). The workspace's other user, sub_829361A8 (which rebuilds
// polygons into a workspace through the same twin fill), calls it right before its own way out: more than 127
// polygons (r23) skips the commit and frees the workspace (829364BC). An abandoned rebuild takes that way.
extern "C" REX_FUNC(sub_8293FED8) {
  if (nav_cut_abandoned) {
    if (ctx.lr == 0x82936418) ctx.r23.u64 = 128;
    return;
  }
  __imp__sub_8293FED8(ctx, base);
}

extern "C" REX_FUNC(sub_829361A8) {
  nav_cut_abandoned = false;
  __imp__sub_829361A8(ctx, base);
  nav_cut_abandoned = false;
}

// Hole bridging (the second freeze: the same picture, a different loop).
// Before it triangulates, the cut (sub_82941278) collapses tiny
// edges (sub_8293FC70), first moving any entry of its (outer ring, hole ring) pair list off the edge it removes
// (sub_8293FA40). sub_8293FD68 then bridges each hole to its outer ring, walking both rings (+20 next) until they come
// back to their start edges. A footprint hole that collapses away completely leaves its pair naming a freed edge
// (+68 flag 0x20, off the workspace's live list [r3+4] linked through +0): in the dump a hole near (1339.3, 129.2,
// -762.5) was cut to two edges that were each other's twin; the entry was moved from one to the other and back, both
// were freed, and the walk from the freed start edge circled a freed self-loop for ever while the worker held the
// NavPower lock, so the main thread's ped queries waited behind it. The live workspace was a sound hexagon. A pair
// whose rings are not closed loops of live edges has no hole left to bridge, so it is dropped before the bridge.
namespace {
bool NavLiveRing(uint8_t* base, uint32_t start, const std::vector<uint32_t>& live) {
  uint32_t edge = start;
  for (size_t steps = 0; steps < live.size(); ++steps) {
    if (!std::binary_search(live.begin(), live.end(), edge) || !GuestU32(base, edge + 20, edge)) return false;
    if (edge == start) return true;
  }
  return false;
}

void DropCollapsedNavHoles(uint8_t* base, uint32_t workspace, uint32_t pairs) {
  uint32_t data = 0, count = 0;
  if (!GuestU32(base, pairs, data) || !GuestU32(base, pairs + 4, count) || data < 0x10000 || count == 0 ||
      count > 65536)
    return;
  std::vector<uint32_t> live;
  uint32_t edge = 0;
  GuestU32(base, workspace + 4, edge);
  while (edge >= 0x10000 && live.size() < 65536) {
    live.push_back(edge);
    if (!GuestU32(base, edge, edge)) break;
  }
  std::sort(live.begin(), live.end());
  static std::atomic<int> logged{0};
  uint32_t kept = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t ring[2] = {};
    if (!GuestU32(base, data + 8 * i, ring[0]) || !GuestU32(base, data + 8 * i + 4, ring[1])) return;
    const bool outer_ok = NavLiveRing(base, ring[0], live), hole_ok = NavLiveRing(base, ring[1], live);
    if (outer_ok && hole_ok) {
      if (kept != i) {
        StoreGuestU32(base, data + 8 * kept, ring[0]);
        StoreGuestU32(base, data + 8 * kept + 4, ring[1]);
      }
      ++kept;
      continue;
    }
    if (logged.fetch_add(1) < 16) {
      const uint32_t dead = hole_ok ? ring[0] : ring[1];
      uint32_t vertex = 0, flags = 0;
      std::array<uint32_t, 3> p{};
      GuestU32(base, dead + 68, flags);
      if (GuestU32(base, dead + 8, vertex))
        for (int c = 0; c < 3; ++c) GuestU32(base, vertex + 8 + 4 * c, p[c]);
      float xyz[3];
      std::memcpy(xyz, p.data(), sizeof(xyz));
      REXLOG_WARN("navpower: hole bridge pair {} of {} names {} ring {:08X} (flags {:08X}) near ({:.2f}, {:.2f}, "
                  "{:.2f}) that is no longer a closed loop of live edges (collapsed away); pair dropped "
                  "({} live edges)",
                  i, count, hole_ok ? "outer" : "hole", dead, flags, xyz[0], xyz[1], xyz[2], live.size());
    }
  }
  if (kept != count) StoreGuestU32(base, pairs + 4, kept);
}
}  // namespace

extern "C" REX_FUNC(sub_8293FD68) {
  DropCollapsedNavHoles(base, ctx.r3.u32, ctx.r4.u32);
  // Edge collapse can free edges whose twins are then dropped, so only the ring links are required here; the bridge
  // and the triangulation after it walk next/prev.
  if (!NavCutPhaseSound(base, ctx.r3.u32, kNavLinks, "the hole bridge")) {
    StoreGuestU32(base, ctx.r4.u32 + 4, 0);
    return;
  }
  const uint32_t workspace = ctx.r3.u32;
  __imp__sub_8293FD68(ctx, base);
  NavCutPhaseSound(base, workspace, kNavLinks, "the triangulation");
}
