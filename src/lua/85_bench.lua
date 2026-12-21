-- Dedicated server benchmark mode (issue #46, src/benchmode.h): the server runs one tick per frame as fast as the CPU allows.
-- Server realm of a dedicated server only. Public API: mcpagent.bench_mode(on [, {keep_stressbots = true, idle_s = 30}]) -> result table.
-- The native side checks the engine code before calling it; this side then checks the effect over CHECK_FRAMES frames and
-- turns the mode off (for the rest of the process) when the engine does not run one tick per frame faster than real time.
local A = __mcpagent
local native = A.native
if A.realm ~= "server" or not native.bench_mode then return end
local J = A.json

local CHECK_FRAMES = 66
local TIMER = "mcpagent_bench_check"

A.bench_last_check = A.bench_last_check  -- survives nothing: a new Lua state (map change) checks again when the mode is set again

-- Pure: the verdict of a speed check. frames/ticks counted over the check, real/game seconds elapsed, cpu = CPU seconds the main
-- thread used meanwhile (nil when unknown). With the mode on, the engine never waits for real time: game time runs faster than
-- real time, unless every frame takes a tick of real time or more (a busy CPU: the main thread then works all the time, so
-- cpu/real is high). Game time at about real time with an idle main thread means the frame limiter still waits: refused.
function A.bench_verdict(frames, ticks, real, game, cpu)
	if frames <= 0 or real <= 0 then return { ok = false, reason = "no frame ran during the check" } end
	local tpf, speed = ticks / frames, game / real
	local v = { ticks_per_frame = tpf, speed = speed, frames = frames, cpu_load = cpu and cpu / real or nil }
	if math.abs(ticks - frames) > math.max(2, frames * 0.05) then
		v.ok, v.reason = false, string.format("the engine ran %.2f ticks per frame (expected 1)", tpf)
	elseif speed >= 1.2 then
		v.ok = true
	elseif cpu and cpu / real >= 0.6 then
		v.ok, v.busy = true, true  -- the CPU is the limit: no speed-up to see, the mode is still on
	else
		v.ok, v.reason = false, string.format("game time ran %.2fx real time while the main thread was idle %d%% of the time: the frame limiter still waits",
			speed, math.floor(100 - 100 * (cpu or 0) / real + 0.5))
	end
	return v
end

local function start_check()
	timer.Remove(TIMER)
	local f0, t0, c0, k0, u0 = native.frames(), SysTime(), CurTime(), engine.TickCount(), native.thread_cpu()
	A.bench_last_check = { pending = true }
	-- A temporary timer, removed after the check (no lasting hook).
	timer.Create(TIMER, 0, 0, function()
		local frames = native.frames() - f0
		if frames < CHECK_FRAMES then return end
		timer.Remove(TIMER)
		local u1 = native.thread_cpu()
		local v = A.bench_verdict(frames, engine.TickCount() - k0, SysTime() - t0, CurTime() - c0, (u0 >= 0 and u1 >= 0) and u1 - u0 or nil)
		A.bench_last_check = v
		if not v.ok then
			native.bench_refuse("speed check failed: " .. v.reason)
			MsgN("[mcpagent] benchmark mode turned off: " .. v.reason)
		end
	end)
end

function mcpagent.bench_mode(on, opts)
	opts = type(opts) == "table" and opts or {}
	-- Issue #49: opts.idle_s = seconds without a tool call or lua_job before the server rests at normal speed (0 = never).
	local rest = tonumber(opts.idle_s)
	if opts.idle_s ~= nil and not (rest and rest >= 0 and rest < math.huge) then
		return { ok = false, error = "invalid_params", reason = "idle_s: seconds, 0 (never rests) or more" }
	end
	local ok, r = pcall(J.decode, native.bench_mode(on and true or false, opts.keep_stressbots == true, rest or -1))
	if not ok or type(r) ~= "table" then return { ok = false, error = "internal", reason = "unreadable answer from the module" } end
	if r.ok and on then
		-- Without a client the server hibernates and stops running Lua (and the check): keep it awake.
		local hib = A.convar("sv_hibernate_think")  -- never the cached GetConVar (10_core.lua)
		if hib and hib:GetFloat() == 0 then
			RunConsoleCommand("sv_hibernate_think", "1")
			r.hibernate_think_set = true
		end
		start_check()
		r.checking_frames = CHECK_FRAMES
		r.note = "check status: bench_mode.check (one tick per frame, game time faster than real time); timers and CurTime run faster, SysTime/RealTime do not"
	elseif r.ok then
		timer.Remove(TIMER)
		A.bench_last_check = nil
	end
	return r
end

function A.bench_status()
	return { check = A.bench_last_check }
end

-- -mcp_bench on the command line: on as soon as the server runtime is up (again in each new Lua state: the engine flag persists,
-- the check runs again).
if native.bench_requested then
	timer.Simple(0, function()
		local r = mcpagent.bench_mode(true)
		if not r.ok then MsgN("[mcpagent] -mcp_bench: benchmark mode unavailable: " .. tostring(r.reason)) end
	end)
end
