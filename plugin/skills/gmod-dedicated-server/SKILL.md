---
name: gmod-dedicated-server
description: Use before running server-side (back-end) Garry's Mod tests, scenarios or measurements that need no game client (NextBots, AI, gamemode logic, entities, timers, hooks), before starting a GMod dedicated server (srcds, Steam app 4020), when instances_launch answers srcds_not_found, or before speeding up game time (never host_timescale, host_framerate or -sv_benchmark). A dedicated server in benchmark mode runs these tests 15-50x faster than a client, with the same results as real time.
---

# Garry's Mod dedicated server for fast server-side tests

A game client costs about 1.6 GB of memory and runs at real time. A dedicated server (srcds) costs about 300 MB and one
CPU core, and in **benchmark mode** it runs one engine tick per frame as fast as the CPU allows (measured 15x to 50x real
time) while the game logic sees exactly what it would see at real time. Use it for anything that runs in the **server
realm** only. Keep a client for what needs one: rendering, screenshots, the client realm, HUD, input, sound.

## Rules

- Ask the user before any download (SteamCMD, the server: several GB) and let them choose the folder.
- Test servers stay local: `instances_launch` starts them with `+sv_lan 1`, on loopback. Never open or forward ports,
  never connect a server to anything remote.
- Never speed up time with `host_timescale` or `host_framerate`, and never use `-sv_benchmark`: they give results that
  differ from real time (several ticks per frame share one frame's budgets: NextBots update less often per game second;
  `-sv_benchmark` makes the system clock false). Benchmark mode is the only way (issue #46 has the measurements).
- A human must not join a server in benchmark mode: the world runs many times too fast.

## 1. Start a server

```json
instances_launch {"kind": "srcds", "map": "gm_construct", "bench": true}
```

It looks for a server in this order: the folder it remembers (in the bridge's cache file, from an earlier launch or
`status`), the Steam library folders (app 4020), the usual SteamCMD places. `server_dir` names a folder explicitly (the
one holding `srcds_win64.exe`); after a successful launch it is remembered for every later session. `cheats` is on by
default (test servers only), so `ai_disable`, `sv_stressbots`, `ent_*` and other cheat commands work from Lua.

Other arguments: `count` (1-8 servers), `bots` (bots added once the map runs; `maxplayers` defaults to 2 or the number
of bots), `lua_mount` (your addon worktree: works on srcds too; the launch reloads the map once so the mount takes effect),
`launch_args` (extra options; the ones the bridge sets itself, such as `-ip`, `-port`, `+map`, `+maxplayers`,
`+sv_cheats`, `-console` or `-mcp_bench`, are refused: use the arguments instead), `keep`, `owner`, `timeout_s`.

The answer gives the instance id (`srcds-<pid>`): pass it as `instance` to every tool. Close it with
`instances_close {pids}` when done (or `owner`).

A server that stays silent long after its siblings are ready is terminated and started again once inside the same call
(`replaced` in the answer: old and new pid). Several servers, or several jobs, need no polling loop: `lua_jobs_wait
{jobs: [{instance, id}], mode: "any"|"all"}` waits for all of them in one call.

A server that never answers (error `timeout`; the ready ones are listed in `instances` and usable): the server has no console log by default; relaunch with
`launch_args: ["-condebug"]` and read `garrysmod/console.log` in its folder. With a module older than 0.3.11, a server
closed while it was starting made the next one start without gmod-mcp (it then never answers): update the module.

`instances_launch {kind: "srcds"}` starts Windows servers only for now (`unsupported` elsewhere); for a Linux server see
"Linux server in WSL" below.

If the module in the server folder is missing or older than the plugin, the answer says so: run
`gmod-mcp-bridge.exe --update-modules` (it updates the game and the servers at once), or install it as the `gmod-mcp`
skill says (section 3, into `<server folder>/garrysmod/...`).

**Keep the server on the game's version.** Steam updates the user's game by itself; a server installed with SteamCMD
never updates by itself. The launch result compares both (`PatchVersion` of each `garrysmod/steam.inf`) and says
`server_outdated: true` (and `versions.verdict: "server_older"`; `versions` is left out when both are the same) with the command in `update_command` when the server is
behind. Tests on an older server than the game are
not valid: ask the user, then run the command it gives (the same `app_update 4020 -beta x86-64 validate` as the
install, in the same folder; SteamCMD updates itself when it starts). Check it at least once per testing session.

**Linux server in WSL: about twice as fast.** On Windows with WSL 2, the Linux build of the server runs benchmark-mode
tests about 2x faster than the Windows build on the same machine (measured 2026-12-11, both servers at the same time,
gm_construct, no player: median 361x real time in WSL against 175x on Windows; the Windows server still pauses about a
fifth of each frame, and each frame costs more). Prefer it when `wsl --status` shows a distribution and the tests are
long:

- Install inside the distribution with the Linux SteamCMD, same command and branch (`+app_update 4020 -beta x86-64
  validate`); copy the Linux module (`gmsv_mcpagent_linux64.dll`) into `garrysmod/lua/bin/`.
- Launch inside WSL: `./srcds_run_x64 -console -mcp -mcp_bench -mcpport <port> +sv_lan 1 +maxplayers 2 +map <map>`.
  Keep stdin open (for example `sleep <seconds> | ./srcds_run_x64 ...`), or the console reads end-of-file and quits.
- The module answers only on 127.0.0.1 inside WSL: from Windows the port does not answer today. An MCP client that runs
  inside WSL (Claude Code with the Linux plugin) drives it normally: the Linux bridge finds the running server by itself
  (checked 2026-12-11: `instances_list`, `status`, `lua_exec`, `lua_job {clock: "game"}`, `errors_since`). From Windows,
  call it from inside WSL with a small script (token in `$XDG_CONFIG_HOME/gmod-mcp/token`, or `~/.config/gmod-mcp/token`).
- Stop only your own server (by its port in the command line) and keep the server on the game's version, as above.

## 2. No server installed (`srcds_not_found`)

The error lists the places searched. Ask the user once, with the size (several GB) and the folder they want:

1. SteamCMD: if it is not installed (the error names where it looked), ask to download it from Valve:
   https://developer.valvesoftware.com/wiki/SteamCMD (Windows: unzip `steamcmd.zip` into a folder of its own).
2. The server, 64-bit branch (the module is 64-bit):

   ```bash
   steamcmd +force_install_dir "<server folder>" +login anonymous +app_update 4020 -beta x86-64 validate +quit
   ```

3. Launch once with `server_dir: "<server folder>"`: the place is remembered from then on.

This is a separate install: never change the branch of the user's own game, and never install into the game's folder.

## 3. Benchmark mode

- `bench: true` at launch (the `-mcp_bench` option), or at any time in the server realm:
  `lua_exec {"realm": "server", "code": "return mcpagent.bench_mode(true)"}` (`false` turns it off).
- The module checks the engine code before it calls it, checks the effect after, and refuses with a reason when a game
  update changed what it expects: `status` shows `bench_mode` (`supported`, `on`, `reason`) and the server realm's
  `bench_check` (`ticks_per_frame`, `speed`; `busy: true` means the CPU is the limit, the mode is still on).
- The engine turns `sv_stressbots` on with the mode; the module sets it back to 0 (bot snapshots cost CPU and change
  tests). `{keep_stressbots: true}` keeps it.
- Without a player the server hibernates and stops running Lua: the mode sets `sv_hibernate_think 1`.
- At full speed a server uses one core. After 30 s without a tool call or a `lua_job` it **rests** at normal speed (a few %
  of a core) and goes back to full speed by itself for the next call. `status.bench_mode.resting` says so, and
  `instances_list` gives `idle_s`. So code left running on its own (a fight started by `lua_exec`, a timer) slows to real
  time after 30 s: run it in a `lua_job`, or `mcpagent.bench_mode(true, {idle_s = 0})` (or `-mcp_bench_idle 0` in
  `launch_args`) to never rest. Close the servers you no longer need: a resting server still holds its memory.

## 4. Write tests that are valid at any speed

In benchmark mode `CurTime()`, timers and every game system run many times faster than real time; `SysTime()` and
`RealTime()` do not. A test written in real seconds looks at the world at the wrong moment.

- Run jobs with `lua_job {"clock": "game"}`: `job:sleep`, `job:elapsed`, `job:wait`'s timeout and `job:dt` then count
  game seconds, so a job written for real time works unchanged. Or use `job:sleep_game(s)`, `job:game_elapsed()`,
  `job:ticks(n)` explicitly. `lua_job_status` reports `game_elapsed_s` next to `elapsed_s` when they differ (`ticks` with `verbose: true`).
- In your own code, measure game durations with `CurTime()` differences or `engine.TickCount()`, never `SysTime()`.
  Keep real time only for what is about real time (CPU cost, a guard against a hung server).
- Read back every convar you set (`convar_get`), and check `errors_since`: a command the engine refused (a cheat command
  without `sv_cheats`, an unknown command) shows there, not in the result of the call that sent it.
- Sounds do not follow the game clock, and network timeouts stay in real time.

## 5. Several servers at once

Launch them in one call (`count`) or several: dedicated servers have no GPU, so the launch / map-load queue that
protects game clients (FP7137) does not hold them. Each uses about one core: keep the number of servers at or below the
number of free cores, and lower than that while the user works on the machine.
