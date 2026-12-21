// Dedicated server benchmark mode (issue #46): IVEngineServer::SetDedicatedServerBenchmarkMode(bool) makes the engine run
// exactly one tick per frame and stops the dedicated server's frame limiter from waiting for real time, so the server runs
// as fast as the CPU allows (15-50x measured) while every per-tick budget, NextBot updates included, keeps its normal value
// per game second. No launch option, command or convar sets it: the module calls the interface slot, after checking it.
//
// Safety (docs/REVERSE.md, "Dedicated server benchmark mode"): the slot is called only when
//   1. the code behind it has the expected SHAPE: the bool argument stored to a global, tested, and when true a tail call
//      `ConVar::SetValue(sv_stressbots, 1)` (the engine turns bot snapshots on with it);
//   2. an independent witness agrees: the ConVar that code passes is named "sv_stressbots" (ConCommandBase::m_pszName);
//   3. the call has the expected effect: the global it stores reads back as the value given.
// The Lua side then checks the speed (one tick per frame, game time faster than real time) and turns the mode off if not.
// Any mismatch turns off this feature only, with a reason in `status.bench_mode`. The module then sets sv_stressbots back
// to 0 through the same ConVar::SetValue the engine used (unless asked to keep it): bot snapshots cost CPU and change tests.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace benchmode {

// IVEngineServer::SetDedicatedServerBenchmarkMode in "VEngineServer021" (Garry's Mod 2026.04.29, x86-64 Windows and Linux,
// found through the RTTI of CVEngineServer; the same index as the public SDK's VEngineServer023).
constexpr int kSlot = 107;
enum class Abi { Win64, SysV64 };

// Where ConCommandBase::m_pszName (the witness of check 2) is, from the ConVar pointer the code passes to the setter. The name
// is at +0x18 of the object (vtable, m_pNext, m_bRegistered, then the name). Linux passes the object itself; MSVC passes the
// IConVar base (ConVar = ConCommandBase (0x30 bytes) + IConVar, and SetValue overrides an IConVar method), so the object
// starts 0x30 bytes before it: seen in the engine's static constructor of sv_stressbots (lea rcx,[obj]) against slot 107's
// lea rcx,[obj+0x30].
constexpr int64_t name_offset(Abi abi) { return abi == Abi::Win64 ? 0x18 - 0x30 : 0x18; }

// What the code behind the slot does, as offsets from the start of the function (a RIP-relative target).
struct Shape {
    bool ok = false;
    std::string why;           // when !ok: what did not match
    int64_t flag_rel = 0;      // the global the argument is stored to (SysV: the GOT entry holding its address)
    bool flag_indirect = false;
    int64_t convar_rel = 0;    // the ConVar passed to the setter (SysV: the GOT entry holding its address)
    bool convar_indirect = false;
    int64_t setter_rel = 0;    // the setter it tail-calls: ConVar::SetValue(int)
};

// Pure: the shape of the function's code (at least the first 48 bytes).
Shape decide(const std::vector<uint8_t> &code, Abi abi);

// Engine side, main thread only. Dedicated servers only: elsewhere `supported` is false.
// {supported, on, reason?, slot, stressbots_reset?}
nlohmann::json status();
// Turns the mode on or off. {ok, on, ...} or {ok:false, error, reason}. keep_stressbots leaves sv_stressbots at 1 when turning on.
nlohmann::json set(bool on, bool keep_stressbots);
// Issue #49: the engine side of the rest (activity.h). In benchmark mode a server uses a whole core even when nobody asks anything of
// it: after `s` seconds without activity the flag is turned off (the server runs at normal speed: a few % of a core, timers go on) and
// the next call or job turns it on again before it runs. `on` stays true meanwhile. 0 = never rests.
void set_rest_after(double s);
// Once per frame, before the jobs and the calls of that frame. busy: a call or a job is in progress.
// stressbots_set: is sv_stressbots on right now? Asked only at a wake-up: the engine turns it on with the mode, so the wake-up puts
// back the value it had.
void rest_frame(bool busy, const std::function<bool()> &stressbots_set);
// The Lua side's speed check failed: turn the mode off and remember why (status.bench_mode.reason).
void refuse_after_check(const std::string &why);
// True when the dedicated server was started with -mcp_bench.
bool requested_on_command_line();

}  // namespace benchmode
