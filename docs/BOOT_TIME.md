# Start-up time of a Windows dedicated test server

Measured 2026-12-21 on one machine (16 threads, Windows 11), server PatchVersion of that day, `gm_construct`, empty
`addons/`, gmod-mcp module 0.3.10, warm file cache unless said. Times are medians from process start (or tool call).
Other work was running on the machine part of the time.

## Where a start goes

`instances_launch {kind: "srcds"}` took **3.10 s**: the engine (1.95 s when started alone) and the bridge's own waits (see
"The safe gain").

| Step (engine) | Seconds after process start |
|---|---|
| Workshop initialised | 0.21 |
| Network open | 0.63 |
| Module loaded (BSP loaded, server Lua starts) | 1.32 |
| Gamemode `Initialize` | 1.53 |
| `InitPostEntity` | 1.85 |
| First frame | 1.93 |
| Registered and on its map | 1.95 |

The engine part is CPU all the way (2.0 CPU seconds, 1.2 of them in the kernel): file system work. A start opens about
2,100 files and fails about 24,000 look-ups, most of them under `garrysmod/workshop/`; one failed open costs about 15 us,
so about 0.4 s. It reads about 440 MB from the cache, the BSP and the VPK chunks first.

With a cold file cache (the server folder evicted before each start, 4 starts alternated with 4 warm ones) the engine
takes 2.45 s against 2.04 s.

## The safe gain: the bridge's own waits

Up to 0.3.10 the launch (`src/bridge/bridge.cpp`) asked for the instance list once a second, and a refused loopback connection takes the
whole 1 s connect timeout on Windows (which happened once before any server is started). `load_s` counts from the server's
spawn. The two waits hide each other: the shorter poll alone does not shorten the call.

| 8 launches each, alternated | `instances_launch` | `load_s` |
|---|---|---|
| 0.3.10 | 3.10 s | 3.02 s |
| Poll every 100 ms | 3.11 s | 2.17 s |
| Poll every 100 ms and 150 ms connect timeout (0.3.11, for the launch's own questions only) | **2.25 s** | 2.13 s |

## Where a `map_load` goes

0.6 to 1.0 s on a running server (one first load of `gm_flatgrass`: 1.7 s). Median of 9 loads, total 0.91 s:

| Step | Seconds |
|---|---|
| Unload and BSP load, until server Lua starts | 0.58 |
| Gamemode `Initialize` | +0.14 |
| `InitPostEntity` | +0.08 |
| First frame | +0.07 |
| The tool answers | +0.005 |

All of it is engine and gamemode work: the tool waits for events, there is nothing of ours to cut.

## A running server against a new one

A `map_load` (0.9 s) is cheaper than a new process (1.95 s, 2.25 s through the patched bridge). What it keeps, checked by
dirtying a server and reloading: engine convar values (`sv_gravity`) and files under `data/`. Lua state, hooks, timers,
scripted entities, network strings, entities and bots are new. So a pool is cheap for tests that restore the convars and
files they touch.

## Tried

Launch options, 6 alternated runs each (plain: 1.95 s). `-noworkshop` gives 1.86 s (CPU 2.01 to 1.88 s): a small gain, and
the same state as a plain start (probe of 66 values: convars, entities, hooks, navmesh, mounted games, addon, weapons,
sounds); it must stay off with `+host_workshop_collection`. No gain: `-nohltv` 1.96, `-nomaster -insecure -nodns` 1.99,
`-nopreload -nopreloadmodels -nopreloadsounds` 1.96, `-nosound` 1.92, `-nominidumps` 1.95.

## Several servers at once

4 servers started together are all ready after 2.3 to 2.4 s (3 runs; one alone in the same series: 1.85 s). Started 0.5 s
apart, the four take 3.5 s. So there is no point in staggering them.

## Linux (not pursued)

Valve's Linux libraries sleep to measure the CPU clock at start-up; the variable `CPU_MHZ=<MHz>` skips it (measured in WSL
only: 5.05 s to 1.21 s). Not measured on a native Linux server, and nothing in gmod-mcp sets it.
