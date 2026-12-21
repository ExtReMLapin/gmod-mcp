#include "agent.h"

#include "activity.h"

#include <embedded_lua.h>

#include <chrono>
#include <map>
#include <mutex>

#include "benchmode.h"
#include "console.h"
#include "events.h"
#include "installer.h"
#include "coordinator.h"
#include "jobs.h"
#include "launch_opts.h"
#include "loadflag.h"
#include "log.h"
#include "luaapi.h"
#include "netaddr.h"
#include "platform/platform.h"
#include "realms.h"
#include "lua_mount.h"
#include "util.h"

using nlohmann::json;

namespace agent {

static Config g_cfg;
static lua_State *g_host = nullptr;
static int g_host_realm = realms::MENU;

static std::atomic<uint64_t> g_gen[realms::COUNT];
static std::atomic<bool> g_present[realms::COUNT];
static std::atomic<bool> g_injected[realms::COUNT];
static double g_inject_retry_at[realms::COUNT] = {0, 0, 0};
static std::atomic<uint64_t> g_ready_gen[realms::COUNT];  // generation for which the realm is "ready"
static bool g_was_present[realms::COUNT] = {false, false, false};
static uint64_t g_map_loaded_key = 0;
static bool g_menu_ready_sent = false;
static std::mutex g_map_mu;
static std::string g_map;

// FP7137 (issue #7): "a map is loading", sent with every heartbeat so the bridge can hold a launch back while any game
// loads a map, whatever started it. See loadflag.h and docs/FP7137.md.
static std::mutex g_loading_mu;  // FP7137
static loadflag::Tracker g_loading;  // FP7137
static double mono_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }  // FP7137
static void loading_set(loadflag::Tracker::Source src, bool on, bool restart = false) {  // FP7137
    bool changed;  // FP7137
    {  // FP7137
        std::lock_guard<std::mutex> lk(g_loading_mu);  // FP7137
        changed = g_loading.set(src, on, mono_s(), restart);  // FP7137
    }  // FP7137
    if (changed) coordinator::wake();  // FP7137: tell the coordinator now, not at the next heartbeat (2 s)
}  // FP7137
// Issue #8: tells the tracker whether a server Lua state exists (every frame): a server state that opened and closed between
// two pump runs (`map x` then `disconnect`) is otherwise never seen to end, and the flag stayed on for minutes.
static void loading_note_server_state(bool present) {
    bool changed;
    {
        std::lock_guard<std::mutex> lk(g_loading_mu);
        changed = g_loading.note_server_state(present, mono_s());
    }
    if (changed) coordinator::wake();
}
// Issue #8 (live check I-C1): what is going on behind the menu's loading screen, fed with every menu poll (see loadflag.h).
static void loading_note_menu_context(bool engaged) {
    bool changed;
    {
        std::lock_guard<std::mutex> lk(g_loading_mu);
        changed = g_loading.note_menu_context(engaged, mono_s());
    }
    if (changed) coordinator::wake();
}
bool map_loading_stuck() {
    std::lock_guard<std::mutex> lk(g_loading_mu);
    return g_loading.menu_stuck(mono_s());
}
bool map_loading(double *since_s) {  // FP7137
    std::lock_guard<std::mutex> lk(g_loading_mu);  // FP7137
    double now = mono_s();  // FP7137
    if (since_s) *since_s = g_loading.since_s(now);  // FP7137
    return g_loading.active(now);  // FP7137
}  // FP7137

MapLoadCall::MapLoadCall() { loading_set(loadflag::Tracker::Call, true); }
MapLoadCall::~MapLoadCall() { loading_set(loadflag::Tracker::Call, false); }

static std::atomic<uint64_t> g_map_load_seq{0};
static std::map<uint64_t, std::string> g_load_maps;  // map load -> map name (filled once map_loaded knows it)
void note_map_load_start(const std::string &map) {
    loading_set(loadflag::Tracker::Server, true, true);  // FP7137: a new server state = a map load begins (console, Lua, map_load...)
    std::lock_guard<std::mutex> lk(g_map_mu);
    g_load_maps[++g_map_load_seq] = map;
    while (g_load_maps.size() > 1000) g_load_maps.erase(g_load_maps.begin());
}
uint64_t map_load_seq() { return g_map_load_seq.load(); }

// Main thread only (module open/close and the pump).
static bool g_gone_valid = false;      // the server state closed and no new one opened yet
static uint64_t g_gone_cursor = 0;     // errors pushed from then on belong to the next load
static bool g_open_noted = false;      // the load of the current server state was counted by its open (pump: skip)
static bool g_pump_noted = false;      // the pump counted a load that no open claimed yet
void on_server_state_close() {
    g_gone_cursor = console::errors_cursor();
    g_gone_valid = true;
}
void on_server_state_open() {
    if (g_pump_noted) {
        g_pump_noted = false;  // the pump already started this load (it ran between the state's creation and the autorun)
    } else {
        note_map_load_start("");
        g_open_noted = true;
    }
    if (g_gone_valid) {
        console::errors_restamp(g_gone_cursor, map_load_seq());
        g_gone_valid = false;
    }
}
void server_realm_appeared() {
    if (g_open_noted) {
        g_open_noted = false;  // its open already counted this load
        return;
    }
    note_map_load_start("");
    g_pump_noted = true;
}
std::string map_of_load(uint64_t seq) {
    std::lock_guard<std::mutex> lk(g_map_mu);
    auto it = g_load_maps.find(seq);
    return it == g_load_maps.end() ? "" : it->second;
}
// Every Lua error is stamped with the map load it happened in.
static const bool g_err_source_set = (console::set_map_load_source(&map_load_seq), true);

std::string current_map() {
    std::lock_guard<std::mutex> lk(g_map_mu);
    return g_map;
}


static std::mutex g_lock_mu;
static json g_lock_status = json{{"client_allowed", false}, {"reason", "no client realm"}};

Config &config() { return g_cfg; }
const char *mode_name() { return g_cfg.mode == Mode::Client ? "client" : "srcds"; }
lua_State *host_state() { return g_host; }
int host_realm() { return g_host_realm; }
uint64_t generation(int r) { return (r >= 0 && r < realms::COUNT) ? g_gen[r].load() : 0; }
bool realm_present(int r) { return (r >= 0 && r < realms::COUNT) && g_present[r].load(); }
bool realm_injected(int r) { return (r >= 0 && r < realms::COUNT) && g_injected[r].load(); }

json err(const std::string &code, const std::string &message, json extra) {
    json e{{"code", code}, {"message", message}};
    if (!extra.is_null()) e["details"] = extra;
    return json{{"ok", false}, {"error", e}};
}

json realm_unavailable_err(int realm) {
    std::string name = realms::name(realm);
    if (g_cfg.mode != Mode::Dedicated) return err("realm_unavailable", "realm " + name + " unavailable (not loaded)");
    json d{{"mode", "srcds"}, {"realm", name}};
    if (realm != realms::SERVER)
        return err("realm_unavailable", "realm " + name + " unavailable in srcds mode: a dedicated server only has the 'server' realm (use realm 'server')", d);
    return err("realm_unavailable", "realm server unavailable (not loaded): a dedicated server has it once its map is loaded, and not for a moment between two maps", d);
}

json lock_status() {
    std::lock_guard<std::mutex> lk(g_lock_mu);
    return g_lock_status;
}

// --- Client-side network lock ---
bool client_allowed(std::string *reason) {
    std::string why;
    bool allowed = false;
    json addr_info = nullptr;
    if (g_cfg.mode != Mode::Client) {
        why = "srcds mode: no client realm";
    } else if (realms::state(realms::SERVER) != nullptr) {
        allowed = true;
        why = "the process hosts the server (singleplayer or listen server)";
    } else {
        netaddr::Result a = netaddr::current_server_address();
        addr_info = json{{"address", a.address}, {"method", a.method}};
        if (!a.ok) {
            why = "server address unknown (" + a.error + "): refused for safety";
        } else {
            std::string how;
            if (netaddr::is_this_machine(a.address, &how)) {
                allowed = true;
                why = "server runs on this machine (" + a.address + ", " + how + ")";
            } else {
                why = "connected to a server that is not on this machine (" + a.address + "): client realm locked";
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_lock_mu);
        bool changed = g_lock_status.value("client_allowed", false) != allowed || g_lock_status.value("reason", "") != why;
        g_lock_status = json{{"client_allowed", allowed}, {"reason", why}};
        if (!addr_info.is_null()) g_lock_status["server_address"] = addr_info;
        if (changed && realms::iface(realms::CLIENT) != nullptr)
            (allowed ? logx::info : logx::warn)("client lock: %s (%s)", allowed ? "allowed" : "REFUSED", why.c_str());
    }
    if (reason) *reason = why;
    return allowed;
}

// --- Native functions exposed to the Lua runtime ---
static int native_push_error(lua_State *L) {
    try {
        json e = json::parse(lua::tostring(L, 1));
        console::push_error(e);
    } catch (...) {
    }
    return 0;
}

// native.hook_error(event, id, message): the hook guard of lua_exec / lua_job names the hook that raised `message` (Issue #15).
static int native_hook_error(lua_State *L) {
    try {
        json stack = nullptr;
        json s = json::parse(lua::tostring(L, 4), nullptr, false);  // no 4th argument: tostring gives "", which is not valid JSON
        if (s.is_array()) stack = s;
        console::note_hook_error(lua::tostring(L, 3), lua::tostring(L, 1) + " / " + lua::tostring(L, 2), stack);
    } catch (...) {
    }
    return 0;
}

static int native_frames(lua_State *L) {
    lua::api().pushnumber(L, (double)jobs::frame_count());
    return 1;
}

static int native_console_cursor(lua_State *L) {
    lua::api().pushnumber(L, (double)console::cursor_now());
    return 1;
}

static int native_uptime(lua_State *L) {
    lua::api().pushnumber(L, console::uptime());
    return 1;
}

// native.user_config() -> string | nil: the text of garrysmod/cfg/config.cfg as it is on disk right now. Only on a test
// client (-mcp_test_client). The Lua file library cannot read it (file.Read "GAME" answers nil for cfg/config.cfg).
static int native_user_config(lua_State *L) {
    const auto &A = lua::api();
    std::string text;
    if (!plat::read_file(g_cfg.game_dir + "/cfg/config.cfg", text) || text.size() > (4u << 20)) {
        A.pushnil(L);
        return 1;
    }
    A.pushlstring(L, text.data(), text.size());
    return 1;
}

// native.compile(code, chunkname) -> function | nil, message
static int native_compile(lua_State *L) {
    const auto &A = lua::api();
    size_t n = 0;
    const char *code = A.tolstring(L, 1, &n);
    if (!code) {
        A.pushnil(L);
        A.pushstring(L, "code: string expected");
        return 2;
    }
    std::string chunk = lua::tostring(L, 2);
    if (chunk.empty()) chunk = "=mcpagent";
    if (A.loadbuffer(L, code, n, chunk.c_str()) != 0) {
        A.pushnil(L);
        A.insert(L, -2);
        return 2;
    }
    return 1;
}

// native.event(type, json): publishes an event to the stream.
static int native_event(lua_State *L) {
    std::string type = lua::tostring(L, 1);
    json data;
    try {
        std::string s = lua::tostring(L, 2);
        data = s.empty() ? json::object() : json::parse(s);
    } catch (...) {
        data = json::object();
    }
    events::publish(type, data);
    return 0;
}

// native.setup_info() -> string: ready-to-paste client configuration (contains the token). Exposed to the host
// state only (menu, or server on srcds) and printed only on explicit request (mcpagent_setup console command).
static int native_setup_info(lua_State *L) {
    const auto &c = g_cfg;
    std::string url = "http://127.0.0.1:" + std::to_string(c.base_port) + "/mcp";
    std::string s;
    s += "gmod-mcp is listening on " + url + " (this instance: port " + std::to_string(c.port) + ").\n";
    s += "Claude Code - install the plugin (it stays connected while the game is closed), in Claude Code:\n\n";
    s += "  /plugin marketplace add ExtReMLapin/gmod-mcp\n  /plugin install gmod-mcp@gmod-mcp\n\n";
    s += "  or, without the plugin, in a terminal (--scope user: every folder, not just this one; then restart Claude Code or use /mcp):\n\n";
    s += "  claude mcp add --scope user --transport http gmod " + url + " --header \"Authorization: Bearer " + c.token + "\"\n\n";
    s += "Other MCP clients (Streamable HTTP), e.g. .mcp.json:\n\n";
    s += "  {\"mcpServers\": {\"gmod\": {\"type\": \"http\", \"url\": \"" + url + "\", \"headers\": {\"Authorization\": \"Bearer " +
         c.token + "\"}}}}\n\n";
    s += "Keep the token private: it gives full control of this game.\n";
    lua::api().pushstring(L, s.c_str());
    return 1;
}

// native.uninstall() -> message: removes the main-menu loader from menu.lua (client mode, menu state only).
static int native_uninstall(lua_State *L) {
    std::string e;
    std::string msg = installer::remove_menu_patch(g_cfg.game_dir, e)
                          ? "gmod-mcp: main-menu loader removed from lua/menu/menu.lua. To uninstall completely, also delete "
                            "lua/bin/gmsv_mcpagent_*.dll and lua/autorun/server/mcpagent_boot.lua (otherwise the loader is "
                            "re-installed the next time the game runs with -mcp and a map is loaded)."
                          : "gmod-mcp: could not remove the loader: " + e;
    lua::api().pushstring(L, msg.c_str());
    return 1;
}

// native.engine_cmd(line) -> true | nil, err  (client mode only; exposed to the menu state only)
static int native_engine_cmd(lua_State *L) {
    const auto &A = lua::api();
    std::string e;
    if (g_cfg.mode == Mode::Client && netaddr::client_cmd(lua::tostring(L, 1), e)) {
        A.pushboolean(L, 1);
        return 1;
    }
    A.pushnil(L);
    A.pushstring(L, e.empty() ? "unavailable in srcds mode" : e.c_str());
    return 2;
}

// native.request_quit(delay_ms) -> true | false  (srcds only, server state): game_quit on a dedicated server. The console
// `quit` is blocked from server Lua there, so the module ends the process itself, delay_ms after the tool's answer went out.
// False when the platform has no clean way (Windows).
static int native_request_quit(lua_State *L) {
    const auto &A = lua::api();
    double ms = A.tonumber(L, 1);
    int delay = ms >= 0 && ms <= 10000 ? (int)ms : 500;
    A.pushboolean(L, g_cfg.mode == Mode::Dedicated && plat::request_quit(delay) ? 1 : 0);
    return 1;
}

// native.bench_mode(on, keep_stressbots, rest_after_s) -> json string; native.bench_refuse(why) (srcds only, server state): the dedicated server
// benchmark mode (issue #46, benchmode.h). The Lua side (85_bench.lua) checks the speed after turning it on and calls bench_refuse
// when the engine does not run one tick per frame faster than real time.
static int native_bench_mode(lua_State *L) {
    const auto &A = lua::api();
    json r;
    try {
        double rest = A.tonumber(L, 3);  // issue #49: -1 (or absent on an off call) leaves it alone
        if (A.toboolean(L, 1) && rest >= 0) benchmode::set_rest_after(rest);
        r = benchmode::set(A.toboolean(L, 1) != 0, A.toboolean(L, 2) != 0);
    } catch (...) {
        r = json{{"ok", false}, {"error", "internal"}, {"reason", "benchmark mode call failed"}};
    }
    std::string s = r.dump(-1, ' ', false, json::error_handler_t::replace);
    A.pushlstring(L, s.data(), s.size());
    return 1;
}
static int native_thread_cpu(lua_State *L) {
    lua::api().pushnumber(L, plat::thread_cpu_seconds());
    return 1;
}
static int native_bench_refuse(lua_State *L) {
    benchmode::refuse_after_check(lua::tostring(L, 1));
    return 0;
}

// native.report(channel, json)
static int native_report(lua_State *L) {
    std::string ch = lua::tostring(L, 1);
    std::string realm = lua::tostring(L, 3);
    json v;
    try {
        v = json::parse(lua::tostring(L, 2));
    } catch (...) {
        v = nullptr;
    }
    events::report(ch, realm, v);
    return 0;
}

std::string cross_call_refusal(int from, int to, int depth) {
    if (to < 0 || to >= realms::COUNT) return "unknown realm";
    if (from == to) return "a job cannot call its own realm: run the code directly";
    if (depth > 0) return "nested cross-realm call";
    return "";
}

// native.call_realm(realm, code, opts_json, from_realm) -> json string {"ok":..,"result"|"error"} (Issue #30: job:call). Runs the chunk
// like lua_exec in that realm, right now, on this same main thread: nothing to wait for and no frame passes. The realm
// checks of call_runtime apply (client lock, srcds has no client or menu, realm not loaded yet: realm_unavailable).
static int native_call_realm(lua_State *L) {
    static int depth = 0;
    const auto &A = lua::api();
    int to = realms::parse(lua::tostring(L, 1));
    // The calling realm: L is the job's coroutine here, not the realm's main state, so the runtime says where it runs.
    int from = realms::parse(lua::tostring(L, 4));
    json out;
    std::string why = cross_call_refusal(from, to, depth);
    if (!why.empty()) {
        out = err("invalid_params", why);
    } else {
        json args = json::object();
        try {
            std::string o = lua::tostring(L, 3);
            json opts = o.empty() ? json::object() : json::parse(o);
            for (const char *k : {"budget", "depth", "limit", "max_string"})
                if (opts.contains(k) && opts[k].is_number()) args[k] = opts[k];
        } catch (...) {
        }
        args["code"] = lua::tostring(L, 2);
        args["chunkname"] = std::string("=mcpagent:call:") + realms::name(to);
        // An exception must not cross the Lua C boundary, and the level must be given back: a counter stuck above 0 would
        // refuse every later call as nested.
        ++depth;
        try {
            out = call_runtime(to, "lua_exec", args);
        } catch (const std::exception &ex) {
            out = err("internal", std::string("cross-realm call failed: ") + ex.what());
        } catch (...) {
            out = err("internal", "cross-realm call failed");
        }
        --depth;
    }
    std::string s = out.dump(-1, ' ', false, json::error_handler_t::replace);
    A.pushlstring(L, s.data(), s.size());
    return 1;
}

static bool has_runtime(lua_State *L) {
    const auto &A = lua::api();
    A.getfield(L, lua::GLOBALSINDEX, "__mcpagent");
    bool ok = A.type(L, -1) == lua::TTABLE;
    if (ok) {
        A.getfield(L, -1, "dispatch");
        ok = A.type(L, -1) == lua::TFUNCTION;
        lua::pop(L, 1);
    }
    lua::pop(L, 1);
    return ok;
}

static bool hook_ready(lua_State *L) {
    const auto &A = lua::api();
    A.getfield(L, lua::GLOBALSINDEX, "hook");
    bool ok = A.type(L, -1) == lua::TTABLE;
    lua::pop(L, 1);
    return ok;
}

static bool inject(int realm, lua_State *L, std::string &e) {
    const auto &A = lua::api();
    // Native table, set before the chunks.
    A.createtable(L, 0, 8);
    A.pushcclosure(L, native_push_error, 0);
    A.setfield(L, -2, "push_error");
    A.pushcclosure(L, native_hook_error, 0);
    A.setfield(L, -2, "hook_error");
    A.pushcclosure(L, native_frames, 0);
    A.setfield(L, -2, "frames");
    A.pushcclosure(L, native_console_cursor, 0);
    A.setfield(L, -2, "console_cursor");
    A.pushcclosure(L, native_uptime, 0);
    A.setfield(L, -2, "uptime");
    A.pushcclosure(L, native_compile, 0);
    A.setfield(L, -2, "compile");
    A.pushcclosure(L, native_event, 0);
    A.setfield(L, -2, "event");
    A.pushcclosure(L, native_report, 0);
    A.setfield(L, -2, "report");
    A.pushcclosure(L, native_call_realm, 0);
    A.setfield(L, -2, "call_realm");
    if (realm == (g_cfg.mode == Mode::Client ? realms::MENU : realms::SERVER)) {
        A.pushcclosure(L, native_setup_info, 0);
        A.setfield(L, -2, "setup_info");
        if (g_cfg.mode == Mode::Client) {
            A.pushcclosure(L, native_uninstall, 0);
            A.setfield(L, -2, "uninstall");
        }
    }
    if (realm == realms::SERVER && g_cfg.mode == Mode::Dedicated) {
        A.pushcclosure(L, native_request_quit, 0);
        A.setfield(L, -2, "request_quit");
        A.pushcclosure(L, native_bench_mode, 0);  // issue #46
        A.setfield(L, -2, "bench_mode");
        A.pushcclosure(L, native_bench_refuse, 0);
        A.setfield(L, -2, "bench_refuse");
        A.pushcclosure(L, native_thread_cpu, 0);
        A.setfield(L, -2, "thread_cpu");
        A.pushboolean(L, benchmode::requested_on_command_line() ? 1 : 0);
        A.setfield(L, -2, "bench_requested");
    }
    if (realm == realms::MENU) {
        A.pushcclosure(L, native_engine_cmd, 0);
        A.setfield(L, -2, "engine_cmd");
    }
    A.pushstring(L, realms::name(realm));
    A.setfield(L, -2, "realm");
    A.pushstring(L, mode_name());
    A.setfield(L, -2, "mode");
    A.pushstring(L, g_cfg.version.c_str());
    A.setfield(L, -2, "version");
    if (g_cfg.test_client) {
        A.pushboolean(L, 1);
        A.setfield(L, -2, "test_client");
        A.pushcclosure(L, native_user_config, 0);
        A.setfield(L, -2, "user_config");
        if (!g_cfg.restore_convars.empty()) {  // Issue #10
            A.pushstring(L, g_cfg.restore_convars.c_str());
            A.setfield(L, -2, "restore_convars");
        }
    }
    A.pushnumber(L, (double)(g_gen[realm].load() + 1));
    A.setfield(L, -2, "generation");
    A.setfield(L, lua::GLOBALSINDEX, "__mcpagent_native");
    for (size_t i = 0; i < embedded::lua_chunk_count; ++i) {
        const auto &c = embedded::lua_chunks[i];
        std::string code(reinterpret_cast<const char *>(c.data), c.size);
        std::string chunk = std::string("@mcpagent/") + c.name;
        if (!lua::run(L, code, chunk.c_str(), nullptr, e)) {
            e = std::string(c.name) + ": " + e;
            lua::run(L, "__mcpagent = nil", "=mcpagent", nullptr, e);
            return false;
        }
    }
    return true;
}

static void ensure_runtime(int realm, lua_State *L) {
    if (has_runtime(L)) {
        g_injected[realm] = true;
        return;
    }
    g_injected[realm] = false;
    if (realm == realms::CLIENT && !client_allowed()) return;
    if (!hook_ready(L)) return;
    double now = console::uptime();
    if (now < g_inject_retry_at[realm]) return;
    std::string e;
    if (inject(realm, L, e)) {
        g_gen[realm]++;
        g_injected[realm] = true;
        lua_mount::note_realm_loaded(realm);  // Issue #9: a new Lua state loaded its files (with the mounted folder or not)
        logx::info("runtime injected into realm %s (generation %llu)", realms::name(realm),
                   (unsigned long long)g_gen[realm].load());
        events::publish("runtime_injected", json{{"realm", realms::name(realm)}, {"generation", g_gen[realm].load()}});
        if (realm == realms::MENU && !g_menu_ready_sent) {
            g_menu_ready_sent = true;
            events::publish("menu_ready", json{{"instance", g_cfg.instance_id}, {"port", g_cfg.port}});
        }
    } else {
        g_inject_retry_at[realm] = now + 5.0;
        static std::string last_err[realms::COUNT];
        if (last_err[realm] != e) {
            last_err[realm] = e;
            logx::warn("failed to inject the runtime into %s: %s", realms::name(realm), e.c_str());
            events::publish("runtime_error", json{{"realm", realms::name(realm)}, {"message", e}});
        }
    }
}

bool realm_ready(int r) {
    return (r >= 0 && r < realms::COUNT) && g_present[r].load() && g_ready_gen[r].load() == g_gen[r].load() && g_gen[r].load() > 0;
}

// One-time in-game notice after the main-menu loader was installed or updated: shown to the local player once the
// client realm is really in game (the runtime adds its own delay).
static std::string g_pending_notice;

void notify_player(const std::string &text) { g_pending_notice = text; }

static void deliver_notice() {
    if (g_pending_notice.empty() || !realm_ready(realms::CLIENT) || !client_allowed()) return;
    json r = call_runtime(realms::CLIENT, "notify", json{{"text", g_pending_notice}, {"delay", 1}});
    if (r.value("ok", false)) g_pending_notice.clear();
}

// Asks the runtime whether the realm is ready (gamemode loaded, local player valid...).
static void poll_ready(int r) {
    if (realm_ready(r) || !g_injected[r]) return;
    json res = call_runtime(r, "ready", json::object());
    if (res.value("ok", false) && res["result"].value("ready", false)) {
        g_ready_gen[r] = g_gen[r].load();
        events::publish("realm_ready", json{{"realm", realms::name(r)}, {"generation", g_gen[r].load()},
                                            {"map", res["result"].value("map", "")}});
    }
}

static void check_map_loaded() {
    bool sv = realm_ready(realms::SERVER);
    bool cl = g_cfg.mode == Mode::Dedicated || realm_ready(realms::CLIENT);
    static uint64_t settle_key = 0, settle_since = 0;
    if (!sv || !cl) {
        settle_key = 0;
        return;
    }
    uint64_t key = g_gen[realms::SERVER].load() * 1000003ULL + (g_cfg.mode == Mode::Dedicated ? 0 : g_gen[realms::CLIENT].load());
    if (key == g_map_loaded_key) return;
    // Client mode: wait for the menu loading screen to be torn down, then 15 settling frames
    // (chaining a "map" during teardown crashed vgui/menusystem).
    if (g_cfg.mode == Mode::Client) {
        json idle = call_runtime(realms::MENU, "menu_idle", json::object());
        if (!idle.value("ok", false) || idle["result"].value("loading", true)) {
            settle_key = 0;
            return;
        }
    }
    uint64_t fc = jobs::frame_count();
    if (settle_key != key) {
        settle_key = key;
        settle_since = fc;
        return;
    }
    if (fc - settle_since < 15) return;
    g_map_loaded_key = key;
    loading_set(loadflag::Tracker::Server, false);  // FP7137: the load is over (the loading screen is gone, the realms are ready)
    json r = call_runtime(realms::SERVER, "status", json::object());
    json st = r.value("ok", false) ? r["result"] : json::object();
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        g_map = st.value("map", "");
        auto it = g_load_maps.find(g_map_load_seq.load());
        if (it != g_load_maps.end() && it->second.empty()) it->second = g_map;
    }
    events::publish("map_loaded", json{{"map", st.value("map", "")},
                                       {"gamemode", st.value("gamemode", "")},
                                       {"maxplayers", st.value("maxplayers", 0)},
                                       {"server_generation", g_gen[realms::SERVER].load()},
                                       {"client_generation", g_gen[realms::CLIENT].load()}});
}

static std::atomic<bool> g_jobs_active[realms::COUNT];

void jobs_wake(int realm) {
    if (realm >= 0 && realm < realms::COUNT) g_jobs_active[realm] = true;
}

// Resumes the lua_job coroutines of every realm that has some (once per frame).
static void tick_lua_jobs() {
    for (int r = 0; r < realms::COUNT; ++r) {
        if (!g_jobs_active[r]) continue;
        if (!realms::state(r)) {
            g_jobs_active[r] = false;  // the state is gone, and its jobs with it
            continue;
        }
        json t = call_runtime(r, "job_tick", json::object());
        if (!t.value("ok", false) || t["result"].value("active", 0) == 0) g_jobs_active[r] = false;
    }
}

// A game started in the background (for example with +map from a script) can believe it has the focus while another
// application's window is in front: it then captures the mouse and keeps pulling the cursor to the center of its window.
// When that state lasts, send the game what Windows sends on a normal focus loss. Gives up after a few tries until the
// game is in front again, so a build that ignores the message is not spammed.
static void check_focus() {
    static int stale = 0, tries = 0;
    if (plat::process_has_foreground() != 0) {
        stale = tries = 0;
        return;
    }
    lua_State *menu = realms::state(realms::MENU);
    std::string out, e;
    if (!menu || !lua::run(menu, "return tostring(system and system.HasFocus and system.HasFocus())", "=mcpagent:focus", &out, e) ||
        out != "true") {
        stale = 0;
        return;
    }
    if (++stale < 2 || tries >= 3) return;
    stale = 0;
    ++tries;
    if (plat::send_focus_lost()) {
        logx::info("the game believed it had the focus while another window is in front: told it the focus was lost "
                   "(releases the mouse)");
        events::publish("focus_released", json{{"try", tries}});
    }
}

// A test client takes the foreground window when it starts and keeps it (live, x86-64 branch: the user's terminal lost the focus at every launch).
// instances_launch records the foreground window before it starts the client (-mcp_return_focus); once this client's own window is the foreground
// window, hand the foreground back to that window. The process that owns the foreground is allowed to do it. Never for a game that is not a test
// client, and never more than a few times, so a window the user gives the focus to on purpose later is left alone.
static void check_return_focus() {
    static const auto t0 = std::chrono::steady_clock::now();
    static bool stopped = false;
    static int returns = 0;
    if (stopped || !g_cfg.test_client || g_cfg.return_focus == 0) return;
    launchopts::FocusFacts f;
    f.test_client = g_cfg.test_client;
    f.target = g_cfg.return_focus;
    plat::focus_target_state(f.target, f.target_exists, f.target_usable);
    plat::UiWindow w;
    f.game_window_found = plat::ui_window(w);
    f.game_is_foreground = plat::process_has_foreground() == 1;
    double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    switch (launchopts::decide_return_focus(f, returns, elapsed)) {
        case launchopts::FocusAction::Stop: stopped = true; return;
        case launchopts::FocusAction::Wait: return;
        case launchopts::FocusAction::Return: break;
    }
    ++returns;
    bool ok = plat::return_focus_to(f.target);
    logx::info("this test client had the foreground window: %s it back to the window the launch recorded (try %d)", ok ? "gave" : "could not give", returns);
    events::publish("focus_returned", json{{"ok", ok}, {"try", returns}});
}

static bool g_close_guard = false;

// The window's close request, on the main thread: queues the convar restore. True when something was queued: the
// request is then held back for a few frames so the engine runs the commands before it shuts down.
static bool on_close_request() {
    json r = call_runtime(realms::MENU, "restore_convars", json::object());
    return r.value("ok", false) && r["result"].value("restored", 0) > 0;
}

void pump(lua_State *host) {
    // Re-entrancy guard: user code run by a job may call __mcpagent_pump() itself.
    static bool in_pump = false;
    if (in_pump) return;
    struct Guard {
        Guard() { in_pump = true; }
        ~Guard() { in_pump = false; }
    } guard;
    g_host = host;
    jobs::on_frame();
    uint64_t fc = jobs::frame_count();
    if (fc % 30 == 0) console::maintain();
    for (int r = 0; r < realms::COUNT; ++r) {
        lua_State *L = realms::state(r);
        bool present = L != nullptr;
        g_present[r] = present;
        if (present != g_was_present[r]) {
            g_was_present[r] = present;
            if (present && r == realms::SERVER) server_realm_appeared();
            events::publish(present ? "realm_up" : "realm_down", json{{"realm", realms::name(r)}});
            if (!present && r != realms::MENU && g_cfg.mode == Mode::Client && !realms::state(realms::CLIENT) &&
                !realms::state(realms::SERVER))
            {
                {
                    std::lock_guard<std::mutex> lk(g_map_mu);
                    g_map.clear();
                }
                loading_set(loadflag::Tracker::Server, false);  // FP7137: nothing left to load
                events::publish("disconnected", json::object());
            }
        }
        if (!L) {
            g_injected[r] = false;
            continue;
        }
        if (g_cfg.mode == Mode::Dedicated && r != realms::SERVER) continue;
        ensure_runtime(r, L);
        if (r != realms::MENU && fc % 10 == 0) poll_ready(r);
    }
    loading_note_server_state(realms::state(realms::SERVER) != nullptr);  // issue #8
    if (fc % 10 == 0) check_map_loaded();
    // FP7137 (issue #7): the engine's own idea of "loading" (the loading screen), so a load is seen from its first frame
    // even when it was started from the console.
    if (g_cfg.mode == Mode::Client && fc % 5 == 0 && realms::state(realms::MENU)) {  // FP7137
        json idle = call_runtime(realms::MENU, "menu_idle", json::object());  // FP7137
        if (idle.value("ok", false)) {  // FP7137
            loading_set(loadflag::Tracker::Menu, idle["result"].value("loading", false));  // FP7137
            // Issue #8: a loading screen with no realm, not connected and no load starting is the engine's stuck state, not a load.
            loading_note_menu_context(realms::state(realms::SERVER) || realms::state(realms::CLIENT) || idle["result"].value("in_game", false));
        }
    }  // FP7137
    if (fc % 30 == 0) deliver_notice();
    if (g_cfg.mode == Mode::Dedicated) {  // issue #49: an idle benchmark-mode server rests; it wakes before the jobs and calls below
        bool busy = activity::in_call() || map_loading();
        for (int r = 0; r < realms::COUNT; ++r) busy = busy || g_jobs_active[r];
        benchmode::rest_frame(busy, [] {
            std::string out, e;
            lua_State *L = realms::state(realms::SERVER);
            return L && lua::run(L, "local c = __mcpagent.convar('sv_stressbots') return tostring(c and c:GetInt() or 0)", "=mcpagent:rest", &out, e) && out == "1";
        });
    }
    tick_lua_jobs();
    // Refreshes the lock state (for status) even without a client call.
    if (g_cfg.mode == Mode::Client && jobs::frame_count() % 15 == 0) {
        client_allowed();
        check_focus();
    }
    if (g_cfg.mode == Mode::Client && g_cfg.test_client && jobs::frame_count() % 5 == 0) check_return_focus();
    // A test client (-mcp_test_client) gives the user's values back to the archived convars its command line changed
    // before the window is closed (the engine saves them at shutdown; see restore_test_client_convars in 30_session.lua).
    if (g_cfg.test_client && g_cfg.mode == Mode::Client && !g_close_guard && fc % 30 == 0)
        g_close_guard = plat::install_close_guard(on_close_request, 400);
    jobs::pump(50.0);
}

json call_runtime(int realm, const std::string &tool, const json &args) {
    if (realm < 0 || realm >= realms::COUNT) return err("invalid_realm", "unknown realm");
    if (g_cfg.mode == Mode::Dedicated && realm != realms::SERVER) return realm_unavailable_err(realm);
    lua_State *L = realms::state(realm);
    if (!L) return realm_unavailable_err(realm);
    if (realm == realms::CLIENT) {
        std::string why;
        if (!client_allowed(&why)) return err("client_locked", why);
    }
    ensure_runtime(realm, L);
    if (!has_runtime(L))
        return err("runtime_unavailable", std::string("runtime not injected into ") + realms::name(realm) + " (state still initializing?)");
    std::string out, e;
    json payload{{"tool", tool}, {"args", args}};
    if (!lua::call_string(L, "__mcpagent", "dispatch", payload.dump(-1, ' ', false, json::error_handler_t::replace), out, e))
        return err("lua_dispatch_failed", e);
    json r;
    try {
        r = json::parse(out);
    } catch (const std::exception &ex) {
        return err("bad_runtime_output", std::string("invalid JSON output from the runtime: ") + ex.what());
    }
    // Optional binary data (screenshots): read outside the JSON.
    if (r.is_object() && r.value("blob", false)) {
        const auto &A = lua::api();
        A.getfield(L, lua::GLOBALSINDEX, "__mcpagent");
        A.getfield(L, -1, "blob");
        std::string blob = lua::tostring(L, -1);
        lua::pop(L, 1);
        A.pushnil(L);
        A.setfield(L, -2, "blob");
        lua::pop(L, 1);
        r["blob_b64"] = util::base64_encode(blob);
    }
    r["realm"] = realms::name(realm);
    return r;
}

json rt(int realm, const std::string &tool, const json &args, double timeout_s) {
    // A realm with no Lua state (no map loaded, srcds client realm, or no game frame yet) answers at once: queueing the call
    // would wait the whole timeout for a main thread that has nothing to run it in (tests_run waited budget x 25 s per realm).
    if (!realm_present(realm)) return realm_unavailable_err(realm);
    json r = jobs::run_on_main([=] { return call_runtime(realm, tool, args); }, timeout_s);
    if (jobs::is_timeout(r))
        return err("main_thread_timeout",
                   "the main thread did not respond in time (map loading, freeze or infinite loop?)",
                   json{{"timeout_s", timeout_s}, {"job_started", r.value("started", false)},
                        {"seconds_since_last_frame", jobs::seconds_since_last_frame()}});
    if (r.is_object() && r.contains("__error")) return err("internal", r["__error"].get<std::string>());
    return r;
}

}  // namespace agent
