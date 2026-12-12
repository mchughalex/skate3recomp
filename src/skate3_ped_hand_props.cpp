// Room for what pedestrians hold.
//
// Pedestrians' hand props (coffee cups, phones, newspapers, briefcases, the
// security guard's taser) are living-world dynamic objects, and so are the
// movable street props (bins, cones, newspaper boxes): the living world has 49
// slots for both. The street prop spawner sub_826B9D58 (and its trim
// sub_826BAD98) stop at 49 minus the reserve [world+0xBF8C], while a hand prop
// may use all 49, so only the reserve leaves room for hand props.
//
// The game sets the reserve to 2 from a callback that one game state (vtable
// 82301A50) registers on event 6 (sub_825C5AF8 -> sub_825C5B20 ->
// sub_825C5B78) and back to 0 in sub_825C5EA0. Outside that state it stays 0:
// on a busy street the street props fill all 49 slots right after a load (244
// spawned in the first 15 s of one session) and every hand prop is refused, so
// pedestrians walk with empty hands. It also breaks the taser: a pedestrian
// who draws one attaches "tazr" as a hand prop, and the aiming step
// (sub_82E3ED50) runs only once that prop's action has begun, so with the
// prop refused she lifts her hand, never aims and puts it away after 10 s.
// This raises the reserve to 2 before each spawner pass, which costs at most
// two movable street props nearby.

#include "generated/skate3_init.h"
#include "native/skate3_native_guest_read.h"

#include <cstdint>

#include <rex/cvar.h>

REXCVAR_DEFINE_BOOL(skate3_ped_hand_prop_slots, true, "Skate 3",
                    "Pedestrians: keep 2 of the living world's 49 movable-object "
                    "slots free for what pedestrians hold (coffee, phones, "
                    "newspapers, the taser); busy streets otherwise give all 49 to "
                    "movable street props and pedestrians hold nothing")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace {

constexpr uint32_t kGameObject = 0x830CFD94;           // the game object pointer
constexpr uint32_t kGameWorld = 212;                   // game +212 = the living world
constexpr uint32_t kDynamicObjectReserve = 0xBF8C;     // world: slots kept for hand props
constexpr uint32_t kHandPropReserve = 2;

bool LoadU32(uint8_t* base, uint32_t address, uint32_t& value) {
  if (address < 0x10000 || address > 0xfffffffb ||
      !skate3::native_scene::GuestTryCopy(&value, base + address, sizeof(value))) {
    return false;
  }
  value = __builtin_bswap32(value);
  return true;
}

}  // namespace

// Street prop spawner (r3 = the population manager).
extern "C" REX_FUNC(sub_826B9D58) {
  uint32_t game = 0, world = 0, reserve = 0;
  if (REXCVAR_GET(skate3_ped_hand_prop_slots) && LoadU32(base, kGameObject, game) &&
      LoadU32(base, game + kGameWorld, world) && world >= 0x10000 &&
      LoadU32(base, world + kDynamicObjectReserve, reserve) && reserve < kHandPropReserve) {
    REX_STORE_U32(world + kDynamicObjectReserve, kHandPropReserve);
  }
  __imp__sub_826B9D58(ctx, base);
}
