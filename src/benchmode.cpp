// Engine side of the dedicated server benchmark mode (benchmode.h, issue #46). Main thread only.
#include "benchmode.h"

#include <cstring>
#include <mutex>

#include "activity.h"
#include "agent.h"
#include "layout.h"
#include "log.h"
#include "platform/platform.h"

namespace benchmode {

using nlohmann::json;

namespace {

using CreateInterfaceFn = void *(*)(const char *, int *);
using SetBenchFn = void (*)(void *self, bool on);
using SetIntFn = void (*)(void *convar, int value);

constexpr Abi kAbi =
#ifdef _WIN32
    Abi::Win64;
#else
    Abi::SysV64;
#endif

struct Resolved {
    bool done = false;     // resolution attempted (once per process: the engine and its globals live as long as the process)
    bool ok = false;
    std::string reason;    // when !ok
    void *engine = nullptr;
    SetBenchFn set_bench = nullptr;
    const volatile uint8_t *flag = nullptr;
    void *convar = nullptr;
    SetIntFn set_int = nullptr;
};

std::mutex g_mu;
Resolved g_r;
bool g_on = false;
bool g_stressbots_reset = false;
// Issue #49: the rest. g_on is what was asked for; the engine's flag is g_on && !g_asleep.
bool g_asleep = false;
double g_rest_after_s = activity::kDefaultRestS;
uint64_t g_rests = 0;
std::string g_refused;  // set when a later check (the Lua speed check) turned the mode off for good

void *read_ptr(const void *at) {
    void *p = nullptr;
    return plat::safe_read(at, &p, sizeof p) ? p : nullptr;
}

std::string read_cstr(const void *at, size_t max = 32) {
    std::string s;
    const char *p = static_cast<const char *>(at);
    for (size_t i = 0; i < max; ++i) {
        char ch = 0;
        if (!plat::safe_read(p + i, &ch, 1)) return "";
        if (!ch) return s;
        s.push_back(ch);
    }
    return "";
}

Resolved resolve() {
    Resolved r;
    r.done = true;
    if (agent::config().mode != agent::Mode::Dedicated) {
        r.reason = "dedicated servers only (a game client runs its own frame loop)";
        return r;
    }
    void *mod = plat::find_loaded_module(plat::engine_names());
    auto ci = reinterpret_cast<CreateInterfaceFn>(mod ? plat::find_symbol(mod, "CreateInterface") : nullptr);
    int rc = 0;
    r.engine = ci ? ci("VEngineServer021", &rc) : nullptr;
    if (!r.engine) {
        r.reason = "VEngineServer021 not found in the engine";
        return r;
    }
    void **vt = static_cast<void **>(read_ptr(r.engine));
    void *fn = vt ? read_ptr(&vt[kSlot]) : nullptr;
    if (!fn) {
        r.reason = "slot " + std::to_string(kSlot) + " of VEngineServer021 is not readable";
        return r;
    }
    // Check 1: the shape.
    Shape s = decide(layout::code_at(fn, 64), kAbi);
    if (!s.ok) {
        r.reason = "slot " + std::to_string(kSlot) + " is not SetDedicatedServerBenchmarkMode in this engine build (" + s.why + ")";
        return r;
    }
    const char *base = static_cast<const char *>(fn);
    const void *flag = base + s.flag_rel;
    if (s.flag_indirect) flag = read_ptr(flag);
    void *convar = const_cast<char *>(base + s.convar_rel);
    if (s.convar_indirect) convar = read_ptr(convar);
    if (!flag || !convar) {
        r.reason = "the globals slot " + std::to_string(kSlot) + " refers to are not readable";
        return r;
    }
    uint8_t now = 0;
    if (!plat::safe_read(flag, &now, 1) || now > 1) {
        r.reason = "the flag slot " + std::to_string(kSlot) + " writes does not hold a bool";
        return r;
    }
    // Check 2: the independent witness, the ConVar's own name.
    std::string name = read_cstr(read_ptr(static_cast<const char *>(convar) + name_offset(kAbi)));
    if (name != "sv_stressbots") {
        r.reason = "the ConVar slot " + std::to_string(kSlot) + " sets is not sv_stressbots (read \"" + name + "\")";
        return r;
    }
    r.ok = true;
    r.set_bench = reinterpret_cast<SetBenchFn>(fn);
    r.flag = static_cast<const volatile uint8_t *>(flag);
    r.convar = convar;
    r.set_int = reinterpret_cast<SetIntFn>(const_cast<char *>(base + s.setter_rel));
    return r;
}

const Resolved &resolved() {
    if (!g_r.done) g_r = resolve();
    return g_r;
}

json refusal(const std::string &why) { return json{{"ok", false}, {"error", "bench_mode_unavailable"}, {"reason", why}}; }

}  // namespace

bool requested_on_command_line() { return agent::config().bench_requested; }

json status() {
    std::lock_guard<std::mutex> lk(g_mu);
    const Resolved &r = resolved();
    json out{{"supported", r.ok && g_refused.empty()}, {"on", g_on}, {"slot", kSlot}};
    if (!r.ok) out["reason"] = r.reason;
    else if (!g_refused.empty()) out["reason"] = g_refused;
    if (g_on) {
        out["stressbots_reset"] = g_stressbots_reset;
        out["resting"] = g_asleep;
        out["rest_after_s"] = g_rest_after_s;
        out["rests"] = g_rests;
    }
    return out;
}

json set(bool on, bool keep_stressbots) {
    std::lock_guard<std::mutex> lk(g_mu);
    const Resolved &r = resolved();
    if (!r.ok) return refusal(r.reason);
    if (on && !g_refused.empty()) return refusal(g_refused);
    activity::touch();
    g_asleep = false;
    r.set_bench(r.engine, on);
    // Check 3: the call did what the code says.
    uint8_t now = *r.flag;
    if (now != (on ? 1 : 0)) {
        g_refused = "the benchmark flag read " + std::to_string(now) + " after the call (expected " + (on ? "1" : "0") + ")";
        if (now) r.set_bench(r.engine, false);
        g_on = false;
        logx::warn("benchmark mode refused: %s", g_refused.c_str());
        return refusal(g_refused);
    }
    g_on = on;
    g_stressbots_reset = false;
    if (on && !keep_stressbots) {
        r.set_int(r.convar, 0);
        g_stressbots_reset = true;
    }
    logx::info("dedicated server benchmark mode %s", on ? "on" : "off");
    return json{{"ok", true}, {"on", on}, {"stressbots_reset", g_stressbots_reset}};
}

void set_rest_after(double s) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_rest_after_s = activity::floor_rest_s(s);
}

void rest_frame(bool busy, const std::function<bool()> &stressbots_set) {
    if (busy) activity::touch();  // the quiet time counts from the end of the last job
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_on || !g_r.ok) return;
    switch (activity::decide_rest(g_on, g_asleep, g_rest_after_s, activity::idle_s(), busy)) {
        case activity::Rest::Keep: return;
        case activity::Rest::Sleep:
            g_r.set_bench(g_r.engine, false);
            g_asleep = true;
            ++g_rests;
            return;
        case activity::Rest::Wake: {
            const bool stressbots = stressbots_set();  // as it is now, whoever set it: a rest changes nothing a test can see
            g_r.set_bench(g_r.engine, true);           // the engine turns sv_stressbots on with it
            if (!stressbots) g_r.set_int(g_r.convar, 0);
            g_asleep = false;
            return;
        }
    }
}

void refuse_after_check(const std::string &why) {
    std::lock_guard<std::mutex> lk(g_mu);
    const Resolved &r = resolved();
    g_refused = why;
    if (r.ok && g_on) r.set_bench(r.engine, false);
    g_on = g_asleep = false;
    logx::warn("benchmark mode turned off: %s", why.c_str());
}

}  // namespace benchmode
