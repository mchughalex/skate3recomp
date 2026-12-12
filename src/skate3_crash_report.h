#pragma once

// Guest crash report: an unhandled-exception filter that writes
// logs/crash_guest_<tick>.txt (the fault, host and guest registers, the guest
// call chain and the guest memory around them) before the normal crash
// handling. Windows only; a no-op elsewhere. Call once from OnPostSetup.
namespace skate3::crash_report {
void Install();
}  // namespace skate3::crash_report
