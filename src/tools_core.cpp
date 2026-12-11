// Tools: status, lua_exec, lua_exec_file, lua_reload, lua_check, lua_inspect, lua_file_*.
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>

#include "agent.h"
#include "console.h"
#include "coordinator.h"
#include "jobs.h"
#include "benchmode.h"
#include "layout.h"
#include "ljdump.h"
#include "mcp.h"
#include "lua_mount.h"
#include "platform/platform.h"
#include "realms.h"
#include "tools.h"
#include "util.h"

namespace tools {

json ok(json result) { return json{{"ok", true}, {"result", std::move(result)}}; }

json realm_prop(const std::string &desc, bool with_menu) {
    json e = with_menu ? json::array({"menu", "client", "server"}) : json::array({"client", "server"});
    return json{{"type", "string"}, {"enum", e}, {"description", desc}};
}

int default_host_realm() { return agent::config().mode == agent::Mode::Client ? realms::MENU : realms::SERVER; }

int realm_of(const json &args, const char *key, int def) {
    if (!args.contains(key)) return def;
    return realms::parse(args[key].get<std::string>());
}

json rt_realm(const json &args, const char *key, int def, const std::string &tool, const json &payload, double timeout_s) {
    int r = realm_of(args, key, def);
    if (r < 0) return agent::err("invalid_params", std::string(key) + ": unknown realm");
    return agent::rt(r, tool, payload, timeout_s);
}

static bool safe_rel(const std::string &name) {
    if (name.empty() || name.size() > 200) return false;
    if (name[0] == '/' || name[0] == '\\' || name.find(':') != std::string::npos) return false;
    for (char c : name)
        if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.' || c == '/')) return false;
    std::string s = "/" + name + "/";
    if (s.find("/../") != std::string::npos || s.find("/./") != std::string::npos || s.find("//") != std::string::npos) return false;
    // Windows reserved device names (con.lua, nul, com1...) in any path component: writing to them can block.
    static const char *reserved[] = {"con", "prn", "aux", "nul", "com1", "com2", "com3", "com4", "com5", "com6", "com7",
                                     "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    size_t start = 0;
    while (start <= name.size()) {
        size_t end = name.find('/', start);
        if (end == std::string::npos) end = name.size();
        std::string comp = util::to_lower(name.substr(start, end - start));
        std::string stem = comp.substr(0, comp.find('.'));
        for (const char *r : reserved)
            if (stem == r) return false;
        if (!comp.empty() && (comp.back() == '.' || comp.back() == ' ')) return false;
        start = end + 1;
    }
    return true;
}

// A path as shown to the agent: the platform's separators, "." / ".." / doubled separators resolved.
static std::string native_path(const std::string &p) {
    return std::filesystem::u8path(p).lexically_normal().make_preferred().u8string();
}

std::string tmp_path(const std::string &name, std::string &err) {
    if (!safe_rel(name)) {
        err = "invalid name: relative to mcpagent_tmp, characters [A-Za-z0-9_.-/], no '..'";
        return "";
    }
    return native_path(agent::config().tmp_dir + "/" + name);
}

static std::string normalize(std::string p) {
    std::replace(p.begin(), p.end(), '\\', '/');
    return p;
}

// Chunk name for a file, as the engine names it: relative to the game folder (e.g. @lua/mcpagent_tmp/x.lua), or, for
// a file of the mounted Lua folder (lua_mount), relative to that folder's root (@lua/my_addon/x.lua: the engine
// names it through the MOD search path, where the root is listed).
static std::string chunk_for(const std::string &abs) {
    std::string na = normalize(abs), game = normalize(agent::config().game_dir) + "/";
    std::string ov = lua_mount::current();
    if (!ov.empty()) {
        ov = normalize(ov) + "/";
        if (util::to_lower(na).rfind(util::to_lower(ov), 0) == 0) return "@" + na.substr(ov.size());
    }
    if (util::to_lower(na).rfind(util::to_lower(game), 0) == 0) return "@" + na.substr(game.size());
    return "@" + na;
}

// Where a relative path may be, in this order: the temporary directory (lua/mcpagent_tmp/), the mounted Lua folder
// when one is set (lua_mount: <root>/<path>, <root>/lua/<path>, <root>/gamemodes/<path>, ahead of the game like the
// engine does), the game folder (garrysmod/<path>), then where include() looks (lua/, gamemodes/, addons/*/lua/,
// addons/*/gamemodes/).
static std::vector<std::string> lua_candidates(const std::string &rel, bool use_mount = true) {
    namespace fs = std::filesystem;
    const auto &c = agent::config();
    std::vector<std::string> out{c.tmp_dir + "/" + rel};
    std::string ov = use_mount ? lua_mount::current() : std::string();
    if (!ov.empty()) {
        out.push_back(ov + "/" + rel);
        out.push_back(ov + "/lua/" + rel);
        out.push_back(ov + "/gamemodes/" + rel);
    }
    for (const auto &g : {c.game_dir + "/" + rel, c.game_dir + "/lua/" + rel, c.game_dir + "/gamemodes/" + rel}) out.push_back(g);
    std::error_code ec;
    std::vector<std::string> addons;
    for (const auto &e : fs::directory_iterator(fs::u8path(c.game_dir + "/addons"), ec))
        if (e.is_directory(ec)) addons.push_back(e.path().filename().u8string());
    std::sort(addons.begin(), addons.end());
    for (const auto &a : addons) {
        out.push_back(c.game_dir + "/addons/" + a + "/lua/" + rel);
        out.push_back(c.game_dir + "/addons/" + a + "/gamemodes/" + rel);
    }
    for (auto &o : out) o = native_path(o);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// Fewer turns: the file names, in the folders where the path could have been, that are close to the one typed (a new line, then
// "Close names: a.lua, b.lua.", or nothing): a typo in a path is not followed by a listing call. `candidates` are the paths tried.
static std::string close_file_names(const std::string &typed_rel, const std::vector<std::string> &candidates) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::string dir_part;
    size_t slash = typed_rel.find_last_of("/\\");
    if (slash != std::string::npos) dir_part = typed_rel.substr(0, slash + 1);
    std::string typed = typed_rel.substr(slash == std::string::npos ? 0 : slash + 1);
    std::vector<std::string> names;
    for (const auto &c : candidates) {
        fs::path parent = fs::u8path(c).parent_path();
        if (!fs::is_directory(parent, ec)) continue;
        for (const auto &e : fs::directory_iterator(parent, ec)) {
            names.push_back(e.path().filename().u8string());
            if (names.size() >= 20000) break;
        }
    }
    std::vector<std::string> close = util::close_names(typed, names);
    if (close.empty()) return "";
    std::string out = "\nClose names: ";
    for (size_t i = 0; i < close.size(); ++i) out += (i ? ", " : "") + dir_part + close[i];
    return out + ".";
}

// Resolves a Lua path given by the agent: absolute, or relative (see lua_candidates). With allow_dir, a folder matches
// too. On failure, err lists every place that was tried.
bool resolve_lua_path(const std::string &path_in, bool allow_dir, std::string &abs, std::string &err, bool use_mount) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto fits = [&](const std::string &p) {
        fs::path fp = fs::u8path(p);
        return fs::is_regular_file(fp, ec) || (allow_dir && fs::is_directory(fp, ec));
    };
    if (fs::u8path(path_in).is_absolute()) {
        abs = native_path(path_in);
        if (fits(abs)) return true;
        err = std::string(allow_dir ? "file or folder" : "file") + " not found: " + abs + close_file_names(abs, {abs});
        return false;
    }
    std::string rel = normalize(path_in);
    while (rel.size() > 2 && rel.compare(0, 2, "./") == 0) rel.erase(0, 2);
    while (!rel.empty() && rel.back() == '/') rel.pop_back();
    if (!safe_rel(rel)) {
        err = "invalid path: absolute, or relative with characters [A-Za-z0-9_.-/] and no '..'";
        return false;
    }
    std::vector<std::string> tried = lua_candidates(rel, use_mount);
    for (const auto &c : tried)
        if (fits(c)) {
            abs = c;
            return true;
        }
    err = std::string(allow_dir ? "file or folder" : "file") + " '" + rel + "' not found; tried:";
    for (const auto &c : tried) err += "\n  " + c;
    err += close_file_names(rel, tried);
    return false;
}

bool resolve_lua_file(const std::string &path, std::string &abs, std::string &chunkname, std::string &err) {
    if (!resolve_lua_path(path, false, abs, err)) return false;
    chunkname = chunk_for(abs);
    return true;
}

// Every file a relative path fits, in the order lua_exec_file would take them (the first one runs). Empty for an absolute path.
std::vector<std::string> lua_matches(const std::string &path_in) {
    namespace fs = std::filesystem;
    std::vector<std::string> out;
    if (fs::u8path(path_in).is_absolute()) return out;
    std::string rel = normalize(path_in);
    while (rel.size() > 2 && rel.compare(0, 2, "./") == 0) rel.erase(0, 2);
    while (!rel.empty() && rel.back() == '/') rel.pop_back();
    if (!safe_rel(rel)) return out;
    std::error_code ec;
    for (const auto &c : lua_candidates(rel, true)) {
        if (!fs::is_regular_file(fs::u8path(c), ec)) continue;
        // The same file reached through two roots (the mounted folder is an installed addon's own folder) is one match.
        bool dup = false;
        for (const auto &o : out) dup = dup || fs::equivalent(fs::u8path(o), fs::u8path(c), ec);
        if (!dup) out.push_back(c);
    }
    return out;
}

// Which file a Lua tool ran (Issue #29): the real path, whether it is the mounted folder's copy, and the other files the same
// path fits (the one that ran is the first of the list the tool searches; the others did not run).
json file_provenance(const std::string &abs, const std::vector<std::string> &others) {
    json out{{"file", native_path(abs)}, {"from_mount", !lua_mount::rel_in_mount(abs).empty()}};
    if (!others.empty()) {
        out["other_matches"] = json::array();
        for (const auto &o : others) out["other_matches"].push_back(native_path(o));
    }
    return out;
}

// What a reload cannot update, read from the text of the file (Issues #25 and #32): sentences for the answer's `note`.
std::vector<std::string> reload_notes(const std::string &code) {
    std::vector<std::string> notes;
    if (code.find("AddCSLuaFile") != std::string::npos)
        notes.push_back("this file calls AddCSLuaFile: a reload runs it in the realms asked for (the client realm too), but clients only receive "
                        "new or changed files from the server at the next map load or reconnect. Code that include()s such a file on a client "
                        "that did not get it fails until then (map_load, or lua_reload with realms [\"client\"] on the machine that hosts the game).");
    // A top-level `local X = {` that also gets `function X:m()` / `function X.m()` / `X.__index`: a class. Running the file again builds
    // a new table, and the objects made before keep the old one with its old methods.
    std::vector<std::string> locals, owners;
    auto ident_at = [](const std::string &l, size_t i, std::string &id) {
        size_t j = i;
        while (j < l.size() && (std::isalnum((unsigned char)l[j]) || l[j] == '_')) ++j;
        id = l.substr(i, j - i);
        return j;
    };
    size_t pos = 0;
    while (pos <= code.size()) {
        size_t eol = code.find('\n', pos);
        if (eol == std::string::npos) eol = code.size();
        std::string l = code.substr(pos, eol - pos);
        pos = eol + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        std::string id;
        if (l.compare(0, 6, "local ") == 0) {
            size_t j = ident_at(l, 6, id);
            while (j < l.size() && l[j] == ' ') ++j;
            if (!id.empty() && j < l.size() && l[j] == '=' && (j + 1 >= l.size() || l[j + 1] != '=')) {
                ++j;
                while (j < l.size() && l[j] == ' ') ++j;
                if (j < l.size() && l[j] == '{') locals.push_back(id);
            }
        } else if (l.compare(0, 9, "function ") == 0) {
            size_t j = ident_at(l, 9, id);
            if (!id.empty() && j < l.size() && (l[j] == ':' || l[j] == '.')) owners.push_back(id);
        } else if (!l.empty() && (std::isalpha((unsigned char)l[0]) || l[0] == '_')) {
            size_t j = ident_at(l, 0, id);
            if (!id.empty() && l.compare(j, 8, ".__index") == 0) owners.push_back(id);
        }
    }
    std::string names;
    size_t count = 0;
    std::vector<std::string> counted;  // each class once (a name given twice, or one that is the end of another, is not a duplicate by substring)
    for (const auto &n : locals)
        if (std::find(owners.begin(), owners.end(), n) != owners.end() && std::find(counted.begin(), counted.end(), n) == counted.end()) {
            counted.push_back(n);
            if (++count <= 3) names += (names.empty() ? "" : ", ") + n;
        }
    if (count)
        notes.push_back("this file builds a local table with methods (" + names + (count > 3 ? ", ..." : "") +
                        "): a reload makes a new table, and objects created before it keep the old table and its old methods "
                        "(a method the new version added fails on them). Rebuild those objects, or map_load.");
    return notes;
}

// Issue #25: a file that looks shared (sh_*.lua, shared.lua, or one that calls AddCSLuaFile) reloaded in one realm only. The other
// half has not run, and for a NEW file the order matters: the server half goes first (it may register something the client half
// reads, e.g. a replicated convar), then the client half, with `realms` set (a client that never got the file does not get it otherwise).
// Empty when the file does not look shared, or both realms ran, or there is no client realm to run it in (srcds).
std::string shared_reload_note(const std::string &file_name, const std::string &code, const std::vector<int> &ran) {
    if (ran.size() != 1 || (ran[0] != realms::SERVER && ran[0] != realms::CLIENT)) return "";
    if (agent::config().mode == agent::Mode::Dedicated) return "";
    std::string l = util::to_lower(file_name);
    l = l.substr(l.find_last_of("/\\") == std::string::npos ? 0 : l.find_last_of("/\\") + 1);
    if (l.rfind("sh_", 0) != 0 && l != "shared.lua" && code.find("AddCSLuaFile") == std::string::npos) return "";
    return std::string("this file looks shared and ran in the ") + realms::name(ran[0]) + " realm only. A new shared file must be reloaded with `realms` set, "
           "`server` first, then `client` (a client that never got the file does not receive it otherwise, and a server half that registers something "
           "the client half reads has to run first): {\"realms\": [\"server\", \"client\"]}.";
}

// `fields`: keeps only these keys of each returned table (e.g. a test's verdict out of a large result).
// Issue #36: a projection that would keep no key of any returned table is NOT applied (the result of a lua_job is delivered only
// once: a wrong key must not turn a multi-minute run into {}); the values come back whole and `fields_note` names the keys the
// tables had. When some keys are kept, the requested keys that no table had are named.
json project_values(json r, const json &args) {
    if (!args.contains("fields") || !r.value("ok", false) || !r.contains("result")) return r;
    json &res = r["result"];
    if (!res.contains("values") || !res["values"].is_array()) return r;
    std::vector<std::string> wanted;
    for (const auto &f : args["fields"])
        if (f.is_string()) wanted.push_back(f.get<std::string>());
    // Issue #11: say so when there was nothing to project (e.g. util.TableToJSON returns a string).
    size_t projected_tables = 0;
    std::string seen;
    std::vector<std::string> table_keys, found;  // the keys the tables had (in order, once each), the requested keys some table had
    for (auto &v : res["values"]) {
        if (!v.is_object()) {
            const char *kind = v.is_string() ? "string" : v.is_array() ? "array" : v.is_null() ? "nil" : "number or boolean";
            if (seen.find(kind) == std::string::npos) seen += (seen.empty() ? "" : ", ") + std::string(kind);
            continue;
        }
        ++projected_tables;
        for (auto it = v.begin(); it != v.end(); ++it)
            if (std::find(table_keys.begin(), table_keys.end(), it.key()) == table_keys.end()) table_keys.push_back(it.key());
        for (const auto &w : wanted)
            if (v.contains(w) && std::find(found.begin(), found.end(), w) == found.end()) found.push_back(w);
    }
    auto list = [](const std::vector<std::string> &v, size_t max) {
        std::string o;
        for (size_t i = 0; i < v.size() && i < max; ++i) o += (i ? ", " : "") + v[i];
        if (v.size() > max) o += ", ... (" + std::to_string(v.size()) + " keys in all)";
        return o;
    };
    if (projected_tables > 0 && found.empty()) {
        res["fields_note"] = "none of the `fields` (" + list(wanted, 20) + ") is a key of the returned table, so the values came back whole (a projection would have given {}). "
                             "The table has: " + list(table_keys, 20) + ".";
        return r;
    }
    for (auto &v : res["values"]) {
        if (!v.is_object()) continue;
        json kept = json::object();
        for (const auto &w : wanted)
            if (v.contains(w)) kept[w] = v[w];
        v = std::move(kept);
    }
    res["projected"] = args["fields"];
    if (projected_tables == 0)
        res["fields_note"] = std::string("`fields` projected nothing: none of the returned values is a table with named keys (") +
                             (seen.empty() ? "no value was returned" : "got: " + seen) +
                             "), so the result came back whole. `fields` only keeps keys of returned tables: return the table itself, "
                             "or if the value is a JSON string (util.TableToJSON) return util.JSONToTable(it) instead, "
                             "or drop `fields`.";
    else {
        std::vector<std::string> missing;
        for (const auto &w : wanted)
            if (std::find(found.begin(), found.end(), w) == found.end() && std::find(missing.begin(), missing.end(), w) == missing.end()) missing.push_back(w);
        if (!missing.empty()) res["fields_note"] = "not keys of the returned table(s), so not in the answer: " + list(missing, 20) + ".";
    }
    return r;
}

json project_keys(json r, const json &args) {
    if (!args.contains("fields") || !r.value("ok", false) || !r.contains("result") || !r["result"].is_object()) return r;
    json kept = json::object();
    for (const auto &f : args["fields"])
        if (f.is_string() && r["result"].contains(f.get<std::string>())) kept[f.get<std::string>()] = r["result"][f.get<std::string>()];
    kept["projected"] = args["fields"];
    r["result"] = std::move(kept);
    return r;
}

static json status_tool(const json &args) {
    const auto &c = agent::config();
    double since = jobs::seconds_since_last_frame();
    bool stalled = since > 5.0;
    json realms_j = json::object();
    for (int r = 0; r < realms::COUNT; ++r) {
        if (c.mode == agent::Mode::Dedicated && r != realms::SERVER) continue;
        realms_j[realms::name(r)] = json{{"available", agent::realm_present(r)},
                                         {"runtime", agent::realm_injected(r)},
                                         {"generation", agent::generation(r)}};
    }
    json s{{"instance", c.instance_id},
           {"mode", agent::mode_name()},
           {"agent_version", c.version},
           {"platform", plat::platform_tag()},
           {"pid", plat::process_id()},
           {"port", c.port},
           {"coordinator", coordinator::is_coordinator()},
           {"coordinator_link", coordinator::link_state()},
           {"uptime_s", console::uptime()},
           {"frames", jobs::frame_count()},
           {"last_tick_age_s", since},
           {"main_thread_stalled", stalled},
           {"loading", agent::map_loading()},  // issue #8: the flag instances_list reports (menu.loading is the raw IsInLoading)
           {"perf", jobs::frame_stats()},
           {"realms", realms_j},
           {"client_lock", agent::lock_status()},
           {"layout_check", layout::report()},  // the fixed vtable slots and offsets the module uses, checked before use (layout.h)
           {"console_capture", console::method()},
           {"tmp_dir", c.tmp_dir},
           {"game_dir", c.game_dir},
           {"pending_jobs", jobs::pending()}};
    if (c.mode == agent::Mode::Dedicated) s["bench_mode"] = benchmode::status();  // issue #46: dedicated server benchmark mode
    if (c.early_lua) {  // Issue #20: the early Lua of a test client: is its autorun file mounted (does it run before the addons)?
        json el{{"mounted", c.early_mount}};
        if (!c.early_error.empty()) el["error"] = c.early_error;
        s["early_lua"] = el;
    }
    if (agent::map_loading_stuck()) {  // issue #8 (I-C1)
        s["loading_stuck"] = true;
        s["loading_stuck_note"] = agent::loading_stuck_note();
    }
    if (stalled) {
        s["warning"] = "the main thread has not run for " + std::to_string((int)since) +
                       " s (long load, freeze or infinite loop). game_terminate remains available.";
        return ok(s);
    }
    double to = args.value("timeout_s", 3.0);
    int host = c.mode == agent::Mode::Client ? realms::MENU : realms::SERVER;
    json h = agent::rt(host, "status", json::object(), to);
    if (h.value("ok", false)) s[c.mode == agent::Mode::Client ? "menu" : "server"] = h["result"];
    else s["host_error"] = h["error"];
    if (c.mode == agent::Mode::Client) {
        if (agent::realm_present(realms::SERVER)) {
            json sv = agent::rt(realms::SERVER, "status", json::object(), to);
            if (sv.value("ok", false)) s["server"] = sv["result"];
        }
        if (agent::realm_present(realms::CLIENT) && agent::lock_status().value("client_allowed", false)) {
            json cl = agent::rt(realms::CLIENT, "status", json::object(), to);
            if (cl.value("ok", false)) s["client"] = cl["result"];
        }
    }
    // Mounted folder (Issue #9): what changed in it since the realms loaded it.
    json lm = mount_state(mount_realms());
    if (!lm.is_null()) s["lua_mount"] = lm;
    // Convenience summary.
    json src = s.contains("server") ? s["server"] : (s.contains("client") ? s["client"] : json());
    if (!src.is_null()) {
        s["map"] = src.value("map", "");
        s["gamemode"] = src.value("gamemode", "");
        s["maxplayers"] = src.value("maxplayers", 0);
    } else {
        s["map"] = nullptr;
        if (s.contains("menu")) {
            s["gamemode"] = s["menu"].value("gamemode", json());
            s["maxplayers"] = s["menu"].value("maxplayers", json());
        }
    }
    if (s.contains("menu")) {
        s["gmod_version"] = s["menu"].value("version", json());
        s["gmod_version_str"] = s["menu"].value("version_str", json());
        s["branch"] = s["menu"].value("branch", json());
    }
    // Frame cap and time scale (a light test client runs at 20 fps: per-frame behaviour differs from a normal game).
    json hostj = s.contains("menu") ? s["menu"] : (s.contains("server") ? s["server"] : json());
    if (!hostj.is_null()) {
        s["fps_max"] = hostj.value("fps_max", json());
        s["host_timescale"] = hostj.value("host_timescale", json());
    }
    return project_keys(ok(s), args);
}

// What the Lua runtime gets for one chunk. `tool` is the tool that sends it (lua_exec, lua_exec_file or lua_reload): the runtime
// records it for hook_list (Issue #34). The hook guard (Issue #15) wraps the hooks of code the agent typed only: a file run by
// lua_exec_file or lua_reload registers its hooks exactly as the game would (Issue #33), so the payload says hook_guard 0 unless
// lua_exec_file was given one (an explicit opt-in); lua_reload has no such argument and never wraps.
json exec_payload(const json &args, const std::string &code, const std::string &chunk, const std::string &tool) {
    json p{{"code", code}, {"chunkname", args.value("chunkname", chunk)}, {"tool", tool}};
    for (const char *k : {"budget", "jit", "depth", "limit", "max_string", "hook_guard", "assign_to"})
        if (args.contains(k)) p[k] = args[k];
    if (tool == "lua_reload" || (tool == "lua_exec_file" && !args.contains("hook_guard"))) p["hook_guard"] = 0;
    return p;
}

// How long the caller waits for the game. There is no budget inside the game by default: an infinite loop freezes it,
// and this wait (timeout_s, default 60 s, or budget + 10 s) is how the caller finds out.
static double exec_timeout(const json &args) {
    if (args.contains("timeout_s")) return args["timeout_s"].get<double>();
    bool off = args.contains("jit") && args["jit"].is_boolean() && args["jit"].get<bool>();
    if (args.contains("budget") && !off) return args["budget"].get<double>() + 10.0;
    return 60.0;
}

// Issue #47: RunConsoleCommand / game.ConsoleCommand only queue the command; the engine runs it at the end of the frame and prints a
// refusal (cheat command without sv_cheats, unknown command) then. When the code queued some, wait two frames so that the refusal is
// in the console (and in this call's `new_errors`) before the answer goes out.
static void wait_for_queued_console_commands(const json &r) {
    if (r.value("ok", false) && r["result"].is_object() && r["result"].value("queued_console_commands", 0) > 0)
        wait_frames_tool(json{{"n", 2}, {"timeout_s", 2.0}});
}

static json lua_exec_tool(const json &args) {
    json r = rt_realm(args, "realm", default_host_realm(), "lua_exec", exec_payload(args, args["code"], "=mcpagent:lua_exec", "lua_exec"), exec_timeout(args));
    wait_for_queued_console_commands(r);
    return project_values(std::move(r), args);
}

static json lua_exec_file_tool(const json &args) {
    std::string abs, chunk, e;
    if (!resolve_lua_file(args["path"], abs, chunk, e)) return agent::err("not_found", e);
    std::string code;
    if (!plat::read_file(abs, code)) return agent::err("io_error", "cannot read: " + abs);
    json r = rt_realm(args, "realm", default_host_realm(), "lua_exec", exec_payload(args, code, chunk, "lua_exec_file"), exec_timeout(args));
    wait_for_queued_console_commands(r);
    if (r.value("ok", false)) {
        // Issue #29: which file ran (the first match of the lookup order), and whether it is the mounted folder's copy.
        std::vector<std::string> all = lua_matches(args["path"]);
        std::vector<std::string> others;
        for (size_t i = 0; i < all.size(); ++i)
            if (native_path(all[i]) != native_path(abs)) others.push_back(all[i]);
        json pv = file_provenance(abs, others);
        for (auto it = pv.begin(); it != pv.end(); ++it) r["result"][it.key()] = it.value();
    }
    return project_values(std::move(r), args);
}

// Finds a Lua file the way include() names it ("autorun/x.lua", "mygm/gamemode/init.lua"), or a path relative to the
// game folder ("lua/...", "addons/<name>/lua/..."), or an absolute path. Every match is returned, in the engine's order (the mounted folder first, then the game folder).
std::vector<std::string> find_game_lua(const std::string &path, std::string &err) {
    namespace fs = std::filesystem;
    std::vector<std::string> out;
    std::error_code ec;
    if (fs::u8path(path).is_absolute()) {
        if (fs::is_regular_file(fs::u8path(path), ec)) out.push_back(path);
        else err = "file not found: " + path;
        return out;
    }
    std::string rel = normalize(path);
    if (!safe_rel(rel)) {
        err = "invalid path: relative, characters [A-Za-z0-9_.-/], no '..'";
        return out;
    }
    const std::string game = agent::config().game_dir;
    auto add = [&](const std::string &p) {
        if (!fs::is_regular_file(fs::u8path(p), ec) || std::find(out.begin(), out.end(), p) != out.end()) return;
        for (const auto &o : out)  // the same file through another root (the mounted folder is an installed addon's own folder)
            if (fs::equivalent(fs::u8path(o), fs::u8path(p), ec)) return;
        out.push_back(p);
    };
    std::string low = util::to_lower(rel);
    // The mounted Lua folder first, like the engine.
    std::string ov = lua_mount::current();
    if (!ov.empty()) {
        if (low.rfind("lua/", 0) == 0 || low.rfind("gamemodes/", 0) == 0) add(ov + "/" + rel);
        add(ov + "/lua/" + rel);
        add(ov + "/gamemodes/" + rel);
    }
    if (low.rfind("lua/", 0) == 0 || low.rfind("addons/", 0) == 0 || low.rfind("gamemodes/", 0) == 0) add(game + "/" + rel);
    add(game + "/lua/" + rel);
    add(game + "/gamemodes/" + rel);
    std::vector<std::string> addons;
    for (const auto &e : fs::directory_iterator(fs::u8path(game + "/addons"), ec))
        if (e.is_directory(ec)) addons.push_back(e.path().filename().u8string());
    std::sort(addons.begin(), addons.end());
    for (const auto &a : addons) {
        add(game + "/addons/" + a + "/lua/" + rel);
        add(game + "/addons/" + a + "/gamemodes/" + rel);
    }
    if (out.empty()) err = "no file '" + rel + "' under lua/, gamemodes/ or addons/*/lua|gamemodes/, nor relative to the game folder";
    return out;
}

// Realms a file runs in, from GMod's naming conventions (folders server/ client/, prefixes sv_ cl_).
static std::vector<int> default_realms(const std::string &chunk) {
    std::string l = util::to_lower(chunk);
    std::string file = l.substr(l.find_last_of('/') + 1);
    if (l.find("/server/") != std::string::npos || file.rfind("sv_", 0) == 0 || file == "init.lua") return {realms::SERVER};
    if (l.find("/client/") != std::string::npos || file.rfind("cl_", 0) == 0 || file == "cl_init.lua") return {realms::CLIENT};
    if (l.find("lua/menu/") != std::string::npos) return {realms::MENU};
    return {realms::SERVER, realms::CLIENT};
}

// ---- Mounted folder: provenance, changes since load, reload (Issue #9) ----

// Where a function came from. `source` is debug.getinfo's, as the engine names the file: "@lua/pba/x.lua" for a file
// of the mounted folder (named from its root) AND for the same Lua path inside a .gma or the game's lua/ folder, so the
// name alone cannot tell. The module knows what the engine was told: if the mounted folder was put in front of this
// realm's Lua path right before the realm loaded (recorded at that moment, with the folder's files), or the file was
// run again from it with lua_reload, the realm's copy came from the mount.
json source_provenance(int realm, const std::string &source) {
    json out{{"from_mount", false}};
    if (source.empty() || source[0] != '@') {
        out["provenance"] = "no_file";
        return out;
    }
    std::string rel = source.substr(1), root = lua_mount::current();
    std::error_code ec;
    bool has = false;
    std::string mfile;
    if (!root.empty() && !std::filesystem::u8path(rel).is_absolute()) {
        mfile = native_path(root + "/" + rel);
        has = std::filesystem::is_regular_file(std::filesystem::u8path(mfile), ec);
    }
    out["mount_has_file"] = has;
    bool reloaded = false;
    if (!mfile.empty() && lua_mount::loaded_from_mount(realm, rel, &reloaded)) {
        out["from_mount"] = true;
        out["disk"] = mfile;
        out["provenance"] = reloaded ? "reloaded_from_mount" : "mount_in_place_at_load";
        if (!has) out["provenance_note"] = "the file was in the mounted folder when this realm loaded it and has been deleted since";
        return out;
    }
    // The mounted folder changed since this realm loaded (another folder or none, no map load): the realm still runs the copy of
    // the folder it loaded with.
    std::string old = std::filesystem::u8path(rel).is_absolute() ? std::string() : lua_mount::loaded_from_other_mount(realm, rel);
    if (!old.empty()) {
        std::string ofile = native_path(old + "/" + rel);
        out["provenance"] = "mount_changed_since_load";
        out["loaded_from"] = old;
        std::string now = root.empty() ? "no folder is mounted now" : "the mounted folder is " + root + " now";
        std::string note = "this realm loaded the file from the mounted folder " + old + ", which is " +
                           (root.empty() ? "no longer mounted" : "not the mounted folder any more") + " (" + now + "): it still runs that copy until map_load";
        if (std::filesystem::is_regular_file(std::filesystem::u8path(ofile), ec)) out["disk"] = ofile;
        else note += ". The file was deleted from that folder since";
        out["provenance_note"] = note;
        return out;
    }
    std::string abs, e;
    if (resolve_lua_path(rel, false, abs, e, false)) {
        out["disk"] = abs;
        out["provenance"] = "installed";
    } else {
        out["provenance"] = "not_on_disk";  // inside a .gma, or only on the server that sent it
    }
    if (has)
        out["provenance_note"] = "the mounted folder has a file of this name, but this realm did not load it from there (the folder was "
                      "mounted after the realm loaded, or the file was added to it since): map_load, or lua_reload the file";
    return out;
}

static const char *realm_name_of(int r) { return realms::name(r); }

// Realms with a Lua state and the module's runtime in it where mounted files matter (client only if it is ours to touch).
std::vector<int> mount_realms() {
    std::vector<int> rs;
    for (int r : {realms::SERVER, realms::CLIENT}) {
        if (!agent::realm_present(r) || !agent::realm_injected(r)) continue;
        if (r == realms::CLIENT && !agent::lock_status().value("client_allowed", false)) continue;
        rs.push_back(r);
    }
    return rs;
}

static std::function<json(int, const std::vector<lua_mount::Probe> &)> g_mount_probe;

void set_mount_probe_for_tests(std::function<json(int, const std::vector<lua_mount::Probe> &)> fn) { g_mount_probe = std::move(fn); }

// Asks one realm's file system about a few files of the mounted folder (Issue #9): answers [{exists, time?}] or null.
static json ask_engine(int realm, const std::vector<lua_mount::Probe> &probes) {
    if (g_mount_probe) return g_mount_probe(realm, probes);
    if (!agent::realm_present(realm) || !agent::realm_injected(realm)) return nullptr;
    json files = json::array();
    for (const auto &p : probes) files.push_back({{"name", p.name}});
    json r = agent::rt(realm, "mount_probe", json{{"files", files}}, 5.0);
    if (!r.value("ok", false) || !r["result"].is_object() || !r["result"].contains("answers")) return nullptr;
    return r["result"]["answers"];
}

// {engine_serves: {realm: bool}, engine_serves_folder: true|false|null}: what the realms' file systems say about the folder.
json mount_engine_serves(const std::vector<int> &rs) {
    json serves = json::object();
    bool any_true = false, any_false = false;
    for (int r : rs) {
        auto probes = lua_mount::pick_probes(lua_mount::probe_sample(r));
        if (probes.empty()) continue;
        json v = lua_mount::probes_verdict(probes, ask_engine(r, probes));
        if (v.is_null()) continue;
        serves[realm_name_of(r)] = v;
        (v.get<bool>() ? any_true : any_false) = true;
    }
    return json{{"engine_serves", serves}, {"engine_serves_folder", any_false ? json(false) : any_true ? json(true) : json(nullptr)}};
}

// status.lua_mount and the map_load check. null when no folder is mounted.
json mount_state(const std::vector<int> &rs) {
    std::string root = lua_mount::current();
    if (root.empty()) return nullptr;
    json st{{"path", root}};
    json with = json::object(), without = json::array();
    std::map<std::string, json> files;
    // Issue #9: a folder renamed or deleted since it was mounted serves nothing; every file would only show up as "deleted".
    bool missing = !lua_mount::folder_present(root);
    if (missing) st["folder_missing"] = true;
    // One scan of the folder for every realm (a big folder costs seconds to stat), and none when no realm has a record.
    lua_mount::Files now;
    bool scanned = false;
    for (int r : rs) {
        bool w = lua_mount::realm_loaded_with_mount(r);
        with[realm_name_of(r)] = w;
        if (!w) without.push_back(realm_name_of(r));
        if (missing) continue;
        if (!scanned && lua_mount::has_record(r)) {
            now = lua_mount::scan_files(root);
            scanned = true;
        }
        for (const auto &c : lua_mount::changed_files(r, now)) {
            auto runs_in = default_realms(c.rel);
            if (std::find(runs_in.begin(), runs_in.end(), r) == runs_in.end()) continue;
            auto it = files.find(c.rel);
            if (it == files.end())
                it = files.emplace(c.rel, json{{"file", c.rel}, {"disk", native_path(root + "/" + c.rel)}, {"reason", c.reason},
                                               {"realms", json::array()}}).first;
            it->second["realms"].push_back(realm_name_of(r));
        }
    }
    json stale = json::array();
    for (auto &kv : files) stale.push_back(std::move(kv.second));
    st["loaded_with_mount"] = with;
    st["realms_without_mount"] = without;
    st["stale_files"] = stale;
    // Issue #9: the engine, not the module's bookkeeping, has the last word: does each realm's file system serve the folder?
    if (!missing) {
        json es = mount_engine_serves(rs);
        st["engine_serves"] = es["engine_serves"];
        st["engine_serves_folder"] = es["engine_serves_folder"];
    }
    std::string w = mount_warning(st);
    if (!w.empty()) st["warning"] = w;
    return st;
}

std::string mount_timeout_hint() {
    std::string root = lua_mount::current();
    if (root.empty()) return "";
    return "A Lua mount is set (" + root + "): a mounted folder can break the game's Lua (a file that replaces a base file, a Lua error in its "
           "autorun, a folder the engine cannot read) and hang the load. errors_since shows the Lua errors of this load, lua_mount {} the "
           "folder's state (base_lua_mounted, engine_serves_folder, folder_missing). If the game does not recover: lua_mount {path: null}, "
           "or close this client and relaunch without lua_mount.";
}

std::string mount_warning(const json &st) {
    if (!st.is_object()) return "";
    std::string out;
    if (st.value("folder_missing", false)) {
        // The rest (stale files, realms that predate the mount) is moot while there is nothing to serve.
        return "mount_folder_missing: the mounted folder " + st.value("path", std::string("?")) +
               " (or its lua/ folder) does not exist any more (renamed, moved or deleted), so the game serves nothing from it and runs the "
               "installed code. Restore it, or mount the right folder with lua_mount {path}, or remove it with lua_mount {path: null}; then map_load.";
    }
    if (st.contains("engine_serves_folder") && st["engine_serves_folder"] == json(false)) {
        out = "The game's file system does not serve this folder's files";
        std::string which;
        if (st.contains("engine_serves") && st["engine_serves"].is_object())
            for (auto it = st["engine_serves"].begin(); it != st["engine_serves"].end(); ++it)
                if (it.value() == json(false)) which += (which.empty() ? "" : "/") + it.key();
        if (!which.empty()) out += " (the " + which + " realm finds none of the files it was asked for)";
        out += ": the game runs the installed code, whatever the module reports as mounted. The path is probably one the engine cannot "
               "read (UNC, junction, over-long or non-ASCII path, a folder moved or deleted). Remove it with lua_mount {path: null}, "
               "mount a plain local path, then map_load.";
    }
    const json &stale = st.contains("stale_files") ? st["stale_files"] : json::array();
    if (stale.is_array() && !stale.empty()) {
        if (!out.empty()) out += " ";
        out += std::to_string(stale.size()) + " file(s) of the mounted folder changed since the game loaded them, so the game still runs the old code: ";
        size_t n = 0;
        for (const auto &f : stale) {
            if (n++) out += ", ";
            if (n > 8) {
                out += "...";
                break;
            }
            out += f.value("file", "");
        }
        out += ". lua_reload {mounted_changed: true} runs them again (or map_load).";
    }
    if (st.contains("realms_without_mount") && st["realms_without_mount"].is_array() && !st["realms_without_mount"].empty()) {
        if (!out.empty()) out += " ";
        out += "The ";
        size_t n = 0;
        for (const auto &r : st["realms_without_mount"]) out += (n++ ? "/" : "") + r.get<std::string>();
        out += " realm did not load with this folder in front (it loaded before the folder was mounted or changed, or its load did not go "
               "through the folder): its code may be another copy than the folder's. map_load loads it again with the folder.";
    }
    return out;
}

// What lua_reload {mounted_changed} runs, from a mount_state: {reload: [{file, disk, realms, reason}], skipped: [{file, why}]}.
// Files that were deleted cannot run; scripted classes (entities, weapons, effects: the engine builds their ENT/SWEP/EFFECT
// table and registers them) are not plain chunks, so running them again is left to an explicit lua_reload {path}.
json plan_mount_reload(const json &st) {
    json plan{{"reload", json::array()}, {"skipped", json::array()}};
    if (!st.is_object() || !st.contains("stale_files")) return plan;
    auto scripted = [](const std::string &rel) {
        std::string l = util::to_lower(rel);
        for (const char *p : {"lua/entities/", "lua/weapons/", "lua/effects/"})
            if (l.rfind(p, 0) == 0) return true;
        return l.find("/entities/") != std::string::npos || l.find("/weapons/") != std::string::npos || l.find("/effects/") != std::string::npos;
    };
    for (const auto &f : st["stale_files"]) {
        std::string rel = f.value("file", "");
        if (f.value("reason", "") == "deleted")
            plan["skipped"].push_back({{"file", rel}, {"why", "deleted from the mounted folder: the game keeps the old code until map_load"}});
        else if (scripted(rel))
            plan["skipped"].push_back({{"file", rel}, {"why", "scripted class file (entity, weapon, effect): the engine builds and registers it, running it again as a plain "
                                                              "chunk would not update the class; map_load, or lua_reload {path} to force it"}});
        else
            plan["reload"].push_back({{"file", rel}, {"disk", f.value("disk", "")}, {"realms", f["realms"]}, {"reason", f.value("reason", "")}});
    }
    return plan;
}

// Runs one file in the given realms (a reload). Files of the mounted folder are recorded as loaded from it, with the file
// time seen BEFORE the read, so an edit during the reload is still reported afterwards.
static json run_file_in_realms(const std::string &abs, const json &args, const std::vector<int> &rs, bool &all_ok, std::string &chunk,
                               std::vector<std::string> *notes = nullptr) {
    long long mt = lua_mount::mtime_of(abs);
    std::string code;
    if (!plat::read_file(abs, code)) {
        all_ok = false;
        return json{{"error", {{"code", "io_error"}, {"message", "cannot read: " + abs}}}};
    }
    chunk = chunk_for(abs);
    if (notes) *notes = reload_notes(code);
    std::string rel = lua_mount::rel_in_mount(abs);
    json per = json::object();
    for (int r : rs) {
        json res = agent::rt(r, "lua_exec", exec_payload(args, code, chunk, "lua_reload"), exec_timeout(args));
        bool rok = res.value("ok", false);
        all_ok = all_ok && rok;
        if (rok && !rel.empty()) lua_mount::note_reloaded(r, lua_mount::current(), rel, mt);
        per[realms::name(r)] = rok ? res["result"] : json{{"error", res.value("error", json())}};
    }
    return per;
}

json mounted_reload_result(const json &st, const json &plan, const json &reloaded, bool all_ok) {
    json out{{"ok", all_ok}, {"mode", "mounted_changed"}, {"path", st["path"]}, {"reloaded", reloaded}, {"skipped", plan["skipped"]},
             {"realms_without_mount", st["realms_without_mount"]}};
    if (reloaded.empty() && plan["skipped"].empty()) out["note"] = "no mounted file changed since the realms loaded them: nothing to reload";
    if (!st["realms_without_mount"].empty())
        out["warning"] = "a realm did not load with the folder in front (see realms_without_mount): the files run here come from the folder, the rest of its code may be another copy: map_load";
    if (all_ok) return ok(out);
    // A file failed in some realm: an error result, like every other tool that fails (isError), with everything that ran in the details.
    std::string msg;
    size_t failed = 0;
    for (const auto &f : reloaded) {
        if (!f.contains("realms") || !f["realms"].is_object()) continue;
        for (auto it = f["realms"].begin(); it != f["realms"].end(); ++it) {
            if (!it.value().is_object() || !it.value().contains("error")) continue;
            const json &e = it.value()["error"];
            if (++failed <= 5)
                msg += (msg.empty() ? "" : "; ") + f.value("file", std::string("?")) + " (" + it.key() + "): " +
                       (e.is_object() ? e.value("code", std::string("error")) + ": " + e.value("message", std::string()) : e.dump());
        }
    }
    if (failed > 5) msg += "; ... " + std::to_string(failed - 5) + " more";
    return agent::err("reload_failed", std::to_string(failed) + " file run(s) failed while running the changed files of the mounted folder again: " + msg +
                                           ". The other files ran: see details.reloaded.", out);
}

static json reload_mounted_changed(const json &args) {
    std::vector<int> present = mount_realms();
    json st = mount_state(present);
    if (st.is_null()) return agent::err("no_mount", "no folder is mounted (lua_mount {path} first): there is nothing to reload from it");
    if (st.value("folder_missing", false)) return agent::err("mount_folder_missing", mount_warning(st));
    json plan = plan_mount_reload(st);
    json reloaded = json::array();
    bool all_ok = true;
    for (const auto &it : plan["reload"]) {
        std::vector<int> rs;
        for (const auto &n : it["realms"]) rs.push_back(realms::parse(n.get<std::string>()));
        std::string chunk;
        std::vector<std::string> notes;
        bool before = all_ok;
        json per = run_file_in_realms(it["disk"].get<std::string>(), args, rs, all_ok, chunk, &notes);
        json entry{{"file", it["file"]}, {"chunkname", chunk}, {"reason", it["reason"]}, {"realms", per}};
        std::string joined;  // Issues #25, #32: what this reload could not update
        for (const auto &n : notes) joined += (joined.empty() ? "" : " ") + n;
        if (!joined.empty() && before == all_ok) entry["note"] = joined;
        reloaded.push_back(std::move(entry));
    }
    return mounted_reload_result(st, plan, reloaded, all_ok);
}

static json lua_reload_tool(const json &args) {
    bool changed = args.value("mounted_changed", false), has_path = args.contains("path");
    if (changed && has_path) return agent::err("invalid_params", "pass either path or mounted_changed, not both");
    if (!changed && !has_path)
        return agent::err("invalid_params", "pass path (one file) or mounted_changed: true (every changed file of the mounted folder)");
    if (changed) return reload_mounted_changed(args);
    std::string e;
    auto found = find_game_lua(args["path"], e);
    if (found.empty()) return agent::err("not_found", e);
    const std::string &abs = found.front();
    std::string probe;
    if (!plat::read_file(abs, probe)) return agent::err("io_error", "cannot read: " + abs);
    std::string chunk = chunk_for(abs);
    std::vector<int> rs;
    if (args.contains("realms")) {
        for (const auto &n : args["realms"]) rs.push_back(realms::parse(n.get<std::string>()));
    } else {
        rs = default_realms(chunk);
        if (agent::config().mode == agent::Mode::Dedicated) {
            // A dedicated server has no client or menu realm: a shared file runs in the server realm only, a client file has nowhere to run.
            rs.erase(std::remove_if(rs.begin(), rs.end(), [](int r) { return r != realms::SERVER; }), rs.end());
            if (rs.empty())
                return agent::err("unsupported", "this file runs in the client or menu realm, which a dedicated server (srcds) does not have");
        }
    }
    bool all_ok = true;
    json per = run_file_in_realms(abs, args, rs, all_ok, chunk);
    json out{{"ok", all_ok}, {"chunkname", chunk}, {"realms", per}};
    json pv = file_provenance(abs, std::vector<std::string>(found.begin() + 1, found.end()));  // Issue #29: file, from_mount, other_matches
    for (auto it = pv.begin(); it != pv.end(); ++it) out[it.key()] = it.value();
    if (found.size() > 1)
        out["warning"] = std::string("several files match this path: the first one was run") +
                         (pv.value("from_mount", false) ? " (the mounted folder's copy, which wins over the installed one)" : "") +
                         "; the others in other_matches did not run (pass a longer or absolute path to pick another)";
    if (all_ok) {  // Issues #25, #32: what this reload could not update, from the text of the file
        std::string notes;
        for (const auto &n : reload_notes(probe)) notes += (notes.empty() ? "" : " ") + n;
        std::string shared = shared_reload_note(abs, probe, rs);  // Issue #25
        if (!shared.empty()) notes += (notes.empty() ? "" : " ") + shared;
        if (!notes.empty()) out["note"] = notes;
    }
    return ok(out);
}

bool is_test_lua_path(const std::string &rel_path) {
    std::string p = util::to_lower(normalize(rel_path));
    size_t slash = p.rfind('/');
    std::string file = slash == std::string::npos ? p : p.substr(slash + 1);
    auto ends = [&](const char *suf) { size_t n = std::strlen(suf); return file.size() >= n && file.compare(file.size() - n, n, suf) == 0; };
    if (file.rfind("test_", 0) == 0 || ends("_test.lua") || ends("_spec.lua")) return true;
    size_t start = 0;
    while (slash != std::string::npos && start < slash) {  // the directory segments, not the file name
        size_t next = p.find('/', start);
        if (next == std::string::npos || next > slash) next = slash;
        std::string seg = p.substr(start, next - start);
        if (seg == "tests" || seg == "test" || seg == "spec" || seg == "specs" || seg == "__tests__") return true;
        start = next + 1;
    }
    return false;
}

static json lua_check_tool(const json &args) {
    constexpr size_t kMaxFiles = 2000, kMaxBytes = 8u << 20;
    bool has_code = args.contains("code"), has_path = args.contains("path");
    if (has_code == has_path) return agent::err("invalid_params", "pass exactly one of code or path");
    json items = json::array();
    std::string abs;
    if (has_code) {
        items.push_back(json{{"file", "code"}, {"chunk", "=mcpagent:lua_check"}, {"code", args["code"]}});
    } else {
        std::string e;
        if (!resolve_lua_path(args["path"], true, abs, e)) return agent::err("not_found", e);
        std::error_code ec;
        auto fp = std::filesystem::u8path(abs);
        std::vector<std::string> files;
        if (std::filesystem::is_directory(fp, ec)) {
            std::string base = normalize(abs);
            while (base.size() > 1 && base.back() == '/') base.pop_back();
            for (const auto &rel : plat::list_files(abs, true)) {
                std::string l = util::to_lower(rel);
                if (l.size() > 4 && l.compare(l.size() - 4, 4, ".lua") == 0) files.push_back(base + "/" + rel);
            }
            std::sort(files.begin(), files.end());
            if (files.empty()) return agent::err("not_found", "no .lua file under: " + abs);
        } else if (std::filesystem::is_regular_file(fp, ec)) {
            files.push_back(abs);
        } else {
            return agent::err("not_found", "file not found: " + abs);
        }
        if (files.size() > kMaxFiles)
            return agent::err("invalid_params", std::to_string(files.size()) + " .lua files, the limit is " + std::to_string(kMaxFiles) +
                                                    ": check a subfolder");
        size_t total = 0;
        for (const auto &f : files) {
            std::string code;
            if (!plat::read_file(f, code)) return agent::err("io_error", "cannot read: " + f);
            if ((total += code.size()) > kMaxBytes) return agent::err("invalid_params", "more than 8 MB of Lua: check a subfolder");
            std::string chunk = chunk_for(f);
            // A test file (tests/, test_*.lua...): judged from the part under the checked folder, or the parent folder of a lone file.
            std::string rel;
            if (std::filesystem::is_directory(fp, ec)) {
                std::string base = normalize(abs);
                while (base.size() > 1 && base.back() == '/') base.pop_back();
                rel = f.size() > base.size() ? f.substr(base.size() + 1) : f;
                // `lua_check {path: ".../tests"}` names the test folder itself.
                size_t bs = base.rfind('/');
                rel = (bs == std::string::npos ? base : base.substr(bs + 1)) + "/" + rel;
            } else {
                std::string nf = normalize(f);
                size_t last = nf.rfind('/'), prev = last == std::string::npos || last == 0 ? std::string::npos : nf.rfind('/', last - 1);
                rel = prev == std::string::npos ? nf : nf.substr(prev + 1);
            }
            json item{{"file", chunk.substr(1)}, {"chunk", chunk}, {"code", std::move(code)}};
            if (is_test_lua_path(rel)) item["test_file"] = true;
            items.push_back(std::move(item));
        }
    }
    json p{{"items", std::move(items)}, {"globals", args.value("globals", true)}, {"limit", args.value("limit", 200)}};
    json r = rt_realm(args, "realm", default_host_realm(), "lua_check", p, 30.0);
    if (has_path && r.value("ok", false)) r["result"]["path"] = abs;
    return r;
}

static json lua_inspect_tool(const json &args) {
    json p{{"expr", args["expr"]}, {"depth", args.value("depth", 1)}, {"limit", args.value("limit", 100)}};
    json r = rt_realm(args, "realm", default_host_realm(), "lua_inspect", p);
    // A function: where its code came from (Issue #9). The runtime gave `source`; the module knows about the mount.
    if (r.value("ok", false) && r["result"].is_object() && r["result"].value("type", "") == "function" && r["result"].contains("source")) {
        json pv = source_provenance(realm_of(args, "realm", default_host_realm()), r["result"]["source"].get<std::string>());
        for (auto it = pv.begin(); it != pv.end(); ++it) r["result"][it.key()] = it.value();
    }
    return r;
}

static std::string decode_dump(const json &r) {
    std::string d = r.value("dump", "");
    if (r.value("encoding", "") == "base64") return util::base64_decode(d);
    std::string out;
    for (size_t i = 0; i + 1 < d.size(); i += 2) out += (char)std::stoi(d.substr(i, 2), nullptr, 16);
    return out;
}

// Is the function running in the game the code of the file on disk? Compares the function's bytecode with the file
// compiled again from disk, in the same realm (same parser), debug info aside.
static json lua_function_source_tool(const json &args) {
    int realm = realm_of(args, "realm", default_host_realm());
    if (realm < 0) return agent::err("invalid_params", "unknown realm");
    json a = agent::rt(realm, "function_dump", json{{"expr", args["expr"]}});
    if (!a.value("ok", false)) return a;
    const json &fi = a["result"];
    std::string src = fi.value("source", "");
    json out{{"source", src}, {"linedefined", fi.value("linedefined", 0)}, {"lastlinedefined", fi.value("lastlinedefined", 0)}};
    if (src.empty() || src[0] != '@') {
        out["matches_disk"] = nullptr;
        out["note"] = "defined by code that has no file (lua_exec, RunString, CompileString): nothing to compare";
        return ok(out);
    }
    json pv = source_provenance(realm, src);  // Issue #9: which copy this realm really ran
    for (auto it = pv.begin(); it != pv.end(); ++it) out[it.key()] = it.value();
    std::string abs, e;
    if (!pv.contains("disk")) {
        out["matches_disk"] = nullptr;
        out["note"] = "the file the realm ran is not on disk (inside a .gma, or only on the server that sent it)";
        return ok(out);
    }
    abs = pv["disk"].get<std::string>();
    {
        std::error_code ec0;
        if (!std::filesystem::is_regular_file(std::filesystem::u8path(abs), ec0)) {
            out["matches_disk"] = nullptr;
            out["note"] = "the file the realm ran no longer exists on disk: " + abs;
            return ok(out);
        }
    }
    out["file"] = abs;
    std::error_code ec;
    auto mt = std::filesystem::last_write_time(std::filesystem::u8path(abs), ec);
    if (!ec) out["file_age_s"] = (int64_t)std::chrono::duration_cast<std::chrono::seconds>(std::filesystem::file_time_type::clock::now() - mt).count();
    if (fi.contains("dump_error")) return agent::err("dump_failed", "string.dump failed: " + fi.value("dump_error", ""), out);
    std::string code;
    if (!plat::read_file(abs, code)) return agent::err("io_error", "cannot read: " + abs);
    json d = agent::rt(realm, "chunk_dump", json{{"code", code}, {"chunkname", src}});
    if (!d.value("ok", false)) {
        if (d["error"].value("code", "") == "lua_syntax_error") {
            out["matches_disk"] = false;
            out["note"] = "the file on disk no longer compiles: " + d["error"].value("message", "");
            return ok(out);
        }
        return d;
    }
    std::vector<ljdump::Proto> live, disk;
    if (!ljdump::parse(decode_dump(fi), live, e) || !ljdump::parse(decode_dump(d["result"]), disk, e))
        return agent::err("dump_unreadable", e, out);
    auto m = ljdump::find(live, disk);
    out["matches_disk"] = m.found;
    if (!m.found) {
        out["note"] = "the running function is NOT the code in the file: the file was edited after it was loaded, or the "
                      "function came from another copy. lua_reload the file (or reload the map) to run the current code.";
    } else {
        out["line_on_disk"] = m.disk_line;
        if (m.disk_line != (uint32_t)fi.value("linedefined", 0))
            out["note"] = "same code, but lines were added or removed above it: it now starts at line " + std::to_string(m.disk_line);
    }
    return ok(out);
}

static json file_write(const json &args) {
    std::string e, p = tmp_path(args["name"], e);
    if (p.empty()) return agent::err("invalid_params", e);
    std::filesystem::path fp = std::filesystem::u8path(p);
    plat::make_dirs(fp.parent_path().u8string());
    std::string content = args["content"];
    if (!plat::write_file(p, content)) return agent::err("io_error", "cannot write: " + p);
    return ok(json{{"path", p}, {"bytes", content.size()}, {"exec_path", args["name"]}});
}

static json file_read(const json &args) {
    std::string e, p = tmp_path(args["name"], e);
    if (p.empty()) return agent::err("invalid_params", e);
    std::string content;
    if (!plat::read_file(p, content)) return agent::err("not_found", "file not found: " + p);
    return ok(json{{"path", p}, {"content", content}});
}

static json file_list(const json &) {
    auto files = plat::list_files(agent::config().tmp_dir, true);
    std::sort(files.begin(), files.end());
    return ok(json{{"dir", agent::config().tmp_dir}, {"files", files}});
}

static json file_delete(const json &args) {
    std::string e, p = tmp_path(args["name"], e);
    if (p.empty()) return agent::err("invalid_params", e);
    if (!plat::remove_file(p)) return agent::err("not_found", "file not found: " + p);
    return ok(json{{"deleted", p}});
}

void register_core() {
    json RO = {{"readOnlyHint", true}};
    json realm_exec = realm_prop("Lua state. Default: menu in client mode (no game libraries), server on srcds; "
                                 "server and client need a map.");

    mcp::register_tool({"status", "Instance status",
                        "Instance status: call it first (it works even if the game is frozen). Summary fields at the "
                        "top (instance, mode, version, map, gamemode, maxplayers, fps, fps_max (the frame cap: 20 on "
                        "a light test client), loading, uptime, main_thread_stalled, tmp_dir) and one object per "
                        "realm (menu, server, client). With a mounted Lua folder `lua_mount` {stale_files...}; on a "
                        "client started with early_lua `early_lua` {mounted, error?}. `fields` keeps only some "
                        "top-level keys.",
                        json{{"properties", {{"timeout_s", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 30},
                                                            {"description", "Max wait in seconds (default 3)."}}},
                                             {"fields", {{"type", "array"}, {"items", {{"type", "string"}}}, {"maxItems", 50},
                                                         {"description", "Keep only these top-level keys, e.g. [\"map\", "
                                                                         "\"perf\"]."}}}}}},
                        RO, status_tool});

    json exec_props = {{"realm", realm_exec},
                       {"budget", {{"type", "number"}, {"minimum", 0.05}, {"maximum", 600},
                                   {"description", "Time limit in seconds (default none): stops loops in this code "
                                                   "(budget_exceeded); the code is then interpreted, slower."}}},
                       {"timeout_s", {{"type", "number"}, {"minimum", 1}, {"maximum", 3600},
                                      {"description", "Seconds to wait for the answer (default 60, or budget + 10): "
                                                      "past it main_thread_timeout."}}},
                       {"chunkname", {{"type", "string"}, {"maxLength", 260},
                                      {"description", "Chunk name for debug.getinfo and tracebacks, e.g. "
                                                      "'@addons/x/lua/x/core.lua'."}}},
                       {"depth", {{"type", "integer"}, {"minimum", 0}, {"maximum", 200},
                                  {"description", "Cut tables deeper than this (default: no cut)."}}},
                       {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10000000},
                                  {"description", "Cut tables longer than this (default: no cut)."}}},
                       {"max_string", {{"type", "integer"}, {"minimum", 16}, {"maximum", 1073741824},
                                       {"description", "Cut strings longer than this (default: no cut)."}}},
                       {"hook_guard", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000},
                                       {"description", "A hook this code adds (hook.Add) is removed after this many "
                                                       "identical errors in a row (default 300; 0 = never); its "
                                                       "function is then a wrapper: mcpagent.unwrap(fn)."}}}};
    exec_props["fields"] = {{"type", "array"}, {"items", {{"type", "string"}}}, {"maxItems", 50},
                            {"description", "Keep only these keys of each returned table, e.g. [\"pass\", \"fails\"]."}};
    json exec_code = exec_props;
    exec_code["code"] = {{"type", "string"}, {"description", "Lua code; `return` values."}};
    mcp::register_tool({"lua_exec", "Execute Lua",
                        "Runs Lua code in a realm under xpcall + debug.traceback at full speed (no time limit unless "
                        "`budget`, which makes LuaJIT interpret: never time code under it). Result: values, output "
                        "(print/Msg), generation (changes on every map load); non-JSON types are {__type: "
                        "Vector|Entity|...}. Errors: lua_syntax_error, lua_error (with traceback), budget_exceeded, "
                        "main_thread_timeout, result_too_large, realm_unavailable, client_locked.\nPitfalls: "
                        "include() only resolves paths under lua/ (else include_failed and a warning): use "
                        "lua_exec_file for other files, and for code already in a file lua_exec_file or lua_job "
                        "{path}, not its content pasted here. RunConsoleCommand silently refuses protected convars "
                        "(blocked_console_commands: use convar_set). Hooks added with hook.Add are wrapped by the "
                        "hook guard (hook_guard; mcpagent.unwrap(fn) gives yours back) and listed by hook_list with "
                        "added_by \"lua_exec\": only lua_exec {code} and lua_job wrap, lua_exec_file and lua_reload "
                        "register hooks exactly as the game would.\nDetails: guide, Tool details, lua_exec.",
                        json{{"properties", exec_code}, {"required", {"code"}}}, json{{"destructiveHint", true}}, lua_exec_tool});

    json exec_file = exec_props;
    exec_file["path"] = {{"type", "string"},
                         {"description", "Absolute path, or relative (lua/mcpagent_tmp/, the mounted folder, the "
                                         "game folder, lua/, gamemodes/, addons/*/lua/)."}};
    exec_file["assign_to"] = {{"type", "string"}, {"pattern", "^[A-Za-z_][A-Za-z0-9_]*$"},
                              {"description", "Realm global that receives the first value the file returns, e.g. "
                                              "\"FIXTURES\" (the answer shows a preview)."}};
    exec_file["hook_guard"] = {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000},
                               {"description", "Default 0: its hooks are registered unwrapped, as the game would. "
                                               "Above 0: the hook guard (see lua_exec)."}};
    mcp::register_tool({"lua_exec_file", "Execute a Lua file",
                        "Like lua_exec but runs a file from the game's disk (relative: the mounted Lua folder first, "
                        "see lua_mount): saves the file's tokens on every call; the chunk is named after the real "
                        "path. Result as lua_exec plus file, from_mount (true: the lua_mount copy), other_matches "
                        "(other files it fits: they did NOT run), compile_ms. A data file outside lua/ (file.Read "
                        "cannot reach it): absolute path + assign_to, e.g. {\"path\": "
                        "\"D:/dev/my-addon-wt/tests/fixtures/walls.lua\", \"assign_to\": \"WALLS\"}. include() of a "
                        "file outside lua/ loads nothing: use this tool. Its hooks are registered unwrapped, as the "
                        "game would (hook_list: added_by \"lua_exec_file\"), unless hook_guard is above 0. With "
                        "`fields` only the verdict comes back.\nDetails: guide, Tool details, lua_exec_file.",
                        json{{"properties", exec_file}, {"required", {"path"}}}, json{{"destructiveHint", true}}, lua_exec_file_tool});

    json reload_props = exec_props;
    reload_props.erase("realm");
    reload_props.erase("hook_guard");  // Issue #33: a reloaded file registers its hooks exactly as the game would, never wrapped
    reload_props["path"] = {{"type", "string"},
                            {"description", "File as include() names it ('my_addon/sh_core.lua'), relative to the "
                                            "game folder, or absolute."}};
    reload_props["mounted_changed"] = {{"type", "boolean"},
                                       {"description", "Instead of `path`: re-run every file of the mounted folder "
                                                       "(lua_mount) changed since each realm loaded it."}};
    reload_props["realms"] = {{"type", "array"}, {"minItems", 1}, {"uniqueItems", true},
                              {"items", {{"type", "string"}, {"enum", json::array({"menu", "client", "server"})}}},
                              {"description", "Realms to run it in. Default from the file name (sv_, server/ -> "
                                              "server; cl_, client/ -> client; else both)."}};
    mcp::register_tool({"lua_reload", "Reload a Lua file from disk",
                        "Runs an edited addon or gamemode file again from disk, in every realm it belongs to "
                        "(mounted folder, lua/, gamemodes/, addons in the engine's order), to test an edit without "
                        "reloading the map. Result per realm: a lua_exec result or {error}, with file, from_mount, "
                        "other_matches (they did NOT run, the first match wins), compile_ms, note?. Pitfalls (the "
                        "`note` says them too): MyAddon.Config = {...} is reset on every reload; a `local Class = "
                        "{}` with methods makes a new table, so objects created before keep the old table and old "
                        "methods; clients get new or changed files only at the next map load or reconnect, even with "
                        "AddCSLuaFile; a NEW shared file needs `realms` set, `server` first then `client`; nothing "
                        "the old copy built is undone. The hook guard never wraps a reload (hook_list: added_by "
                        "\"lua_reload\"). Several agents on one game: call once per file with `path`. "
                        "`mounted_changed: true` instead of `path` re-runs every changed file of the lua_mount "
                        "folder (errors no_mount, reload_failed).\nDetails: guide, Tool details, lua_reload.",
                        json{{"properties", reload_props}}, json{{"destructiveHint", true}}, lua_reload_tool});

    mcp::register_tool(
        {"lua_check", "Check Lua without running it",
         "Compiles Lua with the game's own parser (GLua: !=, &&, continue, /* */) and runs nothing. `code`, or "
         "`path`: a file or a whole folder (every .lua under it, e.g. an addon). Result: {ok, realm, checked, "
         "errors: [{file, line, message}] (one per file: the parser stops at the first), unknown_globals (read but "
         "neither defined in the checked files nor present in the realm: typos, missing includes, wrong realm: pick "
         "the realm the code runs in), globals_written (a forgotten `local`)}. ENT, SWEP, GM, EFFECT, TOOL are never "
         "reported; `expect` is known in test files. Errors: realm_unavailable, not_found.",
         json{{"properties",
               {{"realm", realm_prop("Lua state whose parser and globals are used (default: menu in client mode, "
                                     "server on srcds).")},
                {"code", {{"type", "string"}, {"description", "Lua code to check (instead of path)."}}},
                {"path", {{"type", "string"}, {"description", "File or folder to check (instead of code): absolute, "
                                                              "or relative like lua_exec_file's path."}}},
                {"globals", {{"type", "boolean"}, {"description", "Also list unknown and written globals (default true)."}}},
                {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 5000}, {"description", "Max entries per list (default 200)."}}}}}},
         RO, lua_check_tool});

    mcp::register_tool({"lua_inspect", "Inspect a Lua value",
                        "Evaluates an expression in a realm (it runs: keep it side-effect free; 2 s limit) and "
                        "describes the value: type, value (to `depth`; 0 = summary only), for a table count and keys "
                        "up to `limit`, metatable, for a function source, linedefined, from_mount, disk, provenance "
                        "(see lua_function_source). To discover an API or a structure; use lua_exec to compute.",
                        json{{"properties",
                              {{"realm", realm_exec},
                               {"expr", {{"type", "string"}, {"description", "Lua expression, e.g. 'hook.GetTable()'."}}},
                               {"depth", {{"type", "integer"}, {"minimum", 0}, {"maximum", 8}, {"description", "Depth (default 1)."}}},
                               {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 5000}, {"description", "Max number of keys (default 100)."}}}}},
                             {"required", {"expr"}}},
                        // Not read-only: `expr` is Lua, and arbitrary Lua can modify the game (the 2 s limit and "keep it side-effect
                        // free" are advice the module cannot enforce). Destructive for the same reason as lua_exec.
                        json{{"readOnlyHint", false}, {"destructiveHint", true}}, lua_inspect_tool});

    mcp::register_tool({"lua_function_source", "Is this function the code on disk?",
                        "Tells where a function was defined and whether the game runs the current code of that file "
                        "(its bytecode is compared with the file compiled again from disk, in the same realm; "
                        "mounted folder first). Use it before trusting a test result after an edit. Result: source, "
                        "linedefined, file/disk (the copy this realm ran), from_mount, provenance, matches_disk: "
                        "true (same code) | false (edited since it loaded, or another copy) | null (no file: "
                        "lua_exec/RunString code, or inside a .gma), line_on_disk, note.",
                        json{{"properties",
                              {{"realm", realm_exec},
                               {"expr", {{"type", "string"}, {"description", "Lua expression giving the function, e.g. "
                                                                             "'MyAddon.Update'."}}}}},
                             {"required", {"expr"}}},
                        // `expr` is Lua too (evaluated to find the function): same reasoning as lua_inspect.
                        json{{"readOnlyHint", false}, {"destructiveHint", true}}, lua_function_source_tool});

    json name_prop = {{"type", "string"}, {"description", "Name under lua/mcpagent_tmp/, e.g. 'lib/util.lua'."}};
    mcp::register_tool({"lua_file_write", "Write a temporary Lua file",
                        "Writes (or overwrites) a file in lua/mcpagent_tmp/, creating subfolders (when you do not "
                        "share the game's disk; if you do, write there directly). Run it with lua_exec_file {path: "
                        "name}. Result: {path, bytes, exec_path}.",
                        json{{"properties", {{"name", name_prop}, {"content", {{"type", "string"}, {"description", "File content."}}}}},
                             {"required", {"name", "content"}}},
                        // Overwrites an existing file's content: destructive (idempotent: the same call leaves the same file).
                        json{{"destructiveHint", true}, {"idempotentHint", true}}, file_write});
    mcp::register_tool({"lua_file_read", "Read a temporary Lua file",
                        "Reads a file of the game's lua/mcpagent_tmp/ folder. Result: {path, content}. Error not_found.",
                        json{{"properties", {{"name", name_prop}}}, {"required", {"name"}}}, RO, file_read});
    mcp::register_tool({"lua_file_list", "List temporary Lua files",
                        "Lists every file under the game's lua/mcpagent_tmp/ folder, subfolders included. Result: {dir (absolute), "
                        "files: [paths relative to dir, sorted]}.", json::object(), RO, file_list});
    mcp::register_tool({"lua_file_delete", "Delete a temporary Lua file",
                        "Deletes one file of the game's lua/mcpagent_tmp/ folder (code it defined keeps running). Result: {deleted}. "
                        "Error not_found.",
                        json{{"properties", {{"name", name_prop}}}, {"required", {"name"}}}, json{{"destructiveHint", true}}, file_delete});
}

void register_all() {
    static bool done = false;
    if (done) return;
    done = true;
    register_core();
    register_session();
    register_console();
    register_world();
    register_render();
    register_ui();
    register_docs();
    register_reports();
    register_lua_tools();
    register_jobs();
    register_instances();
    register_lua_mount();
    // Long-running tools executable as MCP tasks (declared after all tools are registered).
    for (const char *n : {"events_wait", "reports_read"}) mcp::set_task_support(n, "optional");
    // Fewer turns: the tools after which agents used to call errors_since get a `new_errors` summary in their result.
    for (const char *n : {"lua_job", "tests_run", "lua_exec", "lua_exec_file", "lua_reload", "map_load"}) mcp::set_reports_new_errors(n);
}

}  // namespace tools
