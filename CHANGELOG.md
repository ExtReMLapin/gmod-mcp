# Changelog

## 0.3.11

### Added

- **A server in benchmark mode rests when nobody uses it** (Fixes #49): after 30 s without a tool call or a running `lua_job` it goes back to
  normal speed (2 % of a core instead of a full one, measured) and is fast again before the next call or job runs. `-mcp_bench_idle <s>` or
  `mcpagent.bench_mode(true, {idle_s = N})` changes the delay, 0 = never. Looking at `instances_list` or `status` does not wake it. Code left
  running alone by `lua_exec` (a timer) slows down to real time after the delay: use `lua_job`, or `idle_s = 0`.
- **`lua_jobs_wait`** (Refs #50): one call waits for several `lua_job` jobs, on one or several instances, until all or any of them ended.
- **`gmod-mcp-bridge --update-modules`** (Windows): copies the plugin's module into the game and every dedicated server it knows, with a backup
  and a read-back. `--dry-run`, `--install`, `--place <folder>`, `--allow-downgrade`.
- `map_load {bots: N}` adds the bots before `then` runs, and refuses before loading when they cannot fit (Fixes #54).

### Changed

- **A finished `lua_job` result can be read again for 10 minutes** with `lua_job_status`, marked `already_delivered` (Fixes #51). The
  descriptions say to keep waits made from a script under 120 s (Fixes #56).
- **Shorter answers**, `verbose: true` gives every field: a running `lua_job_status` and the `lua_job {async}` acknowledgement (Fixes #52),
  `instances_launch`, `instances_list`, `bots_add` (`count` and `ids`) (Fixes #58). `coordinator_warning` is only in the verbose list (Refs #59).
- `new_errors` gives an error in full once per caller, then counts it in `already_reported`; an unchanged `lua_mount` warning is one line
  (Fixes #53).
- Argument names agents guess are accepted, declared in the schemas: `job_id`, `count` (`bots_add`), `instance` (`instances_close`); an unknown
  argument of a bridge tool names the closest valid one (Fixes #57).
- `instances_launch {kind: "srcds"}` no longer adds waits of its own: 3.1 s to 2.25 s for one server (docs/BOOT_TIME.md).

### Fixed

- **A dedicated server that never answered** (Fixes #55): a server closed while gmod-mcp was loading made the next one start without gmod-mcp.
  Servers and test clients no longer do that (the user's own game keeps this protection). A server that stays silent anyway is replaced once
  inside the launch (`replaced`), and a timeout lists the servers that are ready and usable.
- A dedicated server that crashed was reported as `client_crashed` by the bridge; it is `server_crashed`.
- `lua_job_cancel` with nothing to cancel said that the job stops at its next frame.
- The skill said that a Linux server in WSL is twice as fast: only an empty map is; on real work it is not faster.

## 0.3.10

### Added

- **Dedicated server benchmark mode** (Refs #46): `-mcp_bench` on a dedicated server's command line, or `mcpagent.bench_mode(true)` in
  its server realm, makes the engine run one tick per frame without waiting for real time (IVEngineServer::SetDedicatedServerBenchmarkMode):
  server-side tests run 15-50x faster with the results they have at real time, unlike `host_timescale`. The module calls the engine slot
  only after checking its code (shape, the ConVar it sets is `sv_stressbots`, the flag it writes reads back), then the server realm checks
  the speed (one tick per frame, faster than real time unless the CPU is the limit); anything unexpected turns the mode off with a reason
  in `status.bench_mode` / `bench_check`. It puts `sv_stressbots` back to 0 and sets `sv_hibernate_think 1`. Windows and Linux x86-64.
- **Plugin skill `gmod-dedicated-server`** and a guide section "Fast server-side tests": when to use a dedicated server, installing one
  with SteamCMD, benchmark mode, writing tests in game time; the server instructions point to them and say never to use
  `host_timescale` / `host_framerate`.
- **Game-clock helpers for `lua_job`, valid when the server runs faster than real time** (Refs #46). `job:sleep`, `job:elapsed`,
  `job:wait`'s timeout and `job:dt` count REAL seconds (SysTime): on a server that runs 15-50x faster (benchmark mode,
  `host_timescale`) a job that waits "1.5 s for the smoke to appear" looks at the world long after it is gone. New:
  `job:sleep_game(s)` (resumes once `CurTime()` advanced `s`), `job:game_elapsed()` (`CurTime()` since the start),
  `job:ticks(n)` (resumes after `n` engine ticks), `job:wait(fn, timeout, {game = true})` (timeout in game seconds), and
  `job:real_elapsed()`. The new `clock: "game"` argument of `lua_job` (default `"real"`, unchanged) makes the plain `job:sleep`,
  `job:elapsed`, `job:wait` timeout and `job:dt` count game seconds, so an existing job works unchanged at any speed.
  `resume_limit_s`, `slice_ms` and `timeout_s` stay in real time (they protect the real CPU). The menu realm has no game clock:
  `clock: "game"` and the game helpers answer `invalid_params` there. `lua_job` and `lua_job_status` results carry
  `game_elapsed_s` and `ticks` (engine ticks since the start) next to `elapsed_s`, so the speed is visible. The `lua_job`
  description, the `write-lua-job` prompt and the guide say that `job:sleep` / `job:elapsed` are real time.
- **A command the engine refuses is no longer invisible** (Refs #47). `Can't use cheat command ai_disable in multiplayer, unless the
  server has sv_cheats set to 1.`, `Can't use cheat cvar ...`, `Can't use command ...`, `Can't change replicated ConVar ...`,
  `Convar ... is marked as cheat and cheats are off` and `Unknown command: x` only printed a console line, and the call that ran the
  command reported success. Each such line is now an entry of `errors_since` (`realm: "console"`, with `refusal`: `cheat_command`,
  `cheat_cvar`, `command_refused`, `replicated_cvar`, `cheat_range` or `unknown_command`, and `command`), so the `new_errors` summary
  of `lua_job`, `lua_exec`, `lua_exec_file`, `tests_run`, `lua_reload` and `map_load` lists it with no extra call. A refusal repeated
  every frame is capped at 20 entries per message per 10 s (the rest is counted in `suppressed`), so it cannot push the Lua errors
  out of the 2000 kept. `lua_exec` waits two frames when its code queued console commands (`RunConsoleCommand` runs at the end of the
  frame), so a refusal shows in its own `new_errors`.
- **`instances_launch {kind: "srcds"}` starts dedicated servers** (Refs #47). `srcds_win64.exe` of an installed Garry's Mod Dedicated Server
  (Steam app 4020) from `server_dir`, else the folder the bridge remembers (`bridge-cache.json`: `srcds_root`, `steamcmd`, filled by a launch and
  by `status` of a srcds instance), Steam's libraries, the usual SteamCMD places; none found: `srcds_not_found` (places searched, the game's
  version, the install command: the plugin skill installs one). Options: `count`, `map` (default gm_construct), `maxplayers` (default 2),
  `bots` (the server's own `bots_add`), `owner`, `cheats` (default true), `bench` (`-mcp_bench`), `launch_args`, `keep`, `timeout_s`. Fixed:
  `-ip 127.0.0.1` (loopback only), `+sv_lan 1`, a free game port each, `+sv_hibernate_think 1`, `-nocrashdialog`, below normal priority, no
  window, never the user's archived config. The answer has the instance ids, pids, MCP and game ports, `load_s` per server. Servers show in
  `instances_list` (`mode: srcds`) and close with `instances_close {pids|owner}`. `lua_mount` works on a server too (the module takes the
  file system object `lua_shared` itself uses: a server has no `filesystem_stdio.dll`, so the old lookup found nothing; the slot layout is
  checked as for a client): the launch mounts the folder, loads the map again and checks it.
- **Server version check** (Refs #47): a SteamCMD server does not update itself while the game does. The launch compares
  `garrysmod/steam.inf` (`PatchVersion`, `ClientVersion`, `ServerVersion`) of the server with the game's, reads the server's `buildid`, and reports
  `versions` and `server_outdated`; an older server gets a `warning` with the exact SteamCMD update command (never run by the bridge).
  An older module in the server folder is refused like a client's (`module_outdated`), with advice to keep a backup of the old files.

### Changed

- **Dedicated servers are outside the FP7137 lock** (Refs #47, docs/FP7137.md): a server launch does not wait or hold the lock, a `map_load`
  sent to a server is not delayed nor counted in the 2 loads at a time, and a server loading its map no longer makes a client launch wait.
  Clients are unchanged. `instances_close {owner}` now also closes `keep: true` test servers of an earlier session.
- **Windows version information** on `gmsv_mcpagent_win64.dll` and `gmod-mcp-bridge.exe` (right click > Properties > Details):
  file and product version, product name, description.
- **A tool call for a realm that does not exist answers at once** with `realm_unavailable` (no map loaded, the client realm of a
  dedicated server). It used to wait its whole timeout first: `tests_run {realm: "both"}` waited about 500 s.

## 0.3.9

### Changed

- **Shorter tool descriptions and argument descriptions** (Refs #38): the text a client pays on every request. `instances_launch` goes from
  13.4k to about 1.9k characters, `lua_job`, `lua_reload`, `lua_exec`, `tests_run`, `map_load`, `screenshot`, `instances_list`, `ui_click`, `ui_key`,
  `lua_mount` and the others to about 1.1-1.4k or less, the `instance` argument (on 62 tools) to one short line, and the argument descriptions
  to a few words each (type, unit, default, the one pitfall). Each description keeps what the tool does, when to use it, the arguments that
  matter, the result fields read first, the error codes to react to and the one pitfall that wastes a turn; the rest (history, measured costs,
  per-option explanations, long pitfalls) is in the guide, section "Tool details", and the description ends with "Details: guide, Tool details,
  <tool>." when something moved. No argument, type, enum or default changed. Estimated total of descriptions plus input schemas: 143.7k to
  about 88k characters (the schema structure itself, about 31k, is not text).
- **The server instructions fit in 3,800 characters** (Refs #38): Claude Code cuts MCP server instructions at 4,096 characters and they were
  6,069, so the feedback offer (at character 5,110) was never seen. The offer is now the second paragraph (about character 70), followed by the
  pitfalls that waste turns and the pointers; the other pitfalls moved to the guide ("Pitfalls the instructions used to list"). The line that
  tells how to turn the offers off is shorter. A test keeps the text under the limit in every variant.

- **Changed default: `lua_job_status` returns only the reports added since your previous call of that job** (Issue #39). The game
  keeps one cursor per job. A running job's answer now carries `reports` (when there are new ones), `reports_from` (index of the
  first), `reports_total` and `reports_already_delivered`; the final result no longer repeats what earlier calls delivered (it
  says so in `reports_note`). `since: N` asks from index N (`0` = every report the job still keeps, as long as it is not
  forgotten). `reports_count` of a running answer is now `reports_total`. `lua_job` waiting for the end itself is unchanged
  (every report at the end), and so is `reports_read`.
- **A wait under 15 s that ends with the job running tells the agent how to stop polling** (Issue #43, option D): the answer
  (`stopped: "wait_elapsed"`) and the answer of `lua_job {async: true}` carry a one-line `next`: `lua_job_status {id, wait_s: 15 or
  more}` waits in the background and comes back by itself. The 3600 s cap of `wait_s` stays: a long wait runs as a task and costs
  the agent no turn.
- **Changed default: `tests_run` answers compactly** (issue #37; it was 17 % of all tool-result text in a measured session, and
  almost all of it green cases). The default answer is `totals`, `ok`, `files_ok` (how many files were fully green) and, in
  `files`, only the files with a fail, an error, a skip or a setup / afterAll error, each with its own `totals` and only its
  non-green cases with their messages. A green run is `{files: [], files_ok: 68, ok: true}`. The old answer (every file, every
  case) is `detail: "all"`; `only_failures: false` still gives it and `only_failures: true` is the new default. `fields` and
  `output` combine as before. Skipped cases are now listed by the compact answer (`only_failures` used to list fail and error only).
- **`fields` no longer turns a result into `{}`** (issue #36). When none of the requested keys is a key of any returned table, the
  values come back whole and `fields_note` names the keys the table had (at most 20) and the keys asked for; when some keys match,
  `fields_note` names the requested keys that were missing. A `lua_job` result is delivered only once, so a wrong key used to lose a
  multi-minute run. Same code for `lua_exec`, `lua_exec_file` and `lua_job` / `lua_job_status`.

- **Changed default: `errors_since` is grouped by message** (issue #11, last comment). Without `group_by` the answer is
  `{groups, groups_total, next_cursor, ...}`: one entry per message and source with its count, first and last time, source and hook,
  most frequent first (a flood is what fills the answer; the groups cut are the rare ones, and they are counted), at most 20
  groups (`limit` changes it). When groups are left out the answer says `groups_omitted`, `errors_omitted` and a one-line `hint`.
  The raw list is `group_by: "none"` (its `limit` still defaults to 100); `group_by: "message"` is the same as the default. A script
  that read `errors` without `group_by` must now pass `group_by: "none"`. The plugin's own `lua_error_spam` check is unchanged.
- **Changed default: `screenshot` and `screenshot_from` are smaller** (issue #40). Without `w`, `h`, `crop`, `scale` or `full: true`,
  the window is captured losslessly, shrunk to at most 960 px wide (same aspect ratio, never enlarged) and sent as a JPEG at quality
  80 (the `format` and `quality` you name are kept; a JPEG encoder and decoder were written for this, no new dependency). The
  result says its size (`w`, `h`), `downscaled_from` and a note; `full: true` returns the full window as before. A `crop` is still taken
  at native pixels. The engine's own JPEG (`source: "engine_jpeg"`, the main menu) is shrunk the same way. `ui_click` needs
  `screenshot_size: [w, h]` for a point read on a shrunk image (the result's note says so); `screenshot_after` of `ui_click` / `ui_key`
  stays at the full size, so its coordinates need nothing.
- **`map_load` and `instances_launch` always report the queue wait and the games' own time** (Issue #41). Every result carries `waited_s`
  (0 when nothing was waited) and `waited_reason` (null then), `duration_s` and `load_s` (the part of `duration_s` that was the game's own
  work), at the same level, in `structuredContent` and its text twin. Before, the wait was only there from 0.05 s on, and `instances_launch`
  had no `duration_s`. Changed default: `map_load`'s `duration_s` is now the whole call (the game's time plus the wait), `load_s` is the game's
  part (from the engine's load command to `map_loaded`); `instances_launch` gets `duration_s` (whole call) and `load_s` (first process creation to
  every client answering), and with `map` each `instances[i]` has `waited_s`, `waited_reason` and `load_s` of its own map load. A map load run as
  an MCP task carries the fields in its final result (`tasks/result`, inline result of `tasks/get`) and its `statusMessage` says the wait
  ("waited 0 s ..." when there was none). Keys of a JSON object are sorted alphabetically, so "at the top" means the top level, not the first key.
### Features

- **`new_errors` in the result of the tools that run code** (fewer turns: agents called `errors_since` in the turn right after one of
  them, 801 times in 15 days). `lua_exec`, `lua_exec_file`, `lua_reload`, `lua_job`, `tests_run` and `map_load` add `new_errors:
  {count, groups: [{message, count, source?, realm}], more_groups, cursor}` to a success result when at least one Lua error was
  recorded (any realm of that game) while the call ran: the 3 most frequent messages (cut at about 200 characters), the number of
  groups left out, and `cursor`, from which `errors_since {cursor}` lists exactly these errors (the log belongs to the module, so
  the cursor survives the realms a map load re-creates). No error: no field. An error that makes the call fail (`lua_error` of
  `lua_exec`) is the call's own error and carries no `new_errors`.

- **`map_load {then: {tool, args}}` runs one follow-up in the same call** (fewer turns: the map load and the first command on the new
  map used to take two turns, and the second re-read the whole conversation). `tool` is `tests_run`, `lua_job`, `lua_exec`,
  `lua_exec_file` or `lua_reload`; the answer carries `then: {tool, ok: true, result}` or `then: {tool, ok: false, error: {code,
  message}}`. It runs after the new realms exist (same point as `map_loaded`), so it reaches the new map's Lua state. A failing
  follow-up does not fail the load. Its wait is cut to what is left of `timeout_s`, its progress and cancellation are the call's.
  A bad `then` (a tool outside the list, `instance` inside `args`, arguments the tool refuses, with the same text as a direct call)
  is `invalid_params` before anything is loaded. Through the bridge the load slot stays held until the follow-up ends.
- **`screenshot {wait_frames: N}`** and `screenshot_from` (1..120): wait N frames before capturing, so `lua_exec` then
  `screenshot {wait_frames: 2}` replaces three calls. (`ui_click` / `ui_key` already had `wait_frames` before `screenshot_after`.)
- **Fewer turns: a known alias of an argument is read as the real one** (a retry after an avoidable `invalid_params` cost one turn each time). Before
  the schema check, an unknown argument that is a known alias is renamed when the real one is absent, the tool really has it, the alias
  leads to only one of its arguments and the renamed call is valid; the answer carries a one-line `note` ("`command` was read as
  `cmd`"; `error.note` for an error). The table is one short list in `src/argcheck.cpp`: `command`, `code_string` -> `cmd`; `file`,
  `filename`, `script` -> `path`; `lua`, `source`, `script`, `code_string` -> `code`; `timeout` -> `timeout_s`; `wait` -> `wait_s`; `job`,
  `job_id` -> `id`; `inst`, `instance_id` -> `instance`; `name`, `map_name` -> `map`. `lua_job {wait}` keeps its pointer to `async` (no
  `wait_s` there), and `script` on a tool with both `code` and `path` is not guessed. The bridge's own tools (`instances_launch`,
  `instance_select`...) do the same. A call that is still invalid keeps the old message, built from the arguments as they were sent.
- **An unknown argument of a bridge tool lists the valid ones** (`x: unknown argument (valid: a, b, c)`); the game's tools already did.
- **`not_found` for a name you typed lists up to 5 close names**: `map_load` (installed maps) and every Lua path that is not found
  (`lua_exec_file`, `lua_job {path}`, `lua_check`, `lua_reload`, `tests_run`: the files of the folders where the path would be). Not done
  for convars, hooks or test names: no cheap list of them.
- **`tests_run {path: [...], exclude: [...]}`** (issue #36): `path` may be an array of files and globs (each file runs once, in
  order), and `exclude` an array of globs to leave out (`cl_slow*.lua` matches a file name, `old/**` the end of a path); the answer
  says how many files it removed (`excluded`). A path of the array that matches nothing is named in the `not_found` error.
Built from agent feedback on token cost: the default answer of a tool is the compact one, the long form is one argument away.

### Fixes

- **A bridge on another base port launches its clients on that port.** With `GMOD_MCP_PORT` (or `--port`), `instances_launch`
  now passes `-mcpport` to the games it starts; they used to register on 27080, out of this bridge's sight, and join whatever
  cluster ran there, so an isolated test cluster next to the user's games was impossible.

- **A task started for another instance survives the coordinator game ending** (Issue #43, Refs #36, #6). A `lua_job` with
  `timeout_s` >= 15, a `lua_job_status` with `wait_s` >= 15, `map_load`... aimed at an instance used to be created by the
  coordinator, which kept the task in its own memory and relayed the call: when that game closed or crashed, `tasks/get` answered
  "task not found" and the result, delivered once, was lost (why agents fell back to `async: true` and polling). The instance that
  runs the call now creates and keeps the task; its id is `<instance id>.<hex>` so any later coordinator routes it, and the
  coordinator only relays `tasks/get`, `tasks/result`, `tasks/cancel`, `tasks/update` and `tasks/list` (the list gathers every
  instance). During a hand-over a task request answers `coordinator_changing` with `retry_after_s` (the bridge retries it like a
  tool call); if the owner ended it answers `instance_gone` / `client_crashed` / `instance_hung` with the reason. A task of a game
  that is gone is no longer "task not found". `tasks/cancel` now reaches the game that runs the call. Task ids are now prefixed
  with the instance id (bare ids are still accepted). Older modules in a mixed cluster fall back to the previous behaviour.

## 0.3.8

Test clients no longer disturb the user's own game: they start on a private Windows desktop, without sound, and an
installed module older than the plugin is refused. Built from agent feedback: Lua errors and erroring hooks are bounded
and named, `tests_run` gets case filters, output capture and honest timing, `lua_reload` / `lua_exec_file` say which file
ran, `job:call` runs code in the other realm of a job, `early_lua` runs before addons, screenshots can be cropped, scaled
and never exceed the client's message limit, and cancelling one session's request no longer cancels another session's.

### Features

- **Test clients start on a private Windows desktop** (`instances_launch {desktop}`, default `"private"`; Issue #14). A starting
  game sends the engine's "release your GPU resources" message to every game window of its own desktop, which froze the user's
  own game for about 10 s and rebuilt its render targets empty; a client on another desktop never finds those windows (measured:
  no video-memory drop, no blocked main thread). One desktop per bridge session (`gmod-mcp-<bridge pid>`), created at the first
  launch and closed after `instances_close` of its last client and at the end of the session; the bridge owns the processes, so
  closing and session end work as before. The result and `instances_list` say `desktop`. Consequences, all in the tool
  description: no visible window (close with `instances_close`), no `-mcp_return_focus` (the client never takes the user's
  focus), `ui_click` / `ui_key` / `screenshot` unchanged (messages are posted from inside the game, the capture is the engine's),
  and **sound off by default** on the private desktop (`-nosound`; `sound: true` keeps it, needed for `SoundDuration` of ADPCM
  WAV files). `desktop: "shared"` is the previous behaviour (sound on by default). Clients of one session still share a desktop.
- **The module in the game folder is checked before a launch** (Issue #13). The module now carries its version as a marker string;
  the bridge reads it from `lua/bin/gmsv_mcpagent_win64.dll` and from the module it ships (`--module-dir`) and refuses a launch with
  `module_outdated` and the update steps when the installed one is older (a module built before this release carries no marker and
  counts as older); `ignore_outdated_module: true` starts anyway, with a warning. A newer installed module (a development build) is
  fine. While no game runs, `instances_list` and the `game_not_running` error carry `module_outdated` and `module_check`.
  `GMOD_MCP_MODULE_DIR` replaces the shipped module folder (tests, unusual layouts).
- **`screenshot {crop, scale, scale_filter}`** (Issue #11, item 8): `crop {x, y, w, h}` captures only that rectangle of the picture
  (pixels of the image you would get without it), `scale` (1 to 16) enlarges it, `scale_filter` is `nearest` (default, every pixel
  becomes a block: for reading small HUD elements) or `smooth`. A cropped and enlarged radar icon no longer needs a script on the
  agent's side. The enlarged picture is always a PNG; `scale` is lowered when the result would pass 4 million pixels and the result says
  so (`scale_requested`). Not applied by the engine's own JPEG (`source: engine_jpeg`): listed in `ignored`. To look at the HUD
  larger, crop and scale the window capture (no `w`/`h`: that render has no interface).
- **`instances_launch {early_lua}`: Lua that runs before the addons** (Issue #20). It runs in the client and server realms of
  each test client before any addon's file, which is the only way to prepare an addon whose convars and globals do not exist
  yet when `commands` run (switch its cache or its deletions off). The module writes it into a small autorun file mounted in
  front of every addon, so it replaces nothing in the game; `status.early_lua` says whether the mount worked. The docs now say
  that test clients share the user's real `data/`, cfg and cookies (nothing isolates them: clean up after the test) and that
  archived convars changed through `commands`, `launch_args` and `fps_max` are given back before a clean quit.
- **Listed in the official MCP Registry.** Each release now attaches `gmod-mcp.mcpb` (one MCP Bundle with the bridge for Windows
  and Linux x86-64, built by `cmake/mcp_registry.py` and run once in CI before the release) and, from a tag, publishes
  `io.github.ExtReMLapin/gmod-mcp` to registry.modelcontextprotocol.io with GitHub Actions OIDC (no secret). The bundle is only the
  bridge; the module for the game is still installed as before. See `docs/MCP_REGISTRY.md`.
- **Lua error spam is now visible, bounded and filterable** (issues #15, #24, #11). `errors_since` filters: `source` / `exclude_source`
  (prefix of the `file:line` the error was raised at, else the first stack frame) and `pattern` / `exclude_pattern` (regex on the
  message), so an agent in a game shared with others reads only its own errors. `group_by: "message"` now groups per message **and
  source**, each group carries its `source` and, when known, the `hook`. `warnings` on the answers: `errors_dropped` when `lost > 0`
  (`errors_since` and `instances_list`, which also gets `lua_errors_lost`), `repeated_errors` on a plain list that is mostly one message,
  and `lua_error_spam`, added by the plugin to the answer of any tool but `errors_since` / `errors_clear` when the game raised 20 or more Lua errors in 5 s since this
  caller's last answer (count, seconds, message, source, hook). **Hook guard** (issues #15, #33): a hook added by `lua_exec {code}` or
  `lua_job` (while the chunk runs, or during a job's resumes) is wrapped and removed after `hook_guard` identical errors in
  a row (default 300, `0` = off) with one log line; it keeps its identifier, so `hook.Remove` still works, and the error is still reported, with the stack of the point where the hook
  raised it (the module keeps it next to the hook name; `errors_since` shows it instead of the guard's rethrow). The wrapper allocates
  nothing per call when the hook succeeds. Only those two tools wrap, so the function in `hook.GetTable()` differs from the one the code
  passed only for their hooks (`mcpagent.unwrap(fn)` gives the original back; `hook_list` already shows its own source). `lua_exec_file` and
  `lua_reload` register the hooks of a real file exactly as the game would, unwrapped, so a test that compares the registered function with
  the addon's own passes after a reload; `lua_exec_file` still opts in with an explicit `hook_guard` above 0, and `lua_reload` has no
  `hook_guard` argument any more. The default of `errors_since` stays the plain list (a result-shape change for scripts).
- **`hook_list` says which hooks the tools added** (issue #34). A hook that `lua_exec`, `lua_exec_file`, `lua_reload` or `lua_job` added
  through `hook.Add` carries `added_by` (the tool), `chunk` (the chunk name) and `added_at` (`SysTime()` of the realm; the result's `now` is
  the same clock), and `added_by: "mcp"` (or one tool's name) keeps only those, combinable with `name` and `event`: one call answers "what did
  the tools leave on this game?". It is recorded by the temporary `hook.Add` replacement that exists only while a chunk runs (it passes
  the function through when the guard is off), nothing stays replaced afterwards. A hook counts only while it is still registered with the
  function the tool added (or its guard wrapper): one the addon replaced since is not reported. The registry is bounded (500, dead hooks
  dropped first) and starts empty at every map load. Hooks added later by a timer or callback the chunk left behind are not seen.
- **`lua_reload` of a new shared file** (issue #25): the description and the guide say to reload it with `realms` set, `server` first, then
  `client`, and the answer carries a `note` when a file that looks shared (`sh_*.lua`, `shared.lua`, or one that calls `AddCSLuaFile`) ran in one
  realm only.

- **`tests_run` is cheaper to read and easier to debug** (issues #16, #21, #22, #26). New arguments: `only_failures` (fail and
  error cases only; every file keeps its `totals`), `case` (run the cases whose name contains the text), `output`
  (`failures` / `all` / `none`: what a case prints with `print` or `MsgN` now comes back as `output`, cut at 4 KB, for failing
  cases by default), `fields` (e.g. `["totals", "ok"]`), `timeout_s`, `realm: "both"` (server then client, each file says its
  realm, `realms` says what each did) and `frames_between_files` (an `Entity:Remove()` of one file is only seen by the next one
  a frame later). A failing assertion now reports its `line` (it was null), a failed `expect()` raises the string
  `file:line: expected ...` instead of a table (so `assert(ok, err)` keeps the message), other error tables are shown as text,
  `expect.skip(reason)` and `skip = "reason"` mark a case skipped, and a relative `path` is found like `lua_exec_file` finds it
  (mounted folder, game folder) with a `not_found` that says where it looked and that an absolute path works. The description and
  `mcpagent://tests-format` now say that `state` is one table per file and is not reset between cases, that calls are queued and
  Lua globals and entities persist between them, and where a too-big result goes (your client may save it to a file).
- **A case that times something can opt out of the budget** (issue #22): `timing = true` (or `timeout = 0`) on a case, or
  `budget: 0` for the run, installs no count hook, so LuaJIT compiles the code and the measurement is real.

- **`job:dt()` in `lua_job`** (issue #31): the real seconds since the job was last resumed. `FrameTime()` in a server job is the
  engine's tick step, not the interval between two resumes (a job runs once per client frame), so an agent moving a player with it
  walked at the wrong speed. The `lua_job` description and the `write-lua-job` prompt now say so.
- **`job:call(realm, code)` in `lua_job`** (issues #30, #13, #18): runs a chunk in another realm of the same instance and returns
  its values (like `lua_exec` there; its `print` goes to the job's output as `[client] ...`). One job can now drive both sides
  (the server moves the player, the client says what it sees) instead of two jobs synchronised through files in `data/`.
  It runs at once on the main thread and never yields; `budget` (10 s by default) stops a runaway chunk; a missing realm
  (`realm_unavailable`), the client lock (`client_locked`) or a Lua error there raise a catchable `{code, message}`.
- **Every tool description starts with its call shape** (issue #18). `tests_run(path, realm?, timeout_s?, budget?, ...)`: required
  arguments first, then optional ones with a `?` (`realm`, `code`, `path`, `name`, `timeout_s` first when present, then alphabetical;
  eight at most, then `...`), `instance` never listed. The tools are often deferred in the agent's client,
  which sees the description before the schema, so four first calls no longer fail on `file` for `path` or `title` for `name`.
  Built from the input schema when the list is served (the game's tools and the bridge's own), so it cannot drift.
- **`convar_get` says whether the convar is archived** (issue #23): `archived`, `archived_from` (`flags` or `config.cfg`) and, on
  test clients (which can read `cfg/config.cfg`), `in_config_cfg`. A convar `CreateClientConVar(name, def, true)` made is saved to
  `config.cfg` although its flags have no `FCVAR_ARCHIVE` bit (and `ConVar:IsFlagSet(FCVAR_ARCHIVE)` is false), so a name that
  `config.cfg` lists counts as archived. `convar_set` and the `console_exec` warning use it. Limit: a convar created this session
  and not saved yet shows `archived: false`; the guide says `IsFlagSet(FCVAR_ARCHIVE)` is not reliable from Lua.
- **`hook_list {name}`** (issue #18): keeps the hooks whose identifier contains the text (plain, any case), in every event or in
  `event`; events left empty are omitted. "Is my hook gone from Think?" no longer reads the whole list.
- **`wiki_page` resolves a name that is not a page** (issue #18): `CurTime` reads `Global.CurTime` (`resolved_from` and a `note`
  say so) when one page can only mean it (the same name in another case, or the only page ending in `.CurTime` / `:CurTime`); when
  several can (`EmitSound`) or none does, the `not_found` error lists the closest pages in `details.candidates` and in its message.
- **`ent_info` has a `transmit` field** (issue #18). Server realm: `always_sent` (`EFL_FORCE_CHECK_TRANSMIT`) and `in_pvs_of` (ids of
  the players whose PVS holds it, `Entity:TestPVS`); client realm: `on_client` and `dormant`. Each only when the engine gives it;
  a `SetPreventTransmit` or an addon's `CheckTransmit` rule cannot be read from Lua, and the `note` says to ask the client realm.
- **`lua_check` knows the test runner's `expect`** (issue #11): in a test file (a `tests/`, `test/`, `spec/` folder, `test_*.lua`,
  `*_test.lua`, `*_spec.lua`) `expect` is no longer reported as an unknown global (hundreds of lines for one test file); every other
  unknown global there is still reported, and a `note` says what was not. A normal file is unchanged.
- **`instances_list {include_crashed: false}`** (issue #11): leaves out the entries whose game crashed (they are listed for an
  hour) and counts them in `crashed_hidden`; a call to such an instance still answers `client_crashed`. The default list is unchanged.
- **Guide and `map_load` description** (issues #27, #23, #18, #11). `InitPostEntity` / `Initialize` have already run when `map_load`
  returns: a hook added afterwards with `lua_exec` never fires, one added before is destroyed with the old realm, and the way to test
  such code (an autorun file or a `lua_mount` folder, or call the init function by hand). New guide section "Small pitfalls":
  that, `IsFlagSet(FCVAR_ARCHIVE)`, `net.Start` raising on a string that was not pooled, the recipe for a second player (bots on a
  listen server; a dedicated server plus a client for a real join), CRLF line endings when writing files on Windows (`newline=""`),
  and that every call to another instance is relayed by the coordinator (often the user's own game: a network thread, no Lua on
  its main thread; not measured).

### Fixes

- **`lua_job_status {wait_s}` no longer stops early without saying why, and "result already delivered" is no longer "not found"**
  (Issue #35). Read, not run: the only way the wait returned `running` before `wait_s` was `reqctx::cancelled()`, and a request was
  found by its JSON-RPC id alone, which is only unique per client, while every Claude session has its own bridge to the same game:
  a `notifications/cancelled` for the request `7` of one session could cancel the request `7` of another (at any moment, which
  fits 17.9 s and 3.2 s; the most likely cause, not reproduced). The bridge now sends `X-Gmod-Mcp-Client` and the game matches a cancellation on that tag and the id. A wait that
  ends early now says why: `stopped: "wait_elapsed"` with `waited_s` / `wait_s` (`elapsed_s` is the job's age, not the wait), and a
  cancelled request is the error `cancelled` (the job keeps running), not a plain `running`. A long `wait_s` (15 s or more) runs as an
  MCP task like `lua_job`'s `timeout_s`. A job whose result was already handed over (by the task notification of `lua_job`, or by an
  earlier `lua_job_status`) or dropped uncollected is remembered for an hour (256 ids): `not_found` then says "result already
  delivered at <time>" with `details.delivered_at`, `delivered_by`, `delivered_ago_s` (or `dropped_at`), instead of "realm reloaded or
  result already collected"; a realm reload still gives the old wording. Tests written, not run.
- **The time budget is documented for what it does** (issue #22). A `budget` (and `resume_limit_s`) installs a count hook, and
  while a hook is installed LuaJIT interprets the code and the helpers it calls (several times slower, up to 40x for a loop in
  a helper, nothing new compiled): the comment on `A.run_budget` and the `lua_exec`, `lua_job` and `tests_run` texts said that
  functions run compiled. Never time code under a budget.
- **A big image can no longer drop the MCP connection** (Issue #17). A full-window PNG went over 16 MB once base64-encoded and the
  MCP client closed the transport for the whole session. No image over 8 MB (base64) is sent any more: a capture that is too big is
  taken again as a JPEG (quality 90, 70, 50, then 30) and the result says so (`size_capped: true`, `requested_format`, `quality`); when
  nothing fits the call fails with `result_too_large` and no image. The bridge also refuses to write any single message above 12 MB
  to the client (every tool, not only images): the call gets a `result_too_large` error instead and the connection stays up.
- **`lua_reload` and `lua_exec_file` say which file ran** (Issue #29): `file` (the real path), `from_mount` (the `lua_mount`
  folder's copy) and `other_matches` (files the same path also fits, which did not run). The descriptions say which copy wins.
  `lua_exec` results also carry `compile_ms`: `duration_ms` is only the run of the top level, about 0.005 ms for a file that
  only defines functions, which read like an empty reload.
- **`lua_reload` says what a reload cannot update.** A `note` for a file that calls `AddCSLuaFile` (clients receive new files at the
  next map load or reconnect, Issue #25) and for a file that builds a `local Class = {}` with methods (objects made before keep the
  old table, Issue #32). The description also says that `X.Config = {...}` is reset, and that `mounted_changed` reloads files other
  agents may be editing (reload only yours with `path`, once per file).
- **`lua_exec_file {path, assign_to}`** (Issue #28) keeps the file's return value in a global of the realm, so a data file outside
  `lua/` (fixtures under `tests/` of a mounted worktree) can be loaded once and used by later calls. The answer shows a preview.
- **A failed `include()` is no longer silent** (Issue #19): during `lua_exec`, `lua_exec_file` and `lua_job`, an `include` that loads
  nothing (the engine returns no value for a file it cannot find) gets `include_failed` and a warning (include only resolves paths under `lua/`; use
  `lua_exec_file` with an absolute path).
- **Tool annotations match what the tools do.** `lua_job_status` no longer reads as destructive (it only forgets the job whose
  result it hands over). `wait_for`, `lua_inspect` and `lua_function_source` run caller-supplied Lua, so they are no longer
  read-only (destructive, like `lua_exec`). `lua_file_write`, `ui_click` and `ui_key` are marked destructive (overwrite a file;
  a click or key can press any button).
- **Every input parameter has a description.** Added to `convar_get.name`, `convar_set.name`, `api_search.pattern`,
  `wiki_search.query`, `wiki_page.name` and `console_buffer.capacity`.
- **The obsolete `jit` argument is no longer advertised** by `lua_exec`, `lua_exec_file`, `lua_reload` and `lua_job`. A client
  that still sends it is not refused and gets the old behaviour (`jit: true` ignores `budget` / `resume_limit_s`).

## 0.3.7

Works with the x86-64 build of Garry's Mod of 2026-11-19 (new install layout, moved engine interface slots, every
fixed slot now checked before use), and with Claude Code's Code Mode. Adds ui_click / ui_key, screenshots without a
map, launch options for test clients and hung / crashed / low-memory reporting; makes the coordinator hand-over,
the map-load lock and lua_mount hold under live chaos tests with several agents; fixes dedicated servers (Linux and
Windows) so a first call never sends the model into a loop.

### Features

- **The fixed vtable slots and offsets are verified before they are used.** The module called `ILuaShared` slots 6, 9 and 17,
  `IVEngineClient` slots 7 and 72 and `INetChannelInfo` slot 1 by fixed index, and trusted two struct offsets of the Lua state, with
  only the `IFileSystem` layout read from the code (the 5 or 9 slot `IAppSystem`). A game update that moves a slot would have made it
  call another function. Each one is now checked once per process against the code behind it (`src/layout.*`: the shape of the
  function, never exact bytes, so a recompiled build still passes): `GetLuaInterface` is the plain read of the realm array, `MountLua`
  calls `MountLuaAdd` for `"lua"` and `"gamemodes"`, `MountLuaAdd` and `UnMountLua` tail-call the file system (and their slots must
  agree with the `IFileSystem` layout that was read), `EmptyCache` walks the file cache, `ClientCmd` hands its text to the command
  buffer, `GetNetChannelInfo` returns a global and the net channel's `GetAddress` formats the remote address (and returns short
  printable text). A slot that is not recognized turns off only the feature that needs it, with the reason: no realms (`realm_unavailable`),
  `lua_mount` refused (`interface_missing`, the failed slots named; `empty_cache` alone is refused when slot 17 is the one), the blocked
  console commands not sent, and the client lock **fails safe** (no address: the client realm stays locked). `status.layout_check`
  reports `ifilesystem`, `iluashared`, `ivengineclient`, `inetchannelinfo` and `lua_offsets` (`ok`, `state`: `verified`, `pending` until
  the first use, `refused`, `not_applicable` on Linux and on a dedicated server; `reason`; the per-slot verdicts and counters), and a
  refused interface is logged once at load. Tested against the real bytes of two builds of each engine library.
- **`ui_click` and `ui_key`: click and type into a test client's UI.** Some UI has no console command: a VGUI2 dialog such as
  "Disconnected by the server", a Derma panel, a button of the menu's HTML. `ui_click {x, y, button?, double?, wheel?, coords?,
  screenshot_size?, wait_frames?, screenshot_after?}` posts `WM_MOUSEMOVE`, then the button down and up (double: down, up,
  double-click, up) a frame apart, or one `WM_MOUSEWHEEL`; `ui_key {key?, text?, wait_frames?, screenshot_after?}` posts a key
  (named keys, f1..f12; enter, tab, backspace and escape as key down, `WM_CHAR`, key up; a letter, a digit or space as the one
  `WM_CHAR` of the character, like `text`: the game's message loop turns a posted key down into its own `WM_CHAR` from the real
  keyboard layout, so key down plus `WM_CHAR` typed "aa" and "5(" on AZERTY) and/or `text` as `WM_CHAR` (256 characters at most). The engine narrows
  every typed `WM_CHAR` through the machine's ANSI code page with best-fit substitutions (live, CP1252: an accent of western Europe
  arrives, `ł` becomes `l`, `α` `a`, Cyrillic and CJK `?`; `WM_UNICHAR`, IME characters and `VK_PACKET` are ignored, so there is no
  other way in): a text with such a character is refused with `text_not_representable` (before anything is typed; `details`
  `code_page` and `characters`) unless `allow_lossy: true`, and the message points to `lua_exec` in the realm that owns the panel
  (`DTextEntry:SetText`; `SetValue` does nothing while the entry has the keyboard focus). The clipboard is never used. Coordinates are pixels of the `screenshot` image by default (`screenshot_size` converts from
  an image of another size, `coords: "window"` gives client-area pixels); the title bar is never part of them, and a client
  area that differs from the backbuffer the engine renders (DPI scaling) is scaled. The messages go to the game's own main window with
  `PostMessage`: the user's real cursor does not move and no window takes the focus (never `SetCursorPos`, `SendInput` or
  `SetForegroundWindow`). Each refusal has its own code: `unsupported` (srcds, not Windows), `not_a_test_client` (only games
  started by `instances_launch` accept input; `allow_user_game: true` overrides it), `client_locked`, `loading`,
  `window_unavailable` (minimized or not found), `cursor_hidden` (the game has the mouse: no menu, dialog or popup is open) and
  `out_of_bounds`; `cursor_hidden` and `loading` carry a `next_call`. The result lists what was sent, the point in client pixels,
  the window size, DPI and scale, and with `screenshot_after` the image like `screenshot`.
- **`screenshot` works at the main menu, in a dialog and on a loading screen.** Without a loaded map there is no client realm, so
  the engine's render capture had nothing to run in (`realm_unavailable`), and a VGUI2 dialog such as "Disconnected by the
  server" could not be seen at all. `screenshot` now uses the engine's own `jpeg` console command when no client realm exists,
  and keeps the render capture when one does. (Windows Graphics Capture was tried first: it returns an all-white image for this
  game's window, covered or not, so it is not used.) The new `source` argument (`auto` by default, `render`, `engine_jpeg`) forces
  one, and the result says which one it used (`source`). The module sends `jpeg` through the engine path `console_exec` uses for
  commands blocked from Lua, waits (4 s at most, `capture_timeout`) for the console line the engine prints,
  `Wrote 'screenshots/<name>.jpg': ... (WxH) ...`, taken after a console cursor read just before sending, reads exactly that file
  under `garrysmod/` and deletes it, and nothing else: the path must be `screenshots/<one name>.jpg` (no `..`, no other folder,
  no link), the file must not be older than the command, and a file that cannot be read stays where it is and is named in a
  `capture_failed` error; one that cannot be deleted is returned all the same with a `warning` that names its path. The result
  has `file` and `file_deleted`. It is the engine's own capture, so it works while other windows cover the game and takes no
  focus. The image is a JPEG at the backbuffer's size (the space `ui_click` reads), at the engine's own quality (the `jpeg_quality`
  convar, which is archived and left alone): `format`, `w`, `h` and `quality` are not applied there and are listed in `ignored`.
  One capture at a time. `ui_click` and `ui_key` `screenshot_after` use the same fallback (they used to answer
  `screenshot_note`). `screenshot_from` still needs a map.
- **`lua_job {wait: false}` is suggested as `async`** (issue #11). The unknown-argument message answered "did you mean
  'jit'?" for `wait` (the closest spelling). A small synonym table (`wait`, `await`, `sync`, `blocking`, `nowait`,
  `background`, `detach`...) now points to `async` when the tool has it. `wait` and `async` are opposites, so the message says
  so and the corrected `next_call` inverts a boolean (`wait: false` becomes `async: true`); a `wait` that is not a boolean gets
  the suggestion without a corrected call.
- **Long waits accept up to an hour** (issue #11). `wait_for`, `wait_frames`, `events_wait`, `reports_read {wait_s}` and
  `lua_job_status {wait_s}` took at most 600 s (`console_wait` already took 3600), so a long series needed chained calls. They
  now take 3600 s. The coordinator's relay of a call to another instance waited at most 900 s for the answer and would have cut
  a long wait on a test client at 15 minutes: it now waits 3700 s. The MCP client's own tool-call timeout is not ours to change
  (Claude Code: `MCP_TOOL_TIMEOUT`).
- **`lua_exec` and `lua_job` report a `RunConsoleCommand` the engine blocked** (issue #11). The engine ignores
  `RunConsoleCommand("fps_max", ...)` (and the other commands on its Lua blacklist) without a word, so an agent believed it had
  changed the frame cap. While the code runs, the runtime now notes the calls that `IsConCommandBlocked` refuses; the result
  carries `blocked_console_commands` and a `warning` pointing at `console_exec` / `convar_set`. Only calls made by the code
  itself while it runs are seen (a job: during each of its resumes); a command refused for another reason is not.
- **`fields` says when it projected nothing** (issue #11). On `lua_exec`, `lua_exec_file`, `lua_job` and `lua_job_status`,
  `fields` only keeps keys of returned tables; when the value was a JSON string (`util.TableToJSON`), a number or an
  array, the whole result came back with no word. The result now carries `fields_note` saying so and what to return instead.
- **`errors_since {group_by: "message"}`** (issue #11). One entry per distinct message (`message`, `count`, `first_seq`,
  `first_time`, `last_seq`, `last_time`, `realms`, `map`, `stack`, `addon`), most frequent first, instead of up to 2000
  mostly identical errors; `limit` caps the groups (`groups_total` counts them) and `next_cursor` covers every error read.
  The default output is unchanged.
- **The mounted Lua folder tells which copy ran, what is out of date, and reloads on demand** (issue #9).
  `lua_function_source` and `lua_inspect` (on a function) return `from_mount`, the real `disk` path, `mount_has_file`
  and `provenance` (`mount_in_place_at_load`, `reloaded_from_mount`, `installed`, `not_on_disk`, `no_file`): the engine names a
  mounted file `@lua/x.lua`, the same as the installed copy, so the name alone could not tell. The module records, when the
  hook puts the folder in front of a realm's Lua path, the folder's files and their times, and uses that, not the name.
  `status.lua_mount` lists `stale_files` (files whose time differs from what each realm loaded: modified, added, deleted; an
  older time after a `git checkout` counts) with the realms each runs in, and `realms_without_mount`; `map_load` empties the
  engine's Lua file cache first when a folder is mounted and warns when the check finds something. `lua_reload
  {mounted_changed: true}` runs every changed file again in its realms and reports them per realm; entity, weapon and
  effect files and deleted files are listed in `skipped`. A reload re-runs the file: it does not undo what the old copy did.

- **`instances_launch` passes frame caps, startup commands and extra engine options to the clients it starts** (issue #10).
  `fps_max` and `fps_max_nofocus` (0 = no cap, or 10 to 1000) replace the preset's frame cap, so a test that needs 45 or
  300 fps no longer has to change the archived `fps_max` with `console_exec` after the launch; the result reports
  `fps_max`, `fps_max_nofocus` and `fps_note`. `commands` runs console commands on each client once it answers, before
  its map loads (`instances[].commands` reports each one; a failure makes the call `isError`). `launch_args` adds engine
  command-line tokens (`["-noborder", "+cl_showfps", "1"]`). Everything is checked before a client starts: `quit`/`exit`,
  `connect`/`retry`/`redirect`/`connect_lobby`, map changes (use `map`), and the options gmod-mcp sets itself
  (`-multirun`, `-mcp*`, `-w`, `-h`, `-width`, `-height`, window-mode options, `-dxlevel`, `-condebug`, `-game`) are refused
  with `invalid_params` naming the offender, and a token with a space, quote, `;` or non-ASCII character is refused too
  (the bridge builds a command line). The archived convars these options change are given back to the user's value
  before a clean quit like the frame cap already was: the bridge lists their names to the module on the command line
  (`-mcp_restore_convars`) and the module restores those that are archived (a convar changed by `exec` of a cfg file is not
  tracked; a module older than this release restores only its four built-in convars). The tool description, the guide, the
  skill and the README say where the options are listed (Valve Developer Community "Command line options", the Garry's Mod
  wiki, `api_search`, `concommand_list`).
- **Hints are data as well as prose** (issue #3). Where a hint names the next call, the result also carries it as
  `next_call: {tool, arguments?, after_s?}` (inside `error` for an error), next to the unchanged prose: a missing realm
  (`map_load`), a frozen main thread (`status`), a crashed or ended game (`instances_launch`), a launch or map load refused
  while another game starts or loads (the same call, later, with a larger `timeout_s`), an argument typo (the corrected call),
  a started `lua_job` (`lua_job_status`), cut values (the call without the limits), a `lua_mount` a launched client lacks. In
  an offline eval (14 payloads, haiku and sonnet, 3 runs) the first call the model made was the right one 83-86 % of the time
  without it and 93-100 % with it, at about 22 more tokens per payload (`tests/eval/hint_eval.py`).
- **Every tool declares its `outputSchema`** (the shape of a success result; types, `required` only where every path sets the
  field, extra fields allowed). Clients that validate results (the MCP SDK in Claude Code) can now rely on it. Results are
  checked against it in the unit tests (`tests/schema/results.json`).
- The guide has a "Reading results" section: where hints live and what each hint field means.
- **Hung, crashed and memory-starved clients are reported** (issue #8). `instances_list` gives every instance `stalled_s` (seconds
  its main thread has been blocked) and `fps_low_s` (seconds under 10 fps, not counted while loading), and `state: "hung"`
  after 60 s of blocked main thread (180 s during a map load) with the advice to close and relaunch; an instance whose
  heartbeats stopped while its process lives stays listed (`unresponsive`, then `hung`) instead of vanishing after 10 s.
  A call in flight to an instance that dies answers `client_crashed` at once (the coordinator and, for the clients it
  launched, the bridge watch the process), and a call to a frozen process fails with `instance_hung` after 30 s without
  heartbeat. A client that died during its map load is `client_crashed` in `map_error`, not `game_not_running`. `instances_launch`
  checks the free commit and RAM before starting anything and refuses with `low_memory` (`free_commit_mb`, `free_ram_mb`,
  `running_clients`, `per_client_mb`) under 1.6 GB of commit and 1.2 GB of RAM per client (measured: a light client holds
  1.55 GB of commit); `ignore_low_memory: true` overrides it. A crash report carries `details.memory` and a hint when memory is low.

### Fixes
- **A closed game no longer makes the next calls wait 10 s** (issue #6, measured live). A successful call that named its game with
  `instance` counted as "several games live", even when that game was the only one (the coordinator itself). Agents always pass
  `instance`: after closing that game, every call waited 10 s for a coordinator hand-over that could not happen
  (`coordinator_changing`), and the next `instances_launch` started its game 10 s late (13.7 s instead of 3.6 s). Only an answer
  relayed to another game (`relayed_by`) counts now.

- **A model's first call on a dedicated server (srcds) is no longer sent in a loop** (issue #3, live on a Linux srcds). The client and
  menu realms never exist on srcds, yet every `realm_unavailable` answered `next_call: map_load`, a dead end (a map never gives a
  srcds a client realm, and `map_load` itself runs through the server realm). `lua_exec`, `lua_exec_file`, `lua_check`,
  `lua_inspect` and `lua_function_source` also defaulted to the menu realm, so `lua_exec {code}` with no realm failed on srcds with
  "realm menu unavailable in srcds mode". Now: those tools default to the server realm on srcds (the menu in client mode, as before);
  a client or menu realm asked for by name says to use `server` and gives no `next_call` (`error.details` is `{mode: "srcds", realm}`);
  the server realm of a srcds, missing only between two maps, points at `status`; `screenshot_from`, `debug_draw`, `debug_clear`,
  `disconnect` and `lua_mount` answer `unsupported` first on srcds (like `screenshot`, `ui_click` and `ui_key`), and their
  descriptions say "unsupported on srcds"; `lua_reload` runs a shared file in the server realm only and refuses a client-only file
  with `unsupported`. Client mode is unchanged.

- **A game closed on purpose is no longer reported as crashed when it was the coordinator** (issue #6, live with four agents in parallel).
  `instances_close` ended the client that held the base port with `game_terminate` (exit code 1). Only a member that says goodbye, or
  one the coordinator relayed `game_quit`/`game_terminate` to, is known to end on purpose; the coordinator itself told nobody. The
  member that took the role over turned it into a tombstone from the directory it kept, with no reason for the end, and an exit
  code of 1 without a dump is judged a crash: another agent's `instances_list` showed it `crashed` ("relaunch...") and a call for it
  answered `client_crashed`. A coordinator that ends on purpose (`game_terminate`, or the game closing: `game_quit`, the menu's Quit)
  now tells every member first (`/internal/leaving`, parallel, short timeouts); the members note it, and the tombstone made at the
  take-over is a goodbye: the instance is simply gone (`instance_gone`, not listed). A notice that comes after the take-over marks the
  tombstone and has it judged again. A coordinator that really crashes is still reported `crashed`. Tested with three real node
  processes (`test_coordinator_closed_cluster`: red first, `client_crashed` and listed `crashed` after a `game_terminate` of the
  coordinator).
- **Code Mode (Claude Code's experimental mode where the model writes JavaScript): long calls are answered in place** (Issue #3).
  Claude Code marks the calls a script makes (`_meta["claudecode/toolUseId"]` starts with `repl_`). The game answered `map_load`
  and waits of 15 s or more with a background task to those calls too, and the script only got a "moved to the background" stub
  (`await map_load(...)` followed by more code broke); they are now answered in place. A new setting, the environment variable
  `GMOD_MCP_TASKS=off` (default `auto`), turns the tasks the server chooses off for every client: set it for Claude Code (the
  bridge then does not forward the Tasks extension to the game) or for the game (the module reads it too). A client that asks for a
  task itself (the 2025-11-25 form) still gets one.

- **Every error text is one JSON object, so `e.detail` works in Code Mode** (Issue #3). Claude Code throws the text of an error
  result and gives the script `e.detail` (the parsed JSON) only when that whole text starts with `{`. The version-mismatch warning
  was a prose block in front of an error without `structuredContent` (it is now a field `version_warning` inside the JSON), and two
  results of the bridge were `isError` with no `error` object: `instances_close` when nothing was closed (now `error.code:
  "refused"`) and `instances_launch` when the clients started but a map, a startup command or the `lua_mount` failed (now
  `error.code: "launch_incomplete"`; the whole result is still there). Checked on every error path the bridge tests drive.

- **A test client no longer keeps the user's foreground** (live, x86-64 branch). Every client `instances_launch` started became the foreground
  window and kept it, so the user's terminal lost the focus at each launch. The bridge now starts the client with a window shown without
  activation (`STARTF_USESHOWWINDOW`, `SW_SHOWNOACTIVATE`: three launches in a row and a launch of two, 0 of 1,216 samples taken during the
  launches differed from the window the user had) and records the foreground window before each start, passing it as
  `-mcp_return_focus <decimal window handle>`. If the client still ends up in front (a game started by hand with the option: the
  engine took it 0.4 s after the start), the module of a test client (`-mcp_test_client` only, never the user's own game) gives the foreground
  back with `SetForegroundWindow` once its window is the foreground one (allowed: the foreground process does it), at most 3 times and
  during the first 3 minutes, so a window the user focuses on purpose later is left alone; a target that is gone, hidden or minimized is
  not used. A later client of the same launch keeps the user's window as target instead of the earlier client's. The option's value is
  validated (plain decimal, 1 to 4294967295). Event `focus_returned`.
- **`ui_click` loses a click now and then while the game is the foreground window** (live, x86-64 branch). In front, the engine also
  reads the real cursor (nowhere near the posted point), and a click posted as one move then a press was lost about one time in five
  (11 of 60 on a test client in front; none in the background, 10 of 10). With the game in front `ui_click` now posts the move three times,
  a frame apart, before the press (0 of 90 lost). The real cursor is never moved (no `SetCursorPos`, no `SendInput`).
- **`instances_list` carries `silent_s` on every entry** (live verification of 0.3.7). A frozen member showed `state: "unresponsive"` and
  `stalled_s` but no `silent_s`, which only the `instance_hung` error had. Every entry now has `silent_s`, the seconds since its last
  heartbeat (0 for this game, rounded to 0.1 s, like the error's), and the `instances_list` result schema describes the entries
  (`state`, `heartbeat_age_s`, `silent_s`, `stalled_s`, `fps_low_s`, `loading`).
- **An unknown argument is named at the start of the `invalid_params` message** (live verification of 0.3.7). `console_exec {cmd,
  timeout_s}` was refused with a message that began with the validator's own words (`At  of {...} - validation failed...`), so a client
  that showed or cut the start of it never saw the name. The message now starts with `invalid arguments: Unknown argument '...'` (and
  `Missing required argument`), then the accepted list, the validator's words last; a wrong type keeps the validator's words first.
  `console_exec` has no wait budget (it waits `wait_frames` frames; `connect_timeout_s` is the wait of `connect` alone): `timeout_s`
  says so and points to `console_wait`, `wait_for` and `events_wait`, instead of suggesting `connect_timeout_s`.
- **Whatever the compiler answers that is not a function is a `lua_syntax_error`** (live verification of 0.3.7: `lua_exec` code with a
  `"\u0041"` escape, invalid in LuaJIT 2.1 which only knows `"\u{41}"`, came back as an empty result once). `A.compile` now
  returns a function or `nil` and a message in every case: a compiler that gives the message as its first value (as `CompileString`
  does) or nothing at all no longer reaches the code that runs the chunk. The plain case already answered `lua_syntax_error` with the
  message and line in the Lua runtime tests; the live empty result could not be reproduced outside the game.
- **`loading` is true while a `map_load` is waiting to start the load** (live verification of 0.3.7). `map_load` first waits for the
  menu to be idle (up to 15 s on a client whose loading screen is stuck) and 30 frames before the engine starts the load; `status` and
  `instances_list` said `loading: false` for those ~18 s, so a launch or another `map_load` was not held back. The call itself now
  counts as a load from its first moment to its answer, whatever the engine does (and a stuck loading screen is not reported as
  `loading_stuck` while it runs).
- **`map_load` with no game answers as fast as `status`**. It answered `game_not_running` after 2-3 s instead of 1 s: before the call itself,
  the bridge asked the directory which other games were loading (to report them), a second refused connection. It no longer asks
  once a call has found nothing listening.
- **A crash answer says where the dump's exception happened** (issue #8, live verification). `client_crashed` / `server_crashed` named
  the minidump and nothing else. The module now reads it (exception record, the faulting thread's stack pointer and stack memory, the
  module list) and `details` and the `instances_list` crash entry carry `fault` (e.g. `engine.dll+0x2069e0`) and `stack_candidates` (up
  to 8 stack words that point into a module, from the stack pointer up). The guide adds that a crash only on test clients may be
  timing (`fps_max` 20 runs several server ticks per frame): retry with `fps_max: 300` to tell.
- **`instances_launch` under a foreign-held base port** (issue #5, live verification). Every call already answered `port_conflict` when a
  program that is not gmod-mcp holds the base port, but `instances_launch` started its clients (which take the next free port, where the
  bridge never looks) and waited its whole budget to fail `timeout` "gmod-mcp did not load in them". It now refuses up front with
  `port_conflict` (the fix, `GMOD_MCP_PORT`, and the gmod-mcp found on the next port when there is one) and starts nothing; when the port
  is taken while a launch waits, it gives up after 10 s and the `timeout` error names the conflict.
- **A frozen but live instance keeps answering `instance_hung`** (issue #8, live chaos test). The first call to a member that stopped
  heartbeating (frozen as a whole) answered `instance_hung`, every later one `instance_gone` in 0.2 s although the process still
  ran: the member had been dropped from the directory and the tombstone assumed it was gone. `instance_gone` now means the process
  ended; a live silent one answers `instance_hung` (details `pid`, `silent_s`) with how to close it.
- **A stuck loading screen is not a load** (issue #8, live check I-C1). After `map gm_flatgrass` then `disconnect` within a second the
  engine kept `IsInLoading()` true for ever with nothing behind it, so `loading` stayed true in `instances_list` and `status` until the
  300 s cap and `instances_launch` failed `map_load_in_progress` for minutes. A loading screen with no server or client realm, no
  connection and no load starting for 12 s of polled time (a blocked main thread is not counted) no longer counts as a load: `loading` is
  false, `status` and `instances_list` say `loading_stuck: true` with the way out (a `map_load` clears it; `disconnect` does not, checked live). A real load,
  even a minute-long one with its realm present, is never cut.
- **`game_quit` on a dedicated server really quits (Linux) or says it cannot.** On srcds the console `quit` is blocked from server Lua
  (the engine's own blacklist), so `game_quit` answered `{quitting: true}` and the server kept running. The runtime now checks
  `IsConCommandBlocked("quit")`: when blocked, the module ends the process itself with SIGTERM half a second after the answer (the
  server's own clean shutdown, `via: "signal"`); where it cannot (Windows srcds) the answer is the error `blocked`, never
  `quitting: true` for nothing. `game_terminate` was already working on Linux (checked live).
- **The Linux module loads on the dev-branch server.** `plat::find_loaded_module` only tried `dlopen(bare name, RTLD_NOLOAD)`, but the
  dev branch loads `lua_shared_srv.so` by full path from `garrysmod/bin/linux64` (no SONAME, not on `LD_LIBRARY_PATH`), so the module
  never found the Lua library and stayed inactive. It now also walks the loaded objects (`dl_iterate_phdr`) for one with a matching
  file name and takes a handle on it by its full path.
- **`lua_mount` file times on libstdc++ < 13** (Linux, GCC 11/12). The file system clock of those libraries counts from the year 2174, so every
  current file time is a negative tick count, and `unix_seconds_of` took negative as unknown: the engine-serves probes then expected no
  time and a copy with another time was reported as served. Unknown is now an explicit marker (`kUnknownTime`), not a sign.
- **Crash on killserver**: `console_exec "killserver"` on a game that hosts a map (default realm or `realm:"server"`) crashed
  the game (access violation in engine.dll) whenever a frame ran several server ticks, as test clients at fps_max 20 always
  do. The engine disconnects the local client and switches to single-player at once but shuts the server down only later;
  the next tick of the same frame sends a snapshot from the half-torn server. `console_exec` now leaves the map first (as
  `disconnect` does, `left_game_first: true` in the result) and then runs `killserver`, which only resets the network mode.
- **A success result never fails an outputSchema because of a non-finite number** (issue #3, live fuzz). `trace` and
  `trace_through` with a huge end point, `players_list` / `player_set` after an overflowing or NaN eye angle, `ents_find` with a
  NaN origin and `convar_get` / `convar_set` with "1e999" answered `null` where the schema said `number`, which the MCP SDK in
  Claude Code rejects as a whole. Every number of every outputSchema now accepts `null` (a test walks all schemas), and the guide
  says a non-finite number reads `null`.
- **`instance_select` refuses an unknown id** (`unknown_instance`, with the known ids; the default stays). When the list of
  instances cannot be read the id is accepted with a warning.
- **`ents_find` explains id -1** (clientside-only entities have no index: no tool can address them) in a `note`.
- **`wiki_page` / `wiki_search` try the client and server realms** when the menu realm has no HTTP function, and say which
  realms were tried when none has.
- **`debug_draw` accepts `{type: "arrow", from, to, head?}`**.
- **Health reporting found wrong by live chaos tests** (issue #8). (1) A client frozen as a whole kept the figures of its last
  heartbeat in `instances_list` (`fps 19`, main thread ticking, `last_tick_age_s 0.05`) for the whole freeze: while the heartbeat
  is stale the entry reads `fps 0`, `main_thread_stalled true` and `last_tick_age_s` as old as the silence, and the last raw
  figures stay under `last_heartbeat`. (2) `map x` then `disconnect` at once left `loading: true` for minutes (every
  `instances_launch` then failed with `map_load_in_progress`) while `status` said false: the server Lua state had opened and
  closed between two pump runs, so nothing switched the load flag off. The pump now drops the flag once no server state
  exists, the server source alone counts 30 s at most once the loading screen is down (it was 300), and `status.loading` is the
  same flag as the list. (3) `instances_launch` refuses with `peer_unhealthy` while a running client is `unresponsive` or `hung`
  (a frozen client keeps a new one from registering, so the launch timed out with `0 of 1 clients answered`), unless
  `ignore_unhealthy: true`, and a timeout names the stuck peers. (4) With `count > 1`, a client that dies at startup no longer
  leaves its siblings unmentioned: the error lists those still running and warns they are not closed. (5) The `owner` label
  now travels with the game (`-mcp_owner`, heartbeat): `instances_list` shows it on every instance and
  `instances_close {owner}` closes `keep: true` test clients of an earlier bridge session (never a game that is not a test
  client, never one without the tag). (6) `low_memory` counts the game's processes, not only registered instances, and reports
  `registered_clients` and `game_processes`.
- **`lua_mount` no longer reports a mount that loads nothing** (issue #9, found by live chaos testing). The module said `active`
  and `loaded_with_mount` from its own bookkeeping for folders the engine takes into its search paths but cannot read. UNC
  paths (also `\\localhost\D$\...`), extended-length paths (`\\?\D:\...`) and roots whose files pass MAX_PATH are now refused
  with the reason, and with a map loaded each realm's file system is asked for a few of the folder's files:
  `engine_serves_folder` / `engine_serves` in `lua_mount {}`, `status.lua_mount` and `map_load` (a warning when false), and
  `instances_launch {lua_mount}` reports such a client `active: false` with `error_code: "mount_not_effective"`.
  A folder renamed or deleted (or only its `lua/`) is reported (`folder_missing`, `mount_folder_missing`) instead of an empty
  "all current" state, and `lua_reload {mounted_changed}` answers `mount_folder_missing`. A folder that replaces the game's own
  base Lua (`lua/includes/init.lua`: the client hung and `map_load` timed out after 180 s) is refused with `shadows_base_lua`
  and the files listed, unless `allow_shadow: true`; a `map_load` timeout with a mount set names the mount. After the mounted
  folder changes without a map load, a function that ran from the old folder reports `provenance: "mount_changed_since_load"`
  with its old copy as `disk`; a file loaded in place and then reloaded is `reloaded_from_mount`. A 30000-file mount no longer
  costs seconds per `status`, `lua_reload {mounted_changed}` or `map_load` (one cheap scan instead of one slow scan per
  realm: 5000 files 1064 ms -> 16 ms). The warning for a realm without a load record no longer claims it ran the installed
  files. Smaller: stored paths compare like Windows does (trailing dot, case), a junction into the game folder is refused,
  unmount removes the `gamemodes` paths even when that folder is gone, and a failing file in
  `lua_reload {mounted_changed}` is an error result (`reload_failed`, details hold the whole result).
- **`lua_mount` works again on the x86-64 build of Garry's Mod of 2026-11-19** (issue #9). That build added four slots to
  the engine's `IAppSystem` interface, so every `IFileSystem` slot moved by four: the module's `AddSearchPath` and
  `RemoveSearchPath` calls landed on two functions that do nothing, and the mounted folder was silently never searched
  (the hook ran, the folder's autorun did not). The old `GetSearchPath` slot became `RemoveAllSearchPaths`: the one call
  the module made wiped every search path, and the next load of a new model blocked the game for good (that call was
  already removed). The module now reads the layout from the engine's code and refuses the mount, with a message, when it
  matches no known build; `lua_mount` reports `fs_first_slot` (5 on older builds, 9 now).
- **`fps` in `instances_list` and `status` is counted over the last 3 s** (issue #8, found with issue #11 item 2): it was the
  mean of the last 256 frames, so a client that ran at 2 fps through a map load kept reporting about 2 fps for minutes
  after it ran at 20 again, and read the rate from before while its main thread was blocked. It reads 0 when blocked.
- **The current x86-64 install of Garry's Mod is found** (issue #4). It has no `gmod_win64.exe`: the 64-bit game is
  `bin\win64\gmod.exe`, and the `gmod.exe` at the root of the game folder is the 32-bit one. `instances_launch` now looks
  for `gmod_win64.exe` at the root, then for `bin\win64\gmod.exe`, prefers the file whose PE header says x86-64, never
  starts a 32-bit one, and starts the game with the game folder as working directory. The `game_not_found` message names
  both paths. The skill no longer tells an agent to give up when `gmod_win64.exe` is missing: it gives the
  `bin\win64\gmod.exe` start command and how to tell a 32-bit executable from a 64-bit one.
- **A foreign program on the base port is no longer reported as a stopped game or a token problem** (issue #5). When
  another program held port 27080, the tools failed with `the game answered HTTP 403 without a JSON-RPC response`, the
  server instructions said the game was not running, the game's log blamed the token and the skill took any HTTP answer
  for a running game. Now the module signs every HTTP answer with an `X-Gmod-Mcp` header (modules before this version are
  recognised by the JSON body of their 401). The bridge answers `port_conflict` (tool errors, server instructions,
  `instances_list` note) when the base port answers without that signature: it names the port, how to find the program
  (`Get-NetTCPConnection -LocalPort`, `ss -ltnp`) and `GMOD_MCP_PORT`, and looks in the background for a gmod-mcp on the
  next 15 ports to name the value to set. A gmod-mcp 401 stays "rejected the token". In the module, a coordinator link
  to a foreign program is `foreign` in `status` (`coordinator_link`) with a log line saying the port is held by another
  program; `refused` (token) is only for a real gmod-mcp coordinator. The skill checks for `401` plus the header, and
  explains how to find and handle the program.
- **Map loads the bridge does not see no longer crash a game that is being started** (issue #7, Garry's Mod issue 7137).
  The launch/`map_load` lock only knew the calls that went through a bridge: a map loaded from the console (`map`,
  `changelevel`), from Lua (`RunConsoleCommand`) or by a script talking HTTP straight to a game was not serialised against
  `instances_launch`, and a launch starting while it ended could crash it. Every game now reports `loading` (a map load in
  progress, whatever started it) with its heartbeat, sent at once when a load starts or ends, and `instances_list` shows it.
  `instances_launch` waits while any game loads (`waited_s`, `waited_reason` starting with `map_load_outside_bridge`; at the
  call's `timeout_s` it fails with `map_load_in_progress` and starts nothing). `map_load` does not wait for such loads but
  lists the other games that were loading when it started (`other_games_loading`). Still not covered: a game you start by
  hand, a game without gmod-mcp, and a console or Lua map load started while a launch is creating its processes (the bridge
  only delays its own calls). Everything is tagged `FP7137` and obeys `GMOD_MCP_FP7137_WORKAROUND=0` (see
  `docs/FP7137.md`); the agent-facing texts (server instructions, `instances_launch` / `map_load` descriptions, guide,
  skill, README) say so.
- **A call lost in flight while the coordinator moves is `relay_lost`, not `game_not_running`** (issue #6, live chaos test).
  When the coordinator died with a call in flight and other games were running, the call answered `game_not_running`
  ("Start the game with -mcp") although its target game lived and the action had happened (a map load completed, a Lua job
  kept running). It now answers the retryable `relay_lost` (`details.retry_after_s`, `details.maybe_executed: true`): the call
  may have run, check the state before repeating one that is not idempotent. `instances_launch {map}` asks the client for its
  `status` after a lost `map_load` answer and reports the map loaded (`map_note`) when it sits on it, instead of `map: null`.
- **A call made in the first moments after the coordinator died is ridden out** (issue #6, live chaos test). The dying
  coordinator's listener still accepts a connection for a fraction of a second, then drops it; only a refused connect counted
  as "coordinator gone", so such a call (and the first calls of bridges that had launched no client) answered
  `game_not_running`. A connection that breaks within 0.5 s with nothing of an answer now counts as refused: with other
  games known to live the bridge waits for the next coordinator like for any hand-over.
- **No wait for a hand-over that cannot happen** (issue #6, live chaos test). After the last games closed, other bridges
  answered `coordinator_changing` for up to 30 s (a call waited 10 s) because "several games live" stayed in their memory for
  30 s. The bridge now remembers which processes could take the coordinator role over (the members of the last list that
  showed several games) and answers `game_not_running` at once when none lives any more, or when a later list shows a single
  game.
- **A game killed together with the coordinator is reported as gone, not `unknown_instance`** (issue #6, live chaos test).
  The new coordinator had never heard from a member that died with the old one: calls for it blocked 7-8 s on
  `coordinator_changing`, then answered `unknown_instance`. Heartbeat answers now carry the directory of instances (the
  coordinator included); the member that takes the base port over keeps a tombstone for every instance it does not hear from,
  and a call for one whose process ended answers `instance_gone` / `client_crashed` at once, with the same reasons as always
  (exit code, dump). A crashed old coordinator is now listed as `crashed` like any other crashed instance.
- **At most 2 maps load at a time across every bridge** (issue #7, live chaos test). The limit of 2 was per call: two
  `instances_launch {count: 2, map}` plus a `map_load` had 5 games loading at once. Every map load of every bridge now
  registers in the shared FP7137 state and waits while 2 others are registered (`map_load_in_progress` at the timeout; the
  kill switch lifts it).
- **A killed bridge no longer leaves its `keep: false` clients running** (issue #8, live chaos test). `taskkill /F` on a
  bridge ran no exit code, so the test clients it had launched ran for ever. On Windows they are now started in a job object
  that closes with the bridge (`KILL_ON_JOB_CLOSE`), helper processes of the game included; `keep: true` clients stay out of it.
- **`low_memory` counts games, not their helper processes** (issue #8, live chaos test). The `game_processes` figure counted
  every process running the game's executable; each game starts helper processes of the same executable (`--type=renderer`,
  `--type=utility`), so it was about 3 times too high and could refuse a launch the machine could take. A process whose parent
  is a game process that started before it is a helper and is no longer counted.
- **`instances_close` says `already_gone` for a process that had already ended** (issue #8, live chaos test). `{owner}`
  listed a pid that had quit before the call as `closed`. Such pids (a client of this session that quit by itself, another
  session's test client whose process is gone) are now in `already_gone`, with a note, and nothing is sent to them.
- **The instance directory survives the coordinator's exit** (issue #6). The game that holds the base port keeps the
  directory of instances; when it ended, `instances_list` was empty and every call with `instance` failed with
  `unknown_instance` for about 10 s (a refused loopback connection takes 2 s on Windows, and the members waited for
  three failed heartbeats). Members now try to take the base port over at their first failed heartbeat (the bind only
  succeeds when nobody holds it), the new coordinator asks every other port of the range to re-register at once, and
  for 8 s it answers the retryable `coordinator_changing` (with `retry_after_s`) instead of `unknown_instance`
  for an instance that has not registered yet. The directory is complete again about 3 s after the coordinator ended
  (about 10 s before). The bridge waits for the new coordinator (up to 10 s) and retries `coordinator_changing`, but
  only when other instances are known to live: with the only game closed a call still says `game_not_running` at once.
- **`instances_launch {lua_mount}` never leaves a client without the mount.** Each client is asked what its engine has
  BEFORE any map loads (it was after, so a client without the mount had already loaded the map), a missing mount is applied
  again with `lua_mount {path}`, and a client that still has none gets no map (`map_error` `lua_mount_not_active`, isError).
  An answer lost to a coordinator change while checking is waited out. A launch that times out says its silent clients keep
  running and must be checked with `lua_mount {instance}` before any `map_load`.
- **Closing the coordinator says so.** `instances_list` names it (`coordinator_id`, `role`) and warns when it is a client
  of this session (`coordinator_warning`); `instances_close` reports `was_coordinator` and `coordinator_moved_to`;
  `game_quit` / `game_terminate` on the coordinator add `coordinator_moved`, `remaining_instances` and a warning.
- **A call with the game not running answers in the module's error shape.** `game_not_running` is now
  `{"error": {code, message, details: {host, port, reason}}}` as the only text block and as `structuredContent` (it was prose
  next to the JSON). The version-mismatch warning is a field of the result's JSON (first key of the text) instead of a prose
  block in front of it, so the text stays the JSON of `structuredContent` (what code-mode hosts parse).

### Docs

- **A "Code Mode" section in the README and the guide, and one line in the server instructions** (Issue #3; live, 2 of 4
  Code Mode sessions first read a result as an object before reading the guide): a result arrives as a JSON string (`JSON.parse` it), an error
  throws with `e.detail` = `{error: {code, message, details, next_call?}}`, long calls are answered in place for a script, at most
  10 calls run in parallel, and map loads are still serialized by the FP7137 lock. `GMOD_MCP_TASKS` is in the README configuration.

## 0.3.6

Guards against an engine crash when a game starts while another finishes a map load (Garry's Mod issue 7137),
reports crashed games as such, keeps test clients out of the user's video settings and config, and fixes the install
steps found by a literal walk-through of the README.

### Features

- **A game that crashed is no longer taken for one that quit** (point 3 of issue #2). A call to an instance whose process
  ended without a clean shutdown answers `client_crashed` (`server_crashed` for a dedicated server) instead of a timeout,
  `instance_unreachable` or `instance_gone`, with `details.dump` (the minidump file name in the game folder's `crashes/`,
  null when none was written), `details.exit_code` and `details.evidence`. `instances_list` keeps a crashed instance for an
  hour as `state: "crashed"` with a `crash` object (live ones have `state: "running"`), a `map_load` in flight when the
  client died reports the crash, and `instances_launch` reports a client that crashed at startup or during its map load
  (`map_error`). A harness can relaunch with `instances_launch`; the dump is for a human.
  How it decides: a game that shuts down cleanly says goodbye to the coordinator, and `game_quit` / `game_terminate` sent
  through it count as asked to end; otherwise a dump written in the 20 s before the process ended (matched by time, never
  given to two instances) means crashed, then the exit code read through a handle the coordinator holds since the instance
  registered (0 = quit, 0xC0000005 and other 0xC... = crash). Limit: a process killed from outside with no dump
  (exit code 1) looks like a crash with `dump: null`; when several games crash together, dumps are matched by time only.
  Dead instances are now noticed when their process ends, not 10 s later. Tool descriptions, the guide, the skill and the
  README say what the codes mean.

### Fixes

- **`mcpagent_uninstall` did not always restore the original `menu.lua` byte for byte.** When the original had no final
  line break (also an empty file, or CRLF without a final line break), the installer added one and removal could not
  tell. The installer now always adds one line break, the block and one line break, and removal takes exactly those
  away; a file installed by an older version is restored from the backup. A test covers LF, CRLF, mixed endings and
  files with and without a final line break.
- `mcpagent_setup` prints `claude mcp add --scope user ...`: without a scope the entry only exists in the folder where
  the command ran.

- **Test clients no longer leave their frame cap in the user's config.** `instances_launch` starts its clients with
  `+fps_max 20 +fps_max_nofocus 20 +snd_mute_losefocus 0`. These convars are FCVAR_ARCHIVE (checked on a test client:
  `fps_max` default 150, `fps_max_nofocus` default 20, `snd_mute_losefocus` default 1; `engine_no_focus_sleep` is not
  a registered convar in this build), so a clean quit wrote them into `cfg/config.cfg`, which the user's own game shares:
  a user's `fps_max "240"` became `"20"` after one `game_quit`. The clients now carry `-mcp_test_client` (read by the
  module as `native.test_client`), and before one quits cleanly the module sets each of those convars back to the value
  `cfg/config.cfg` has at that moment (read from disk, the user's game may have written it since the launch), or to the
  convar's default when the file has no line. Covered: `game_quit`, `quit`/`exit` sent with `console_exec` or
  `engine_cmd`, the main menu's Quit button (`RunGameUICommand("quit")` is wrapped), and the window's close button
  (X, Alt+F4): the module subclasses the test client's window, queues the restore, holds the close request back 0.4 s
  and posts it again. Why not a hook at shutdown: the engine writes `config.cfg` before it closes the menu Lua state
  (`gmod13_close` runs after the write) and the `ShutDown` hook never runs in the menu state (both checked live).
  Not covered: a `quit` typed by hand in a test client's console, and a game started by hand. `instances_close` kills
  the process and writes nothing. A client that an older version started and quit may have left `fps_max` 20 in the
  user's config: set it again.
- **Test clients no longer overwrite the user's video settings.** `instances_launch` started its clients with
  `-w 640 -h 360`, and the engine wrote that mode (ScreenWidth, ScreenHeight, ScreenMSAA, ...) into
  `HKCU\Software\Valve\Source\garrysmod\Settings` at startup and at exit: the user's own game then
  started at 640x360 without anti-aliasing. Both writes are skipped when `-dxlevel` is on the command line (read in
  engine.dll, read-only), and the stored settings are then not read either, so the clients now carry `-dxlevel 95`, the
  level the engine keeps on current hardware. Settings damaged by an earlier version are not repaired: set the
  resolution again in the video options.
- **Starting a game could crash another game that was finishing a map load** (Garry's Mod issue 7137, issue #2).
  Starting any `gmod_win64.exe` makes every other running game release and restore its graphics resources for 2-10 s;
  a map load ending in that window crashes the game in `shaderapidx9`. The bridges of all your Claude sessions now
  share a lock: `instances_launch` waits while any game loads a map, and `map_load` waits while a game is being
  started and for 15 s after the last start. The wait is bounded by the call's `timeout_s` (error `map_load_in_progress`
  / `launch_in_progress`), reported as progress, and in the result (`waited_s`, `waited_reason`). A game started by
  hand is not seen. `instances_launch {map}` loads its maps after that delay and at most 2 at a time instead of all at
  once. Set `GMOD_MCP_FP7137_WORKAROUND=0` to turn it off. Everything is in `src/bridge/fp7137.*` and
  tagged `FP7137`, to be removed when the engine is fixed: see `docs/FP7137.md`.
  The `instances_launch` and `map_load` descriptions, the server instructions, the guide, the skill and the README now say it
  (what waits, `waited_s` / `waited_reason`, the two errors, what the bridge does not see, games unreachable for 15-18 s
  after a start, launch everything in one call first).

### Docs

- README, from a literal walk through its install steps: updating by hand needs `claude plugin marketplace update
  gmod-mcp` before `claude plugin update gmod-mcp@gmod-mcp` (alone it answers "already at the latest version"); `claude
  mcp add` takes `--scope user` (also in the text `mcpagent_setup` prints), otherwise the entry only exists in the
  folder where it was run; the plugin does not replace a manual `gmod` entry (both stay, tools listed twice: remove it
  with `claude mcp remove gmod`); the Linux zip is named (`gmod-mcp-linux64.zip`) and the top folder of both zips
  explained; `mcpagent_setup` and the plugin work with a dedicated server; uninstall keeps `-mcp` until
  `mcpagent_uninstall` has run, then removes it from the launch options, deletes `menu.lua.mcpagent.bak` and removes the
  marketplace; auto-update: no `claude plugin` subcommand turns it on (the `/plugin` menu does); the `feedback_offers`
  opt-out and the "1 userConfig option not yet set" notice; configuration (`GMOD_MCP_PORT` is what works with the
  plugin, `-mcpport` range, a base port held by another program); manual-path updates; the version warning shows a
  moment after the game first answers; `lua_function_source` in the tools table; the comparison has its own section; links
  that broke in the release zip and in the marketplace clone are absolute; the Linux token path honours
  `XDG_CONFIG_HOME`. The skill carries the update commands and the manual-entry facts.

## 0.3.5

A crash fix, then the findings of an independent review of everything since 0.3.1, each with a test seen failing
first, and checked in a real game.

### Fixes

- **The game could crash on `console_exec` after a map change** (since 0.3.2). `console_exec` reads back every convar it
  sets, through `convar_get` in the menu realm, and GMod's `GetConVar` caches the ConVar object per name. For a convar
  an addon re-creates at every map load, the cached object pointed to freed memory after the change: access violation.
  gmod-mcp now always asks the engine afresh (`GetConVar_Internal`) and reads a convar back in the realm that owns it.
- **`console_exec "echo x; connect ..."` sent `connect` while a map was loaded**, which crashes the engine: a line with
  `connect` is refused unless `connect` is alone on it.
- **Printing could throw into the engine**: the console capture code called by the engine's print functions now never
  lets an exception out, skips error parsing of lines over 4 KB, and parses frame numbers without exceptions.
- **A slow regex in `console_read` / `console_wait` froze the game**: it ran while holding the lock every engine print
  waits for. Lines are now copied, then matched outside the lock; a regex too costly to run is an error instead of a
  crashed thread.
- **Async job ids were reused after a map change**: `lua_job_status {id}` could return another map's job. Ids carry the
  realm's generation (`server-g3-1`); an old id answers `realm_reset`.
- **Memory could grow without limit**: finished async jobs nobody collected are now pruned even when no job runs, and
  each job report is bounded (depth, entries, string size, 32 MiB per job), cuts being counted.
- **`instances_launch {lua_mount}` reported a mount it never checked**: it now asks each client what its engine really
  has, and a mount that is not active is an error naming the clients. A folder with non-ASCII characters is refused:
  the game's file system lists it but loads none of its files (use an ASCII junction).
- **`instance_gone` could call a dead game "frozen"** when its pid had been reused: the process start time is compared.
- **`errors_since {since_map_load: true}` kept the wrong errors.** A map load now starts when the new server Lua state
  appears (the module is required in it by the autorun loader), in client and srcds modes, instead of when the pump later
  noticed the realm: errors raised while the map loaded were stamped with the previous map, and on a dedicated server the
  number never grew after the first map. Errors raised between the old server state closing and the new one opening
  (shared autorun files) are re-stamped to the new load. The `realm` and `since_map_load` filters now apply before
  `limit`: with more than `limit` older errors kept, the current map's errors were returned as an empty list.

### Tests

- Live regression cases (`test_bridge.py convar_crash`, `fixes_live`): the crash reproduced before the fix, 3/3 after;
  the review fixes 11/11 in a real game. The bridge suite runs its cases in parallel (29 s instead of 2 min 30).

### Docs

- Comparison with the other Garry's Mod MCP servers: a heatmap in the README and the full table in
  [docs/COMPARISON.md](https://github.com/ExtReMLapin/gmod-mcp/blob/main/docs/COMPARISON.md) (22 servers, every cell linked to its evidence at a pinned commit). It is
  generated from `docs/comparison/data.json` by `docs/comparison/render.py`.

### Upgrading

- Update the plugin (auto-update, or `claude plugin update gmod-mcp@gmod-mcp`), restart Claude Code, then let Claude
  update the module in the game (quit it first) when the version warning asks for it. Update soon if agents use
  `console_exec` on addon convars across map loads (the crash).

## 0.3.4

### New

- **Agents report their frictions with gmod-mcp, with the user's agreement.** The server instructions, the guide
  ("Reporting frictions") and the skill ask agents to note what got in their way with gmod-mcp (a wrong or unclear
  description, an error without a reason, a missing tool, a workaround they had to write) and, at the end of a task,
  to offer once to report what cost real time or a feature. The issue is public and in English: no secrets, paths,
  project names or code; it names the coding agent, the model and the versions. Agents look for duplicates, file it
  with `gh` when it is signed in, otherwise give a prefilled link. New issue template and `agent-feedback` label.
- **Plugin option `feedback_offers`** (on by default): turns these offers off. Set it with
  `/plugin configure gmod-mcp@gmod-mcp`, or ask the agent to stop offering: it sets the option for you. Restart
  Claude Code after a change.

### Upgrading

- Update the plugin (auto-update, or `claude plugin update gmod-mcp@gmod-mcp`), restart Claude Code, then let Claude
  update the module in the game (quit it first) when the version warning asks for it.

## 0.3.3

### Fixes

- **The version warning was missing from the bridge's own tools.** Seen in a real update from 0.3.1: "launch an
  instance" went through `instances_launch`, a tool of the bridge itself, whose answers did not carry the warning, so
  the agent only saw it later in a `status`. `instances_launch`, `instances_close` and `instance_select` now carry it,
  `instances_launch` checks the version of the clients it just started before answering, and the warning explains why
  tools listed while the game was closed can be missing (that list is the plugin's, the live one is the module's).
- CI: the Linux build ran every compile at once and the runner killed it; it now runs 4 at a time.

### Upgrading

- Update the plugin (auto-update, or `claude plugin update gmod-mcp@gmod-mcp`), restart Claude Code, then let Claude
  update the module in the game (quit it first) when the warning asks for it.

## 0.3.2

From the field feedback of agents that ran up to 17 test clients in parallel, then checked in game on a Windows
client, a Windows dedicated server and a Linux dedicated server (also all three behind one bridge).

### Fixes

- **A plugin newer than the module in the game went unnoticed.** Claude Code updates the plugin (bridge, skill, a copy
  of the module), not the module the game loads. The mismatch was only in the connection instructions, and only when
  the game was already running then. The bridge now asks the game its version whenever it becomes reachable, and while
  they differ every tool result starts with a warning that names both versions and says what to do.
- **Console capture was empty on the x86-64 Linux dedicated server** (its libtier0 has no `SpewOutputFunc`): no
  `console_exec` output, no `console_wait`, no Lua errors. gmod-mcp now listens to tier0's logging system there.
- **On a dedicated server, Lua errors in code without a .lua file** (`lua_exec`, `CompileString`) were not caught from
  the console.
- **A game whose gmod-mcp config folder differs was refused by the coordinator in silence** (another token: HTTP 401)
  and stayed invisible. It now logs why and how to fix it, and `status` gives `coordinator_link`.
- **Some tool descriptions were wrong or left agents guessing**: `screenshot` claimed to capture the main menu,
  `lua_reload` claimed a client `include()` ignores edits (it reads the disk on the hosting machine). Every tool now
  says what it does and does not do, what it needs, each parameter's unit and default, the result's shape, its side
  effects, with an example; facts the code could not settle were checked in game.
- **A console line could still connect to a remote server.** The network rule split the line its own way and kept a
  quote open across a line break, so `echo "a` + line break + `connect 1.2.3.4` passed as one `echo` but ran as an
  `echo` and a `connect`. It now checks exactly the statements that run.
- **Some text broke a whole answer.** The runtime let UTF-16 surrogates, overlong 3-byte sequences and code points above
  U+10FFFF through, which the module's JSON parser refuses: the call failed with `bad_runtime_output`. They are escaped
  like any invalid byte. `mcpagent://config` no longer fails on a game path that is not valid UTF-8.
- **The bridge accepted bad arguments for its own tools.** `instances_launch {count: 0}` answered with no client, and an
  `lua_mount` that is not a string or an unknown `preset` were ignored and real clients started. Arguments are now checked
  against each tool's schema first, and the error names the argument.
- lua_mount refuses a folder inside the game folder (garrysmod itself or an installed addon): the engine already
  searches it.
- **Test clients started together could lose gmod-mcp.** The crash guard was one marker file shared by every game: a
  client that started while another was loading took that for a crash and skipped gmod-mcp, and a real crash blocked
  every later launch until someone deleted the file. Each process now has its own marker, checked by the module: a
  load in progress elsewhere is ignored, and a real crash skips gmod-mcp for exactly one launch.
- **Sub-agents closed each other's clients.** Sub-agents of one Claude Code session share one bridge, so
  `instances_close {all: true}` closed all their clients and `instance_select` redirected all their calls.
  `instances_launch` takes an `owner` label, `instances_close {owner}` closes only those, and the descriptions and the
  skill say not to use `all` or `instance_select` with sub-agents.
- **Clients in which gmod-mcp never loaded could only be killed by hand.** `instances_launch` names them
  (`silent_pids`) when it times out, and `instances_close {pids}` closes them.
- `convar_set` retries through the engine console when Lua is silently ignored (`volume_sfx`), and says which way
  worked.
- `lua_check`, `lua_exec_file` and `lua_job` find relative paths in the game folder too (`addons/x/lua`), and a miss
  lists every place tried.
- The text of `mcpagent_setup` gives the right plugin install commands.
- **Results were cut without warning.** `lua_exec` and `lua_job` replaced any string over 64 KiB, and tables deeper
  than 4 levels or longer than 200 entries, by a stub; a script that read the stub as data saw an empty list. Values
  now come back whole. `depth`, `limit` and `max_string` cut only when asked, and the result then says
  `truncated: <count>`. Only a value too big to send (over a million values or 64 MiB of strings) fails with `result_too_large`; the client
  realm's whole `_G` (4.5 MB of JSON) comes back whole.
- **Code loaded through `lua_exec` ran several times slower than real.** The LuaJIT compiler was turned off for the
  chunk and for every function it defined (hooks, timers), for their whole life, so the time budget could interrupt
  loops; performance measured through such functions was wrong. gmod-mcp no longer turns the compiler off, and there
  is no time limit by default: an infinite loop freezes the game, the call fails with `main_thread_timeout` after
  `timeout_s` (default 60 s), `status` shows `main_thread_stalled` and `game_terminate` ends it. `budget` (and
  `lua_job`'s `resume_limit_s`) are now optional and best effort. `jit` is obsolete.
- **`lua_job` scripts that read `args` got nil** (the arguments are in `job.args`): `args` is now a global of the
  script too.
- **`console_exec "a 1;b 1"` set `a` to `"1;b 1"`.** The whole line went to the first command. It is now split into
  statements on `;` and line breaks outside quotes, like the engine console does, and each one runs in turn
  (`statements` lists them).
- **A mistyped command answered "ok".** The engine only prints `Unknown command: x`; `console_exec` now reads that
  line and fails with `unknown_command`.
- **`console_exec` output mixed in gmod-mcp's own log lines** (`[mcpagent] initialize ...`): they are left out, and
  `regex` filters what remains (the console is shared, so other prints of the same frames can still appear).
- **Nothing said whether a convar set through `console_exec` took.** Every convar it sets or names is read back
  (`convars`: value, number), with a warning for archived ones (FCVAR_ARCHIVE): they land in the user's
  `cfg/config.cfg` and are shared by every instance.
- **The same convar value read `"0.0"` or `"0.000000"`**, so snapshot comparisons flagged false changes:
  `convar_get` also returns `number`.
- **Errors raised before a map reload were easy to miss.** Each Lua error now carries `map_load` (a number that grows
  with every map load) and `map`; `errors_since {since_map_load: true}` keeps only the current map's, including those
  raised while it loaded. The buffer itself survives map loads.
- **Read-only tools failed with `ambiguous_instance` as soon as two games ran**, even `map_list`, which is the same for
  all: `map_list` (like `status` and the wiki tools) now works without `instance`.
- **A call to an instance that had died gave a bare network error**, then `unknown_instance`. It now says
  `instance_gone` with the pid and whether the process exited (relaunch) or is still running (frozen:
  `game_terminate`).
- **`instances_list` said "not reachable" when no game ran, and did not show clients that never answered.** Through
  the bridge it now answers with an empty list and a note, lists the clients it launched that never answered
  (`launched_not_answering`, close them with `instances_close {pids}`), gives each client's `owner` label and filters
  on `owner`.
- **`instances_launch` timed out without saying which clients answered**: the error lists them (`answered`) next to
  `silent_pids`.

### New

- `lua_function_source`: tells whether a function running in the game is the code of its file on disk (bytecode
  compared with the file compiled again), and where it now starts in the file. For test results after an edit.
- `fields` on `lua_exec`, `lua_exec_file` and `lua_job`: only these keys of returned tables come back.
- `chunkname` on `lua_exec`, `lua_exec_file` and `lua_job`: the source name that `debug.getinfo` and tracebacks show,
  e.g. an addon-relative name for code that identifies its caller by file.
- `lua_job {async: true}` returns a job id at once; `lua_job_status` polls it (or lists every job) and returns the
  result once finished; `lua_job_cancel` stops it. A job started while another runs in the same realm reports it
  (`concurrent_jobs`).
- `lua_job {fresh_env: true}`: the script's globals stay in its own table instead of leaking into the next job.
- `lua_exec` results give `chunk_bytes`, `chunkname` and the realm's `generation` (it changes on every map load).
- **Per-instance Lua mount** (`lua_mount`, `instances_launch {lua_mount}`): one game process loads Lua from a folder
  of your choice (e.g. an addon's git worktree) before every addon, at every map load, so a branch can be tested in
  one test client without touching the shared `addons/` folder, the other clients or the user's game. Agents used to
  re-inject their files by hand after every map load, and tests silently ran on the old code when they forgot.
  Windows only for now.
  gmod-mcp's own Lua tools follow it: `lua_exec_file`, `lua_job {path}`, `lua_check`, `lua_reload` and
  `lua_function_source` find the folder's files first, in the engine's order, and name them like the engine
  (`@lua/...`). The guide resource and the server instructions explain it to agents ("Mounted Lua folder").
- `instances_list` gives each instance's version, uptime, fps, a stalled flag and its Lua error count.
- `console_wait {regex, count, timeout_s}`: blocks until that many console lines match (the end line of a test batch,
  for example), with progress, and returns them with a cursor for the next wait. Replaces hand-written polling loops.
- `status` gives `fps_max` (20 on a light test client: per-frame behaviour differs from a normal game) and
  `host_timescale`, and takes `fields` to return only some keys. `instances_launch` returns the preset's `fps_max`
  with a note.
- `instances_launch` documents what its presets change (the 20 fps cap hides per-frame cost; `-nosound` changes
  `SoundDuration` of compressed WAVs) and that clients share `data/` and cookies with the user's game.

### Upgrading

- Update the plugin: with auto-update on (`/plugin` → Marketplaces → gmod-mcp → Enable auto-update) it comes by itself;
  otherwise `claude plugin update gmod-mcp@gmod-mcp`. Then restart Claude Code.
- Then update the module in the game (quit it first): ask Claude to update gmod-mcp. Until then every tool result
  starts with the version warning (module 0.3.1, plugin 0.3.2).

### Tests

- Native unit tests without a game (`gmod-mcp-unittests`, `gmod-mcp-coretests`), and a stand-in game for the bridge
  tests, all in CI on Windows and Linux.
- Lua runtime tests without a game (`tests/lua/runtime_test.lua`, plain LuaJIT 2.1.0-beta3 like the game's, in CI on
  Linux): whole values, explicit cuts flagged, size guard, chunk names, the compiler left on for defined functions,
  explicit budgets, job arguments, fresh environments, concurrent and async jobs.
- No-game checks of the console helpers (statement splitting, unknown commands, own log lines), `console_wait`, error
  map-load tags, `status` fields, instance-independent tools and the dead-instance message; bridge checks of
  `instances_list` without a game, with silent clients and with an owner filter.

## 0.3.1

### Fixes

- **Setup skill, Windows**: the command that finds the module shipped with the plugin called `gmod-mcp-bridge`, which
  Git Bash resolves to the Linux build of the bridge (same folder, no extension), so it failed with "Exec format error".
  It now calls `gmod-mcp-bridge.exe` on Windows. Found by an end-to-end run of the published 0.3.0 plugin: install from
  the marketplace, module installed from the plugin, game started, tools through the bridge, `instances_launch`.

### Upgrading

- Update the plugin (`/plugin`, Marketplaces, update gmod-mcp, or wait for the auto-update) and restart Claude Code.
- Then update the module in the game (quit it first): ask Claude to update gmod-mcp. Until then the bridge reports a
  version mismatch (module 0.3.0, plugin 0.3.1); the module itself has no functional change.

## 0.3.0

### Highlights

- **Claude Code stays connected while the game is closed.** The plugin now starts `gmod-mcp-bridge`, a small stdio
  server, as the `gmod` MCP server. With the game closed, every tool is listed and answers that the game is not
  running; as soon as the game starts, the tools work, with no `/mcp` reconnect. The token never lands in Claude Code's
  settings. Several Claude Code sessions each get their own bridge.
- **Test clients on demand** (Windows): `instances_launch` starts 1 to 8 extra clients (small window, frame cap, map
  loaded through `map_load`), `instances_close` closes the ones this session started, `instance_select` sets the
  session's default instance. They close when the session ends.
- **One plugin, one zip per release**: skill, bridge and module for both platforms, pinned by SHA-256 in the
  marketplace. The skill installs the module shipped with the plugin.

### New tools and options

- `lua_reload`: runs an addon or gamemode file again from the disk in its realms. On the client, `include()` runs the
  copy the server sent at map load, so edits were silently ignored.
- `lua_check`: compiles a snippet, a file or a whole addon folder without running it; syntax errors with their line,
  unknown globals (typos, missing includes, wrong realm) and global assignments (a forgotten `local`).
- `jit: true` on `lua_exec` and `lua_job`: keeps the LuaJIT compiler on for performance measurements. By default it is
  off for the code and every function it defines, which made timings taken through hooks and timers several times
  slower than real.
- Invalid arguments now name the unknown and missing ones, suggest the closest accepted name (`command` → `cmd`) and
  list what the tool accepts. Syntax errors of `lua_exec` and `lua_job` carry their line.

### Fixes

- **Mouse grabbed by a background client**: a client that loaded a map while another application had the focus
  believed it had the focus and kept pulling the cursor to its window. The module now tells it the focus is elsewhere.
- **Linux: the module crashed the dedicated server on load** (its C++ exception handling called the game's own
  runtime). It now keeps its runtime private, and no start-up error can reach the game. Tested in a real Linux server.
- Paths returned to the agent use one separator style.

### MCP specification (2026-07-28)

Checked with the official conformance suite (`@modelcontextprotocol/conformance`); every applicable scenario passes, on
Windows and Linux. Fixed along the way: requests missing required `_meta` fields (-32602), header/body version mismatch
(-32020), `initialize` and `ping` removed in 2026-07-28 (404, -32601), local `Origin` headers accepted (others still
refused), strict `Mcp-Param-*` validation, Tasks methods without the Tasks capability (-32021). Protocol constants live in
one header, checked in CI against the official schema.

### Upgrading

- Install or update the plugin: `/plugin marketplace add ExtReMLapin/gmod-mcp` then `/plugin install gmod-mcp@gmod-mcp`
  (third-party marketplaces do not auto-update by default: enable it in `/plugin`, Marketplaces). Restart Claude Code.
  If you added the server by hand earlier (`claude mcp add ... gmod`), remove that entry.
- Update the module in the game (quit the game first): ask Claude to update gmod-mcp, or copy the two files from the
  release zip as before. The bridge warns when the module and the plugin versions differ.
- **Test clients and your resolution**: Garry's Mod saves the window size it starts with as its video setting. After an
  agent ran test clients, set your resolution back in the video options.
- Dedicated servers on Linux need the `x86-64` beta branch (the default branch has no 64-bit server).

### Release files

- `gmod-mcp-plugin.zip`: the Claude Code plugin (installed by `/plugin install`, not by hand).
- `gmod-mcp-win64.zip`, `gmod-mcp-linux64.zip`: the module to drop into the game or server folder, plus
  `gmod-mcp-bridge` for MCP clients other than Claude Code.
