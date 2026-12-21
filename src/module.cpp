// Binary module entry point: gmod13_open / gmod13_close.
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "agent.h"
#include "console.h"
#include "coordinator.h"
#include "activity.h"
#include "benchmode.h"
#include "crashguard.h"
#include "early_lua.h"
#include "events.h"
#include "http_server.h"
#include "installer.h"
#include "launch_opts.h"
#include "lua_mount.h"
#include "jobs.h"
#include "log.h"
#include "luaapi.h"
#include "mcp.h"
#include "netaddr.h"
#include "platform/platform.h"
#include "realms.h"
#include "resources.h"
#include "tools.h"
#include "util.h"

#ifdef _WIN32
#define EXPORT extern "C" __declspec(dllexport)
#else
#define EXPORT extern "C" __attribute__((visibility("default")))
#endif

// Issue #13: the version, as text inside the file. The bridge reads it from the module on disk (src/modcheck.cpp) to tell that the module installed in
// the game is older than the one it ships, before any game starts. Exported so that the linker keeps it; the prefix must not change.
EXPORT const char gmcp_module_version[] = "GMCP_MODULE_VERSION=" GMOD_MCP_VERSION;

static bool g_started = false;
static bool g_bootstrap = false;       // started from a listen/singleplayer server state (first run)
static lua_State *g_host_L = nullptr;  // state that runs the pump: menu (client mode) or server (srcds)
static bool g_disabled = false;
static lua_State *g_server_L = nullptr;  // the server state that loaded the module (each new map has a new one)

static std::string command_line() {
    using PlatCmd = const char *(*)();
    auto fn = reinterpret_cast<PlatCmd>(plat::find_symbol(plat::find_loaded_module(plat::tier0_names()), "Plat_GetCommandLine"));
    if (fn) {
        const char *c = fn();
        if (c && *c) return c;
    }
    return plat::process_command_line();
}

static bool global_true(lua_State *L, const char *name) {
    const auto &A = lua::api();
    A.getfield(L, lua::GLOBALSINDEX, name);
    bool b = A.toboolean(L, -1) != 0;
    lua::pop(L, 1);
    return b;
}

static std::string load_or_create_token(std::string &path_out) {
    std::string dir = plat::user_config_dir() + "/gmod-mcp";
    std::string path = dir + "/token";
    path_out = path;
    std::string tok;
    if (plat::read_file(path, tok)) {
        while (!tok.empty() && (tok.back() == '\n' || tok.back() == '\r' || tok.back() == ' ')) tok.pop_back();
        if (tok.size() >= 32) return tok;
    }
    unsigned char raw[32];
    if (!plat::random_bytes(raw, sizeof raw)) return "";
    tok = util::hex(raw, sizeof raw);
    plat::make_dirs(dir);
    if (!plat::write_file(path, tok + "\n")) return "";
    return tok;
}

static int pump_fn(lua_State *L) {
    try {
        agent::pump(L);
    } catch (const std::exception &e) {
        logx::warn("exception in the pump: %s", e.what());
    }
    return 0;
}

static void register_pump(lua_State *L) {
    const auto &A = lua::api();
    A.pushcclosure(L, pump_fn, 0);
    A.setfield(L, lua::GLOBALSINDEX, "__mcpagent_pump");
    std::string e;
    const char *code =
        agent::config().mode == agent::Mode::Client
            ? "hook.Add('Think', '__mcpagent_pump', function() __mcpagent_pump() end)"
            : "hook.Add('Think', '__mcpagent_pump', function() __mcpagent_pump() end)\n"
              "RunConsoleCommand('sv_hibernate_think', '1')";
    if (!lua::run(L, code, "=mcpagent", nullptr, e)) logx::warn("failed to register the pump: %s", e.c_str());
}

// Issue #20: the early Lua of a test client. The bridge writes <dir>/early.lua (the user's code) and passes <dir> on the command
// line; the module writes the early autorun file under <dir>/root and mounts it in front of every addon
// (lua_mount::set_early_root). Without the mount the code does not run: `status` says so (early_lua.mounted, early_lua.error).
static void setup_early_files(agent::Config &cfg, const std::vector<std::string> &args) {
    auto wide = util::split_args(plat::process_command_line());
    auto flag = [&](const char *name) {
        std::string v = util::flag_value(wide, name, "");  // the wide command line is exact for non-ASCII folders
        return v.empty() ? util::flag_value(args, name, "") : v;
    };
    std::string dir = flag("-mcp_early_dir");
    if (dir.empty()) return;
    std::string early;
    {
        std::ifstream in(std::filesystem::u8path(dir) / "early.lua", std::ios::binary);
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            early = ss.str();
            if (!earlylua::check_early_lua(early).empty()) early.clear();
        }
    }
    cfg.early_lua = true;  // the client was started with early_lua: status says so, also when the code cannot run
    if (early.empty()) {
        cfg.early_error = "early.lua is missing, empty, unreadable or too large in " + dir;
        logx::warn("early Lua file not mounted: %s", cfg.early_error.c_str());
        return;
    }
    std::error_code ec;
    std::filesystem::path root = std::filesystem::u8path(dir) / "root";
    std::filesystem::create_directories(root / "lua" / "autorun", ec);
    std::ofstream out(root / "lua" / "autorun" / earlylua::kShimName, std::ios::binary);
    out << earlylua::build_shim(early);
    out.close();
    std::string rootu8 = root.u8string(), checked, nerr, why;
    if (ec || !out) cfg.early_error = "could not write the early file under " + dir;
    else if (!lua_mount::normalize_root(rootu8, checked, nerr)) cfg.early_error = nerr;
    else if (!lua_mount::supported(&why)) cfg.early_error = why;
    else if (!lua_mount::set_early_root(checked, nerr)) cfg.early_error = nerr;
    else cfg.early_mount = true;
    if (!cfg.early_mount) logx::warn("early Lua file not mounted: %s", cfg.early_error.c_str());
}

static bool start(lua_State *L) {
    std::string e;
    auto args = util::split_args(command_line());
    if (!util::has_flag(args, "-mcp")) {
        logx::info("inactive: the -mcp flag is not on the command line (no server started)");
        return false;
    }
    auto &cfg = agent::config();
    cfg.test_client = util::has_flag(args, "-mcp_test_client");
    cfg.bench_requested = util::has_flag(args, "-mcp_bench");  // issue #46
    benchmode::set_rest_after(activity::parse_rest_s(util::flag_value(args, "-mcp_bench_idle", "")));  // issue #49
    cfg.owner = launchopts::decode_owner(util::flag_value(args, "-mcp_owner", ""));  // issue #8 (G3): the launching bridge's owner label, carried in the heartbeat
    cfg.return_focus = cfg.test_client ? launchopts::parse_return_focus(util::flag_value(args, "-mcp_return_focus", "")) : 0;  // never for the user's own game
    // Issue #10: convars instances_launch {commands, launch_args, fps_max} may change; only names are kept (checked again here).
    cfg.restore_convars = launchopts::join_list(launchopts::parse_restore_list(util::flag_value(args, "-mcp_restore_convars", "")));
    bool menu = global_true(L, "MENU_DLL");
    bool server = global_true(L, "SERVER");
    g_bootstrap = false;
    if (menu) {
        cfg.mode = agent::Mode::Client;
        g_host_L = L;
    } else if (server) {
        std::string ded;
        lua::run(L, "return tostring(game and game.IsDedicated and game.IsDedicated())", "=mcpagent", &ded, e);
        if (ded == "true") {
            cfg.mode = agent::Mode::Dedicated;
            g_host_L = L;
        } else {
            // First run of a singleplayer/listen game: loaded by the server autorun because the main-menu loader is not
            // installed yet. Attach to the menu state of this same process and install the loader for next time.
            lua_State *menu_L = realms::state(realms::MENU);
            if (!menu_L) {
                logx::warn("refused: loaded in a listen/singleplayer server state but no menu state was found");
                return false;
            }
            cfg.mode = agent::Mode::Client;
            g_host_L = menu_L;
            g_bootstrap = true;
        }
    } else {
        logx::warn("refused: the module must be loaded in the menu state or in a server state");
        return false;
    }
    if (!plat::pin_self_module()) logx::warn("unable to pin the module in memory");

    std::string cwd = plat::current_directory();
    cfg.game_dir = cwd + "/garrysmod";
#ifdef _WIN32
    for (auto &c : cfg.game_dir)
        if (c == '/') c = '\\';
    cfg.tmp_dir = cfg.game_dir + "\\lua\\mcpagent_tmp";
    cfg.data_dir = cfg.game_dir + "\\data\\mcpagent";
#else
    cfg.tmp_dir = cfg.game_dir + "/lua/mcpagent_tmp";
    cfg.data_dir = cfg.game_dir + "/data/mcpagent";
#endif
    plat::make_dirs(cfg.tmp_dir);
    plat::make_dirs(cfg.data_dir);

    std::string tok_path;
    cfg.token = load_or_create_token(tok_path);
    if (cfg.token.empty()) {
        logx::warn("refused: unable to read or create the token (%s)", tok_path.c_str());
        return false;
    }

    std::string pstr = util::flag_value(args, "-mcpport", "27080");
    cfg.base_port = std::atoi(pstr.c_str());
    if (cfg.base_port <= 0 || cfg.base_port > 65000) cfg.base_port = 27080;

    // The line observer is set BEFORE the capture is installed: once installed, the engine prints from any thread and
    // calls the observer (a std::function) concurrently; assigning it afterwards would be a data race.
    // Connection failures are shown by a native engine dialog the agent cannot click: surface them as events.
    console::set_line_observer([](const std::string &line) {
        static const std::string a = "Disconnected: ", b = "Connection failed";
        if (line.rfind(a, 0) == 0) events::publish("disconnect_reason", nlohmann::json{{"reason", line.substr(a.size())}});
        else if (line.rfind(b, 0) == 0 || line.find("Bad server address") != std::string::npos)
            events::publish("connection_failed", nlohmann::json{{"message", line}});
    });
    std::string cm = console::install(util::has_flag(args, "-condebug") ? cfg.game_dir + "/console.log" : "");
    if (cfg.mode == agent::Mode::Dedicated) console::set_parse_errors_from_console(true);

    tools::register_all();

    // The fixed vtable slots and offsets the module relies on are checked once, now (layout.h): a slot the game build moved turns off
    // the feature that needs it, with a reason in `status` (layout_check) and one log line here, instead of calling another function.
    realms::verify_layout();
    lua_mount::verify_layout(cfg.mode == agent::Mode::Dedicated);
    netaddr::verify_layout(cfg.mode == agent::Mode::Client);

    // -mcp_lua_mount "<folder>": a test client started on a worktree's code (instances_launch {lua_mount}).
    // The game's own command line is ANSI (tier0): a folder with characters outside the code page would arrive damaged.
    // The process's wide command line (UTF-8) is exact; the game's copy stays the fallback.
    std::string ov = util::flag_value(util::split_args(plat::process_command_line()), "-mcp_lua_mount", "");
    if (ov.empty()) ov = util::flag_value(args, "-mcp_lua_mount", "");
    if (!ov.empty()) {
        std::string root, oerr, why;
        if (!lua_mount::normalize_root(ov, root, oerr)) logx::warn("-mcp_lua_mount ignored: %s", oerr.c_str());
        else if (!(oerr = lua_mount::refuse_mount(root, cfg.game_dir, util::has_flag(args, "-mcp_lua_mount_allow_shadow") ||
                                                  util::has_flag(util::split_args(plat::process_command_line()), "-mcp_lua_mount_allow_shadow"))).empty())
            logx::warn("-mcp_lua_mount ignored: %s", oerr.c_str());
        else if (!lua_mount::supported(&why)) logx::warn("-mcp_lua_mount ignored: %s", why.c_str());
        else {
            nlohmann::json r = lua_mount::set(root, false);
            if (!r.value("ok", false)) logx::warn("-mcp_lua_mount failed: %s", r.dump().c_str());
        }
    }

    if (cfg.test_client) setup_early_files(cfg, args);

    cfg.port = httpsrv::start(cfg.base_port, 16, cfg.token);
    if (cfg.port == 0) {
        logx::warn("refused: no free port between %d and %d", cfg.base_port, cfg.base_port + 15);
        return false;
    }
    cfg.instance_id = std::string(agent::mode_name()) + "-" + std::to_string(plat::process_id());
    mcp::set_instructions(resources::instructions());
    coordinator::start();
    events::start_watchdog(5.0);
    logx::info("active: mode %s, instance %s, http://127.0.0.1:%d/mcp (console capture: %s, token: %s)", agent::mode_name(),
               cfg.instance_id.c_str(), cfg.port, cm.c_str(), tok_path.c_str());
    logx::info("to connect Claude Code or another MCP client, type mcpagent_setup in this console");
    if (g_bootstrap) logx::info("first run: loaded by the server autorun, now attached to the main menu state");
    if (cfg.mode == agent::Mode::Client) {
        // Keep the main-menu loader installed and up to date (game updates overwrite menu.lua).
        lua_State *hostL = g_host_L;
        auto compiles = [hostL](const std::string &src, std::string &cerr) {
            const auto &A = lua::api();
            int top = A.gettop(hostL);
            bool ok = A.loadbuffer(hostL, src.data(), src.size(), "=menu.lua") == 0;
            if (!ok) cerr = lua::tostring(hostL, -1);
            A.settop(hostL, top);
            return ok;
        };
        std::string ierr, state = installer::ensure_menu_patch(cfg.game_dir, ierr, compiles);
        if (state.empty()) logx::warn("could not install the main-menu loader: %s", ierr.c_str());
        else if (state != "unchanged") {
            logx::info("main-menu loader %s in lua/menu/menu.lua (from the next game start the module loads at the main menu)",
                       state.c_str());
            agent::notify_player("gmod-mcp is installed and running. To connect Claude Code, open the console (~) and type: mcpagent_setup");
        }
    }
    return true;
}

static int open_impl(lua_State *L);

// Entry point. No exception may reach the game: one would end the game process.
EXPORT int gmod13_open(lua_State *L) {
    try {
        return open_impl(L);
    } catch (const std::exception &ex) {
        logx::warn("not loaded: unexpected error during start-up: %s", ex.what());
    } catch (...) {
        logx::warn("not loaded: unexpected error during start-up");
    }
    // Caught, so not a crash: the crash guard's marker is already gone (unwinding), the next start may try again.
    g_disabled = true;
    return 0;
}

// Removes this process's crash-guard marker when the first load is over, by any path except a crash.
struct CrashGuardEnd {
    std::string dir;
    ~CrashGuardEnd() {
        if (!dir.empty()) crashguard::end(dir, plat::process_id());
    }
};

static int open_impl(lua_State *L) {
    logx::init();
    if (g_disabled) return 0;
    CrashGuardEnd guard;
    if (!g_started && util::has_flag(util::split_args(command_line()), "-mcp")) {
        // If the game crashes during the first load, the next launch skips the module once (no crash loop). One marker
        // per process: test clients started together do not take each other's load for a crash.
        std::string dir = plat::current_directory() + "/garrysmod/data/mcpagent";
        // Issue #55: a dedicated server (its program is named srcds) or a test client is closed while it starts all the time.
        auto words = util::split_args(command_line()), exact = util::split_args(plat::process_command_line());
        std::string exe = exact.empty() ? "" : exact[0];
        exe = exe.substr(exe.find_last_of("/\\") + 1);
        bool test_process = exe.rfind("srcds", 0) == 0 || util::has_flag(words, "-mcp_test_client");
        auto r = crashguard::begin(dir, plat::process_id(), plat::process_start_stamp, test_process);
        for (const auto &n : r.notes) logx::warn("%s", n.c_str());
        if (r.skip) {
            g_disabled = true;
            return 0;
        }
        guard.dir = dir;
    }
    std::string e;
    if (!lua::load(e) || !realms::init(e)) {
        logx::warn("initialization failed: %s", e.c_str());
        g_disabled = true;
        return 0;
    }
    if (!g_started) {
        bool ok = start(L);
        if (ok) register_pump(g_host_L);
        if (!ok) {
            g_disabled = true;
            return 0;
        }
        g_started = true;
        // Dedicated server or first run from a listen/singleplayer server state: this is the first map's server state.
        if (global_true(L, "SERVER") && !global_true(L, "MENU_DLL")) {
            g_server_L = L;
            agent::on_server_state_open();
        }
        return 0;
    }
    // Already running. Client mode: the module lives in the menu state; another state requiring it (the server autorun
    // of every map) is a no-op. Dedicated mode: the server state is new after each map change, re-register the pump.
    // A new server state (client mode too: the autorun loader requires the module in each map's server state) is a new
    // map load; the earliest moment the module can tell, before the pump sees the realm and before most autorun files.
    if (global_true(L, "SERVER") && !global_true(L, "MENU_DLL")) {
        g_server_L = L;
        agent::on_server_state_open();
    }
    if (agent::config().mode == agent::Mode::Dedicated) {
        g_host_L = L;
        register_pump(L);
    }
    return 0;
}

EXPORT int gmod13_close(lua_State *L) {
    if (!g_started) return 0;
    if (agent::config().mode == agent::Mode::Client && L == g_host_L) {
        // Menu state closing = game shutting down.
        coordinator::say_goodbye();
        coordinator::stop();
        events::stop_watchdog();
        httpsrv::stop();
        jobs::cancel_all();
        console::uninstall();
        g_started = false;
        g_disabled = true;
    }
    if (L == g_server_L) {
        g_server_L = nullptr;
        agent::on_server_state_close();
    }
    // In srcds, the server state is recreated on every map: the HTTP server keeps running, the pump will be re-registered.
    return 0;
}
