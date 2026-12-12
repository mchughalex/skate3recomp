// Guest crash report (Windows).
//
// A crash in recompiled code leaves a minidump with no guest memory in it, so
// the guest side of the crash (which object, which guest function and caller)
// is lost. This unhandled-exception filter writes logs/crash_guest_<tick>.txt
// next to the executable first: the exception and host registers, the
// crashing guest thread's registers and call chain (back chain from r1, saved
// lr at caller sp - 8), and the guest memory around the fault and around every
// register that points into guest memory. It then hands the exception to the
// previous filter, so the minidump and the normal crash handling are unchanged.
// No cost until a crash.

#include "skate3_crash_report.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/thread_state.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#endif

namespace skate3::crash_report {
#if defined(_WIN32)
namespace {
LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = nullptr;
uint8_t* g_crash_base = nullptr;

bool HostReadable(const void* p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  const auto end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
  return reinterpret_cast<uintptr_t>(p) + n <= end;
}

bool GuestWord(uint32_t address, uint32_t& value) {
  const uint8_t* p = g_crash_base + address;
  if (!HostReadable(p, 4)) return false;
  value = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
  return true;
}

bool IsGuest(uint64_t host) {
  const auto b = reinterpret_cast<uint64_t>(g_crash_base);
  return g_crash_base && host >= b && host < b + 0x100000000ull;
}

void DumpGuest(FILE* f, const char* what, uint32_t address, int before, int after) {
  const uint32_t start = (address - uint32_t(before)) & ~15u;
  fprintf(f, "-- %s: guest %08X (%08X..%08X)\n", what, address, start, address + uint32_t(after));
  for (uint32_t line = start; line < address + uint32_t(after); line += 16) {
    const uint8_t* p = g_crash_base + line;
    if (!HostReadable(p, 16)) {
      fprintf(f, "%08X  (unreadable)\n", line);
      continue;
    }
    fprintf(f, "%08X ", line);
    for (int i = 0; i < 16; i += 4) fprintf(f, " %02X%02X%02X%02X", p[i], p[i + 1], p[i + 2], p[i + 3]);
    fprintf(f, "  ");
    for (int i = 0; i < 16; ++i) fputc(p[i] >= 32 && p[i] < 127 ? p[i] : '.', f);
    fputc('\n', f);
  }
}

void WriteCrashReport(EXCEPTION_POINTERS* info) {
  if (!g_crash_base) {
    auto* state = rex::system::kernel_state();
    if (state && state->memory()) g_crash_base = state->memory()->virtual_membase();
  }
  wchar_t exe[MAX_PATH] = {};
  if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
  std::wstring dir(exe);
  dir.resize(dir.find_last_of(L"\\/") + 1);
  wchar_t name[64];
  swprintf(name, 64, L"logs\\crash_guest_%llu.txt", static_cast<unsigned long long>(GetTickCount64()));
  FILE* f = _wfopen((dir + name).c_str(), L"w");
  if (!f) return;
  const EXCEPTION_RECORD* rec = info->ExceptionRecord;
  const CONTEXT* c = info->ContextRecord;
  const auto exe_base = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
  fprintf(f, "Skate 3 guest crash report (src/skate3_crash_report.cpp). Code %08lX at host %016llX (skate3.exe image "
             "address %016llX for llvm-symbolizer), thread %lu\n",
          rec->ExceptionCode, reinterpret_cast<unsigned long long>(rec->ExceptionAddress),
          static_cast<unsigned long long>(reinterpret_cast<uint64_t>(rec->ExceptionAddress) - exe_base +
                                          0x140000000ull),
          GetCurrentThreadId());
  uint64_t fault = 0;
  if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2) {
    fault = rec->ExceptionInformation[1];
    fprintf(f, "%s of %016llX%s\n", rec->ExceptionInformation[0] == 1 ? "write" : "read",
            static_cast<unsigned long long>(fault), IsGuest(fault) ? " (guest memory)" : "");
  }
  const std::pair<const char*, uint64_t> host[] = {
      {"rax", c->Rax}, {"rbx", c->Rbx}, {"rcx", c->Rcx}, {"rdx", c->Rdx}, {"rsi", c->Rsi}, {"rdi", c->Rdi},
      {"rbp", c->Rbp}, {"rsp", c->Rsp}, {"r8", c->R8},   {"r9", c->R9},   {"r10", c->R10}, {"r11", c->R11},
      {"r12", c->R12}, {"r13", c->R13}, {"r14", c->R14}, {"r15", c->R15}};
  for (const auto& [n, v] : host)
    fprintf(f, "  %-3s %016llX%s\n", n, static_cast<unsigned long long>(v), IsGuest(v) ? "  guest" : "");
  if (!g_crash_base) {
    fclose(f);
    return;
  }
  std::vector<std::pair<std::string, uint32_t>> dumps;
  if (IsGuest(fault))
    dumps.emplace_back("fault address", uint32_t(fault - reinterpret_cast<uint64_t>(g_crash_base)));
  for (const auto& [n, v] : host)
    if (IsGuest(v)) dumps.emplace_back(std::string("host ") + n, uint32_t(v - reinterpret_cast<uint64_t>(g_crash_base)));
  auto* ts = rex::runtime::ThreadState::Get();
  const PPCContext* ctx = ts ? ts->context() : nullptr;
  if (ctx && HostReadable(ctx, sizeof(PPCContext))) {
    const uint32_t r[32] = {ctx->r0.u32,  ctx->r1.u32,  ctx->r2.u32,  ctx->r3.u32,  ctx->r4.u32,  ctx->r5.u32,
                            ctx->r6.u32,  ctx->r7.u32,  ctx->r8.u32,  ctx->r9.u32,  ctx->r10.u32, ctx->r11.u32,
                            ctx->r12.u32, ctx->r13.u32, ctx->r14.u32, ctx->r15.u32, ctx->r16.u32, ctx->r17.u32,
                            ctx->r18.u32, ctx->r19.u32, ctx->r20.u32, ctx->r21.u32, ctx->r22.u32, ctx->r23.u32,
                            ctx->r24.u32, ctx->r25.u32, ctx->r26.u32, ctx->r27.u32, ctx->r28.u32, ctx->r29.u32,
                            ctx->r30.u32, ctx->r31.u32};
    fprintf(f, "guest thread %u: lr %08X ctr %08X\n", rex::runtime::ThreadState::GetThreadID(), uint32_t(ctx->lr),
            ctx->ctr.u32);
    for (int i = 0; i < 32; ++i) {
      const uint32_t v = r[i];
      fprintf(f, "  r%-2d %08X%s", i, v, i % 4 == 3 ? "\n" : "");
      if (i >= 3 && v >= 0x40000000u && v < 0xA0000000u) dumps.emplace_back("guest r" + std::to_string(i), v);
    }
    fprintf(f, "guest call chain (lr, then saved lr per frame from r1's back chain):\n  %08X\n",
            uint32_t(ctx->lr));
    uint32_t sp = ctx->r1.u32;
    for (int frame = 0; frame < 48 && sp >= 0x10000; ++frame) {
      uint32_t caller_sp = 0, saved_lr = 0;
      if (!GuestWord(sp, caller_sp) || caller_sp <= sp || caller_sp - sp > 0x100000) break;
      if (GuestWord(caller_sp - 8, saved_lr)) fprintf(f, "  %08X  (frame sp %08X)\n", saved_lr, caller_sp);
      sp = caller_sp;
    }
  } else {
    fprintf(f, "no guest thread state on this thread\n");
  }
  for (size_t i = 0; i < dumps.size() && i < 40; ++i)
    DumpGuest(f, dumps[i].first.c_str(), dumps[i].second, i == 0 && IsGuest(fault) ? 512 : 64,
              i == 0 && IsGuest(fault) ? 512 : 192);
  fclose(f);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info) {
  static std::atomic<bool> written{false};
  if (!written.exchange(true)) WriteCrashReport(info);
  return g_previous_filter ? g_previous_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void Install() {
  static std::atomic<bool> installed{false};
  if (installed.exchange(true)) return;
  g_previous_filter = SetUnhandledExceptionFilter(CrashFilter);
}
#else
void Install() {}
#endif
}  // namespace skate3::crash_report
