// Tools: map_list, map_load, disconnect, game_quit, game_terminate, wait_for, wait_frames.
#include <chrono>
#include <mutex>
#include <thread>

#include "agent.h"
#include "coordinator.h"
#include "events.h"
#include "jobs.h"
#include "log.h"
#include "lua_mount.h"
#include "map_then.h"
#include "mcp.h"
#include "platform/platform.h"
#include "realms.h"
#include "reqctx.h"
#include "tools.h"
#include "util.h"

namespace tools {

using Clock = std::chrono::steady_clock;

static double since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

static int host() { return agent::config().mode == agent::Mode::Client ? realms::MENU : realms::SERVER; }

static json map_list_tool(const json &args) {
    json p{{"filter", args.value("filter", "")}, {"limit", args.value("limit", 1000)}};
    return agent::rt(host(), "map_list", p);
}

static json disconnect_tool(const json &args);

// map_load and disconnect change the game state: only one at a time (concurrent calls get "busy").
static std::mutex g_lifecycle;

static json map_load_impl(const json &args);
static json disconnect_impl(const json &args);

// Fewer turns: runs map_load's `then` (one follow-up tool, already checked by map_then::check) once the realms of the new map exist.
// The call counts in the time of the whole map_load (`left_s`), its progress carries on the load's (seconds since the call began),
// and the cancellation of the call reaches it. A failing follow-up is reported in `then`, never as an error of the load.
static json run_then(const json &then, double left_s, Clock::time_point t0) {
    std::string tool = then["tool"].get<std::string>();
    if (reqctx::cancelled()) return map_then::not_run(tool, "cancelled", "map_load was cancelled after the load: the follow-up did not run");
    if (left_s < 1.0)
        return map_then::not_run(tool, "timeout", "the map took the whole timeout_s: no time was left for the follow-up (timeout_s of map_load counts for both)");
    json fargs = map_then::with_time_left(tool, then.contains("args") ? then["args"] : json::object(), left_s);
    // The follow-up always runs on this game: `instance` is this instance's own id (call_tool removes it and calls the handler),
    // which also keeps the "several instances share this endpoint" refusal away from a coordinator that has peers.
    fargs["instance"] = agent::config().instance_id;
    reqctx::Ctx *outer = reqctx::current();
    reqctx::Ctx inner;
    std::unique_ptr<reqctx::Scope> scope;
    if (outer) {
        reqctx::ProgressFn up = outer->progress;  // copied: inside the scope, reqctx::progress would call the inner one
        inner.cancel = outer->cancel;
        if (up) inner.progress = [up, t0, tool](double, double, const std::string &msg) { up(since(t0), 0, "then " + tool + ": " + msg); };
        scope = std::make_unique<reqctx::Scope>(&inner);
    }
    reqctx::progress(since(t0), 0, "starting");
    json call = mcp::call_tool(tool, fargs);
    return map_then::from_call_result(tool, call);
}

static json map_load_tool(const json &args) {
    // Fewer turns: a bad `then` is refused before anything is loaded.
    json then = args.contains("then") ? args["then"] : json();
    if (!then.is_null()) {
        json bad = map_then::check(then);
        if (!bad.is_null()) return bad;
    }
    auto t0 = Clock::now();
    json res;
    {
        std::unique_lock<std::mutex> lk(g_lifecycle, std::try_to_lock);
        if (!lk.owns_lock()) return agent::err("busy", "another map_load/disconnect is in progress");
        res = map_load_impl(args);
    }  // the lifecycle lock and the "load in progress" flag end here: a follow-up (lua_job, tests_run) can take long
    if (then.is_null() || !res.value("ok", false) || !res.contains("result")) return res;
    res["result"]["then"] = run_then(then, args.value("timeout_s", 180.0) - since(t0), t0);
    return res;
}

static json disconnect_tool(const json &args) {
    if (agent::config().mode != agent::Mode::Client) return agent::err("unsupported", "disconnect: client mode only (a dedicated server has no menu to return to)");
    std::unique_lock<std::mutex> lk(g_lifecycle, std::try_to_lock);
    if (!lk.owns_lock()) return agent::err("busy", "another map_load/disconnect is in progress");
    return disconnect_impl(args);
}

static json map_load_impl(const json &args) {
    auto t0 = Clock::now();
    std::string map = args["map"];
    double timeout = args.value("timeout_s", 180.0);
    json ex = agent::rt(host(), "map_exists", json{{"map", map}});
    if (!ex.value("ok", false)) return ex;
    if (!ex["result"].value("exists", false)) {
        // Fewer turns: up to 5 installed maps with a close name, so a typo is not followed by a map_list call.
        std::string close;
        json ml = agent::rt(host(), "map_list", json{{"filter", ""}, {"limit", 100000}});
        if (ml.value("ok", false) && ml.contains("result") && ml["result"].value("maps", json::array()).is_array()) {
            std::vector<std::string> names;
            for (const auto &m : ml["result"]["maps"])
                if (m.is_string()) names.push_back(m.get<std::string>());
            close = util::did_you_mean(map, names);
        }
        return agent::err("not_found", "map not found: maps/" + map + ".bsp" + (close.empty() ? std::string() : "." + close));
    }
    if (args.contains("maxplayers") && agent::config().mode == agent::Mode::Dedicated)
        return agent::err("invalid_params", "maxplayers cannot be changed at runtime on srcds (launch parameter)");
    // From here to the answer this map_load is a load in progress for status and instances_list (`loading`), even while it waits for
    // the menu: the engine has not started the load yet and nothing else says so (live verification of 0.3.7: ~18 s of loading false).
    agent::MapLoadCall in_flight;
    // Changing maxplayers mid-game: full disconnect first (the engine refuses otherwise).
    if (args.contains("maxplayers") && agent::realm_present(realms::SERVER)) {
        json sv = agent::rt(realms::SERVER, "status", json::object(), 5.0);
        if (sv.value("ok", false) && sv["result"].value("maxplayers", 0) != args["maxplayers"].get<int>()) {
            json d = disconnect_impl(json{{"timeout_s", 30}});
            if (!d.value("ok", false)) return d;
        }
    }
    // Let the menu's HTML loading screen settle before starting a new load: back-to-back transitions crash the game's
    // embedded Chromium (html_chromium.dll). Wait until the menu is idle, then ~30 frames.
    if (agent::config().mode == agent::Mode::Client) {
        reqctx::progress(since(t0), 0, "waiting for the menu to be idle");
        auto tw = Clock::now();
        while (since(tw) < 15.0) {
            json idle = agent::rt(realms::MENU, "menu_idle", json::object(), 5.0);
            if (idle.value("ok", false) && !idle["result"].value("loading", true)) break;
            plat::sleep_ms(100);
        }
        uint64_t f0 = jobs::frame_count();
        while (jobs::frame_count() < f0 + 30 && since(tw) < 20.0) plat::sleep_ms(10);
    }
    // Issue #9: a mounted file edited or checked out behind the engine's back may be served from its Lua file cache (seen once
    // after a git checkout: the old code ran). Empty it before the realms load, as lua_mount does when it sets the folder.
    bool mount_cache_emptied = false;
    if (!lua_mount::current().empty()) {
        json c = jobs::run_on_main([] { return json(lua_mount::empty_cache()); }, 5.0);
        if (!jobs::is_timeout(c) && c.is_boolean()) mount_cache_emptied = c.get<bool>();
    }
    uint64_t gs = agent::generation(realms::SERVER), gc = agent::generation(realms::CLIENT);
    uint64_t cursor = events::cursor_now();
    json p{{"map", map}};
    if (args.contains("gamemode")) p["gamemode"] = args["gamemode"];
    if (args.contains("maxplayers")) p["maxplayers"] = args["maxplayers"];
    auto t_load = Clock::now();  // issue #41: load_s counts from the engine's load command
    json st = agent::rt(host(), "map_start", p);
    if (!st.value("ok", false)) return st;
    reqctx::progress(since(t0), 0, "loading " + map);
    bool dedicated = agent::config().mode == agent::Mode::Dedicated;
    for (;;) {
        if (reqctx::cancelled()) return agent::err("cancelled", "map_load cancelled (the map may keep loading)");
        double left = timeout - since(t0);
        if (left <= 0)
            return agent::err("timeout", "map not ready after " + std::to_string((int)timeout) + " s" +
                                             (lua_mount::current().empty() ? std::string() : ". " + mount_timeout_hint()),
                              json{{"server_available", agent::realm_present(realms::SERVER)},
                                   {"client_available", agent::realm_present(realms::CLIENT)},
                                   {"client_lock", agent::lock_status()}});
        json w = events::wait({"map_loaded"}, cursor, std::min(left, 1.0), 10);
        reqctx::progress(since(t0), 0,
                         "loading " + map + " (" + std::to_string((int)since(t0)) + " s; server " +
                             (agent::realm_present(realms::SERVER) ? "up" : "not yet") + ", client " +
                             (agent::realm_present(realms::CLIENT) ? "up" : "not yet") + ")");
        cursor = w["next_cursor"].get<uint64_t>();
        for (const auto &e : w["events"]) {
            const json &d = e["data"];
            bool new_sv = d.value("server_generation", (uint64_t)0) > gs;
            bool new_cl = dedicated || d.value("client_generation", (uint64_t)0) > gc;
            if (new_sv && new_cl) {
                json r = d;
                r["duration_s"] = since(t0);
                r["load_s"] = since(t_load);  // issue #41: the part of duration_s that was the game loading (not the wait for the menu)
                r["requested_map"] = map;
                if (d.value("map", "") != map) r["warning"] = "the loaded map does not match the requested map";
                // Issue #9: a mounted folder whose files changed since the realms loaded them (edited during the load), or a
                // realm that did not get the folder: the running code is not what is on disk.
                json lm = mount_state(mount_realms());
                if (!lm.is_null()) {
                    std::string mw = mount_warning(lm);
                    if (!mw.empty()) {
                        r["lua_mount"] = lm;
                        r["warning"] = r.contains("warning") ? r["warning"].get<std::string>() + "; " + mw : mw;
                    }
                    if (mount_cache_emptied) r["lua_cache_emptied"] = true;
                }
                return ok(r);
            }
        }
    }
}

static json disconnect_impl(const json &args) {
    if (agent::config().mode != agent::Mode::Client) return agent::err("unsupported", "disconnect: client mode only");
    auto t0 = Clock::now();
    double timeout = args.value("timeout_s", 30.0);
    bool was = agent::realm_present(realms::CLIENT) || agent::realm_present(realms::SERVER);
    json r = agent::rt(realms::MENU, "disconnect", json::object());
    if (!r.value("ok", false)) return r;
    while (since(t0) < timeout) {
        if (!agent::realm_present(realms::CLIENT) && !agent::realm_present(realms::SERVER) && jobs::seconds_since_last_frame() < 1.0)
            return ok(json{{"disconnected", true}, {"was_in_game", was}, {"duration_s", since(t0)},
                           {"realms", {{"client", false}, {"server", false}, {"menu", agent::realm_present(realms::MENU)}}}});
        if (reqctx::cancelled()) return agent::err("cancelled", "disconnect cancelled");
        plat::sleep_ms(50);
    }
    return agent::err("timeout", "client/server realms still present after " + std::to_string((int)timeout) + " s");
}

static json quit_tool(const json &) {
    json r = agent::rt(host(), "quit", json::object(), 5.0);
    if (!r.value("ok", false)) return r;
    json res{{"quitting", true}, {"note", "clean shutdown requested; the MCP server will go away with the process"}};
    json lv = coordinator::leaving_note();  // issue #6: the coordinator ends while other instances live
    if (!lv.is_null()) res.update(lv);
    return ok(res);
}

static json terminate_tool(const json &args) {
    int delay = args.value("delay_ms", 200);
    uint32_t pid = plat::process_id();
    logx::warn("game_terminate: immediate termination of process %u in %d ms", pid, delay);
    // Runs from the network thread: works even if the main thread is frozen.
    std::thread([delay] {
        plat::sleep_ms(delay);
        coordinator::announce_leaving();  // issue #6: the coordinator ends on purpose: the member that takes over must not call it a crash
        plat::terminate_process(1);
    }).detach();
    json res{{"terminating", true}, {"pid", pid}, {"main_thread_stalled", jobs::seconds_since_last_frame() > 5.0},
             {"last_tick_age_s", jobs::seconds_since_last_frame()}};
    json lv = coordinator::leaving_note();  // issue #6: the coordinator ends while other instances live
    if (!lv.is_null()) res.update(lv);
    return ok(res);
}

static json wait_for_tool(const json &args) {
    auto t0 = Clock::now();
    int r = realm_of(args, "realm", realms::SERVER);
    if (r < 0) return agent::err("invalid_params", "unknown realm");
    double timeout = args.value("timeout_s", 10.0);
    double interval = args.value("interval_s", 0.0);
    std::string code = args["condition"];
    if (!agent::realm_present(r)) return agent::realm_unavailable_err(r);
    uint64_t gen0 = agent::generation(r);
    int polls = 0;
    for (;;) {
        if (reqctx::cancelled()) return agent::err("cancelled", "wait_for cancelled");
        double left = timeout - since(t0);
        json res = agent::rt(r, "eval_cond", json{{"code", code}}, std::max(0.5, std::min(left, 5.0)));
        polls++;
        if (!agent::realm_present(r) || (agent::generation(r) != gen0 && gen0 != 0))
            return agent::err("realm_lost", std::string("realm ") + realms::name(r) + " disappeared or was recreated during the wait",
                              json{{"elapsed_s", since(t0)}, {"polls", polls}});
        if (!res.value("ok", false)) {
            std::string code_e = res["error"].value("code", "");
            if (code_e == "realm_unavailable" || code_e == "runtime_unavailable")
                return agent::err("realm_lost", res["error"].value("message", ""), json{{"elapsed_s", since(t0)}});
            if (code_e != "main_thread_timeout") return res;
        } else if (res["result"].value("truthy", false)) {
            return ok(json{{"satisfied", true}, {"elapsed_s", since(t0)}, {"polls", polls}, {"value", res["result"]["value"]}});
        }
        if (polls % 30 == 1) reqctx::progress(since(t0), timeout, "condition still false after " + std::to_string(polls) + " polls");
        if (since(t0) >= timeout)
            return agent::err("timeout", "condition still false after " + std::to_string(timeout) + " s",
                              json{{"polls", polls}, {"last_value", res.value("ok", false) ? res["result"]["value"] : json()}});
        if (interval > 0) plat::sleep_ms((int)(interval * 1000));
        else {
            uint64_t f = jobs::frame_count();  // wait for the next frame
            auto tw = Clock::now();
            while (jobs::frame_count() == f && since(tw) < 0.5) plat::sleep_ms(2);
        }
    }
}

json wait_frames_tool(const json &args) {
    auto t0 = Clock::now();
    uint64_t n = args["n"].get<uint64_t>();
    double timeout = args.value("timeout_s", 30.0);
    uint64_t start = jobs::frame_count(), reported = 0;
    while (jobs::frame_count() < start + n) {
        if (since(t0) > timeout)
            return agent::err("timeout", "only " + std::to_string(jobs::frame_count() - start) + " frames in " + std::to_string(timeout) + " s");
        if (reqctx::cancelled()) return agent::err("cancelled", "wait_frames cancelled");
        uint64_t done = jobs::frame_count() - start;
        if (n >= 120 && done / 60 != reported / 60) {
            reported = done;
            reqctx::progress((double)done, (double)n, "frames");
        }
        plat::sleep_ms(2);
    }
    return ok(json{{"frames", jobs::frame_count() - start}, {"elapsed_s", since(t0)}});
}

void register_session() {
    json RO = {{"readOnlyHint", true}};
    mcp::register_tool({"map_list", "List maps", "Installed maps: every maps/*.bsp on the game's GAME path (garrysmod, addons, workshop, mounted games such as "
                        "HL2), names without .bsp, sorted, filtered by a case-insensitive substring. Same answer on every instance of "
                        "this game folder (callable without `instance`). Result: {maps: [names], count (all matches), truncated, filter}. "
                        "Example: {\"filter\": \"gm_\"}.",
                        json{{"properties", {{"filter", {{"type", "string"}, {"description", "Substring (empty = all)."}}},
                                             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10000}, {"description", "Default 1000."}}}}}},
                        RO, map_list_tool});
    mcp::register_tool({"map_load", "Load a map",
                        "Loads a map and WAITS until it is playable: client mode = the console `map` command (singleplayer when "
                        "maxplayers is 1, listen server otherwise), then it waits until NEW server and client realms are up and "
                        "ready (gamemode loaded, local player valid) and the loading screen is gone; srcds = `changelevel`, server "
                        "realm only. Every Lua state of the previous map is destroyed: its globals, hooks, timers, jobs and debug "
                        "drawings are gone, and the addons' files are loaded again from disk. InitPostEntity and Initialize have ALREADY run "
                        "when it returns: a hook added afterwards with lua_exec never fires, and one added before is destroyed with the old "
                        "state. To test code that reacts to them, put it in a file loaded at map load (an addon autorun, or a lua_mount "
                        "folder) and map_load, or call your init function by hand (guide: \"Map load and InitPostEntity\"). "
                        "Changing maxplayers on a running "
                        "game disconnects first (client mode only). Result: {map, gamemode, maxplayers, requested_map, duration_s, load_s, "
                        "server_generation, client_generation, warning?, lua_mount?, lua_cache_emptied?, then?}. `then` {tool, args} runs one follow-up "
                        "tool after the load (answer: then {tool, ok, result | error}; its failure is not the load's). With a mounted Lua folder (lua_mount) "
                        "it empties the engine's Lua file cache before loading (lua_cache_emptied), and when the load ends it checks the "
                        "folder: if its files changed since the realms loaded them (edited during the load) or a realm did not get the folder, "
                        "`warning` says so and `lua_mount` is the status.lua_mount object. Errors: not_found (no maps/<map>.bsp), busy (another "
                        "map_load/disconnect runs), timeout (with which realms are up), cancelled. If the game crashes during the load, "
                        "the call through the coordinator answers client_crashed (dump name in details; relaunch with instances_launch). IMPORTANT: when your client "
                        "runs it as a background MCP task, wait for its result before calling a realm tool: a call made before it "
                        "ends reaches the OLD map's state. Every lua_exec/lua_job result carries the realm's `generation`: equal to "
                        "server_generation/client_generation = the new map's state. "
                        // FP7137 (git grep FP7137: agent-facing text A1-A3, see docs/FP7137.md)
                        "Starting a game makes every other running Garry's Mod release its GPU resources for 2-10 s, and a map load "
                        "ending in that window crashes that game (engine bug, Facepunch garrysmod-issues #7137). So a map_load that goes "
                        "through the bridge (any session, any target instance) first waits while a game is being started "
                        "(instances_launch) and for 15 s after the last start. Every result carries waited_s (0 if none), "
                        "waited_reason (null); load_s is the game's own part of duration_s. If the wait would exceed timeout_s it fails with error "
                        "launch_in_progress and sends nothing to the game: retry later, or with a larger timeout_s. When another game "
                        "was loading a map at that moment (started by anything: console, Lua, a script, another session), the result "
                        "lists it as other_games_loading; it does not delay the load. A launch, however, waits for loads like that. "
                        "Not held back by the bridge: a game started by hand, and a map change triggered from Lua or the console "
                        "while a game is being started (changelevel, `map` through console_exec): do not do those. Right after a game starts, the other games "
                        "can be unreachable for 15-18 s (instance_unreachable, timeouts): expected, wait and retry. "
                        "Example: {\"map\": \"gm_construct\"}.",
                        json{{"properties",
                              {{"map", {{"type", "string"}, {"minLength", 1}, {"description", "Name without extension, e.g. gm_construct."}}},
                               {"gamemode", {{"type", "string"}, {"description", "Gamemode (e.g. sandbox). Default: unchanged."}}},
                               {"maxplayers", {{"type", "integer"}, {"minimum", 1}, {"maximum", 128}, {"description", "1 = singleplayer, >1 = listen server (needed for bots_add). Default: unchanged."}}},
                               {"timeout_s", {{"type", "number"}, {"minimum", 5}, {"maximum", 900}, {"description", "Max wait in seconds (default 180); the follow-up `then` counts in it."}}},
                               {"then", {{"type", "object"},
                                         {"properties", {{"tool", {{"type", "string"}, {"description", "tests_run, lua_job, lua_exec, lua_exec_file or lua_reload."}}},
                                                         {"args", {{"type", "object"}, {"description", "The tool's arguments, checked before the load; no `instance`."}}}}},
                                         {"required", {"tool"}},
                                         {"additionalProperties", false},
                                         {"description", "One follow-up tool run once the map is loaded (same call, saves a turn)."}}}}},
                             {"required", {"map"}}},
                        json{{"destructiveHint", true}}, map_load_tool});
    mcp::set_task_support("map_load", "optional");
    mcp::register_tool({"disconnect", "Return to main menu", "Leaves the current map for the main menu (console `disconnect`) and waits until the client and server realms "
                        "are gone; their Lua states are destroyed. Client only (unsupported on srcds). Result: {disconnected, "
                        "was_in_game, duration_s, realms}. Errors: busy (a map_load runs), timeout.",
                        json{{"properties", {{"timeout_s", {{"type", "number"}, {"minimum", 1}, {"maximum", 120}, {"description", "Default 30."}}}}}},
                        json{{"destructiveHint", true}, {"idempotentHint", true}}, disconnect_tool});
    mcp::register_tool({"game_quit", "Quit the game cleanly", "Asks the game to quit cleanly (console `quit`): it saves its config (cfg/config.cfg, video settings) and exits; "
                        "the MCP server of this instance goes away with it. For test clients started by instances_launch, prefer "
                        "instances_close (it kills the process: nothing is saved, and the exit is short); game_quit is safe on them "
                        "too: before quitting, the module gives the archived convars their command line changed (fps_max, "
                        "fps_max_nofocus, snd_mute_losefocus, and those named by instances_launch commands or launch_args) the user's values from cfg/config.cfg, or their defaults when the file "
                        "has no line. "
                        "On a dedicated server the console `quit` is blocked from server Lua: on Linux the module then ends the process itself with SIGTERM (the server's own clean shutdown, half a second after the answer); where that is not possible (Windows srcds) the error is `blocked` and nothing quits. "
                        "Result: {quitting: true}; on the coordinator while other instances live, also coordinator_moved: true, remaining_instances and a warning (they elect a new coordinator).",
                        json::object(), json{{"destructiveHint", true}}, quit_tool});
    mcp::register_tool({"game_terminate", "Kill the game immediately",
                        "Kills this game process at once (no config saved, no clean shutdown), from the network thread, so it works "
                        "even when the game is frozen (infinite loop, status main_thread_stalled). The answer {terminating, pid, "
                        "main_thread_stalled, last_tick_age_s} is sent first, then the process ends after delay_ms. With `instance`, "
                        "the coordinator relays it to that game. Never use it on the user's own game unless they ask.",
                        json{{"properties", {{"delay_ms", {{"type", "integer"}, {"minimum", 0}, {"maximum", 5000}, {"description", "Delay before termination (default 200, to let the response go out)."}}}}}},
                        json{{"destructiveHint", true}}, terminate_tool});
    mcp::register_tool({"wait_for", "Wait for a Lua condition",
                        "Waits until a Lua condition is true. `condition` is an expression (\"IsValid(Entity(57))\") or a block "
                        "with return (\"local d = Entity(57) return IsValid(d) and d:GetInternalVariable('m_eDoorState') == 2\"), "
                        "compiled once and evaluated in `realm` every frame (or every interval_s); true = anything but nil/false. "
                        "Each evaluation may run 1 s at most. Result: {satisfied: true, elapsed_s, polls, value (the last value)}. "
                        "Errors: timeout (details: polls, last_value), realm_lost (the realm was destroyed or recreated, e.g. a map "
                        "change, during the wait), realm_unavailable, lua_syntax_error, lua_error. Reports progress; can run as an "
                        "MCP task.",
                        json{{"properties",
                              {{"realm", realm_prop("Evaluation realm (default server).")},
                               {"condition", {{"type", "string"}, {"description", "Lua expression or block with return, e.g. 'IsValid(Entity(1)) and Entity(1):Alive()'."}}},
                               {"timeout_s", {{"type", "number"}, {"minimum", 0}, {"maximum", 3600}, {"description", "Max wait in seconds (default 10)."}}},
                               {"interval_s", {{"type", "number"}, {"minimum", 0}, {"maximum", 60}, {"description", "Seconds between evaluations (default 0 = every frame)."}}}}},
                             {"required", {"condition"}}},
                        // Not read-only: `condition` is Lua evaluated every frame, and arbitrary Lua can modify the game. Destructive
                        // for the same reason as lua_exec (the module cannot tell a pure condition from one that changes something).
                        json{{"readOnlyHint", false}, {"destructiveHint", true}}, wait_for_tool});
    mcp::set_task_support("wait_for", "optional");
    mcp::register_tool({"wait_frames", "Wait N frames", "Waits until the game's main loop has run n more frames (counted by gmod-mcp every frame, map or not), e.g. to let "
                        "a console command, a spawn or a SetPos take effect. Result: {frames, elapsed_s}. Error timeout if the game "
                        "renders fewer frames in timeout_s (frozen, minimized with a low fps_max_nofocus). A light test client runs "
                        "at 20 fps: 20 frames = 1 s.",
                        json{{"properties", {{"n", {{"type", "integer"}, {"minimum", 1}, {"maximum", 100000}, {"description", "Number of frames to wait."}}},
                                             {"timeout_s", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 3600}, {"description", "Max wait in seconds (default 30)."}}}}},
                             {"required", {"n"}}},
                        RO, wait_frames_tool});
}

}  // namespace tools
