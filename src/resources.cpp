#include "resources.h"

#include <algorithm>

#include "agent.h"
#include "console.h"
#include "platform/platform.h"
#include "tools.h"
#include "util.h"

using nlohmann::json;

namespace resources {

std::string instructions() {
    // Issue #38: Claude Code cuts MCP server instructions at 4096 characters, and the bridge adds up to about 560 more (offline or
    // version prefix, feedback line). Keep this text under 3,300 characters with the longest tmp_dir (test "instructions size"),
    // most important first. What does not fit is in the guide ("Pitfalls the instructions used to list").
    const auto &c = agent::config();
    std::string s;
    s += "gmod-mcp drives a LOCAL Garry's Mod instance (mode " + std::string(agent::mode_name()) + ", instance '" +
         c.instance_id + "').\n";
    s += "Feedback: while you work, note frictions with gmod-mcp itself (a wrong description, an error without a reason, a "
         "missing tool, a workaround). At the end of your task, only if one cost real time or came back, offer the user in one "
         "line to report it to the maintainers (you do everything). The issue is PUBLIC: no secrets, personal paths, project "
         "or addon names, or project code. Procedure: guide \"Reporting frictions\" (https://github.com/ExtReMLapin/gmod-mcp).\n";
    s += "Realms: 'menu' (client mode, always there), 'client' and 'server' (once a map is loaded, recreated on every map "
         "change); srcds has only 'server'. Order: status -> map_load -> lua_exec / ents_find / trace / screenshot... -> "
         "errors_since.\n";
    s += "Pitfalls: (1) realm_unavailable: load a map (srcds: use realm 'server'; client-side tools answer 'unsupported'); "
         "client_locked: no client realm while connected to a non-loopback server. (2) Effects take a frame: use wait_for / "
         "wait_frames, not guesses. (3) map_load run as a background task: wait for its result before any realm tool (an "
         "earlier call reaches the OLD map; results carry `generation`). (4) Every instance shares the game folder with the "
         "user's own game (archived convars, data/, cookies): restore what a test changes. More: guide \"Pitfalls the instructions used to list\".\n";
    s += "Lua files: if you share this disk, write them to " + c.tmp_dir +
         " (lua/mcpagent_tmp/), then lua_exec_file(realm, 'name.lua'); else lua_file_write.\n";
    s += "Long Lua work (scans, timed tests): never loop inside lua_exec (the game freezes): use lua_job (job:step() in loops, "
         "job:progress, `return` the result); prompt write-lua-job.\n";
    s += "Docs: api_search (what exists per realm), wiki_search / wiki_page. Full guide: resource mcpagent://guide.\n";
    // Issue #3: live, Code Mode sessions first read a result as an object; the guide says it too, but only if it is read.
    s += "Code Mode (tools called from a script): a call returns a JSON string: JSON.parse it (accept an object too); an "
         "error throws, e.detail.error.code / .message say why (guide \"Code Mode\").\n";
    s += "Multi-instance: instances_list; every tool accepts 'instance'. client_crashed / server_crashed = that game crashed "
         "(details.dump is for a human): relaunch and rerun; instance_hung = frozen: close it and relaunch; instances_launch "
         "refuses with low_memory on a full machine.\n";
    // FP7137 (git grep FP7137: agent-facing text A1-A3, see docs/FP7137.md)
    s += "Launches and map loads (engine bug FP7137: a starting game makes the others release their GPU resources for 2-10 s, "
         "and a map load ending then crashes them): the bridge makes instances_launch and map_load wait for each other "
         "(waited_s; errors map_load_in_progress / launch_in_progress: retry). Launch all clients in one call; start no game and "
         "change no map by hand meanwhile; other games can be unreachable for 15-18 s after a start. Guide \"Launches and map "
         "loads\".\n";
    s += "Testing an addon branch: lua_mount {path: <your worktree>} (or instances_launch {lua_mount}), effective at the next "
         "map_load. Guide \"Mounted Lua folder\".\n";
    // Issue #46: agents reach for host_timescale first; one line, the details are in the guide and the plugin skill.
    s += "Server-side tests: a dedicated server in benchmark mode is 15-50x faster, never host_timescale (guide \"Fast "
         "server-side tests\").";
    return s;
}

static std::string guide() {
    const auto &c = agent::config();
    std::string g = R"(# gmod-mcp - agent guide

## Realms
| realm | exists when | usage |
|---|---|---|
| menu | always (client mode) | loading maps, console, wiki/HTTP, error capture (OnLuaError) |
| server | map loaded (singleplayer/listen or srcds) | entities, players, traces, sounds, game logic |
| client | map loaded and lock allowed | rendering, screenshots (the main menu and dialogs too: the engine's jpeg command), debug_draw, local player state |

The client and server states are destroyed and recreated on every map change: keep no references across maps.
The agent runtime (global table `__mcpagent`) is re-injected automatically.

## Workflow
1. `status`: available realms, map, fps, age of the main thread's last tick.
2. `map_load {map:"gm_construct"}` waits until client AND server are ready (timeout). `then: {tool, args}` runs your first command in the same call
   `bots: N` adds bots once the map is loaded, before `then` (none survive a load; they need free slots: `maxplayers`).
   (one of `tests_run`, `lua_job`, `lua_exec`, `lua_exec_file`, `lua_reload`; no `instance` in `args`, it runs on the game that loaded the map): the answer
   gets `then: {tool, ok, result}` or `then: {tool, ok: false, error: {code, message}}`. It runs on the NEW map's state, after InitPostEntity, its time counts in
   `timeout_s` (give a long test run a larger one), a bad `then` is refused before the map is loaded, and a failing follow-up does not turn the load into an error.
3. Iterate: `lua_check` (syntax and unknown globals before running anything; `path` takes a whole addon folder), `lua_reload` after editing an addon file (it runs the file again in every realm it belongs to; on a client connected to a separate server, include() would only find the copy that server sent), `lua_exec`, `lua_exec_file`, `ents_find`, `trace`, `trace_through`, `screenshot_from`, `debug_draw`...
4. Check: the results of `lua_exec`, `lua_exec_file`, `lua_reload`, `lua_job`, `tests_run` and `map_load` carry `new_errors` (3 groups at most, with `cursor`) when Lua errors happened during the call (a group you were already given in full is only counted, in `already_reported {groups, errors, sources, read}`): `errors_since {cursor}` only to dig deeper. `errors_since {cursor}` (grouped by message, 20 groups at most; `group_by: "none"` for the raw list) and `console_read {cursor}` (monotonic cursors; `lost` > 0 = lines lost).
5. Test: `tests_run {realm, path}` (GLuaTest format: `return { groupName=..., cases={ {name=..., func=function() expect(1).to.equal(1) end} } }`).

## Temporary Lua files
- Directory: `)" + c.tmp_dir + R"(`
- If your file system is the same as the game's, write there directly; otherwise use `lua_file_write {name, content}`.
- `lua_exec_file {realm, path}`: `path` is absolute, or relative: looked up in this directory first (e.g. `test.lua`,
  `sub/a.lua`), then in the mounted Lua folder (lua_mount) if any, the game folder (`addons/x/lua/y.lua`), then `lua/`,
  `gamemodes/` and `addons/*/lua/` like include(). A miss lists every place tried. Same rule for `lua_job {path}`,
  `lua_check`, `lua_reload` and `tests_run` (a path, or a pattern such as `tests/*.lua`; the folder of a pattern is found the same way).
- The chunk is named `@lua/mcpagent_tmp/<name>`, so errors and tracebacks point to the file; `include("mcpagent_tmp/x.lua")` works.
- The result of `lua_exec_file` and `lua_reload` says which file ran: `file`, `from_mount` (the lua_mount folder's copy) and
  `other_matches` (files the same path also fits, which did not run: the first one wins, in the order above).
- A data file outside `lua/` (fixtures under `tests/` of a worktree): `lua_exec_file {path: <absolute>, assign_to: "NAME"}`; the
  file ends with `return {...}` and the realm's global `NAME` keeps it. `file.Read(path, "LUA")` does not reach it, even mounted.
- `include()` only resolves paths under `lua/`; for any other file it loads nothing and returns no value (the "Couldn't include file" error goes only to the game console). A chunk run by a tool then
  gets `include_failed` and a warning; load the file with `lua_exec_file` and its absolute path.
- `lua_reload` re-runs the file: `X.Config = {...}` is reset, objects built from a `local Class = {}` of the old copy keep the old
  methods, and clients get new files only at the next map load or reconnect (the answer's `note` says so). To reload only some
  files, call it once per file with `path`; `mounted_changed` reloads every changed file of the folder.

## Returned values
`lua_exec` returns all return values (`n` = exact count, `nil`s in the middle preserved), serialized to JSON:
Vector/Angle/Color/Entity/functions/cyclic tables have a `{"__type": ...}` form.
`print`/`Msg`/`MsgN`/`MsgC` emitted during execution are captured in `output`.

**Hooks added by the tools.** A hook that `lua_exec {code}` or `lua_job` adds with `hook.Add` is wrapped by the hook guard: after
`hook_guard` identical errors in a row (default 300) it is removed and one line is logged. `hook.GetTable()[event][id]` is then the
guard's wrapper, not your function: compare behaviour, or `mcpagent.unwrap(fn)` for the function you passed. `lua_exec_file` and
`lua_reload` register hooks exactly as the game would, unwrapped (the file's own functions), unless `lua_exec_file` gets a `hook_guard`
above 0. Every hook the four tools added is named by `hook_list` (`added_by`, `chunk`, `added_at`), and `hook_list {added_by: "mcp"}` answers
"what did the tools leave on this game?" so a temporary hook (for example one that hides the HUD) does not silently change a later test;
a hook the addon replaced since is not listed. `hook.Remove(event, id)` in `lua_exec` removes a leftover.

## Long-running Lua: lua_job
`lua_exec` runs in one go on the main thread (the game is frozen meanwhile; no time limit unless `budget`, so an infinite
loop freezes the game: the call fails with `main_thread_timeout` after `timeout_s`, `status` shows `main_thread_stalled`,
`game_terminate` ends it). The LuaJIT compiler is never turned off unless you pass `budget` (or `resume_limit_s` for `lua_job`): that installs a count hook,
and while a hook is installed LuaJIT interprets the code and the helpers it calls, several times slower (a loop in a helper up to
40x), and compiles nothing new. Never time code under a budget.
Returned values come back whole unless you pass `depth`/`limit`/`max_string` (the result then says `truncated`); a value
too big to send (over a million values or 64 MiB of strings) fails with `result_too_large`; a whole `_G` is
about 4.5 MB, which your client may save to a file instead of showing it: return only what you need. For anything that spans frames,
use `lua_job`: the script runs as a coroutine resumed once per frame and talks to the agent through `job`:

| call | effect |
|---|---|
| `job:progress(done, total, msg)` / `job:progress(msg)` | progress shown to the user (MCP progress, or task status) |
| `job:step()` | in loops: yields once this frame's slice (`slice_ms`, default 8 ms) is used |
| `job:yield()`, `job:frames(n)`, `job:sleep(s)` | resume on a later frame |
| `job:wait(fn, timeout [, {game = true}])` | resume once `fn()` is true (checked every frame); false on timeout (real seconds; game seconds with `{game = true}`) |
| `job:sleep_game(s)`, `job:ticks(n)`, `job:game_elapsed()` | game time: resume once `CurTime()` advanced `s` / after `n` engine ticks; `CurTime()` since the start. `job:sleep` / `job:elapsed` / `job:wait`'s timeout are REAL seconds, which break on a server that runs faster than real time (benchmark mode, `host_timescale`): wait in game time for game behaviour, or pass `clock: "game"` to `lua_job` and the plain helpers (and `job:dt()`) count game seconds. Results carry `elapsed_s`, `game_elapsed_s` and `ticks`. The menu realm has no game clock. `resume_limit_s` and `slice_ms` stay real |
| `job:report(value [, channel])` | intermediate result: returned at the end, live through `reports_read` (`job:<id>`); each item is bounded (depth 8, 5000 entries, 1 MiB strings; cut parts are marked, `reports_truncated` counts them), 1000 items kept |
| `args` (global) = `job.args`, `job:elapsed()` | call arguments, seconds since start |
| `job:dt()` | real seconds since the job was last resumed; `FrameTime()` on the server is the tick step, not that interval |
| `job:call(realm, code [, opts])` | runs a chunk in another realm of the instance (`"server"`, `"client"`, `"menu"`) now and returns its values (a Vector, Angle or Color comes back as a real one; an Entity as a `{__type, id, class}` table); it never yields, so one job drives both sides (opts: `budget` 10 s by default, `depth`, `limit`, `max_string`; its `print` goes to the job's output as `[client] ...`); failures raise `{code, message}` (`realm_unavailable`, `client_locked`, `lua_error`...) |
| `return ...` | final result |

A resume that never yields freezes the game (optional `resume_limit_s`: best effort, stops loops written in the script
itself). Cancelling the request stops the job at the next frame; a map change destroys it (`realm_reset`). With
`timeout_s` >= 15 the call runs as an MCP task: the task notification delivers the result. Lost it (a call moved to the
background, a script that stopped)? `lua_job_status {id}` reads it again for 10 minutes after that delivery, marked
`already_delivered {at, ago_s, by}` so you do not take it for a new run; after that `not_found` with
`details.delivered_at`. From a script keep each wait under 120 s and loop. To poll a long job yourself start it with
`async: true`.

Globals the script assigns land in the realm's `_G` and the next job sees them: pass `fresh_env: true` to keep them in the
job's own table. `async: true` returns `{job_id, state}` at once: `lua_job_status {id, wait_s}` polls it and returns the result
once finished (`wait_s` >= 15 runs as a task like `lua_job`'s `timeout_s` and comes back by itself: prefer it to polling with a
short wait; a running answer is `{job_id, state, progress?, elapsed_s, reports?}`, `verbose: true` for every field, among them
`stopped: "wait_elapsed"` and `waited_s`; a cancelled request is the error `cancelled`). Each `lua_job_status` returns only the reports added since your
previous call (`reports`, `reports_from`, `reports_total`, `reports_already_delivered`; `since: 0` asks for all again),
`lua_job_cancel {id}` stops it (ids look like `server-g3-1`: the number after `g` is the realm's generation, so after a map change an old id answers `realm_reset` instead of reaching a newer job); a job started while another runs in the same realm gets `concurrent_jobs`.
Pitfall: `EyePos()` / `EyeAngles()` are only reliable inside rendering hooks (wiki); a job runs outside them (agents saw
(0,0,0)): use `LocalPlayer():EyePos()` / `LocalPlayer():EyeAngles()`.

```lua
local found = {}
for i, ent in ipairs(ents.GetAll()) do
    if ent:GetClass() == "prop_physics" then found[#found + 1] = ent:EntIndex() end
    if i % 100 == 0 then job:progress(i, #ents.GetAll(), #found .. " props") end
    job:step()
end
return found
```
)"
    R"(
## Mounted Lua folder (lua_mount)
`lua_mount {path}` plugs a folder into ONE game process: typically the git worktree of an addon (the folder that
contains `lua/`). From then on every Lua lookup of that game looks in the folder FIRST, then in the game and its addons.
Other games (other test clients, the user's own game) are not affected. Windows game clients only (not srcds, not Linux).

Example. The worktree `D:/dev/my-addon-wt` is a copy of the addon installed as `garrysmod/addons/my_addon`.
`lua_mount {path: "D:/dev/my-addon-wt"}` (or `"D:/dev/my-addon-wt/lua"`: same result), then `map_load`:

| File on disk | What this game does with it | Source name (`debug.getinfo`) |
|---|---|---|
| `D:/dev/my-addon-wt/lua/autorun/my_addon.lua` | runs as the autorun file `autorun/my_addon.lua` at every map load (instead of the installed one) | `@lua/autorun/my_addon.lua` |
| `D:/dev/my-addon-wt/lua/my_addon/core.lua` | what `include("my_addon/core.lua")` loads; hides `garrysmod/addons/my_addon/lua/my_addon/core.lua` | `@lua/my_addon/core.lua` |
| `D:/dev/my-addon-wt/lua/my_addon/new.lua` (only in your branch) | `include("my_addon/new.lua")` finds it | `@lua/my_addon/new.lua` |
| `garrysmod/addons/my_addon/lua/my_addon/old.lua` (deleted in your branch) | STILL loaded from the installed addon if something includes it | `@addons/my_addon/lua/my_addon/old.lua` |
| `D:/dev/my-addon-wt/gamemodes/mygm/gamemode/shared.lua` | the gamemode file `mygm/gamemode/shared.lua` | `@gamemodes/mygm/gamemode/shared.lua` |
| `D:/dev/my-addon-wt/materials/...`, `sound/...`, `models/...` | NOT mounted: the game keeps the installed copies | - |
| `D:/dev/my-addon-wt/.git/`, `README.md`, anything outside `lua/` and `gamemodes/` | ignored | - |

Refused paths: a relative path, a folder without `lua/` (e.g. `D:/dev`, or a folder holding several addons), a folder
inside the game folder (`garrysmod/` or an installed addon: the engine already searches it), a path with `"`, `;` or a
line break, a path with non-ASCII characters, a UNC path (`\\server\share`, also `\\localhost\D$`), an extended-length or
device path (`\\?\D:\x`, `\\.\D:\x`) and a folder holding a file whose full path would pass Windows' 259
characters (MAX_PATH). The engine accepts all of these into its search paths and then loads nothing from them, so the
mount would report `active` while the game ran the installed code. For the non-ASCII, UNC and long cases a junction on a
short local path (`mklink /J C:\gmod-wt "<your folder>"`) is the way out.
A folder that REPLACES the game's own base Lua is refused too (error `shadows_base_lua`, the files are listed): any .lua of
the folder's `lua/` that also exists in the game's own `garrysmod/lua/`, or of its `gamemodes/base/` that exists in the game's
`gamemodes/base/` (e.g. `lua/includes/init.lua`: the client then hangs in its load and `map_load` times out). Move those
files out of the folder; `allow_shadow: true` (`lua_mount`, `instances_launch`) mounts it anyway. A `map_load` that times out
with a mount set names the mount in its message: look at `errors_since` and `lua_mount {}`.

When it takes effect: a Lua file is read when something loads it, and the game loads its addons at each map load. So:
set the folder, then `map_load`. Code already running stays as it was until it is loaded again. Removing it
(`path: null`) also applies from the next map load. `instances_launch {lua_mount}` starts a client with it from its first
map, then asks each client's engine what it really has: `instances[i].lua_mount` is `{requested, active, base_lua_mounted,
error?}` and a mount that is not active is a top-level `warning` with `isError: true` (never trust a test on that client).

Which file is used, per Lua path (e.g. `my_addon/core.lua`):
- in the folder (`<folder>/lua/my_addon/core.lua`): the folder's copy, even if the installed addon has one;
- only in the game or an addon: still loaded from there (the rest of the addon, other addons, the gamemode);
- deleted in your branch but still in the installed addon: STILL loaded, from the addon;
- `<folder>/gamemodes/` works the same way for gamemode files.

What sees the folder (checked live):

| Way code is loaded | With a mounted folder |
|---|---|
| autorun files, `include()`, `AddCSLuaFile` (the client gets the folder's copy) | folder first |
| console `lua_openscript` / `lua_openscript_cl` | folder first |
| `file.Read` / `file.Find` / `file.Exists` with `"LUA"` | see the folder's files (`"GAME"` does not) |
| gmod-mcp tools given a relative Lua path: `lua_exec_file`, `lua_job {path}`, `lua_check`, `lua_reload`, `lua_function_source` | folder first, same order as the engine; a miss lists the folder's paths too |
| materials, sounds, models, `data/` | not affected |

Names: the engine names a file of the folder relative to the folder's root. `debug.getinfo(f).source` is
`@lua/my_addon/core.lua`, not `@addons/my_addon/lua/my_addon/core.lua` as for the installed addon. Code that identifies
a caller by its file path sees another name. gmod-mcp's tools use the same names as the engine (`chunkname` overrides).

Editing a file of the folder: there is no autorefresh, saving a file does not reload it. `status.lua_mount` tells what is
out of date: `stale_files` lists the folder's .lua files whose time differs from what each realm loaded (modified, added,
deleted; a `git checkout` that brings an OLDER file counts too), with the realms each runs in; `realms_without_mount`
names a realm that did not load with the folder in front (the folder was mounted or changed after that realm loaded, or the
load did not go through it: its code may be another copy than the folder's: `map_load`). `map_load` repeats the
check when it ends (`warning` and `lua_mount` in its result) and empties the engine's Lua file cache first. To run the edits:
`lua_reload {mounted_changed: true}` runs again every changed file of the folder in its realms (alphabetical order; deleted
files and entity/weapon/effect files are listed in `skipped`: `map_load`, or `lua_reload {path}` to force one), or
`lua_reload {path: "my_addon/core.lua"}` for a single file, or `map_load` for a clean state. A reload re-runs the file: it
does not undo what the old copy did (hooks or timers under another name, net strings, entities already spawned) and what
the file built at load time is not reset. A NEW shared file (`sh_*.lua`, `shared.lua`, or one that calls `AddCSLuaFile`) must be reloaded
with `realms` set, `server` first, then `client`: `lua_reload {path: "my_addon/sh_core.lua", realms: ["server", "client"]}` (a client that never got
the file does not receive it otherwise, and a server half that registers something the client half reads, a replicated convar for
instance, must run first; the answer's `note` says so when only one realm ran). A reload registers the file's hooks exactly as the game
would (the hook guard never wraps them). If a file fails (a syntax error, a Lua error) `lua_reload {mounted_changed}` answers
the error `reload_failed` (`isError`): `details` holds the whole `reloaded` list, the other files did run.
Limit of `stale_files`: it compares file times, not contents. An edit that leaves the file's time as it was (a tool that
restores the time, or two saves inside the clock's resolution) is not seen, whatever its size; `map_load` still runs the
new code (the engine reads the files again, and the module empties its Lua cache first). Check with `lua_function_source {realm, expr: "MyAddon.Update"}`.

Which copy a function came from: the source name `@lua/my_addon/core.lua` is the same for the folder's copy and for the
installed copy (a Workshop addon is named that way too). `lua_function_source` and `lua_inspect` (on a function) say
which one the realm really ran: `from_mount` (true: the folder; false: the installed copy), `disk` (the real file),
`mount_has_file` (the folder has a file of that name now) and `provenance`: `mount_in_place_at_load` (the module put the
folder in front of this realm's Lua path right before the realm loaded, and the file was in the folder at that moment: recorded
at load time, not guessed from the name), `reloaded_from_mount` (the file was run again from the folder with lua_reload, whether it was loaded in place at load
or not), `mount_changed_since_load` (the realm loaded it from a folder that is no longer the mounted one: another folder was
mounted, or none, without a map load; `from_mount` is false, `loaded_from` is that folder and `disk` its copy when it
still exists: this is what the realm runs until `map_load`), `installed`, `not_on_disk` (inside a .gma), `no_file` (code from lua_exec/RunString). Limit: the engine, not the module,
reads each file, so `from_mount` comes from the folder's content when the realm loaded, not from a trace of each read.

Typical flow:
1. `instances_launch {count: 1, owner: "<you>", lua_mount: "D:/dev/my-addon-wt", map: "gm_construct"}` (or, on a client
   you already have: `lua_mount {path}` then `map_load`).
2. `lua_mount {}`: `lua_mount` is your folder and `base_lua_mounted: true` (the server realm finds the base Lua; null before a map is loaded).
3. `lua_function_source {realm: "server", expr: "MyAddon.Update"}`: `file` is in your folder, `matches_disk: true`.
4. Edit, then `lua_reload` or `map_load`, then test.
5. Done: `instances_close {owner}` (or `lua_mount {path: null}` then `map_load`).

Clients started by `instances_launch` carry `-mcp_test_client`. Their command line sets the archived convars `fps_max`,
`fps_max_nofocus` and `snd_mute_losefocus` (FCVAR_ARCHIVE: a clean quit saves them into `cfg/config.cfg`, which the
user's own game shares). Before such a client quits cleanly, the module sets each one back to the value `cfg/config.cfg`
has at that moment (the user's game may have written it since the launch), or to the convar's default when the file has
no line for it: `game_quit`, a `quit`/`exit` sent with `console_exec`, the main menu's Quit button and the window's close
button (the X, Alt+F4: the close request is held back 0.4 s while the values are put back) are covered. The same goes for
the archived convars changed through `instances_launch {fps_max, commands, launch_args}`: the bridge lists their names
on the command line (`-mcp_restore_convars a,b`) and the module restores those that are archived too (a convar changed
by `exec` of a cfg file is not tracked; the list is fixed at launch: a convar an addon creates later and that you set with `convar_set` is not restored). Not covered: a
`quit` the user types by hand in that client's console, and a process killed from outside (which writes nothing). A
`convar_set` of one of these three on such a client is reverted at quit too. `instances_close` kills the process:
nothing is written. The same options on a game you start by hand are not restored: set them back yourself before it quits.

`data/` of a test client: the clients share the user's real `data/`, cfg and cookies and nothing isolates them (the module
replaces none of the game's file functions). `early_lua` (Issue #20) runs your Lua in the client and server realms before any addon's
file (through a file the module mounts in front of every addon; `status.early_lua` says `mounted`): use it to switch an addon's writes
off, then clean up after the test.

Clients started by `instances_launch` carry `-dxlevel 95`: with it the engine neither reads nor writes the user's video
settings (resolution, anti-aliasing), so test clients do not change the way the user's own game starts. A client you
start by hand with `-w`/`-h` does: add `-dxlevel 95` to it.

If `base_lua_mounted` is false, the game's own `lua/` is missing from the server paths: remove the folder at once.

`engine_serves_folder` (in `lua_mount {}` and `status.lua_mount`, once a map is loaded; per realm in `engine_serves`) is the
engine's own answer, not the module's bookkeeping: the module asks each realm's file system (`file.Exists` and `file.Time`
with `"LUA"`) for up to three files of the folder and compares the file time with the folder's. `false` means the engine lists
the folder but serves none of its files: the game runs the installed code, whatever `active` or `loaded_with_mount` say. A
`warning` says so, `map_load` repeats it, and `instances_launch {lua_mount}` reports that client's mount as `active: false`
with `error_code: "mount_not_effective"`. `null`: nobody could be asked (no map loaded yet). Remove the folder
(`lua_mount {path: null}`) and mount a plain local path.

A mounted folder that is renamed, moved or deleted (or whose `lua/` is deleted) serves nothing: `lua_mount {}`, `status.lua_mount`
and `map_load` then carry `folder_missing: true` and a `mount_folder_missing` warning (no list of "deleted" files), `lua_reload
{mounted_changed}` answers the error `mount_folder_missing`, and a realm that loaded while the folder was gone is not
`loaded_with_mount`. Restore the folder (or mount the right one) and `map_load`.
)"
    R"(
## Reporting frictions
The maintainers want to hear about every friction agents meet with gmod-mcp, without making work for the user.

1. While you work, note frictions with gmod-mcp itself: a description that was wrong or unclear, an error without a
   reason, a missing tool or option, a workaround you had to write that gmod-mcp could provide. Sub-agents report theirs
   to the agent that started them. Not frictions: your own mistakes, problems of the user's project or of the game.
2. Report only what matters: it cost real time or a feature, or it came back several times. At most one offer per task.
3. At the end of your task, in one line and in the user's language, offer to report it, and make clear it costs them
   nothing: e.g. "I hit 2 frictions with gmod-mcp (X, Y). Want me to report them to its maintainers? I do everything:
   draft, duplicate check and filing on GitHub."
4. If they agree, write the issue in English, PUBLIC-SAFE: no secrets, tokens, personal paths, user or machine names,
   project or addon names, or project code. Describe the context in general terms ("testing an audio addon on four test
   clients"). Use the template below.
5. Look for duplicates first, in https://github.com/ExtReMLapin/gmod-mcp/issues (open and closed): with `gh issue list
   --repo ExtReMLapin/gmod-mcp --state all --search "<keywords>"` if gh is available, or by fetching the issues page.
   If one exists, add a comment with your new facts instead of a new issue. No tool to search: skip this step.
6. File it:
   - if `gh auth status` succeeds: `gh issue create --repo ExtReMLapin/gmod-mcp --label agent-feedback --title "[agent] ..."
     --body-file <file>` (nothing for the user to click), then give them the link;
   - otherwise open (or give) this URL, filled in and URL-encoded, and tell them one click on "Submit new issue" is
     left: `https://github.com/ExtReMLapin/gmod-mcp/issues/new?labels=agent-feedback&title=<title>&body=<body>`
     (keep the body short enough for a URL, about 6000 characters).

Template (body):

```
## Context
<what you were doing, in general terms>
## What happened
<tool, arguments (shape only), what came back; how often; what it cost>
## What was expected
## Workaround used
## Suggestion
## Environment
- gmod-mcp module: <agent_version from status>
- gmod-mcp plugin / bridge: <if a version warning named another one>
- Platform: <win64/linux64, client or dedicated server>
- Coding agent: <Claude Code, Codex, OpenCode... and version if known>
- Model: <the model you run on>
```

## Prompts and resources
Prompts (slash commands): `write-lua-job`, `debug-errors`, `run-tests`, `check-map`.
Resources: `gmod://errors` and `gmod://console` (subscribable), templates `gmod://wiki/{page}` and `gmod://lua/{path}`.

## Structured errors
Every tool returns `isError: true` and `{"error": {"code", "message", "details"}}`. Common codes:
`realm_unavailable`, `client_locked`, `main_thread_timeout`, `invalid_params`, `lua_error`, `timeout`, `not_found`.
Calls to another instance (`instance` argument) can also fail with: `unknown_instance`, `coordinator_changing` (the game that
held the directory of instances ended and another is taking the role over, or has not heard from that instance yet: nothing
was sent, retry after `details.retry_after_s`; the plugin already waits a few seconds before giving it to you), `relay_lost` (the connection to the coordinator broke while the call was in flight and other games run: the call MAY HAVE BEEN EXECUTED, `details.maybe_executed`; check the game's state before repeating a call that is not idempotent), `instance_unreachable` (its process
runs but does not answer: frozen or busy; `status {instance}`, `game_terminate {instance}`), `instance_gone` (its process
ended normally: quit, closed or killed on request), `instance_hung` and `client_crashed` / `server_crashed` (see below).

## Reading results
Every result is one JSON object, sent twice with the same content: `structuredContent` and one text block. Some clients show
the model only `structuredContent` on success and only the text on an error (`isError: true`), so a hint is always a field
of that JSON, never prose around it. Every tool declares an `outputSchema` for its success result (an error is not checked against
it). Every successful result of the game has `answered_by` (the instance that answered). The hint
fields, all plain sentences for you, present only when they apply:
- `note`: how to read this result (a caveat, what a value means; also "`command` was read as `cmd`" when you wrote an argument under a known other name). `warning`: something is wrong or risky now and what to do.
- `next`: the call that goes on, as a sentence (`lua_job` start with `verbose`: poll with `lua_job_status`; `instances_list`: how to pick an instance).
- `next_call`: the same kind of hint as data, `{tool, arguments?, after_s?}`: the call to make next (wait `after_s` seconds first).
  In an error it is `error.next_call`. It is a suggestion, always next to its prose: check it fits what you are doing. Given for
  `realm_unavailable` (map_load; on srcds none for the menu and client realms, status for the server realm), `main_thread_timeout` (status), `ambiguous_instance` (instances_list), `client_crashed` and
  `instance_gone` (instances_launch), `instance_unreachable` (status, later), `budget_exceeded` (the code as a lua_job), a refused
  launch/map load (`launch_in_progress`, `map_load_in_progress`: the same call later with a larger timeout_s), an argument typo
  (`invalid_params`: the corrected call), a started `lua_job` with `verbose` (lua_job_status), cut values (the call without the limits) and a
  wrong `lua_mount` on a launched client.
- `truncated_note`: values were cut by `depth`/`limit`/`max_string`; they are marked `__type = "truncated"`; raise the limit.
- `output_note`: the console lines in `output` are shared with the game; `fps_note`: a test client runs at most 20 fps.
- `version_warning`: the module in the game and the Claude Code plugin have different versions; tell the user.
- `warnings`: a list of `{code, text, ...}` entries. `lua_error_spam` (added by the plugin on the answer of any tool except errors_since and errors_clear): the game raised a
  burst of Lua errors (20 or more in 5 s) since your last call; it names the message, its source, the hook when known and the count:
  a hook added by `lua_exec` that fails keeps failing until removed (`hook.Remove`), and floods the user's game. `errors_dropped`
  (`errors_since`, `instances_list`): the 2000 kept errors overflowed, the oldest were dropped. `repeated_errors` (`errors_since`): most of the
  list is one message (the default grouped answer already collapses it). Only the plugin adds `lua_error_spam` (not a client that talks to the game's port directly).
- `waited_s` / `waited_reason` (always on `map_load` and `instances_launch`, 0 / null when nothing waited): the call waited for another launch or map load (see "Launches and map loads"). `load_s`: the part of `duration_s` that was the game's own work.
A number the game cannot hold is `null`, never a string: JSON has no NaN or infinity, so a non-finite value (NaN, +-infinity,
a coordinate or a "1e999" that overflows a double) reads `null` where a number is expected (`distance`, `pos`, `eye_ang`,
`number` of a convar...). Every number of every `outputSchema` accepts `null` for that reason: treat a null number as
"not a finite number", not as an error of the call.
An error is `{"error": {"code", "message", "details"}}`: branch on `code`, read `message` for what to do, `details` holds
the numbers. When the game is not running the plugin itself answers `game_not_running` in that same shape (`details`: `host`,
`port`, `reason`); start the game with `-mcp` and call again.

## Code Mode (Claude Code)
In Claude Code's experimental Code Mode you write JavaScript and call a tool as `await tools["mcp__<server>__<tool>"]({...})`.
- A success arrives as a string: the JSON of `structuredContent`. `JSON.parse` it, and accept an object too
  (`typeof r === "string" ? JSON.parse(r) : r`).
- An error throws. `e.detail` is the parsed error, `{"error": {code, message, details, next_call?}}` (the text of every error of
  this server is exactly that one JSON object): branch on `e.detail.error.code`. A call refused before it reaches the game
  (bad arguments, a permission) throws with `e.message` only and no `e.detail`.
- Long calls (`map_load`, waits of 15 s or more) are answered synchronously to a Code Mode call, so `await map_load(...)` gives
  the real result. A normal call may be run as a background task; a script would only get a stub for that.
- At most 10 calls run in parallel in a script. Map loads and launches still go one at a time (the FP7137 lock, see "Launches and
  map loads"): parallel `map_load` calls queue.

## A game crashed
`client_crashed` (a client) or `server_crashed` (a dedicated server) means the instance's process ended without a clean
shutdown. The answer's `details` hold `instance`, `pid`, `dump` (the minidump file name in `crashes/` of the game folder,
or null when none was found), `exit_code` (when known) and `evidence`. What to do: relaunch a client with
`instances_launch` (a server must be restarted by whoever runs it); what it held (map, Lua state, running tests) is lost,
so run the test again. The dump is for a human with a debugger: do not try to read it. When the dump could be read, `details`
also holds `fault` (where the exception happened, module+offset, e.g. `engine.dll+0x2069e0`) and `stack_candidates` (up to 8
words of the faulting thread's stack that point into a module, from the stack pointer up: a list of places to look at, not an
unwound call stack; the first ones are usually the callers): worth quoting in a bug report. A crash that happens only on
test clients can be timing: they run at `fps_max` 20, so several server ticks run per frame; relaunch with `fps_max: 300`
(`instances_launch {fps_max}`) and rerun to tell a timing bug (it disappears) from a plain one. A crash is told from a clean quit
by what the coordinator saw: a goodbye the game sends when it shuts down, a `game_quit`/`game_terminate` sent through it,
a dump written just before the process ended, then its exit code (0 = quit, 0xC0000005 and other 0xC... = crash). Limits:
a process killed from outside (Task Manager) with no dump looks like a crash with exit code 1 and `dump: null`; with
several games crashing together the dump is matched by time only (`dump_matched_by_time_only`). `instances_list` shows
a crashed instance for an hour as `state: "crashed"` with a `crash` object ({dump, exit_code, evidence, fault, stack_candidates}); a map_load in
flight when the client died answers `client_crashed` too (through `instances_launch {map}`: in that client's `map_error`).
A call in flight to an instance that dies is answered at once, not at its own timeout: the coordinator and, for the clients
it launched, the bridge watch the process. `details.memory` ({free_commit_mb, free_ram_mb}, measured when the crash is
reported) is added, with a sentence when the free commit is under 4 GB: out of memory is a likely cause (exit code
0xC000041D, no dump).
)"
    R"(
## A game is hung, or the machine is out of memory
- **Hung.** `instances_list` gives every instance `stalled_s` (seconds its main thread has been blocked, 0 when it ticks) and
  `fps_low_s` (seconds the frame rate has stayed under 10 fps, 0 when fine; not counted while it loads: measurements taken
  while it is above 0 are suspect). `fps` is counted over the last 3 s. After 60 s of blocked main thread (180 s while a map
  load is in progress) or of silence from a process that still runs, the entry is `state: "hung"` with a `note`: it will not
  recover by itself, close it with `instances_close {pids}` (or `game_terminate {instance}`) and relaunch; results measured on
  it since it stalled are void. `state: "unresponsive"` is the first stage: no heartbeat for 10 s but the process runs.
  A call in flight to an instance whose process runs but sent no heartbeat for 30 s fails with `instance_hung`
  (`details`: `instance`, `pid`, `silent_s`), and every later call to it answers `instance_hung` at once for as long as the process lives
  (`instance_gone` is only for a process that ended); a client whose heartbeats still come keeps the call waiting for its own timeout.
- **Out of memory.** `instances_launch` checks the machine before starting anything: free commit (virtual memory: RAM plus
  page file) must cover 1.6 GB per client plus 1 GB for the rest of the machine, free RAM 1.2 GB per client (a measured
  light client holds about 1.55 GB of commit and 1.2 GB of RAM). Otherwise it fails with `low_memory` and starts nothing:
  `details` = {free_commit_mb, free_ram_mb, running_clients (every session), per_client_mb, count, needed_commit_mb,
  needed_ram_mb}. Close clients you no longer use, start fewer, or pass `ignore_low_memory: true`.
- **Telling infrastructure from test results.** `low_memory`, `instance_hung`, `client_crashed`, `server_crashed`,
  `instance_gone`, `instance_unreachable`, `coordinator_changing`, `game_not_running` and `port_conflict` are about the
  machine or the games, never about the code under test: a harness should stop and report them, not count a failed test.

)";
    // FP7137 (git grep FP7137: agent-facing text A1-A3, see docs/FP7137.md)
    g += R"(
## Launches and map loads (several games)
Starting any Garry's Mod process makes every other running game release and restore its GPU resources for 2-10 s; the
main thread of those games is blocked meanwhile. A game whose map load ends inside that window crashes (engine bug,
Facepunch garrysmod-issues #7137).
- **What the bridge does.** It serialises `instances_launch` and `map_load` for every session that uses it (several
  Claude sessions and sub-agents included). `instances_launch` waits while any game loads a map. `map_load` (any target
  instance) waits while a game is being started and for 15 s after the last start. `instances_launch {map}` loads its
  maps after that delay, 2 at a time.
- **What you see.** Every result carries `waited_s` (0 if none) and `waited_reason` (null), next to `duration_s` and `load_s` (the
  games' own time; for `instances_launch {map}` also in each `instances[i]`; for a `map_load` run as a task: in its `statusMessage` and
  final result), and progress is reported while it waits.
  If the wait would go beyond the call's `timeout_s`, the call fails and nothing was started or sent: `map_load_in_progress`
  (a launch blocked by a map load) or `launch_in_progress` (a map load blocked by a launch or by the 15 s delay). Retry
  later, or with a larger `timeout_s`.
- **Loads the bridge did not start.** Every game tells the coordinator when it is loading a map (`loading: true` in
  `instances_list`, within a fraction of a second of the start), whatever started the load: `map` or `changelevel` in the
  console, Lua `RunConsoleCommand`, a script talking HTTP to the game, `map_load`. `instances_launch` waits for all of them
  (`waited_reason` starts with `map_load_outside_bridge`; same `map_load_in_progress` error at the timeout), and `map_load`
  lists the other games that were loading when it started (`other_games_loading`, it does not wait for them).
- **What it cannot do.** Hold back a game started by hand (not through `instances_launch`), a game without gmod-mcp (no
  `-mcp`), or a load started by the console or a script while a launch is already creating its processes or within 15 s
  after one: the bridge only delays its own calls. Do not do those while other games load or launch.
- **Unreachable after a launch.** Right after a game starts, the other games can be unreachable for 15-18 s
  (`instance_unreachable`, timeouts). That is expected: wait and retry. A dead game is `client_crashed`, not a timeout.
- **Order.** Launch every client you need in ONE `instances_launch` call (with `map` it loads 2 at a time after the
  settle delay), then work. Avoid interleaving launches with map loads, yours or another session's.
- **Dedicated servers are outside this lock.** They have no GPU: `instances_launch {kind: "srcds"}` neither waits nor holds the
  lock, a `map_load` sent to a `srcds-<pid>` instance is not delayed (nor counted in the 2 loads at a time), and a server loading its
  map never makes a client launch wait. Clients keep the lock. (Measured: 4 servers started together were ready in 21-23 s with a
  client running beside them at 30 fps.)

## Fast server-side tests (dedicated server, benchmark mode)

Tests that only need the server realm (AI, NextBots, gamemode logic, entities, timers) run much faster on a dedicated server
(srcds, Steam app 4020: about 300 MB and one core, against 1.6 GB for a client) in **benchmark mode**: the engine runs one tick
per frame and stops waiting for real time, so the server runs as fast as the CPU allows (15-50x measured) while the game sees
what it would see at real time. Claude Code's plugin skill `gmod-dedicated-server` has the whole procedure (install with SteamCMD,
launch, pitfalls). On Windows with WSL 2, the Linux server inside WSL runs these tests about 2x faster than the Windows server
(skill section "Linux server in WSL").

- **Never** `host_timescale` / `host_framerate` (several ticks share one frame's budgets: NextBots update less often per game
  second; `host_framerate` does not speed a dedicated server up at all) and never `-sv_benchmark` (it makes the system clock
  false). Issue #46 has the measurements.
- **Turn it on**: launch option `-mcp_bench` (dedicated servers only), or `mcpagent.bench_mode(true)` in the server realm
  (`false` turns it off; `{keep_stressbots = true}` as second argument). The module calls the engine only after checking the code
  of the slot (its shape, and that the ConVar it sets is `sv_stressbots`) and the flag it writes; then the server realm checks the
  speed over 66 frames. A game update that changes any of it turns the mode off with a reason: `status.bench_mode`
  (`supported`, `on`, `reason`) and the server realm's `bench_check` (`ticks_per_frame`, `speed`, `busy` = the CPU is the limit).
- **Side effects**: the engine sets `sv_stressbots 1` with the mode; the module sets it back to 0. The mode sets
  `sv_hibernate_think 1` (an empty server stops running Lua otherwise). At full speed it uses one core; after 30 s without a
  tool call or a `lua_job` the server rests at normal speed (`status.bench_mode.resting`, `idle_s` in `instances_list`) and the next
  call wakes it. Code left running alone slows to real time then: use a `lua_job`, or `{idle_s = 0}` / `-mcp_bench_idle 0`.
- **Write tests in game time**: `CurTime()`, timers and every game system run faster; `SysTime()` / `RealTime()` do not. Use
  `lua_job {clock: "game"}` or the job's game-time helpers, and `CurTime()` / `engine.TickCount()` differences in your own code.
  A human must not join such a server.

## UI input (ui_click, ui_key)
For what has no console command: the buttons of VGUI2 dialogs ("Disconnected by the server" > Close), Derma panels, the menu's
HTML. `ui_click {x, y}` takes the pixel of a `screenshot` image (coordinates are those of the image; pass `screenshot_size`
when it is not the game window's size, or `coords: "window"` for client-area pixels); `ui_key {key, text}` presses a key and
types text (only what the machine's ANSI code page keeps, see below). Click a text field first, then type. `screenshot_after: true` returns the result of the click.
- The input is posted to the game's own window (PostMessage): the user's real mouse does not move and no window takes the
  focus. Windows game client only.
- Refusals, each its own error code: `unsupported` (srcds, not Windows), `not_a_test_client` (only games started by
  `instances_launch` accept input; `allow_user_game: true` overrides it), `client_locked`, `loading` (a map is loading),
  `window_unavailable` (minimized or not found), `cursor_hidden`, `out_of_bounds` (ui_click: outside the image or window).
- `cursor_hidden`: the game has the mouse (no menu or popup is open), so a click would be game input. The cursor counts as
  visible when the game menu is up (main menu, ESC menu, a dialog on it: `gui.IsGameUIVisible()`) or, in game, a Derma popup,
  the context or spawn menu has it (`vgui.CursorVisible()` in the client realm). `console_exec {cmd: "gameui_activate"}`
  opens the game menu.
- `ui_key` text: the engine narrows each typed character through the machine's ANSI code page with best-fit (CP1252: accents of
  western Europe arrive, `ł` becomes `l`, Cyrillic and CJK `?`). A text with such a character is refused (`text_not_representable`,
  details `code_page` and `characters`) unless `allow_lossy: true`; set it from Lua instead (`lua_exec` in the realm that owns the
  panel: `entry:SetText("...")` on a DTextEntry; `SetValue` does nothing while the entry has the focus a click gave it). A letter,
  a digit or space as `key` is typed as a character (`WM_CHAR`), not pressed.
- `screenshot` works at the main menu, in a dialog and on a loading screen too (no client realm): it uses the engine's own
  `jpeg` command (`source: "engine_jpeg"`, chosen by itself when no map is loaded), read the point on that image and click
  (the default image is shrunk to 960 px: pass its size as `screenshot_size`, or take it with `full: true`). `screenshot_after` returns the full-size image. See "Screenshots".

## Screenshots
`screenshot` has two sources (`source`, default `auto`; the result says which one it used). `render`: the engine's capture of
what the player sees; needs a loaded map (client realm), takes `w`/`h` to render the view again at another size. `engine_jpeg`:
the engine's own `jpeg` console command; the only way to see the main menu, a VGUI2 dialog ("Disconnected by the server") or a
loading screen. The engine writes garrysmod/screenshots/<name>.jpg and prints its name in the console; the module reads exactly
that file and deletes it, and nothing else (`file`, `file_deleted`; a `warning` with the path if the delete failed). It is the
engine's own capture, so it works while other windows cover the game, takes no focus and does not touch the window. The image is
a JPEG at the game's screen size (the space ui_click coordinates are read on) and at the engine's own quality (convar
jpeg_quality, left alone): `format`, `w`, `h`, `quality`, `crop`, `scale` and `scale_filter` are not applied and are listed in
`ignored`. No `Wrote` line within 4 s gives `capture_timeout` (game minimized or frozen); a file that cannot be taken gives
`capture_failed` and is left in place.

Default size: a `screenshot` (or `screenshot_from`) without `w`, `h`, `crop`, `scale` or `full: true` is shrunk to at most 960 px wide
(same aspect ratio, never enlarged) and sent as a JPEG at quality 80; the result gives the size
returned (`w`, `h`), `downscaled_from` and a note, and `full: true` returns the full window. A `crop` is taken at native pixels. The
coordinates of `ui_click` are read on the image you got: for a shrunk one pass `screenshot_size: [w, h]` (`screenshot_after` returns the
full-size image, so its coordinates need nothing). The engine_jpeg source is shrunk the same way.

`wait_frames: N` (1..120) on `screenshot` and `screenshot_from` waits N frames of the game's main loop before capturing (the wait_frames tool's code): `lua_exec`
then `screenshot {wait_frames: 2}` replaces lua_exec, wait_frames, screenshot. A light test client runs at 20 fps, so 20 frames is one second.
`ui_click` and `ui_key` already have their own `wait_frames` (default 5) before `screenshot_after`.

Size cap: no image over 8 MB once encoded is ever returned (an MCP client drops the whole connection above 16 MB per message, and the
game tools are gone for the session). A `png` with `full: true` and without `w`/`h` is a full window and can be that big: the module retakes it as a
JPEG (quality 90, then 70, 50, 30) and says so (`size_capped: true`, `requested_format`, `quality`); when nothing fits the call fails
with `result_too_large` and no image. The bridge also never writes one message above 12 MB, whatever the tool.

Small HUD elements: `crop {x, y, w, h}` captures only that rectangle of the picture, `scale` (1-16, `scale_filter` nearest or
smooth) enlarges it as a PNG: `{crop: {x: 20, y: 280, w: 90, h: 60}, scale: 8}`. Without `w`/`h` the picture is the window with
its HUD; with `w`/`h` the view is rendered again without the HUD, so use crop + scale to see the HUD larger. Crop in the window's own
pixels (no `w`/`h`); a crop is not shrunk.

## Small pitfalls
- **Map load and InitPostEntity.** `InitPostEntity` and `Initialize` have already run when `map_load` returns. A hook added with
  `lua_exec` after it never fires (measured: 0 calls in 21 s), and one added before it is destroyed with the old realm (the
  `generation` changes). To test code that reacts to them: put it in a file the game loads at map load (an addon `autorun` file,
  or a `lua_mount` folder, see "Mounted Lua folder") and call `map_load`: it fires once per load, client and server, before
  `map_load` returns. Or call your init function by hand after `map_load`.
- **Archived convars.** `convar_get` returns `archived` (will changing it be saved into `cfg/config.cfg`, shared with the user's
  game and every instance) and `flags`. Do not rely on `ConVar:IsFlagSet(FCVAR_ARCHIVE)` from Lua: it can answer false for a
  convar that is archived (`CreateClientConVar(name, def, true)`: its flags have no 128 bit although `config.cfg` lists it).
  `archived_from` says what told (`flags`, or `config.cfg` on test clients, which can read that file; `in_config_cfg`). A convar
  created this session and not saved yet shows `archived: false`.
- **`net.Start` with a string that was not pooled raises an error** (it does not return false): `util.AddNetworkString` was not run
  on a server that was not reloaded. A client sending to an old server needs a `pcall`.
- **Testing with a second player.** Singleplayer has one player. With one game: `map_load {maxplayers: 4, bots: 1}` (or `bots_add`): bots
  are real players on the server (a networked variable read on a remote player works), but they are not clients: nothing joins, nothing loads on their side. For a real second client
  (a join in progress, a message sent while another client loads): start a dedicated server with the module yourself (README,
  "Dedicated server"; it shows in `instances_list` as `mode: srcds`), start a client with `instances_launch`, then
  `console_exec {instance: "<client id>", cmd: "connect 127.0.0.1:<server game port>"}` (a loopback address is the only one
  accepted) and wait with `wait_for` until the client's realms exist.
- **Line endings when you write files on Windows.** Python's `open(path, "w")` turns `\n` into CRLF; in a repository that uses
  LF, write with `open(path, "w", newline="")` (or `"wb"`), and check `git diff --stat` for a whole file changed. The module's
  own file writers (`lua_file_write`, the temporary files) write exactly the bytes you send.
- **Every call to another instance goes through the coordinator.** The coordinator is the game that holds the base port, often
  the user's own game (`relayed_by` in the result says which). It carries the traffic of every other instance: its network
  thread forwards each call and the answer (a screenshot or a big result passes through it), a thread per call in flight. No Lua
  runs on its main thread for a relayed call (the target game runs it), so the load is the network thread, not the frame. The
  cost was not measured. If the coordinator game closes, calls answer `coordinator_changing` until another game takes the role.
- **A task (a call that runs as an MCP task: `lua_job` with `timeout_s` >= 15, `lua_job_status` with `wait_s` >= 15, `map_load`...)
  for another instance lives in that instance**, not in the coordinator: its id is `<instance id>.<hex>`, and `tasks/get`,
  `tasks/result`, `tasks/cancel` and `tasks/list` go through whichever game is the coordinator to the game that runs it. So
  the coordinator closing does not lose it while that game lives: during the hand-over (about 3 s) the request answers
  `coordinator_changing` (the plugin retries it), and if the owner ended it answers `instance_gone` / `client_crashed` /
  `instance_hung` with the reason (`error.data.error.code`), never "task not found". `async: true` is only needed to
  poll a job's result yourself.

## Limits
- No connection to remote servers; the client realm is refused outside singleplayer/listen/srcds loopback.
- The only outgoing network access is GET to wiki.facepunch.com (wiki_*).
)";
    g += R"GUIDE(
## Tool details
What the long tool descriptions used to say, kept here so the descriptions stay short (they are sent with every request). A description ends with "Details: guide, Tool details, <tool>." when something is here.
)GUIDE";
    g += R"GUIDE(
### instances_launch
Starts 1 to 8 extra Garry's Mod clients for tests, and works while no game runs (the first one then becomes the main instance). Each starts with -multirun, gmod-mcp on, a small window and a frame cap, on a private Windows desktop (below), waits until it answers, then loads `map` through map_load (never +map: a game loading a map in the background can grab the mouse). Returns their instance ids and pids: pass an id as `instance` on every call.
DEFAULTS that change what your test sees: (1) desktop private: no window, never the focus, close only with instances_close; (2) silent: -nosound, so the sound engine answers differently (SoundDuration of an ADPCM WAV 0.49 s instead of 1.24 s): pass sound: true for any test that touches sound; (3) test clients share the user's real data/, cfg and cookies: switch an addon's writes off with early_lua, clean up after the test; (4) an installed module older than the plugin's is refused (module_outdated).
Without keep: true they end with this bridge session (when it ends, the clients it started are closed, also when the bridge is killed: they run in a job object that dies with it); with keep: true they outlive it, and a later session closes them by `owner` (below) or by pid / game_terminate. Close them earlier with instances_close (at once) or game_quit (a clean quit, see the convar note below). Sub-agents of one Claude Code session share this bridge: give each one's clients an `owner` label and close them with instances_close {owner}, never {all: true}, which would close the other sub-agents' clients too. The `owner` label goes to the game (-mcp_owner) and back in its heartbeat: instances_list shows `owner` on every instance whichever bridge session launched it, and instances_close {owner} also closes keep: true test clients of an EARLIER session that carry that label (only test clients started by instances_launch, never the user's own game or an instance without the tag). The game is found through Steam; pass game_dir (the folder holding gmod_win64.exe or bin/win64/gmod.exe) if it is elsewhere. Windows only for now.
Dedicated servers (`kind: "srcds"`, Windows): `instances_launch {kind: "srcds", count, map (default gm_construct), maxplayers (default 2, or the bots if more), bots, owner, cheats (default true), bench, launch_args, server_dir, keep, timeout_s}` starts `srcds_win64.exe` (Steam app 4020; the 64-bit server, the module is 64-bit) from `server_dir`, else the folder the bridge remembers (bridge-cache.json: `srcds_root`, `steamcmd`, filled by a successful launch and by `status` of a srcds instance), Steam's library folders, then the usual SteamCMD places. None found: `srcds_not_found` with `details.searched`, `game_version` (the game's PatchVersion, to compare a fresh install with), `steamcmd` and `install_command`: load the plugin skill (section Dedicated server) to install one, then pass `server_dir` once so it is remembered. Fixed options: `-mcp -mcp_test_client -ip 127.0.0.1 -port <free> +sv_lan 1 +sv_hibernate_think 1 -nocrashdialog` below normal priority, no window, never the user's archived config; `+sv_cheats 1` unless `cheats: false`; `-mcp_bench` with `bench: true`; `-mcpport` is this bridge's own. Each server gets its own free game port (`game_port` in the result). Loopback only: a GMod server ignores a client on 127.0.0.1, so a game client cannot join these servers (use bots, or start the server by hand to join it). A server still silent (never registered: gmod-mcp did not load in it) when its siblings are long ready (45 s and 3x the slowest; alone: 120 s and 2/3 of timeout_s) is terminated and started again ONCE inside the call: `replaced` [{pid, by_pid, after_s}], `replaced_pid` on the instance; never one that answered and still loads its map, nor several when none is ready. On a timeout the ready servers are usable (mount and bots applied) and listed in `instances`, with silent_pids, loading, answered. The call waits until each server is registered, on `map`, not loading (`load_s` per instance), then adds `bots` through the server's `bots_add` (`bots`, `bots_error`). It is not under the FP7137 lock (waited_s 0). Client-only options (`preset`, `sound`, `desktop`, `fps_max*`, `commands`, `early_lua`, `game_dir`, `ignore_*`) are refused with invalid_params; `lua_mount` (+ `allow_shadow`) mounts the folder on each server once it answers, loads the map again (the module starts during the first load) and reports per instance `lua_mount {active, map_reloaded, ...}` (`launch_incomplete` if the engine does not report the folder); `launch_args` may not set `-ip`, `-port`, `+maxplayers`, `+map`, `+sv_lan`, `+sv_cheats`. The module in the server folder is checked like a client's (`module_outdated`, with a backup of the old files before copying). A SteamCMD server does not update itself while the game does: when the two differ or one is unknown, the result carries `versions {server, game, verdict}` (garrysmod/steam.inf PatchVersion, the server's appmanifest buildid) and `server_outdated` (true / false / null = unknown, then `versions.note` says why); when true, `warning` and `update_command` give the exact SteamCMD command: ask the user (a download), close the servers, run it yourself; the bridge never runs SteamCMD. instances_close {pids|owner} closes servers like clients; instances_list shows `mode: srcds`.
Presets: 'light' (default: 640x360, 20 fps; for most tests, NOT for performance measurements: the 20 fps cap hides per-frame cost) and 'normal' (640x360, 30 fps; for rendering checks, screenshots and frame-time sensitive tests).
Desktop (Windows): by default each client runs on a private Windows desktop of this bridge session (desktop: "private"; result desktop, desktop_name). A starting game makes every game on ITS desktop release and restore its GPU resources (the user's own game freezes about 10 s and its render targets are rebuilt empty); a client on another desktop never finds the user's windows, so the user's game is not disturbed. Consequences: the client has no visible window and no taskbar button (nothing to close by hand: instances_close), it never takes the user's focus, and sound is OFF unless you pass sound: true (nobody sees it, and its audio would still reach the speakers). ui_click, ui_key and screenshot still work (posted window messages and the engine's own capture: no real input and no screen grab). Clients of one session share that desktop, so they still disturb each other as described below. desktop: "shared" starts them on the user's desktop (visible window, the foreground handed back to the user's window): use it only to look at the window. If the private desktop cannot be created the call fails with launch_failed and starts nothing: pass desktop: shared.
Before starting anything the module installed in the game folder (lua/bin) is compared with the one this plugin ships: an older one is refused with module_outdated and the update steps (a client would run it and only say so afterwards), unless ignore_outdated_module: true. instances_list and the game_not_running error show module_outdated while no game runs. To update: close games and servers, then `gmod-mcp-bridge --update-modules` (Windows; the plugin's bin folder): every known game and server folder, old files backed up, `--dry-run`, `--place <folder>`, `--install`.
Pass-through options (checked before anything starts; a refused one is invalid_params naming it): fps_max and fps_max_nofocus (integers: 0 = no cap, or 10 to 1000) replace the preset's frame cap (fps_max_nofocus follows fps_max when only that one is given): timing-sensitive tests give different verdicts at 20, 45 and 300 fps, and perf measurements need more than 30. commands: console commands run on each client once it answers, before `map` loads, one at a time in order, e.g. ["fps_max 300", "snd_mute_losefocus 0"] (a `;` splits a line as in the console); refused: quit and exit (close with instances_close), connect, retry, redirect and connect_lobby (gmod-mcp never connects to a server) and map changes (map, changelevel, load: use `map`). Each result is in instances[i].commands [{cmd, ok, error?}]; a command that fails makes the call isError, the others still run. launch_args: extra engine command-line tokens, one per array element (a printable ASCII word without spaces, quotes or `;`), e.g. ["-noborder", "+cl_showfps", "1"]; a `+name value` token runs a console command at startup. Refused: what gmod-mcp sets itself (-multirun, -mcp*, -w, -h, -width, -height and the window-mode options, -dxlevel, -condebug, -game), +connect and the other connecting or map-loading commands. -nosound is the same as sound: false. Archived convars changed this way (fps_max, a `+convar` token, a command such as `cl_showfps 1` or `toggle snd_mute_losefocus`) are given back to the user's value before a clean quit like the frame cap (needs the module of this release in the game folder: an older module restores only fps_max, fps_max_nofocus, engine_no_focus_sleep and snd_mute_losefocus; a convar changed by `exec` of a cfg file is not tracked). Where the options are listed: command-line options, Valve Developer Community "Command line options" (https://developer.valvesoftware.com/wiki/Command_line_options) and, for the GMod-specific ones, the Garry's Mod wiki (wiki_search "command line"); console commands and convars: api_search and concommand_list on a running client.
All clients share the game folder with the user's own game: same addons, cfg, data/ and cookies (sv.db/cl.db). A test that writes cookies, data files or archived convars changes the user's game too: clean up after it. An addon that caches into data/ (or deletes its cache when its format changes) does it in the first seconds after the map loads, before you can switch it off (commands run before the addon's convars exist): nothing isolates your data/ from a test client, so pass early_lua (Issue #20), Lua that runs in each client's client and server realms before any addon's file (set the addon's own switch off, hook or wrap something before its first write). The module writes it into an autorun file it mounts in front of the addons, so it replaces nothing in the game; if it cannot mount it, the code does not run (status of the client: early_lua.mounted false, early_lua.error says why). A Lua error in it is printed to the console, not raised. Its temporary folder is removed by instances_close and when the session ends; a client killed with its bridge leaves it and the next launch removes folders nothing touched for three days. The frame cap and the focus options these clients start with (fps_max, fps_max_nofocus, snd_mute_losefocus) are archived convars: the module gives each one the user's value from cfg/config.cfg (its default when the file has no line) before the client quits cleanly (game_quit, console quit, the Quit button, the window's close button; not a `quit` the user types by hand in that client's console), so none of them leaks into the user's config. The same holds for archived convars changed through `commands`, `launch_args` or fps_max (the module restores the ones that exist and are archived at quit); a convar an addon creates later and that you set from console_exec or convar_set is NOT restored (the list is fixed at launch). Closing with instances_close kills the process and writes nothing.
Video settings: the clients start with -dxlevel 95, so the engine neither reads nor writes the user's stored video mode (resolution, anti-aliasing): the user's own game keeps its resolution.
Measured cost per client on gm_construct (16-core PC, the game and its 4 browser subprocesses): light about 19% of one core, 1.55 GB of commit (virtual memory) and 1.2 GB of RAM; normal 24% and the same memory. Eight clients: about 1.5 cores and 12 GB. Memory is the limit, not CPU: a machine out of commit makes every game crash (0xC000041D, no dump), so before starting anything this call checks the free commit and free RAM and refuses with the error low_memory {details: free_commit_mb, free_ram_mb, running_clients (all sessions: the registered instances, this bridge's clients and every process of the game's executable, so clients another session started that have not registered yet count), registered_clients, game_processes, per_client_mb, count, needed_commit_mb, needed_ram_mb} when they do not cover the clients asked for (1.6 GB of commit each plus 1 GB for the rest of the machine, 1.2 GB of RAM each); nothing is started then. Close clients you no longer use (instances_close), start fewer, or pass ignore_low_memory: true to start anyway. The frame cap is what saves CPU (30 to 20 fps: -20%); sound: false saves about 12% more. Window size barely matters, and a client narrower than 640 pixels crashes while loading a map (integer division by zero in client.dll at client Lua startup: seen at 480x270 and 320x240; it only survived with the HUD turned off). -textmode and lower graphics settings were measured: no real gain (and graphics settings would be saved into the user's own), so neither is offered.
Result: {instances: [{instance, pid, port, owner?, commands? [{cmd, ok, error?}], early_lua? (true), map? (or map: null + map_error)}], game_dir, preset, desktop, desktop_name?, sound, fps_max, fps_max_nofocus, keep? (true), launch_args?, lua_mount?, module? (only when not the shipped version, or unknown), warning?}. `verbose: true` (both kinds) also gives module and versions when all is well, found_by, next and the notes (fps_note, desktop_note; srcds: note, address, and cheats / bench / maxplayers at their defaults). If they do not all answer within timeout_s: error timeout with silent_pids (started but never answered: close them with instances_close {pids}) and answered [{instance, pid}]. A client that crashed during startup or its map load is reported as client_crashed (startup: the whole call's error; map load: that client's map_error), with the minidump file name in details.dump (for a human) and exit_code: launch a replacement. With count > 1 the other clients of the call are not closed when one dies at startup: the error lists the ones still running in details.still_running [{pid, state: answering or still starting, instance?}] and a top-level warning; close them (instances_close) or use them. When the clients started but a map, a startup command or the lua_mount did not work, the call is isError with the whole result above plus error {code: launch_incomplete, message}. Example: {"count": 2, "map": "gm_construct", "owner": "fork-a"}, then pass each returned instance id as `instance`.
Starting a game makes every other running Garry's Mod release its GPU resources for 2-10 s, and a map load that ends in that window crashes that game (engine bug, Facepunch garrysmod-issues #7137). So the bridge serialises the launches and map loads that go through it, from any session: this call first waits while any game loads a map, and with `map` the maps load after a 15 s settle delay, 2 at a time across every session (a map_load of another session counts). "Any game" includes loads the bridge did not start (console `map`, changelevel, Lua RunConsoleCommand, a script talking to the game): every game reports when it is loading a map (instances_list `loading`), and waited_reason then starts with map_load_outside_bridge. Every result reports waited_s (0 if none), waited_reason (null), duration_s and load_s (process start to ready; per instance with map). If the wait would exceed timeout_s it fails with error map_load_in_progress and starts nothing: retry later, or with a larger timeout_s. Not covered: a game started by hand (not by this call) and a load that begins while a launch is already creating its processes (only launches and map_load calls of the bridge wait, a load started by other means is never held back).
A client that is frozen (instances_list state unresponsive or hung: suspended, crash dialog, a load that never ends) keeps a new client from registering (engine FP7137 handshake), so a launch beside it ends with `0 of N clients answered`: before starting anything this call refuses with peer_unhealthy {details.unhealthy: [{instance, pid, state}]}, naming the way out (instances_close {pids} for a client this session started, game_terminate {instance} for any), unless ignore_unhealthy: true; a timeout also names the stuck peers it saw meanwhile (details.unhealthy_peers).
When a program that is not gmod-mcp holds the base port (port_conflict, see status), the launch is refused up front with the fix (GMOD_MCP_PORT) and nothing is started: the clients would register on the next port, where this bridge cannot see them.
Right after a game starts, the other games can be unreachable for 15-18 s (instance_unreachable or timeouts): expected, wait and retry; it is not a dead game (client_crashed is the signal for a dead one).
Order: launch all the clients you need in ONE call (with `map`, they load 2 at a time after the settle delay), then work. Do not interleave launches with map loads, yours or another session's.
)GUIDE";
    g += R"GUIDE(
### instances_close
Closes clients this session started with instances_launch, at once and without writing their config, by instance id, by pid (also for a client that never answered, e.g. gmod-mcp did not load in it) or by owner label. By id, pid or all, only this bridge session's clients: other games (the user's own, another session's) are refused, close those only if the user asks, with game_terminate. By owner label it also closes keep: true test clients of an earlier session (a bridge restarted, another agent) that carry that label (instances_list shows it as `owner`; closed[i].launched_by_other_session is true), but never a game that is not a test client or one without the tag. Sub-agents of one Claude Code session share it: all: true closes their clients too. The selectors add up (instances, pids, owner). `instance` / `id` / `ids` are read as `instances` and `pid` as `pids` (one value or a list), never together with all or owner: they close exactly what they name. Result: {closed: [{pid, instance?, owner?}], already_gone?: [{pid, instance?, owner?}] (processes that had ended before the call: nothing was closed), refused?: [ids, pids or "owner:<label>" not started by this session or already closed], why_refused?}; an error (code refused, the same fields beside it) only when nothing was closed. Closing the client that is the coordinator (the game on the base port, see instances_list: role; coordinator_warning with verbose: true) while other games live moves that role: the answer says so (closed[i].was_coordinator, coordinator_moved_to, warning) and calls of other agents answer coordinator_changing for a few seconds. Example: {"owner": "fork-a"}.

### instances_list
Known gmod-mcp instances (this one, and on the coordinator every registered member): id, mode (client/srcds), port, pid, map, realms (client true = the client is in game), role, heartbeat age and health: agent_version, uptime_s, fps (over the last 3 s), main_thread_stalled, stalled_s (seconds the main thread has been blocked, 0 when it ticks), silent_s (seconds since its last heartbeat, 0 for this game: it grows for a frozen one, state "unresponsive", and is the number the instance_hung error gives; heartbeat_age_s is the same figure unrounded), fps_low_s (seconds the frame rate has stayed under 10 fps, 0 when fine or while the game loads: measurements taken meanwhile are suspect), loading (true while a map load is in progress, whatever started it: console, Lua, map_load, which counts from its first moment, while it still waits for the menu and the engine has not started the load; sent at once when it starts and ends; it ends when the server state that started it is gone, e.g. a `disconnect` right after `map`, and a load whose loading screen has been down for 30 s no longer counts; a loading screen with nothing behind it for 12 s (no server or client realm, not connected, no load starting: the engine's stuck state after `map` then `disconnect` at once) is not a load: `loading` is false and the entry carries loading_stuck: true, and map_load clears it (`disconnect` does not); status reports the same flags), lua_errors (count since start; errors_since for the details). The instance with role "coordinator" (also named by coordinator_id) holds the directory: when it ends, another takes over within about a second, and during the hand-over `coordinator_changing: true` (calls with `instance` answer the retryable error coordinator_changing, with retry_after_s). Instances whose process ended are removed, except those that crashed: they stay an hour with state "crashed" and crash {dump (crashes/*.mdmp file name or null), exit_code, evidence}; relaunch with instances_launch, the dump is for a human. States: "running" (live); "hung" (main thread blocked for 60 s, 180 s during a map load, or no heartbeat for that long while the process lives: a load that never ends, an infinite loop, a crash dialog; it will not recover: the `note` says to close it with instances_close {pids} or game_terminate {instance} and relaunch, and what was measured on it since is void); "unresponsive" (no heartbeat for 10 s but the process lives: busy or frozen, becomes hung after the limit); "crashed". A call in flight to an instance that dies is answered at once with client_crashed / server_crashed, and one whose process is frozen with no heartbeat for 30 s with instance_hung. Any tool accepts an `instance` argument: the coordinator relays the call to that instance. Through the plugin's bridge, `verbose: true` also gives `coordinator_warning` (a client of this session is the coordinator), and entries carry the `owner` label given to instances_launch (sent by the game itself, so it shows for every instance whichever bridge session launched it) and `test_client` (true for clients started by instances_launch), `owner` filters on it, `desktop` (private or shared) and `launched_by_this_session` on the clients this session launched, and launched_not_answering lists the clients it launched that never answered (close them with instances_close {pids}); with no game running the list is empty, with a note. `include_crashed: false` leaves the crashed entries out (they stay known: a call to one still answers client_crashed) and says how many in crashed_hidden.

### lua_exec
Executes Lua code in a realm under xpcall + debug.traceback, at full speed (the LuaJIT compiler is left on; no time limit unless `budget`: a budget installs a count hook, which makes LuaJIT interpret, so never time or benchmark code under one). Returns all serialized return values (values, n), captured print/Msg/MsgN/MsgC (output), duration_ms, chunk_bytes, chunkname and the realm's generation (it changes on every map load: compare it with map_load's result to know which state ran the code). Values come back whole: nothing is cut unless you pass depth, limit or max_string, and then the result says truncated: <count>. A value too big to send (over a million values or 64 MiB of strings) fails with result_too_large; a whole _G is about 4.5 MB: return only what you need. Non-JSON types: {__type: Vector|Angle|Color|Entity|function|cycle|...}. Example: {"realm": "server", "code": "return #player.GetAll(), game.GetMap()"} -> {values: [1, "gm_construct"], n: 2, output: "", duration_ms, chunk_bytes, chunkname, generation}. Errors: lua_syntax_error, lua_error (with traceback), budget_exceeded, main_thread_timeout, result_too_large, realm_unavailable, client_locked. compile_ms is the time to compile the code, duration_ms the time to run it (a file that only defines functions runs in a few microseconds: that is not an empty run). include() only resolves paths under lua/ (for any other file it loads nothing and returns no value; the error only goes to the game console): then the result has include_failed and a warning; lua_exec_file with an absolute path loads a file from anywhere. Code that is already in a file: lua_exec_file (or lua_job {path}), not its content pasted here. Some convars cannot be set from Lua (RunConsoleCommand is refused for protected ones, e.g. volume_sfx, fps_max, silently): when the code calls RunConsoleCommand with such a command the result lists it in blocked_console_commands with a warning (only RunConsoleCommand calls made by this code while it runs are seen; a command refused for another reason, e.g. a cheat convar, is not): use convar_set or console_exec, then read the value back. Hooks: a hook this code adds with hook.Add is wrapped by the hook guard (see hook_guard) and listed by hook_list with added_by "lua_exec": hook.GetTable()[event][id] is then the guard's wrapper, not your function (mcpagent.unwrap(fn) gives your function back); only lua_exec {code} and lua_job wrap, lua_exec_file and lua_reload register hooks exactly as the game would. A temporary hook is yours to remove: hook_list {added_by: "mcp"} lists what the tools left on the game.

### lua_exec_file
Like lua_exec but reads the code from a file on the game's disk (with a mounted Lua folder, see lua_mount, a relative path finds its files first, like the engine). The chunk is named after the real path (e.g. @lua/mcpagent_tmp/test.lua) for actionable errors and tracebacks, or `chunkname` (e.g. the addon-relative name of a file from your git worktree). Prefer it to pasting a file into lua_exec's code: it saves the tokens of the file on every call. With `fields`, only the test's verdict comes back. Example: {"realm": "server", "path": "tests/check_doors.lua", "fields": ["pass", "fails"]} (relative: lua/mcpagent_tmp/tests/check_doors.lua first). Which file ran: the result has file (the real path), from_mount (true: the lua_mount folder's copy) and other_matches (other files the same relative path fits: they did NOT run; the first match wins: lua/mcpagent_tmp/, then the mounted folder, then the game folder, then lua/, gamemodes/, addons/*/lua/). A data file outside lua/ (fixtures under tests/ of a worktree, which file.Read(..., "LUA") cannot reach even when the worktree is mounted): give its absolute path and assign_to, e.g. {"path": "D:/dev/my-addon-wt/tests/fixtures/walls.lua", "assign_to": "WALLS"}; the file ends with `return { ... }` and later calls read WALLS. compile_ms / duration_ms say how long compiling and running took. include() of a file outside lua/ loads nothing and returns nothing (the error goes only to the game console) (see include_failed in the result): this tool with an absolute path is the way to load it. Hooks: the file's hooks are registered exactly as the game would, unwrapped (hook.GetTable() holds the file's own functions), unless you pass hook_guard above 0 (then they are the guard's wrappers). hook_list names them with added_by "lua_exec_file".
)GUIDE";
    g += R"GUIDE(
### lua_reload
Reads an addon or gamemode file from the disk again and runs it in its realms, to test an edit without reloading the map, in every realm it belongs to in one call. On the machine that hosts the game (singleplayer or listen server) include() from lua_exec also reads the edited file, in the server and the client realm (checked live); a client connected to a separate server (e.g. a local srcds) only has the copies that server sent, so there lua_reload is the way to run an edit on the client. Looks under the mounted Lua folder if any (lua_mount), then lua/, gamemodes/, addons/*/lua|gamemodes/: the engine's order, so the copy the game would load. Which file ran: file (the real path), from_mount (true: the lua_mount folder's copy) and, when several files match, other_matches (they did NOT run) with a warning: the first match wins, and the mounted folder is searched before the installed addons. Errors name the real file. Running a file again redefines its functions and hooks; what it built at load time (entities, timers, net strings) is not reset. Pitfalls: a file that does `MyAddon.Config = {...}` resets that state to the file's values on every reload; a file that builds a `local Class = {}` with methods makes a new table, so objects created before the reload keep the old table and its old methods (rebuild them, or map_load: the result's note says so when it sees one); clients receive new or changed files only at the next map load or reconnect, even if the file calls AddCSLuaFile (the note says so too; lua_reload runs the file in the client realm itself, but code on the client that include()s a file it never received fails until then). A NEW shared file must be reloaded with `realms` set, `server` first then `client` (a client that never got the file does not receive it otherwise, and a server half that registers something the client half reads, a replicated convar for instance, must run first): {"path": "my_addon/sh_core.lua", "realms": ["server", "client"]}; when a file that looks shared (sh_*.lua, shared.lua, or one that calls AddCSLuaFile) ran in one realm only, the note says so. Dependent files are reloaded in dependency order by hand. The hooks the file adds are registered exactly as the game would, with the file's own functions: the hook guard never wraps a reload (hook.GetTable() holds your functions, so a test may compare them), and hook_list {added_by: "mcp"} names them added_by "lua_reload". In each realm's result, compile_ms is the time to compile the file and duration_ms the time to run its top level (a file that only defines functions runs in microseconds: that is not an empty reload). Several agents on one game: `mounted_changed` also reloads files another agent is editing; to reload only your own files, call this tool once per file with `path` (there is no list mode). Returns {ok, file, from_mount, chunkname, realms: {<realm>: lua_exec result or {error}}, other_matches?, note?, warning?}. Example: {"path": "my_addon/sh_core.lua"} (shared file: runs in server then client). With a mounted folder (lua_mount) there is no autorefresh: `mounted_changed: true` (instead of `path`) runs again every file of that folder whose time differs from what each realm loaded (modified, added; the list is status.lua_mount.stale_files), in alphabetical order and in the realms each file belongs to, and returns {ok, mode, path, reloaded: [{file, chunkname, reason, realms: {<realm>: lua_exec result or {error}}}], skipped: [{file, why}] (deleted files, entity/weapon/effect files: map_load or lua_reload {path}), realms_without_mount, note?, warning?}; error no_mount if no folder is mounted, error reload_failed (isError, the whole result in details) if a file fails in a realm. Limits: a reload re-runs the file, it does not undo what the old copy did (hooks and timers it added under another name, net strings, entities), and it does not reload a realm that loaded before the folder was mounted (map_load).

### lua_job
Runs a Lua script as a coroutine resumed once per frame, so long work (scans, batches of traces, multi-second tests) does not freeze the game and reports progress while it runs. The script MUST cooperate through the `job` object (global inside the chunk, also its first argument):
- job:progress(done, total, message) or job:progress(message): forwarded to the client as MCP progress (and as the task status when run as a task).
- job:step(): call it inside long loops; it yields only when this frame's time slice (slice_ms, default 8 ms) is used up.
- job:yield() / job:frames(n) / job:sleep(seconds) / job:wait(fn, timeout): resume on a later frame.
- job:report(value [, channel]): intermediate result, returned at the end (async: the new ones with each lua_job_status) or live with reports_read (channel "job:<id>"). Each report is bounded: depth 8, 5000 entries per table, strings of 1 MiB (an item the serializer cannot take, over 20000 values, becomes a {__type="report_too_large"} marker); a cut part is marked truncated and counted in reports_truncated. At most 1000 reports are kept (more are counted in reports_dropped), 32 MiB of strings in all: put big data in the returned values or a file instead.
- args (a global, same table as job.args): the `args` object of this call. job:elapsed(): real seconds since start.
- Game time (Issue #46): job:sleep / job:elapsed / job:wait's timeout / job:dt count REAL seconds (SysTime), which breaks when the server runs faster than real time (benchmark mode, host_timescale: 1.5 real seconds can be 40 game seconds). For game behaviour use job:sleep_game(s) (resumes once CurTime() advanced s), job:game_elapsed() (CurTime() since the start), job:ticks(n) (resumes after n engine ticks) and job:wait(fn, timeout, {game = true}); or start the job with clock: "game" and the plain job:sleep / job:elapsed / job:wait timeout / job:dt then count game seconds, so an existing job works unchanged at any speed (resume_limit_s and slice_ms stay real: they protect the real CPU; timeout_s stays real). The result and lua_job_status carry elapsed_s, game_elapsed_s and ticks (engine ticks since the start), so the speed is visible. The menu realm has no game clock: clock "game" and the game helpers answer invalid_params there.
- job:dt(): real seconds since this job was last resumed (since the start on the first resume). Use it for movement per frame: ply:SetPos(a + dir * speed * job:dt()). FrameTime() on the server is the engine's tick step, not the interval between two resumes (a job runs once per client frame): do not use it to scale a step.
- job:call(realm, code [, {budget, depth, limit, max_string}]): runs the chunk in ANOTHER realm of this instance ("server", "client" or "menu") right now and returns its values, like lua_exec there (what it prints goes into the job's output as "[client] ..."). It never yields, so one job can drive both sides: a server job moves the player, waits a frame, then asks the client what it sees: `local pos = job:call("client", "return LocalPlayer():GetPos()")`. To wait for something over there: job:wait(function() return job:call("client", "return cond") end, 10). Values come back as JSON: a Vector, Angle or Color is a real one again, an Entity is {__type="Entity", id, class} (not an entity), a function or userdata a description; strings are valid UTF-8 text, not binary; a nil inside a table is dropped (field) or a null placeholder (array item). Budget (default 10 s) stops a runaway chunk. Failure raises {code, message}: realm_unavailable (no map yet, srcds has only the server, the realm was re-created by a map change: retry, or catch it with pcall), runtime_unavailable (that state is still initializing: retry), client_locked, lua_syntax_error, lua_error, budget_exceeded, result_too_large, invalid_params (your own realm). Do not synchronise two jobs through files in data/: use one job and job:call.
- `return value, ...` ends the job: the values are the tool result.
Realm: server by default (a map must be loaded); menu always exists in client mode. The code is `code`, or `path` (a file, found like lua_exec_file finds it).
By default the call waits for the end and returns {job_id, values, n, reports, output (printed text), frames, resumes, cpu_ms, elapsed_s, game_elapsed_s, ticks, generation, truncated?, concurrent_jobs?}; timeout_s (default 300) cancels a job that is still running. Errors: lua_syntax_error, lua_error (with traceback, reports and output so far), realm_reset (the map changed: the job died with its Lua state), cancelled, timeout.
With timeout_s of 15 or more the call runs as a background task (when the client supports tasks): the task notification delivers the result. The result of a finished job can be read again with lua_job_status {id} for 10 minutes (real time) after its first delivery: the same answer plus already_delivered {at, ago_s, by} (32 results / 64 MiB at most per realm, oldest dropped first); after that not_found with details.delivered_at. From a script keep each wait under 120 s and loop: a call that outlives it may be lost to the script (the result stays readable). To poll a long job yourself, start it with async: true.
Globals the script assigns go to the realm's _G (they outlive the job and the next job sees them) unless fresh_env: true.
async: true starts the job and returns {job_id, state} at once (verbose: true adds realm and generation): follow it with lua_job_status (wait_s of 15 or more comes back by itself), stop it with lua_job_cancel. A job started while another runs in the same realm is reported in concurrent_jobs: their timings and state mix.
Returned values come back whole (no cut unless depth/limit/max_string; then the result says truncated).
include() only resolves paths under lua/: when it loads nothing because the file is not there, the result has include_failed and a warning; lua_exec_file with an absolute path loads a file from anywhere.
The LuaJIT compiler stays on (timings are real), except with resume_limit_s, whose count hook makes LuaJIT interpret. A resume that never yields freezes the game: polling it then fails with main_thread_timeout (about 10 s) and status shows main_thread_stalled. resume_limit_s (optional, best effort) aborts a resume that runs that long without yielding, for loops written in the script itself. Cancelling the request (or the task) stops the coroutine at the next frame. The job dies with its realm (map change). Example:
local hits = 0
for i = 1, 5000 do
  local tr = util.TraceLine({ start = Vector(0, 0, 64), endpos = VectorRand() * 4096 })
  if tr.Hit then hits = hits + 1 end
  if i % 250 == 0 then job:progress(i, 5000, hits .. " hits") end
  job:step()
end
return { hits = hits }
called as {"realm": "server", "code": "<the script above>", "timeout_s": 120}.

### lua_job_status
With id (job_id is accepted too): a running job answers {job_id, state, progress?, elapsed_s, game_elapsed_s?, reports?, reports_from?} (game_elapsed_s only when game time runs differently); verbose: true adds every field (frames, resumes, cpu_ms, ticks, generation, reports_total, reports_already_delivered, waited_s, wait_s, stopped "wait_elapsed"). reports are only those added since your previous lua_job_status call of that job; since: N asks from index N (0 = all again). Once finished: its result like lua_job's, without the reports already delivered; it stays readable for 10 minutes after the first delivery, marked already_delivered {at, ago_s, by} (by: lua_job or lua_job_status). wait_s waits up to that long for the end. With wait_s of 15 or more the call runs as a background task (when the client supports tasks), like lua_job: the result arrives as the task notification, so do not poll; from a script keep it under 120 s. A cancelled request is the error cancelled (the job keeps running: call again). After the 10 minutes the id answers not_found with details.delivered_at / delivered_by while the Lua state lives; the plain "realm reloaded or result already collected" means no memory of it (reload, or over 1 h ago), dropped_at a result nobody collected in time. An id of an old Lua state (map change) answers realm_reset. Without id: every job of every realm, running or finished but not collected yet, plus `delivered` (the results still readable).

### lua_jobs_wait
The plugin bridge's own tool: one call waits for several jobs on one or several instances (jobs: [{instance, id}], instance optional; mode all, default, or any; wait_s default 60, at most 3600, 0 = look once). It polls each instance's job list (nothing is consumed) and collects a result only when it answers: finished [{instance, id, state: done | failed | cancelled | error, result (what lua_job_status returns) | error}], running [{instance, id, elapsed_s?, progress?, last_error? (the game is busy)}], stopped (all, any, wait_elapsed), waited_s. An unknown or reset job, and a dead instance, end with state error (so does an already delivered result, except for the 10 minutes a 0.3.11 module keeps it); the others go on. A cancelled call loses nothing: the next one returns what had been collected. About 1 MB of results per answer: the rest stays in `ready` (call again with them); one result over 2 MB is cut (truncated_bytes, preview). Works with 0.3.10 modules.
)GUIDE";
    g += R"GUIDE(
### tests_run
Runs test files in GLuaTest format in one realm and returns structured results. A file returns {groupName, beforeAll, beforeEach, afterEach, afterAll, cases = {{name, func, skip?, when?, timeout?, timing?}}}; inside, expect(x).to.equal(y) / .notTo / .beTrue / .beNil / .exist / .beA(type) / .beValid / .beGreaterThan / .beLessThan / .beBetween / .aboutEqual(x, tol) / .haveLength / .contain / .err / .errWith(msg) / .succeed. Skip a case with skip = "reason", when = false, or expect.skip(reason) inside it (status skip, with the reason). `state` (first argument of every step) is ONE table per file, shared by beforeAll, beforeEach, the cases, afterEach and afterAll, and NOT reset between cases: reset what you need in beforeEach. `path`: a file, a pattern in the file name (*.lua, **/*.lua for subfolders) or an array of them, absolute, or relative to lua/mcpagent_tmp/, then the mounted folder (lua_mount) and the game folder (so `addons/<addon>/tests/x.lua` works); `exclude`: an array of globs to leave out (`cl_slow*.lua`, `old/**`). There is no `filter`: files = `path`, cases = `case`. Result, compact by default: {files: [only the files with a fail, error or skip: {file, group, cases: [their non-green cases: {name, status: fail|error|skip, message?, line? (of the failing assertion), traceback?, output?, duration_ms}], totals {pass, fail, error, skip}, error?, setup_error?, filtered?, realm?}], files_ok (green files, not listed), totals, ok, excluded?, realms? (realm both: what each realm did)}. `detail: "all"` lists every file and every case. `fields: ["totals", "ok"]` returns just the verdict; a result too big for your client may be saved to a file: read its path. `case` runs only the cases whose name contains it. What a failing case prints (print, MsgN) comes back as `output` (cut at 4 KB; `output`: all or none). The run is one call on the main thread (the game is frozen meanwhile; for multi-frame tests use lua_job), so every file runs in the same frame: Entity:Remove() only takes effect next frame, a removed entity is still valid for the next file. frames_between_files (default 0) waits that many frames between files. Calls sent together are queued and run one after the other; Lua globals, entities and convars persist between calls. `realm: "both"` runs the files in the server, then the client (each file says its realm; for sh_ files). The `budget` (default 10 s per step) makes LuaJIT interpret (up to 40x slower): never time anything under it; give that case `timing = true` (or timeout = 0), or pass budget 0 for the whole run (no time limit: a loop freezes the game until timeout_s). Full format: resource mcpagent://tests-format. Examples: {"realm": "server", "path": "tests/*.lua", "exclude": ["sh_slow*.lua"]}; one case of one file: {"path": "addons/myaddon/tests/sh_x.lua", "realm": "both", "case": "saves the value"}.

### lua_mount
Mounted Lua folder: plugs a folder (e.g. the git worktree of an addon: the folder that contains lua/) into THIS game process only. Every Lua lookup of this game then looks there first: autorun, include(), AddCSLuaFile (the client gets the folder's copy), lua_openscript, file.Read/Find with "LUA", and gmod-mcp's own lua_exec_file / lua_job {path} / lua_check / lua_reload / lua_function_source. A file in the folder hides the installed addon's file of the same Lua path; files only in the game are still loaded. Other games are not affected. Example: path "D:/dev/my-addon-wt" (a worktree of the addon installed as addons/my_addon): D:/dev/my-addon-wt/lua/autorun/my_addon.lua runs as autorun/my_addon.lua; D:/dev/my-addon-wt/lua/my_addon/core.lua is what include("my_addon/core.lua") loads, instead of addons/my_addon/lua/my_addon/core.lua; D:/dev/my-addon-wt/gamemodes/<gm>/... are gamemode files; materials/, sound/, models/ and everything outside lua/ and gamemodes/ are not mounted: file.Read("tests/x.lua", "LUA") cannot reach a fixture of the worktree; load a data file from anywhere with lua_exec_file {path: absolute, assign_to: "NAME"} (the file returns its table, NAME keeps it). IT TAKES EFFECT AT THE NEXT MAP LOAD: call map_load right after (code already running stays until loaded again). No autorefresh: status.lua_mount.stale_files lists the folder's files that changed since each realm loaded them; lua_reload {mounted_changed: true} runs them again (or lua_reload {path}, or map_load); lua_function_source / lua_inspect of a function say which copy it came from (from_mount, disk). The engine names the folder's files from the folder's root (debug.getinfo source "@lua/my_addon/x.lua", not "@addons/my_addon/lua/my_addon/x.lua"). Only Lua (not materials, sounds, data/). `path`: the addon's root or its lua/ folder, absolute; null removes it (from the next map load); omitted: the current folder and the engine's Lua search paths (lsv = server, lcl = client). If the result says base_lua_mounted: false, remove the folder at once. engine_serves_folder (with a map loaded) is what the game's own file system says: false means it lists the folder but finds none of its files (a path it cannot read), so the game runs the installed code whatever else says mounted: a warning names the way out. A test client can start with one: instances_launch {lua_mount}. empty_cache (default true) empties the engine's Lua file cache. Windows game clients only (unsupported_platform on Linux; client only, unsupported on srcds). Full guide: resource mcpagent://guide, section "Mounted Lua folder".

### map_load
Loads a map and WAITS until it is playable: client mode = the console `map` command (singleplayer when maxplayers is 1, listen server otherwise), then it waits until NEW server and client realms are up and ready (gamemode loaded, local player valid) and the loading screen is gone; srcds = `changelevel`, server realm only. Every Lua state of the previous map is destroyed: its globals, hooks, timers, jobs and debug drawings are gone, and the addons' files are loaded again from disk. InitPostEntity and Initialize have ALREADY run when it returns: a hook added afterwards with lua_exec never fires, and one added before is destroyed with the old state. To test code that reacts to them, put it in a file loaded at map load (an addon autorun, or a lua_mount folder) and map_load, or call your init function by hand (guide: "Map load and InitPostEntity"). Changing maxplayers on a running game disconnects first (client mode only). Result: {map, gamemode, maxplayers, requested_map, duration_s, load_s, server_generation, client_generation, warning?, lua_mount?, lua_cache_emptied?, bots?, then?}. `bots: N` adds N bots once loaded, before `then` (answer bots {count, ids}; when not all could be added it has requested and error, and `then` does not run); when they cannot fit, no_slots before anything is loaded. A lua_mount warning that is still the same as on your previous map_load is one short line without the lua_mount object. `then` {tool, args} runs one follow-up tool after the load (answer: then {tool, ok, result | error}; its failure is not the load's). With a mounted Lua folder (lua_mount) it empties the engine's Lua file cache before loading (lua_cache_emptied), and when the load ends it checks the folder: if its files changed since the realms loaded them (edited during the load) or a realm did not get the folder, `warning` says so and `lua_mount` is the status.lua_mount object. Errors: not_found (no maps/<map>.bsp), busy (another map_load/disconnect runs), timeout (with which realms are up), cancelled. If the game crashes during the load, the call through the coordinator answers client_crashed (dump name in details; relaunch with instances_launch). IMPORTANT: when your client runs it as a background MCP task, wait for its result before calling a realm tool: a call made before it ends reaches the OLD map's state. Every lua_exec/lua_job result carries the realm's `generation`: equal to server_generation/client_generation = the new map's state. Starting a game makes every other running Garry's Mod release its GPU resources for 2-10 s, and a map load ending in that window crashes that game (engine bug, Facepunch garrysmod-issues #7137). So a map_load that goes through the bridge (any session, any target instance) first waits while a game is being started (instances_launch) and for 15 s after the last start. Every result carries waited_s (0 if none), waited_reason (null); load_s is the game's own part of duration_s. If the wait would exceed timeout_s it fails with error launch_in_progress and sends nothing to the game: retry later, or with a larger timeout_s. When another game was loading a map at that moment (started by anything: console, Lua, a script, another session), the result lists it as other_games_loading; it does not delay the load. A launch, however, waits for loads like that. Not held back by the bridge: a game started by hand, and a map change triggered from Lua or the console while a game is being started (changelevel, `map` through console_exec): do not do those. Right after a game starts, the other games can be unreachable for 15-18 s (instance_unreachable, timeouts): expected, wait and retry. Example: {"map": "gm_construct"}.

### game_quit
Asks the game to quit cleanly (console `quit`): it saves its config (cfg/config.cfg, video settings) and exits; the MCP server of this instance goes away with it. For test clients started by instances_launch, prefer instances_close (it kills the process: nothing is saved, and the exit is short); game_quit is safe on them too: before quitting, the module gives the archived convars their command line changed (fps_max, fps_max_nofocus, snd_mute_losefocus, and those named by instances_launch commands or launch_args) the user's values from cfg/config.cfg, or their defaults when the file has no line. On a dedicated server the console `quit` is blocked from server Lua: on Linux the module then ends the process itself with SIGTERM (the server's own clean shutdown, half a second after the answer); where that is not possible (Windows srcds) the error is `blocked` and nothing quits. Result: {quitting: true}; on the coordinator while other instances live, also coordinator_moved: true, remaining_instances and a warning (they elect a new coordinator).
)GUIDE";
    g += R"GUIDE(
### errors_since
Lua errors of every realm of this game, as the game reports them (client mode: the menu's OnLuaError hook; srcds: parsed from the console). Cursor: 0 = from the oldest kept error; pass next_cursor to read only new ones (the results of lua_exec, lua_job, tests_run, map_load... already carry new_errors with such a cursor; new_errors gives a group in full once per client session, later results count it in already_reported {groups, errors, sources, read}, and read is the call that lists it). The last 2000 are kept and survive map loads: each error carries map_load (grows with every map load) and map; since_map_load: true keeps only the current map's errors. Grouped by default, because a shared game or a stuck loop repeats the same error thousands of times: {groups: [{message, source, count, first_seq, first_time, last_seq, last_time, realms, map, stack, hook?, addon}], groups_total, groups_omitted?, errors_omitted?, hint?, next_cursor, lost, map_load, map, warnings?}, most frequent first, 20 groups unless limit says more. group_by: "none" gives the raw list {errors: [{seq, realm, message, stack: [{file, line, function}], addon, addon_id, time, map_load, map, hook?}], ...}. source / exclude_source keep or drop the errors raised under a file prefix (e.g. "lua/my_addon/client/"), pattern / exclude_pattern a regex on the message. warnings: errors_dropped (lost > 0: the oldest errors were dropped before you read them), repeated_errors (raw list mostly one message). hook: the hook lua_exec / lua_job's guard removed or watched. Example: {"cursor": 0, "since_map_load": true, "source": "lua/my_addon/"}.

Refused commands (Issue #47): a console command the engine refuses (`Can't use cheat command ai_disable in multiplayer, unless the server has sv_cheats set to 1.`, `Can't use cheat cvar ...`, `Can't use command ...`, `Can't change replicated ConVar ...`, `Unknown command: x`) only prints a console line, and the call that ran it (RunConsoleCommand, game.ConsoleCommand, a script) reports success. Each such line is an entry here with realm "console", `refusal` (cheat_command, cheat_cvar, command_refused, replicated_cvar, cheat_range, unknown_command) and `command`, so `new_errors` of lua_job, lua_exec, tests_run... lists it with no extra call; `lua_exec` waits two frames when its code queued commands (they run at the end of the frame). The same refusal repeated every frame is capped at 20 entries per 10 s (`suppressed` counts the rest). Fix: set sv_cheats 1 on a test server, or use a command that is not a cheat.
)GUIDE";
    g += R"GUIDE(
## Pitfalls the instructions used to list
The server instructions (sent with every request, cut by some clients at 4096 characters) keep only the pitfalls that waste the
most turns. The others:
- Entity names (targetname) are server-side: `ents.FindByName` does nothing on the client and `Entity:GetName` / `SetName` are
  server-only.
- `EyePos()` / `EyeAngles()` are only reliable inside rendering hooks; use `LocalPlayer():EyePos()` elsewhere, e.g. in a `lua_job`.
- A background test client may believe it has the focus (`system.HasFocus()` true), so `fps_max_nofocus` is not exercised there.
- Everything is asynchronous on the game side: a console command or a spawn takes effect on the next frame. Use
  `wait_for(realm, condition)` or `wait_frames(n)` instead of guessing.
- Every instance shares the game folder with the user's own game: archived convars (FCVAR_ARCHIVE) are saved to `cfg/config.cfg` and
  seen by every instance, and `data/` and the cookies (`sv.db` / `cl.db`) are shared too: restore what a test changes.
- When your client runs `map_load` as a background task, wait for its result before calling a realm tool: an earlier call reaches the
  previous map's Lua state. Every `lua_exec` / `lua_job` result has `generation`; `map_load` returns `server_generation` /
  `client_generation`.
- Multi-instance: `client_crashed` / `server_crashed` = that game crashed (`details.dump` names the minidump, for a human): relaunch it
  with `instances_launch` and rerun what it was doing; `instance_gone` = it ended normally; `instance_hung` = frozen with no sign of
  life (close it, relaunch); `instances_list` state `hung` = main thread blocked for 60 s (180 s while loading), `stalled_s` and
  `fps_low_s` say how long.
- Long Lua work: the script of a `lua_job` runs as a coroutine resumed every frame and MUST cooperate with the `job` object:
  `job:step()` in loops, `job:progress(done, total, msg)`, `job:report(value)` for intermediate results,
  `job:sleep(s)` / `job:frames(n)` / `job:wait(fn)`, `return` for the result. A loop inside `lua_exec` freezes the game until it
  returns, and a call longer than `timeout_s` fails with `main_thread_timeout`.
- Launches and map loads: `instances_launch` also waits for a map load the bridge did not start (console, Lua, a script talking to the
  game: every game reports `loading` in `instances_list`), reason `map_load_outside_bridge`; `map_load` lists such games as
  `other_games_loading`. The bridge cannot hold back a game started by hand or a load started by other means during a launch: avoid
  those.
)GUIDE";
    return g;
}

static std::string tests_format() {
    return R"(# Test format (GLuaTest compatible)

A test file returns a table:

```lua
return {
    groupName = "My group",
    beforeAll = function(state) end,   -- optional
    beforeEach = function(state) end,  -- optional
    afterEach = function(state) end,   -- optional
    afterAll = function(state) end,    -- optional
    cases = {
        { name = "addition", func = function(state) expect(1 + 1).to.equal(2) end },
        { name = "expected error", func = function() expect(error, "x").to.err() end },
    },
}
```

Assertions: `expect(v).to.equal(x)`, `.to.beTrue()`, `.to.beFalse()`, `.to.beNil()`, `.to.exist()`, `.to.beA("string")`,
`.to.beValid()`, `.to.beInvalid()`, `.to.beGreaterThan(x)`, `.to.beLessThan(x)`, `.to.beBetween(a, b)`, `.to.aboutEqual(x, tol)`,
`.to.err()`, `.to.errWith("msg")`, `.to.succeed()`, `.to.haveLength(n)`, `.to.contain(v)`; negate with `.notTo` / `.toNot`.
Optional case fields: `skip = true` (or `skip = "reason"`), `when = false`, `timeout` (seconds; 0 = no limit and no hook), `timing = true`.
`tests_run` returns for each case: status (pass/fail/error/skip), message, line (the line of the failing assertion), duration, and
`output` (what the case printed: failing cases by default).

Skip at run time: `expect.skip("player is dead")` stops the case and marks it skipped with that reason (a test that just
returns early shows as a pass). In `beforeAll` it skips every case of the file. A `case` filter that matches no case
anywhere adds a `warning` (nothing ran; `ok` stays true).

`state`: ONE table per file, handed to beforeAll, beforeEach, every case, afterEach and afterAll. It is NOT reset between cases
(a field set by case 1 is seen by case 2; a counter incremented in beforeEach keeps growing) and it is not shared between files.
Reset what you need in beforeEach.

A failed `expect()` raises a string `file:line: expected ...`, so `local ok, err = pcall(...); assert(ok, err)` keeps the message.
Other error values (`error({ code = 1 })`) are shown as text.

Timing: `budget` (default 10 s per step) installs a count hook, and while a hook is installed LuaJIT interprets: the case body and
the helpers it calls run several times slower (a loop in a helper up to 40x) and nothing new is compiled. A case that measures
time gives itself `timing = true` (or `timeout = 0`): no hook, no time limit. `budget: 0` does that for the whole run.

Frames: one call runs every file in the same frame on the main thread. `Entity:Remove()` only takes effect at the end of the
frame, so a file still sees what the previous file removed: use `frames_between_files`. Calls sent together are queued and run
one after the other; Lua globals, entities and convars stay between calls.

Answer size: the default answer is compact. It has `totals`, `ok`, `files_ok` (how many files were fully green) and, in `files`, only the
files with a fail, an error, a skip or a setup/afterAll error, each with its `totals` and only its non-green cases and their messages. A green
run is `{files: [], files_ok: 68, ok: true}`. `detail: "all"` lists every file and every case (the old answer; `only_failures: false` is the
same). `fields: ["totals", "ok"]` returns the verdict alone and combines with both; `output` only changes what a case printed.

Files: `path` is a file, a glob (`tests/*.lua`, `tests/**/*.lua`) or an array of them (`["a/sh_x.lua", "b/*.lua"]`, each file runs once);
`exclude` is an array of globs to leave out (`cl_slow*.lua` matches a file name, `old/**` the end of a path); `excluded` in the answer says
how many files it removed. `case` runs the cases whose name contains the text; `realm: "both"` runs the files in the server, then the client.
)";
}

json list() {
    return json::array({
        json{{"uri", "mcpagent://guide"}, {"name", "guide"}, {"title", "gmod-mcp agent guide"},
             {"description", "Realms, workflow, temporary files, return formats, error codes."},
             {"mimeType", "text/markdown"}},
        json{{"uri", "mcpagent://tests-format"}, {"name", "tests-format"}, {"title", "Lua test format"},
             {"description", "GLuaTest format accepted by tests_run and list of assertions."}, {"mimeType", "text/markdown"}},
        json{{"uri", "mcpagent://config"}, {"name", "config"}, {"title", "Instance configuration"},
             {"description", "Absolute paths (game, Lua temporary directory, data), mode, port, instance identifier."},
             {"mimeType", "application/json"}},
        json{{"uri", "gmod://errors"}, {"name", "errors"}, {"title", "Recent Lua errors"},
             {"description", "Last 100 Lua errors of every realm (JSON). Subscribable: updated when a new error is captured."},
             {"mimeType", "application/json"}},
        json{{"uri", "gmod://console"}, {"name", "console"}, {"title", "Game console"},
             {"description", "Last 200 console lines. Subscribable: updated when new lines are printed."}, {"mimeType", "text/plain"}},
    });
}

json templates() {
    return json::array({
        json{{"uriTemplate", "gmod://wiki/{page}"}, {"name", "wiki-page"}, {"title", "GMod wiki page"},
             {"description", "Raw markup of a page of https://wiki.facepunch.com/gmod/ (e.g. gmod://wiki/Entity:EmitSound). Cached 7 days."},
             {"mimeType", "text/plain"}},
        json{{"uriTemplate", "gmod://lua/{path}"}, {"name", "lua-tmp-file"}, {"title", "Temporary Lua file"},
             {"description", "A file of the agent's Lua working directory (lua/mcpagent_tmp/), e.g. gmod://lua/test.lua."},
             {"mimeType", "text/x-lua"}},
    });
}

bool subscribable(const std::string &uri) { return uri == "gmod://errors" || uri == "gmod://console"; }

// Version stamp of a subscribable resource: changes whenever its content changes.
uint64_t version(const std::string &uri) {
    if (uri == "gmod://errors") return console::errors_cursor();
    if (uri == "gmod://console") return console::cursor_now();
    return 0;
}

static std::string percent_decode(const std::string &s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2])) {
            out.push_back((char)std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

static json error(const std::string &code, const std::string &msg) { return json{{"__error", {{"code", code}, {"message", msg}}}}; }

static json read_dynamic(const std::string &uri) {
    const std::string wiki = "gmod://wiki/", lua = "gmod://lua/";
    if (uri == "gmod://errors")
        return json{{"uri", uri}, {"mimeType", "application/json"}, {"text", console::errors_since(0, 100).dump(2, ' ', false, json::error_handler_t::replace)}};
    if (uri == "gmod://console") {
        uint64_t now = console::cursor_now();
        std::string err, text;
        auto r = console::read(now > 200 ? now - 200 : 0, 200, "", err);
        for (const auto &l : r.lines) text += l.text + (l.text.empty() || l.text.back() != '\n' ? "\n" : "");
        return json{{"uri", uri}, {"mimeType", "text/plain"}, {"text", text}};
    }
    if (uri.rfind(wiki, 0) == 0) {
        std::string page = percent_decode(uri.substr(wiki.size()));
        if (page.empty() || page.size() > 200) return nullptr;
        json r = tools::wiki_page_tool(json{{"name", page}});
        if (!r.value("ok", false)) {
            if (r["error"].value("code", "") == "not_found") return nullptr;
            return error(r["error"].value("code", "error"), r["error"].value("message", ""));
        }
        return json{{"uri", uri}, {"mimeType", "text/plain"}, {"text", r["result"].value("content", "")}};
    }
    if (uri.rfind(lua, 0) == 0) {
        std::string err, path = tools::tmp_path(percent_decode(uri.substr(lua.size())), err);
        std::string body;
        if (path.empty() || !plat::read_file(path, body)) return nullptr;
        return json{{"uri", uri}, {"mimeType", "text/x-lua"}, {"text", body}};
    }
    return nullptr;
}

std::vector<std::string> complete(const std::string &uri_template, const std::string &arg, const std::string &value) {
    std::vector<std::string> out;
    std::string v = util::to_lower(value);
    auto starts = [&](const std::string &x) { return util::to_lower(x).rfind(v, 0) == 0; };
    if (uri_template == "gmod://wiki/{page}" && arg == "page") {
        std::vector<std::string> contains;
        for (const auto &p : tools::pagelist_from_cache()) {
            if (starts(p)) out.push_back(p);
            else if (!v.empty() && util::to_lower(p).find(v) != std::string::npos) contains.push_back(p);
        }
        out.insert(out.end(), contains.begin(), contains.end());
    } else if (uri_template == "gmod://lua/{path}" && arg == "path") {
        for (const auto &f : plat::list_files(agent::config().tmp_dir, true))
            if (starts(f)) out.push_back(f);
        std::sort(out.begin(), out.end());
    }
    return out;
}

json read(const std::string &uri) {
    const auto &c = agent::config();
    if (uri == "mcpagent://guide") return json{{"uri", uri}, {"mimeType", "text/markdown"}, {"text", guide()}};
    if (uri == "mcpagent://tests-format") return json{{"uri", uri}, {"mimeType", "text/markdown"}, {"text", tests_format()}};
    if (uri == "mcpagent://config")
        return json{{"uri", uri},
                    {"mimeType", "application/json"},
                    {"text", json{{"mode", agent::mode_name()},
                                  {"instance_id", c.instance_id},
                                  {"port", c.port},
                                  {"base_port", c.base_port},
                                  {"game_dir", c.game_dir},
                                  {"tmp_dir", c.tmp_dir},
                                  {"data_dir", c.data_dir},
                                  {"version", c.version}}
                                 .dump(2, ' ', false, json::error_handler_t::replace)}};  // paths need not be UTF-8
    return read_dynamic(uri);
}

}  // namespace resources
