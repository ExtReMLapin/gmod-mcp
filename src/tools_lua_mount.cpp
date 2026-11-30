// Tool: lua_mount (per-instance Lua mount: a folder searched before every addon, in this game process only).
#include "agent.h"
#include "jobs.h"
#include "mcp.h"
#include "lua_mount.h"
#include "tools.h"

namespace tools {

static json lua_mount_tool(const json &args) {
    // The engine's file system is not reached on a dedicated server: say so before anything else (nothing to chase).
    if (agent::config().mode != agent::Mode::Client)
        return agent::err("unsupported", "the Lua mount is not supported on a dedicated server (srcds): use it on a game client (instances_launch {lua_mount})");
    bool set = args.contains("path");
    std::string root;
    // The path is checked first, on any platform, before touching the game's main thread.
    if (set && args["path"].is_string() && !args["path"].get<std::string>().empty()) {
        std::string e;
        if (!lua_mount::normalize_root(args["path"].get<std::string>(), root, e)) return agent::err("invalid_params", e);
        std::string code;
        e = lua_mount::refuse_mount(root, agent::config().game_dir, args.value("allow_shadow", false), &code);
        if (!e.empty()) return agent::err(code, e);
    }
    std::string why;
    if (!lua_mount::supported(&why)) return agent::err("unsupported_platform", why);
    bool empty_cache = args.value("empty_cache", true);
    json r = jobs::run_on_main([=] { return set ? lua_mount::set(root, empty_cache) : lua_mount::info(); }, 10.0);
    if (jobs::is_timeout(r))
        return agent::err("main_thread_timeout", "the main thread did not respond in time (map loading, freeze or infinite loop?)");
    if (r.is_object() && r.contains("__error")) return agent::err("internal", r["__error"].get<std::string>());
    // Issue #9: with a map loaded, ask each realm's file system whether it really serves the folder (the engine takes paths
    // it cannot read into its search paths without a word).
    if (r.is_object() && r.value("ok", false) && r["result"].is_object() && r["result"].value("lua_mount", json()).is_string()) {
        std::string mounted = r["result"]["lua_mount"].get<std::string>();
        json es = lua_mount::folder_present(mounted) ? mount_engine_serves(mount_realms()) : json::object();
        if (!lua_mount::folder_present(mounted)) {  // renamed or deleted since it was mounted
            r["result"]["folder_missing"] = true;
            std::string w = mount_warning(json{{"folder_missing", true}, {"path", mounted}});
            r["result"]["warning"] = r["result"].contains("warning") ? r["result"]["warning"].get<std::string>() + " " + w : w;
        }
        r["result"].update(es);
        if (es.contains("engine_serves_folder") && es["engine_serves_folder"] == json(false)) {
            std::string w = mount_warning(json{{"engine_serves", es["engine_serves"]}, {"engine_serves_folder", false}});
            r["result"]["warning"] = r["result"].contains("warning") ? r["result"]["warning"].get<std::string>() + " " + w : w;
        }
    }
    return r;
}

void register_lua_mount() {
    mcp::register_tool(
        {"lua_mount", "Load Lua from another folder first",
         "Plugs a folder (e.g. the git worktree of an addon: the folder that contains lua/) into THIS game process "
         "only: every Lua lookup of this game then looks there first (autorun, include(), AddCSLuaFile, "
         "file.Read/Find \"LUA\", lua_exec_file, lua_job {path}, lua_check, lua_reload). A file in the folder hides "
         "the installed addon's file of the same Lua path. Only Lua (not materials, sounds, data/): a data file "
         "outside lua/ loads with lua_exec_file {path: absolute, assign_to: \"NAME\"}. IT TAKES EFFECT AT THE NEXT "
         "MAP LOAD: call map_load right after. No autorefresh: status.lua_mount.stale_files lists the changed files; "
         "lua_reload {mounted_changed: true} runs them again. `path`: the addon's root or its lua/ folder; null "
         "removes it; omitted reads the state. Check the result: base_lua_mounted false = remove the folder at once; "
         "engine_serves_folder false = the engine finds none of its files (a path it cannot read): the game runs the "
         "installed code. Windows game clients only (unsupported on srcds).\nDetails: guide, section \"Mounted Lua "
         "folder\" and Tool details, lua_mount.",
         json{{"properties",
               {{"path", {{"type", json::array({"string", "null"})},
                          {"description", "Absolute path of the addon's root (containing lua/) or its lua/ folder, "
                                          "outside the game folder. null or \"\" unmounts it."}}},
                {"empty_cache", {{"type", "boolean"}, {"description", "Empty the engine's Lua file cache (default "
                                                                      "true)."}}},
                {"allow_shadow", {{"type", "boolean"}, {"description", "Mount a folder that replaces base Lua files "
                                                                       "(lua/includes/init.lua...): refused by default "
                                                                       "(shadows_base_lua), it hung a client."}}}}}},
         json{{"destructiveHint", false}, {"idempotentHint", true}}, lua_mount_tool});
}

}  // namespace tools
