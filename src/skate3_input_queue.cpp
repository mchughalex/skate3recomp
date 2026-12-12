// Room in the game's input event queues.
//
// Quitting a film goal could crash in sub_8268CB40, the GameInputBroadcaster's
// dispatch (vtable 0x82307960 slot 2, called from the front-end 2D render
// through sub_826656F8): it read its queued events from guest address 0.
//
// The broadcaster (584 bytes, built by sub_8268D6F8) queues event pointers in
// a fixed vector: begin +8, end +12, capacity +16, 128 inline slots at +24,
// lock +544. The crash report showed begin 0, end 0x26C, capacity 0x400: a
// burst of 155 events grew the queue past its 128 slots, the growth's
// allocation returned null, the vector moved to address 0 and the next pushes
// wrote there. Each new broadcaster gets a queue of kBroadcastQueue slots in
// guest memory instead, so it never grows; queue sizes past the game's 128 are
// logged (each one would have needed that growth).

#include "generated/skate3_init.h"
#include "native/skate3_native_guest_read.h"

#include <atomic>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>

REXCVAR_DEFINE_BOOL(skate3_input_queue_room, true, "Skate 3",
                    "Give the game's input event queues room for 1024 events "
                    "(the game has 128, and a burst past that crashed after "
                    "quitting a goal)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace {

constexpr uint32_t kBroadcastQueue = 1024;

bool LoadU32(uint8_t* base, uint32_t address, uint32_t& value) {
  if (address < 0x10000 || address > 0xfffffffb ||
      !skate3::native_scene::GuestTryCopy(&value, base + address, sizeof(value))) {
    return false;
  }
  value = __builtin_bswap32(value);
  return true;
}

void StoreU32(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(base + address, &value, sizeof(value));
}

}  // namespace

// GameInputBroadcaster constructor (r3 = the broadcaster).
extern "C" REX_FUNC(sub_8268D6F8) {
  __imp__sub_8268D6F8(ctx, base);
  const uint32_t broadcaster = ctx.r3.u32;
  if (broadcaster < 0x10000 || !REXCVAR_GET(skate3_input_queue_room)) {
    return;
  }
  uint32_t begin = 0, end = 0, capacity = 0;
  if (!LoadU32(base, broadcaster + 8, begin) || !LoadU32(base, broadcaster + 12, end) ||
      !LoadU32(base, broadcaster + 16, capacity) || begin != broadcaster + 24 ||
      end != begin || capacity != begin + 512) {
    REXLOG_WARN(
        "input-queue: broadcaster {:08X} not in its new state (begin {:08X} end "
        "{:08X} capacity {:08X}); the game's 128 slots kept",
        broadcaster, begin, end, capacity);
    return;
  }
  const uint32_t queue =
      rex::system::kernel_memory()->SystemHeapAlloc(kBroadcastQueue * 4, 16);
  if (!queue) {
    return;
  }
  StoreU32(base, broadcaster + 8, queue);
  StoreU32(base, broadcaster + 12, queue);
  StoreU32(base, broadcaster + 16, queue + kBroadcastQueue * 4);
  static std::atomic<uint32_t> made{0};
  if (made.fetch_add(1) < 8) {
    REXLOG_INFO("input-queue: broadcaster {:08X} queue {:08X}, room for {} events (game: 128)",
                broadcaster, queue, kBroadcastQueue);
  }
}

// The broadcaster's dispatch (r4 = the broadcaster): queue sizes past the
// game's 128, new peaks only.
extern "C" REX_FUNC(sub_8268CB40) {
  uint32_t begin = 0, end = 0;
  if (LoadU32(base, ctx.r4.u32 + 8, begin) && LoadU32(base, ctx.r4.u32 + 12, end) &&
      end > begin) {
    static std::atomic<uint32_t> peak{128};
    const uint32_t queued = (end - begin) / 4;
    uint32_t seen = peak.load();
    while (queued > seen && !peak.compare_exchange_weak(seen, queued)) {
    }
    if (queued > seen) {
      REXLOG_WARN("input-queue: {} events queued on broadcaster {:08X} (the game holds 128)",
                  queued, ctx.r4.u32);
    }
  }
  __imp__sub_8268CB40(ctx, base);
}
