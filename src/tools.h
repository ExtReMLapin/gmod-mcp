#pragma once

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "lua_mount.h"

namespace tools {

using json = nlohmann::json;

void register_all();

// Per-domain registration.
void register_core();
void register_session();
void register_console();
void register_world();
void register_render();
void register_ui();
void register_docs();
void register_reports();
void register_lua_mount();
void register_lua_tools();
void register_jobs();
void register_instances();

// Shared helpers.
// What the `screenshot` tool does: the render capture of the client realm's frame (render hook + poll) when that realm exists,
// else the engine's own `jpeg` command (src/enginejpeg.h); `a` is the tool's arguments ({source, format, quality, w, h}).
// {ok, result, image} or an error (ui_click / ui_key use it for screenshot_after).
json take_screenshot(const json &a);
// The wait_frames tool's code ({n, timeout_s?}): used by screenshot / screenshot_from for their `wait_frames`.
json wait_frames_tool(const json &args);
// Test seam (native tests only): replaces what sends the `jpeg` command (the menu state's engine_cmd). The sender returns "" when
// it sent it, else the reason with the error code in its argument. An empty function restores the real one.
void set_engine_jpeg_sender_for_tests(std::function<std::string(std::string &code)> fn);
json ok(json result);
// Fewer turns: the Lua errors recorded since `from` (a console::errors_cursor() taken before a call) as {count, groups: [{message, count,
// source?, realm}] (3 at most), more_groups, cursor}, or null when there were none. mcp::call_tool adds it as `new_errors` to the result
// of the tools marked with mcp::set_reports_new_errors.
json new_errors_since(uint64_t from);
// Issue #53: map_load's lua_mount warning, said once per caller: unchanged since the last one, one short line and no state block.
// `warning` "" (the folder is fine) forgets it.
void add_mount_notice(json &result, const json &state, const std::string &warning);
void forget_reported_errors();  // errors_clear (and tests): every error and warning is news again
json realm_prop(const std::string &desc, bool with_menu = true);
// The realm the module itself lives in: menu in client mode, server on srcds (a dedicated server has no menu). The default realm of
// the Lua tools.
int default_host_realm();
int realm_of(const json &args, const char *key, int def);  // -1 if invalid
// Runtime call with realm resolution and an error message if invalid.
json rt_realm(const json &args, const char *key, int def, const std::string &tool, const json &payload, double timeout_s = 10.0);
// Path inside the Lua temporary directory (escape-proof validation). Returns "" if invalid.
std::string tmp_path(const std::string &name, std::string &err);
// Traces an event (start_tool -> trace_poll -> trace_stop); used by hook_trace and sound_trace.
json trace_hook(int realm, const std::string &start_tool, const json &start_args, double duration_s, int max_calls);
// Path resolution for lua_exec_file/tests_run (relative to tmp_dir or absolute) + chunk name.
bool resolve_lua_file(const std::string &path, std::string &abs, std::string &chunkname, std::string &err);
// Same lookup for a file, or with allow_dir a folder too (lua_check). err lists the places tried.
// use_mount false skips the mounted folder (the installed copy of a file).
bool resolve_lua_path(const std::string &path, bool allow_dir, std::string &abs, std::string &err, bool use_mount = true);
// tests_run: the files a path or pattern names (found like lua_exec_file finds a file); err (with a hint) when there are none.
std::vector<std::string> resolve_test_files(const std::string &pattern, std::string &err);
// Issue #36: `path` of tests_run is a pattern or an array of them; `exclude` is an array of globs (a glob with no `/` matches the
// file name, one with a `/` the end of the path; `*` stays inside one folder name, `**` crosses folders). Files in the order of
// `path`, each once; `excluded` counts the files `exclude` removed. err names the path that matched nothing, or says that
// everything was excluded.
std::vector<std::string> resolve_test_paths(const json &path, const json &exclude, size_t &excluded, std::string &err);
// tests_run: adds up several runtime results ({files, files_ok?, totals, ok}).
json merge_test_runs(const std::vector<json> &runs);
// Issue #11: is this relative path (folder segments + file name) a test file: a directory named tests, test, spec, specs or
// __tests__, or a file named test_*.lua, *_test.lua, *_spec.lua? lua_check then knows the globals tests_run gives (expect).
bool is_test_lua_path(const std::string &rel_path);
// The payload the Lua runtime gets for a chunk of `tool` (lua_exec, lua_exec_file, lua_reload): hook_guard is 0 for a real file
// (Issue #33), `tool` is what hook_list reports as added_by (Issue #34).
json exec_payload(const json &args, const std::string &code, const std::string &chunk, const std::string &tool);
// Applies the `fields` argument (lua_exec, lua_exec_file, lua_job): keeps only these keys of each returned table.
json project_values(json result, const json &args);
// `fields` on an object result (status): keeps only these top-level keys.
json project_keys(json result, const json &args);
// lua_reload's lookup: every file matching an include()-style or game-relative path, in the engine's order.
std::vector<std::string> find_game_lua(const std::string &path, std::string &err);
// Every file a relative path fits in lua_exec_file's lookup order, the first one runs (empty for an absolute path).
std::vector<std::string> lua_matches(const std::string &path);
// Issue #29: {file, from_mount, other_matches?} for the file a Lua tool ran and the files the same path also fits.
json file_provenance(const std::string &abs, const std::vector<std::string> &others);
// Issues #25 and #32: sentences for a reload's `note` from the file's text (AddCSLuaFile; a local table with methods).
std::vector<std::string> reload_notes(const std::string &code);
// Issue #25: the note for a shared-looking file reloaded in one realm only ("" otherwise); file_name may be a full path.
std::string shared_reload_note(const std::string &file_name, const std::string &code, const std::vector<int> &ran);
// Mounted folder (Issue #9). Where a function's file came from: {from_mount, mount_has_file?, disk?, provenance, note?}.
json source_provenance(int realm, const std::string &source);
// status.lua_mount: {path, loaded_with_mount, realms_without_mount, stale_files:[{file, disk, reason, realms}], warning?}
// for the given realms; null when no folder is mounted.
json mount_state(const std::vector<int> &realms);
// {engine_serves: {realm: bool}, engine_serves_folder: true|false|null} (Issue #9): whether each realm's file system really finds
// the mounted folder's files (null: nobody could be asked, e.g. before a map is loaded).
json mount_engine_serves(const std::vector<int> &realms);
// One sentence for map_load / status when mounted files changed since they were loaded; "" when all is current.
std::string mount_warning(const json &state);
// {reload:[{file, disk, realms, reason}], skipped:[{file, why}]}: what lua_reload {mounted_changed} would run.
json plan_mount_reload(const json &state);
// What lua_reload {mounted_changed} answers once its files ran: `reloaded` is [{file, chunkname, reason, realms: {<realm>: result or
// {error}}}]. All ran: ok {ok:true, mode, path, reloaded, skipped, realms_without_mount, note?, warning?}. A file failed in a realm
// (`all_ok` false): the error reload_failed (isError at the MCP layer), the same object in its details.
json mounted_reload_result(const json &state, const json &plan, const json &reloaded, bool all_ok);
// Tests only: replaces what asks a realm's file system about the mounted folder's files (answers [{exists, time?}] one per
// probe, or null when it cannot be asked); an empty function restores the real one (the realm's mount_probe).
void set_mount_probe_for_tests(std::function<json(int, const std::vector<lua_mount::Probe> &)> fn);
// For a map_load that timed out: one sentence naming the mounted folder and where to look ("" when no folder is mounted).
std::string mount_timeout_hint();
// The realms where the mounted folder matters now (server, client) that are up with the runtime.
std::vector<int> mount_realms();
// Non-negotiable network rule: "" if the console line may run, else why it is refused (connect/redirect/retry to a
// server that is not this machine, in any of its statements).
std::string forbidden_network_cmd(const std::string &line);

// The `job` protocol of lua_job (tool description, also used by the write-lua-job prompt).
const char *job_protocol();
// The one-line `next` hint of a started or still running async job: a wait_s of 15 or more comes back by itself (Issue #43).
std::string job_wait_hint(const std::string &id);
// lua_job ids: "<realm>-g<generation>-<n>" (e.g. "server-g3-1"); the old "<realm>-<n>" still parses (no generation).
struct JobId {
    int realm = -1;  // -1: not a job id
    bool has_generation = false;
    uint64_t generation = 0;
};
JobId parse_job_id(const std::string &id);
// The answers of lua_job / lua_job_status, made from what the runtime returns (pure: tested without a game). `args` are the tool's
// arguments (`verbose`, `fields`); `snapshot` is a job_poll result; `start` a job_start result.
json job_final_answer(const json &snapshot, const json &args);  // a finished job: its result, or the job's error
json job_running_answer(const json &snapshot, const json &args, double waited_s, double wait_s);
json job_started_answer(const std::string &id, const std::string &realm, const json &start, const json &args);  // lua_job {async: true}
void job_list_merge(json &answer, const json &listing, const std::string &realm);  // one realm's job_list into {jobs, delivered?}
const char *job_cancel_note(bool cancelled);  // lua_job_cancel's `note`
// "" if the job may still exist; otherwise why not: the id was issued by an earlier Lua state of its realm (map change).
std::string job_reset_message(const JobId &id, uint64_t current_generation);
// Wiki helpers shared with resources and completion.
json wiki_page_tool(const json &args);  // {name, format?, refresh?} -> tool result
std::set<std::string> pagelist_from_cache();  // never hits the network
// Issue #18: a wiki name that is not a page ("CurTime"; the page is Global.CurTime), looked up in the page list. `resolved` is the
// one page it must mean (same name in another case, or the only page whose part after the last . or : is that name), else empty;
// `candidates` are the closest pages (best first, at most 8), Global.* first when the name has no prefix.
struct WikiResolution {
    std::string resolved;
    std::vector<std::string> candidates;
};
WikiResolution resolve_wiki_name(const std::string &name, const std::set<std::string> &pages);
// Realms the wiki GET may run in, in order: the host realm (menu in client mode, server on srcds), then the others that can
// carry HTTP. Issue #3: the menu realm of a game build can lack the HTTP function; wiki_page then tries the next one.
std::vector<int> wiki_http_realms(bool client_mode);

}  // namespace tools
