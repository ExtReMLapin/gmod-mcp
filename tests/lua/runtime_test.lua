-- Runtime tests without the game: loads the embedded runtime chunks into plain LuaJIT with a few GMod stubs and checks
-- the serializer, lua_exec and lua_job handlers. Run: luajit tests/lua/runtime_test.lua src/lua
local dir = arg[1] or "src/lua"

-- GMod stubs (only what the tested handlers touch).
SysTime = os.clock
CurTime = os.clock
MENU_DLL, SERVER, CLIENT = nil, true, nil
-- Like GMod: with handleError false, a syntax error is returned as a string instead of a function.
function CompileString(code, chunk, handle)
	local f, e = loadstring(code, chunk)
	if f then return f end
	if handle == false then return e end
	error(e)
end
util = {}
Vector = function(x, y, z) return { x = x, y = y, z = z } end
Angle = function(p, y, r) return { p = p, y = y, r = r } end
IsColor = function() return false end

__mcpagent = {}
__mcpagent_native = { realm = "server", mode = "client", version = "test", generation = 7 }
-- Convars: GetConVar (GMod's cached wrapper) must never be used by the runtime: in the menu state its cache keeps a
-- ConVar whose engine object an addon re-creates at every map load, and the next call crashed the game (0.3.2).
bit = bit or { band = function(a, b) return 0 end }
local fake_cv = { GetFlags = function() return 0 end, GetName = function() return "x" end, GetHelpText = function() return "" end,
	GetDefault = function() return "0" end, GetString = function() return "1" end, GetFloat = function() return 1 end }
fake_cv.__index = fake_cv
function ConVarExists(n) return true end
function GetConVar(n) error("cached GetConVar used (crash risk)") end
function GetConVar_Internal(n) return setmetatable({}, fake_cv) end
function RunConsoleCommand() end
game = game or { ConsoleCommand = function() end }
for _, name in ipairs({ "00_json.lua", "10_core.lua", "20_lua.lua", "22_check.lua", "25_jobs.lua", "30_session.lua", "50_tests.lua" }) do
	local f = assert(loadfile(dir .. "/" .. name))
	f()
end
local A = __mcpagent
local H = A.handlers
local J = A.json

local fails, passes = 0, 0
local function check(cond, what)
	if cond then passes = passes + 1 else fails = fails + 1 print("FAIL " .. what) end
end
-- Issue #20: the runtime keeps no data/ overlay and replaces none of the game's file.* functions (a test client's data/ is the real one).
check(A.data_overlay == nil and rawget(_G, "__mcpagent_data_overlay_state") == nil and rawget(_G, "__mcpagent_data_cfg") == nil, "no data overlay in the runtime")
local function call(tool, args)
	return J.decode(A.dispatch(J.encode({ tool = tool, args = args })))
end

-- lua_exec: plain values, no cut.
local r = call("lua_exec", { code = "return 1, 'a', { x = 2 }" })
check(r.ok and r.result.n == 3 and r.result.truncated == nil, "plain values are not flagged")
check(r.result.generation == 7 and r.result.chunk_bytes == 24 and r.result.budget_s == nil,
	"exec reports generation and size; no budget by default")

-- A1: nothing is cut by default (SW2: a 150 KB string came back as a stub and gave 340 false findings).
r = call("lua_exec", { code = "return string.rep('x', 200000)" })
check(r.ok and r.result.truncated == nil and #r.result.values[1] == 200000, "long string returned whole")
r = call("lua_exec", { code = "return {{{{{{{{{{1}}}}}}}}}}" })
check(r.ok and r.result.truncated == nil and r.result.values[1][1][1][1][1][1][1][1][1][1][1] == 1, "deep table returned whole")
r = call("lua_exec", { code = "local t = {} for i = 1, 5000 do t[i] = i; t[-i] = i end return t" })
check(r.ok and r.result.truncated == nil, "big table returned whole")
-- Limits asked for explicitly still cut, and say so at the top level.
r = call("lua_exec", { code = "return string.rep('x', 70000)", max_string = 100 })
check(r.ok and r.result.truncated == 1 and r.result.truncated_note ~= nil and r.result.values[1].length == 70000,
	"explicit max_string cuts and flags")
r = call("lua_exec", { code = "return {{{{1}}}}", depth = 2 })
check(r.ok and r.result.truncated == 1, "explicit depth cuts and flags")
r = call("lua_exec", { code = "local t = {} for i = 1, 300 do t[i] = i end return t", limit = 10 })
check(r.ok and r.result.truncated == 1, "explicit limit cuts and flags")
-- The only guard: a value too big to send (e.g. return _G with everything it reaches) fails loudly, fast.
local t0 = os.clock()
r = call("lua_exec", { code = "local t = {} for i = 1, 3000000 do t[i] = i end return t", budget = 30 })
check(not r.ok and r.error.code == "result_too_large" and r.error.message:find("fields", 1, true), "huge result: explicit error")
check(os.clock() - t0 < 10, "huge result: the guard stops early")
-- Cycles are still fine.
r = call("lua_exec", { code = "local t = {} t.self = t return t" })
check(r.ok and r.result.values[1].self.__type == "cycle", "cycle")

-- chunkname.
r = call("lua_exec", { code = "return debug.getinfo(1, 'S').short_src", chunkname = "@addons/pba/lua/pba/x.lua" })
check(r.ok and r.result.values[1] == "addons/pba/lua/pba/x.lua", "chunkname is the source")

-- A4: no budget and no JIT cut by default (an infinite loop freezes the game: the caller notices through its timeout and
-- status). A budget asked for explicitly is best effort: it stops a loop at the chunk's top level and a loop that
-- calls compiled code, not a loop inside a compiled function.
local function spin(n) local s = 0 for i = 1, n do s = s + i % 7 end return s end
for _ = 1, 50 do spin(100000) end
__spin = spin
t0 = os.clock()
r = call("lua_exec", { code = "local x = 0 while true do x = x + 1 end", budget = 0.3 })
check(not r.ok and r.error.code == "budget_exceeded" and os.clock() - t0 < 5, "explicit budget: infinite top-level loop stopped")
r = call("lua_exec", { code = "while true do __spin(100000) end", budget = 0.3 })
check(not r.ok and r.error.code == "budget_exceeded", "loop over compiled code stopped")
-- ...but the functions it defines run compiled, as fast as the addon's own (P2: 44 ms vs 16.7 ms).
call("lua_exec", { code = "function __fast(n) local s = 0 for i = 1, n do s = s + i % 7 end return s end" })
local function plain(n) local s = 0 for i = 1, n do s = s + i % 7 end return s end
local function best(f)
	local b = math.huge
	for _ = 1, 3 do
		local t = os.clock()
		for _ = 1, 10 do f(2000000) end
		b = math.min(b, os.clock() - t)
	end
	return b
end
best(__fast) best(plain)
local ratio = best(__fast) / best(plain)
check(ratio < 1.4, string.format("functions defined by lua_exec run compiled (ratio %.2f)", ratio))
-- With an explicit budget too, the functions the chunk defines run compiled (only its own body is interpreted).
call("lua_exec", { code = "function __fast2(n) local s = 0 for i = 1, n do s = s + i % 7 end return s end", budget = 5 })
best(__fast2)
ratio = best(__fast2) / best(plain)
check(ratio < 1.4, string.format("explicit budget: defined functions still compiled (ratio %.2f)", ratio))
-- Timing measured inside the call itself runs compiled too.
r = call("lua_exec", { code = [[local t = os.clock() for _ = 1, 10 do __fast(2000000) end
	local s = 0 for i = 1, 20000000 do s = s + i % 7 end return os.clock() - t]] })
local inside = r.ok and r.result.values[1]
local t1 = os.clock() for _ = 1, 10 do plain(2000000) end local s0 = 0 for i = 1, 20000000 do s0 = s0 + i % 7 end
local outside = os.clock() - t1
check(inside and inside / outside < 1.4, string.format("code timed inside lua_exec runs compiled (ratio %.2f)", inside and inside / outside or -1))
-- jit: true (old parameter) is still accepted.
r = call("lua_exec", { code = "return 1", jit = true })
check(r.ok, "jit: true still accepted")

-- run_budget keeps its old signature (tests pass extra arguments).
local ok, res = A.run_budget(function(a, b) return a + b end, 1, 2, 3)
check(ok and res[1] == 5, "run_budget passes extra arguments")

-- lua_job: global args, fresh_env, concurrent jobs, truncation.
local function run_job(args)
	local st = call("job_start", args)
	if not st.ok then return st end
	for _ = 1, 1000 do
		H.job_tick()
		local p = call("job_poll", { id = st.result.id, peek = true })
		if p.ok and p.result.state ~= "running" then break end
	end
	local out = call("job_poll", { id = st.result.id })
	out.start = st.result
	return out
end
r = run_job({ code = "return args.n * 2, job.args.n", args = { n = 21 } })
check(r.ok and r.result.state == "done" and r.result.values[1] == 42 and r.result.values[2] == 21, "job sees global args")
check(r.start.generation == 7, "job_start reports the generation")

run_job({ code = "LEAK_A = 1 return true" })
check(rawget(_G, "LEAK_A") == 1, "default env writes globals")
run_job({ code = "LEAK_B = 1 return true", fresh_env = true })
check(rawget(_G, "LEAK_B") == nil, "fresh_env keeps globals local")
r = run_job({ code = "return LEAK_A, type(hook), print ~= nil", fresh_env = true })
check(r.ok and r.result.values[1] == 1 and r.result.values[3] == true, "fresh_env still reads _G")

r = run_job({ code = "return string.rep('y', 200000)" })
check(r.ok and r.result.truncated == nil and #r.result.values[1] == 200000, "job values returned whole")
r = run_job({ code = "return string.rep('y', 70000)", max_string = 100 })
check(r.ok and r.result.truncated == 1, "job explicit max_string flags the cut")
r = run_job({ code = "job:report(string.rep('z', 100000)) return 1" })
check(r.ok and #r.result.reports[1] == 100000, "job reports returned whole")
-- A runaway loop in a job (no job:step) is stopped by an explicit resume_limit_s.
r = run_job({ code = "local x = 0 while true do x = x + 1 end", resume_limit_s = 0.3 })
check(r.ok and r.result.state == "failed", "runaway job stopped")
-- Functions a job defines run compiled.
run_job({ code = "function __jfast(n) local s = 0 for i = 1, n do s = s + i % 7 end return s end return 1" })
best(__jfast)
ratio = best(__jfast) / best(plain)
check(ratio < 1.4, string.format("functions defined by a job run compiled (ratio %.2f)", ratio))

-- Two jobs at once: the second start says the first is running.
local s1 = call("job_start", { code = "job:sleep(10) return 1", chunkname = "=first" })
local s2 = call("job_start", { code = "return 2" })
check(s2.ok and type(s2.result.other_jobs) == "table" and s2.result.other_jobs[1].id == s1.result.id, "concurrent job reported")
local l = call("job_list", {})
check(l.ok and #l.result.jobs >= 2, "job_list lists jobs")
call("job_cancel", { id = s1.result.id })
H.job_tick()
local p = call("job_poll", { id = s1.result.id })
check(p.ok and p.result.state == "cancelled", "cancel stops a sleeping job")

-- Async jobs are kept longer when nobody collects them.
local s3 = call("job_start", { code = "return 3", async = true })
H.job_tick()
A.jobs[s3.result.id].finished = SysTime() - 1000
H.job_tick()
check(A.jobs[s3.result.id] ~= nil, "async result kept after 300 s")

-- Issue #31: job:dt() is the real time between two resumes (FrameTime() on the server is the tick step).
do
	local real = SysTime
	local t = 1000
	SysTime = function() return t end
	local st = call("job_start", { code = "local a = job:dt() job:yield() local b = job:dt() job:yield() local c = job:dt() job:sleep(2) return a, b, c, job:dt()" })
	t = 1000.5 H.job_tick()   -- first resume: 0.5 s after the start
	t = 1000.52 H.job_tick()  -- one frame later
	t = 1000.55 H.job_tick()
	t = 1003 H.job_tick()     -- after a 2 s sleep
	local out = call("job_poll", { id = st.result.id })
	SysTime = real
	local v = out.ok and out.result.values or {}
	check(out.ok and out.result.state == "done", "Issue #31: dt job finished")
	check(math.abs((v[1] or 0) - 0.5) < 1e-6 and math.abs((v[2] or 0) - 0.02) < 1e-6 and math.abs((v[3] or 0) - 0.03) < 1e-6,
		"Issue #31: job:dt() is the time since the previous resume")
	check(math.abs((v[4] or 0) - 2.45) < 1e-6, "Issue #31: job:dt() after a sleep is the whole interval")
end

-- Issue #46: on a server that runs faster than real time (benchmark mode), job:sleep / job:elapsed / job:wait / job:dt count
-- REAL seconds (SysTime) while the game runs 15-50x faster. The game-clock helpers (job:sleep_game, job:game_elapsed, job:ticks,
-- job:wait {game = true}) and `clock: "game"` count CurTime() instead. The clocks are driven by hand here: `sys` is the real
-- clock, `cur` the game clock, `tick` the engine tick counter.
do
	local real_sys, real_cur, real_engine = SysTime, CurTime, engine
	local sys, cur, tick = 1000, 50, 0
	SysTime = function() return sys end
	CurTime = function() return cur end
	engine = { TickCount = function() return tick end }
	local function advance(real_s, game_s, ticks)
		sys, cur, tick = sys + real_s, cur + game_s, tick + (ticks or 0)
		H.job_tick()
	end
	local function state(id) return call("job_poll", { id = id, peek = true }).result.state end

	-- job:sleep_game(s) resumes once CurTime() advanced s, however much real time passed.
	local st = call("job_start", { code = "job:sleep_game(2) return 'woke'" })
	advance(0.1, 0.0)  -- first resume: starts the sleep
	advance(100, 1.0)  -- 100 real seconds, 1 game second
	check(state(st.result.id) == "running", "Issue #46: sleep_game(2) still sleeps after 100 real s and 1 game s")
	advance(0.01, 1.5)
	check(state(st.result.id) == "done", "Issue #46: sleep_game(2) wakes once the game clock advanced 2 s")

	-- job:game_elapsed() is CurTime() since the job started.
	st = call("job_start", { code = "job:sleep_game(3) return job:game_elapsed(), job:elapsed()" })
	advance(0.1, 0.0) advance(1, 3.5)
	local out = call("job_poll", { id = st.result.id })
	check(out.ok and out.result.state == "done" and math.abs(out.result.values[1] - 3.5) < 1e-6, "Issue #46: job:game_elapsed() counts CurTime")
	check(out.ok and math.abs(out.result.values[2] - 1.1) < 1e-6, "Issue #46: job:elapsed() still counts real seconds by default")
	check(out.ok and math.abs(out.result.game_elapsed_s - 3.5) < 1e-6 and out.result.ticks == 0,
		"Issue #46: the result reports game_elapsed_s and ticks next to elapsed_s")

	-- job:ticks(n) resumes after n engine ticks.
	st = call("job_start", { code = "job:ticks(5) return 'ticked'" })
	advance(0.1, 0.1, 0)
	advance(0.1, 0.1, 4)
	check(state(st.result.id) == "running", "Issue #46: ticks(5) waits after 4 ticks")
	advance(0.1, 0.1, 1)
	out = call("job_poll", { id = st.result.id })
	check(out.ok and out.result.state == "done" and out.result.ticks == 5, "Issue #46: ticks(5) resumes after 5 engine ticks, and the result counts them")

	-- job:wait(cond, timeout, {game = true}): the timeout is in game seconds.
	st = call("job_start", { code = "return job:wait(function() return false end, 2, { game = true })" })
	advance(0.1, 0.0)
	advance(100, 1.0)
	check(state(st.result.id) == "running", "Issue #46: wait {game = true} does not time out after 100 real s (1 game s)")
	advance(0.1, 1.5)
	out = call("job_poll", { id = st.result.id })
	check(out.ok and out.result.state == "done" and out.result.values[1] == false, "Issue #46: wait {game = true} times out after 2 game seconds")
	-- Without the option the timeout stays real.
	st = call("job_start", { code = "return job:wait(function() return false end, 2)" })
	advance(0.1, 0.0)
	advance(100, 0.0)
	out = call("job_poll", { id = st.result.id })
	check(out.ok and out.result.state == "done" and out.result.values[1] == false, "Issue #46: wait without {game = true} times out in real seconds")

	-- clock = "game": the plain helpers use the game clock; the job's CPU guard stays real.
	st = call("job_start", { code = "local d = job:dt() job:sleep(2) return job:elapsed(), job:dt(), job:wait(function() return false end, 1)", clock = "game" })
	check(st.ok, "Issue #46: clock \"game\" accepted")
	advance(0.1, 0.5)
	advance(100, 1.0)
	check(state(st.result.id) == "running", "Issue #46: clock game: job:sleep(2) counts game seconds")
	advance(0.1, 1.5)  -- game elapsed since the start: 3.0; the sleep ended; the dt of this resume is 2.5 game s
	advance(100, 0.4)
	check(state(st.result.id) == "running", "Issue #46: clock game: job:wait timeout counts game seconds")
	advance(0.1, 0.7)
	out = call("job_poll", { id = st.result.id })
	local v = out.ok and out.result.values or {}
	check(out.ok and out.result.state == "done" and math.abs(v[1] - 3.0) < 1e-6 and math.abs(v[2] - 2.5) < 1e-6 and v[3] == false,
		"Issue #46: clock game: job:elapsed() and job:dt() count CurTime (" .. tostring(v[1]) .. ", " .. tostring(v[2]) .. ")")
	-- A job at clock "real" is unchanged: 100 real seconds end a 2 s job:sleep.
	st = call("job_start", { code = "job:sleep(2) return 'real'" })
	advance(0.1, 0.0) advance(100, 0.0)
	check(state(st.result.id) == "done", "Issue #46: default clock stays real (job:sleep(2) ends after 100 real s)")
	-- A running job reports both clocks in its status.
	st = call("job_start", { code = "job:sleep_game(1000) return 1" })
	advance(0.1, 0.0) advance(7, 3, 12)
	out = call("job_poll", { id = st.result.id })
	check(out.ok and out.result.state == "running" and math.abs(out.result.game_elapsed_s - 3.0) < 1e-6 and out.result.ticks == 12
		and math.abs(out.result.elapsed_s - 7.1) < 1e-6, "Issue #46: lua_job_status of a running job reports elapsed_s, game_elapsed_s and ticks")
	local l = call("job_list", {})
	local seen = false
	for _, j in ipairs(l.result.jobs) do if j.id == st.result.id then seen = j.game_elapsed_s ~= nil end end
	check(seen, "Issue #46: job_list reports game_elapsed_s")
	call("job_cancel", { id = st.result.id }) H.job_tick() call("job_poll", { id = st.result.id })
	-- clock = "game" with a resume limit: the limit is still real CPU time (a runaway loop is stopped).
	SysTime, CurTime = real_sys, real_cur
	r = run_job({ code = "local x = 0 while true do x = x + 1 end", resume_limit_s = 0.3, clock = "game" })
	check(r.ok and r.result.state == "failed", "Issue #46: resume_limit_s stays in real time under clock game")
	SysTime, CurTime = function() return sys end, function() return cur end

	-- Errors: a bad clock, and no game clock in the menu realm.
	local e = call("job_start", { code = "return 1", clock = "fast" })
	check(not e.ok and e.error.code == "invalid_params", "Issue #46: an unknown clock is invalid_params")
	local saved_realm = A.realm
	A.realm = "menu"
	e = call("job_start", { code = "return 1", clock = "game" })
	check(not e.ok and e.error.code == "invalid_params" and e.error.message:find("menu", 1, true), "Issue #46: clock game is refused in the menu realm")
	st = call("job_start", { code = "job:sleep_game(1)" })
	advance(0.1, 0.1)
	out = call("job_poll", { id = st.result.id })
	check(out.ok and out.result.state == "failed" and out.result.error.code == "invalid_params", "Issue #46: job:sleep_game fails with invalid_params in the menu realm")
	st = call("job_start", { code = "return 1" })
	advance(0.1, 0.1)
	out = call("job_poll", { id = st.result.id })
	check(out.ok and out.result.game_elapsed_s == nil and out.result.ticks == nil, "Issue #46: the menu realm reports no game clock")
	A.realm = saved_realm
	SysTime, CurTime, engine = real_sys, real_cur, real_engine
end

-- Issue #30 / #13 item 2 / #18 item 5: job:call(realm, code, opts) runs a chunk in another realm of the same instance and
-- hands its values back. The module does the crossing (native.call_realm, same main thread); here it is a stub.
do
	local native = A.native
	local calls = {}
	local answers = {}
	native.call_realm = function(realm, code, opts_json)
		calls[#calls + 1] = { realm = realm, code = code, opts = J.decode(opts_json) }
		local a = table.remove(answers, 1) or { ok = true, result = { values = J.array({}), n = 0, output = "" } }
		return J.encode(a)
	end
	local function run(code, ans)
		calls, answers = {}, ans or {}
		return run_job({ code = code })
	end
	local r = run("return job:call('client', 'return 1, nil, \"a\", LocalPlayer():Health()')",
		{ { ok = true, result = { values = J.array({ 1, J.null, "a", 100 }), n = 4, output = "" } } })
	check(r.ok and r.result.state == "done" and r.result.n == 4 and r.result.values[1] == 1 and r.result.values[3] == "a" and r.result.values[4] == 100,
		"Issue #30: job:call returns the values of the chunk")
	check(#calls == 1 and calls[1].realm == "client" and calls[1].code:find("LocalPlayer", 1, true), "Issue #30: job:call sends realm and code")
	check(calls[1] and calls[1].opts.budget == 10, "Issue #30: job:call has a default budget")
	run("return job:call('menu', 'return 1', { budget = 2, depth = 3 })")
	check(calls[1] and calls[1].opts.budget == 2 and calls[1].opts.depth == 3, "Issue #30: job:call passes budget and depth")
	-- Output printed by the other realm lands in the job's output, prefixed with the realm.
	r = run("job:call('client', 'print(1)') return true",
		{ { ok = true, result = { values = J.array({}), n = 0, output = "hello" .. string.char(10) } } })
	check(r.ok and r.result.output:find("[client] hello", 1, true), "Issue #30: output of the other realm is kept, prefixed")
	-- A failure comes back as a structured error the job can catch (a realm that does not exist yet, a Lua error there).
	r = run("local ok, e = pcall(job.call, job, 'client', 'x') return ok, e.code, e.message",
		{ { ok = false, error = { code = "realm_unavailable", message = "realm client unavailable" } } })
	check(r.ok and r.result.values[1] == false and r.result.values[2] == "realm_unavailable" and r.result.values[3]:find("client", 1, true),
		"Issue #30: job:call raises a catchable error with the code")
	r = run("job:call('client', 'error(1)') return 1",
		{ { ok = false, error = { code = "lua_error", message = "boom", details = { traceback = "tb" } } } })
	check(r.ok and r.result.state == "failed" and r.result.error.code == "lua_error" and r.result.error.message:find("boom", 1, true),
		"Issue #30: an uncaught remote error fails the job with its code")
	-- (review, unverified) What the chunk printed before it failed comes back in the error's details: it reaches the job's output.
	r = run("job:call('client', 'print(1) error(1)') return 1",
		{ { ok = false, error = { code = "lua_error", message = "boom", details = { output = "seen before the error" } } } })
	check(r.ok and r.result.state == "failed" and (r.result.output or ""):find("[client] seen before the error", 1, true),
		"job:call keeps the output printed before a remote error")
	-- (review, unverified) Vector / Angle / numbers JSON cannot hold are given back as what they were; the blocked commands and
	-- failed include() calls the other realm noted join the job's own result.
	r = run("local v, nan, inf, t = job:call('client', 'x') return v.x, v.__type == nil, nan ~= nan, inf == math.huge, t.list[1].y",
		{ { ok = true, result = { n = 4, output = "", values = J.array({
			{ __type = "Vector", x = 1, y = 2, z = 3 }, { __type = "number", value = "nan" }, { __type = "number", value = "inf" },
			{ list = J.array({ { __type = "Vector", x = 4, y = 5, z = 6 } }) } }),
			blocked_console_commands = J.array({ "quit" }), include_failed = J.array({ "x/y.lua" }) } } })
	check(r.ok and r.result.state == "done" and r.result.values[1] == 1 and r.result.values[2] == true and r.result.values[3] == true
		and r.result.values[4] == true and r.result.values[5] == 5, "job:call gives Vector, nan and inf back as values")
	check(r.ok and r.result.blocked_console_commands and r.result.blocked_console_commands[1] == "quit"
		and r.result.include_failed and r.result.include_failed[1] == "x/y.lua", "job:call keeps what the other realm noted (blocked commands, include_failed)")
	-- Bad calls never reach the module.
	r = run("job:call('server', 'return 1')")
	check(r.ok and r.result.state == "failed" and r.result.error.code == "invalid_params" and #calls == 0, "Issue #30: job:call to its own realm refused")
	r = run("job:call('moon', 'return 1')")
	check(r.ok and r.result.state == "failed" and r.result.error.code == "invalid_params" and #calls == 0, "Issue #30: unknown realm refused")
	r = run("job:call('client', 42)")
	check(r.ok and r.result.state == "failed" and r.result.error.code == "invalid_params" and #calls == 0, "Issue #30: code must be a string")
	-- The calls cost no frame: a server job polls the client until it sees something, across frames.
	local n = 0
	calls, answers = {}, {}
	native.call_realm = function(realm, code, opts_json)
		n = n + 1
		return J.encode({ ok = true, result = { values = J.array({ n >= 3 }), n = 1, output = "" } })
	end
	r = run_job({ code = "local seen = job:wait(function() return job:call('client', 'return x') end, 5) return seen, job:elapsed() >= 0" })
	check(r.ok and r.result.values[1] == true and n == 3, "Issue #30: job:call inside job:wait polls across frames")
	-- An older module without the native function.
	native.call_realm = nil
	r = run_job({ code = "job:call('client', 'return 1')" })
	check(r.ok and r.result.state == "failed" and r.result.error.code == "unsupported", "Issue #30: no native.call_realm gives unsupported")
end

-- ===================== Edge cases =====================
-- Strict UTF-8 check (what nlohmann::json::parse on the C++ side accepts): no overlongs, no surrogates, <= U+10FFFF.
local function strict_utf8(str)
	local i, n = 1, #str
	while i <= n do
		local c = str:byte(i)
		if c < 0x80 then i = i + 1
		else
			local need, lo, hi
			if c >= 0xC2 and c <= 0xDF then need, lo, hi = 1, 0x80, 0xBF
			elseif c == 0xE0 then need, lo, hi = 2, 0xA0, 0xBF
			elseif c == 0xED then need, lo, hi = 2, 0x80, 0x9F
			elseif c >= 0xE1 and c <= 0xEF then need, lo, hi = 2, 0x80, 0xBF
			elseif c == 0xF0 then need, lo, hi = 3, 0x90, 0xBF
			elseif c == 0xF4 then need, lo, hi = 3, 0x80, 0x8F
			elseif c >= 0xF1 and c <= 0xF3 then need, lo, hi = 3, 0x80, 0xBF
			else return false, i end
			if i + need > n then return false, i end
			local c2 = str:byte(i + 1)
			if c2 < lo or c2 > hi then return false, i end
			for k = 2, need do local cc = str:byte(i + k) if cc < 0x80 or cc > 0xBF then return false, i end end
			i = i + need + 1
		end
	end
	return true
end
local function raw(tool, args) return A.dispatch(J.encode({ tool = tool, args = args })) end

-- Binary strings and every malformed UTF-8 shape must give strictly valid JSON (else the C++ side fails to parse
-- the runtime's answer: bad_runtime_output).
for _, case in ipairs({
	{ "nul byte", "a\\0b" }, { "lone 0xFB", "\\251" }, { "lone continuation", "\\128" },
	{ "overlong 2-byte", "\\192\\175" }, { "overlong 3-byte", "\\224\\128\\175" },
	{ "UTF-16 surrogate in UTF-8", "\\237\\160\\128" }, { "above U+10FFFF", "\\244\\144\\128\\128" },
	{ "truncated 3-byte", "x\\226\\130" }, { "valid euro sign", "\\226\\130\\172" }, { "valid emoji", "\\240\\159\\152\\128" },
}) do
	local out = raw("lua_exec", { code = "return '" .. case[2] .. "'" })
	local ok, at = strict_utf8(out)
	check(ok, "strict UTF-8 output for " .. case[1] .. (ok and "" or (" (bad byte at " .. tostring(at) .. ")")))
end
-- Valid UTF-8 comes back unchanged.
r = call("lua_exec", { code = "return '\\226\\130\\172 \\240\\159\\152\\128'" })
check(r.ok and r.result.values[1] == "\226\130\172 \240\159\152\128", "valid UTF-8 unchanged")
-- Numbers.
r = call("lua_exec", { code = "return 0/0, 1/0, -1/0, -0, 2^53, 2^63, 1e308, 5e-324, 0.1" })
local v = r.ok and r.result.values or {}
check(r.ok and v[1].value == "nan" and v[2].value == "inf" and v[3].value == "-inf", "nan/inf/-inf tagged")
check(r.ok and v[4] == 0 and v[5] == 2^53 and v[6] == 2^63 and v[7] == 1e308 and v[8] == 5e-324 and v[9] == 0.1, "number round trip")
-- Odd tables.
r = call("lua_exec", { code = "return { [1] = 'a', [3] = 'c' }, { 'x', k = 'y' }, { [true] = 1, [false] = 2 }, { [{}] = 1 }, { [print] = 1 }, { [1.5] = 1 }, {}" })
v = r.ok and r.result.values or {}
check(r.ok and v[1]["[1]"] == "a" and v[1]["[3]"] == "c", "sparse array as an object")
check(r.ok and v[2]["[1]"] == "x" and v[2].k == "y", "mixed table")
check(r.ok and v[3]["[boolean:true]"] == 1 and v[3]["[boolean:false]"] == 2, "boolean keys")
local tk, fk = 0, 0
for k in pairs(v[4] or {}) do if k:find("^%[table:") then tk = tk + 1 end end
for k in pairs(v[5] or {}) do if k:find("^%[function:") then fk = fk + 1 end end
check(tk == 1 and fk == 1, "table and function keys named by type")
check(r.ok and v[6]["[1.5]"] == 1, "fractional key")
check(r.ok and type(v[7]) == "table" and next(v[7]) == nil, "empty table")
-- Depth beyond the hard cap: cut and flagged, no stack overflow.
r = call("lua_exec", { code = "local t = {} local c = t for i = 1, 5000 do c.n = {} c = c.n end return t" })
check(r.ok and r.result.truncated == 1, "5000-deep table cut at the hard cap, flagged")
-- Metatables that throw while being serialized.
r = call("lua_exec", { code = "return setmetatable({ a = 1 }, { __index = function() error('idx') end, __tostring = function() error('ts') end })" })
check(r.ok and r.result.values[1].a == 1, "throwing __index/__tostring on a table")
r = call("lua_exec", { code = "return setmetatable({}, { __metatable = 'locked' })" })
check(r.ok, "protected metatable")
r = call("lua_exec", { code = "return newproxy and setmetatable and newproxy(true) or 1" })
check(r.ok, "plain userdata")
r = call("lua_exec", { code = "local u = newproxy(true) getmetatable(u).__tostring = function() error('ud ts') end return u" })
check(r.ok and r.result.values[1].__type == "userdata", "userdata whose __tostring throws")
-- Errors of every shape.
r = call("lua_exec", { code = "error(nil)" })
check(not r.ok and r.error.code == "lua_error", "error(nil)")
r = call("lua_exec", { code = "error({ code = 42 })" })
check(not r.ok and r.error.code == "lua_error" and type(r.error.message) == "string", "error(table)")
r = call("lua_exec", { code = "error(setmetatable({}, { __tostring = function() return 'custom' end }))" })
check(not r.ok and r.error.message == "custom", "error object with __tostring")
r = call("lua_exec", { code = "error(setmetatable({}, { __tostring = function() error('ts fails') end }))" })
check(not r.ok and r.error.code == "lua_error", "error object whose __tostring throws")
local out = raw("lua_exec", { code = "error(setmetatable({}, { __tostring = function() error('ts fails') end }))" })
check(pcall(J.decode, out), "dispatch still answers JSON when the error's __tostring throws")
r = call("lua_exec", { code = "error('\\251 bad bytes')" })
check(not r.ok and strict_utf8(raw("lua_exec", { code = "error('\\251 bad bytes')" })), "error message with invalid UTF-8")
r = call("lua_exec", { code = "return" })
check(r.ok and r.result.n == 0, "no return value")
r = call("lua_exec", { code = "return nil, nil" })
check(r.ok and r.result.n == 2, "two nils counted")
r = call("lua_exec", { code = "print('a\\0b\\251') return 1" })
check(r.ok and strict_utf8(raw("lua_exec", { code = "print('a\\0b\\251') return 1" })), "captured output with binary bytes")
-- Syntax errors and odd code.
r = call("lua_exec", { code = "" })
check(r.ok and r.result.n == 0, "empty code")
r = call("lua_exec", { code = "return 1 +" })
check(not r.ok and r.error.code == "lua_syntax_error", "syntax error")
r = call("lua_exec", { code = "\\239\\187\\191return 1" })
check(r.ok or (not r.ok and r.error.code == "lua_syntax_error"), "BOM at the start: clean answer")
-- Live verification of 0.3.7: code with a "\\u0041" escape (LuaJIT 2.1 only knows "\\u{41}") came back as an empty result instead of a syntax error.
-- Every way the compiler can say "no" must come back as lua_syntax_error with the message: the plain error, the escape, and a compiler that
-- answers with something that is not a function (no message, or the message as the first value, as CompileString does).
r = call("lua_exec", { code = 'return "\\u0041"' })
check(not r.ok and r.error.code == "lua_syntax_error" and r.error.message:find("escape", 1, true), "an invalid unicode escape is a syntax error")
check(r.error and r.error.details and r.error.details.line == 1, "its line is reported")
r = call("lua_exec", { code = 'return "\\u{41}"' })
check(r.ok and r.result.values[1] == "A", "\\u{41} is fine")
do
	local old = __mcpagent_native.compile
	__mcpagent_native.compile = function() return nil end
	r = call("lua_exec", { code = "return 1" })
	check(not r.ok and r.error.code == "lua_syntax_error" and r.error.message ~= "nil" and #r.error.message > 10, "compiler answering nothing: a syntax error with a message")
	__mcpagent_native.compile = function() return "bad:1: boom" end
	r = call("lua_exec", { code = "return 1" })
	check(not r.ok and r.error.code == "lua_syntax_error" and r.error.message == "bad:1: boom", "compiler answering the message first: a syntax error")
	__mcpagent_native.compile = function() return false, "bad:2: nope" end
	r = call("lua_exec", { code = "return 1" })
	check(not r.ok and r.error.code == "lua_syntax_error" and r.error.message == "bad:2: nope" and r.error.details.line == 2, "false + message")
	__mcpagent_native.compile = old
end
r = call("lua_exec", {})
check(not r.ok and r.error.code == "invalid_params", "missing code")
r = call("no_such_tool", {})
check(not r.ok and r.error.code == "unknown_tool", "unknown tool")
check(J.decode(A.dispatch("not json")).ok == false, "bad request payload")

-- Jobs: error after reports, yield inside pcall, nothing returned, cancel twice, unknown id, many jobs.
r = run_job({ code = "job:report('r1') job:frames(1) error('late failure')" })
check(not r.ok or r.result.state == "failed", "job failing after a report")
local st = call("job_start", { code = "job:report('r1') job:frames(1) error('late failure')" })
for _ = 1, 5 do H.job_tick() end
local p2 = call("job_poll", { id = st.result.id })
check(p2.ok and p2.result.state == "failed" and #p2.result.reports == 1 and p2.result.error.message:find("late failure"), "failed job keeps its reports and message")
r = run_job({ code = "local ok, v = pcall(function() job:frames(2) return 7 end) return ok, v" })
check(r.ok and r.result.values[1] == true and r.result.values[2] == 7, "yield inside pcall")
r = run_job({ code = "local ok, e = pcall(function() job:frames(1) error('inner') end) return ok, e ~= nil" })
check(r.ok and r.result.values[1] == false and r.result.values[2] == true, "error caught by pcall across a yield")
r = run_job({ code = "job:frames(1)" })
check(r.ok and r.result.state == "done" and r.result.n == 0, "job returning nothing")
st = call("job_start", { code = "job:sleep(60)" })
local c1, c2 = call("job_cancel", { id = st.result.id }), call("job_cancel", { id = st.result.id })
check(c1.ok and c2.ok and c1.result.cancelled and c2.result.cancelled, "cancel twice")
H.job_tick()
check(call("job_poll", { id = st.result.id }).result.state == "cancelled", "cancelled after a double cancel")
check(call("job_cancel", { id = "server-999999" }).result.cancelled == false, "cancel of an unknown id")
local up = call("job_poll", { id = "server-999999" })
check(not up.ok and up.error.code == "not_found", "poll of an unknown id")
local ids = {}
for i = 1, 100 do ids[i] = call("job_start", { code = "job:frames(" .. (i % 3 + 1) .. ") return " .. i, async = true }).result.id end
for _ = 1, 10 do H.job_tick() end
local good = 0
for i = 1, 100 do
	local p = call("job_poll", { id = ids[i] })
	if p.ok and p.result.state == "done" and p.result.values[1] == i then good = good + 1 end
end
check(good == 100, "100 jobs at once all finish with their own result (" .. good .. ")")
local lst = call("job_list", {})
local still = 0
for _, j in ipairs(lst.result.jobs) do for i = 1, 100 do if j.id == ids[i] then still = still + 1 end end end
check(still == 0, "collected jobs leave job_list")
r = run_job({ code = "job:sleep(0) job:sleep(-5) job:frames(0) job:frames('x') return 1" })
check(r.ok and r.result.state == "done", "odd sleep/frames arguments do not break the job")
r = run_job({ code = "coroutine.yield('weird', 1) return 2" })
check(r.ok and r.result.values[1] == 2, "plain coroutine.yield with odd values")

r = call("convar_get", { name = "pba_x" })
check(r.ok and r.result.number == 1, "convar_get uses the uncached GetConVar_Internal" .. (r.ok and "" or (" " .. tostring(r.error and r.error.message))))
r = call("convar_set", { name = "pba_x", value = 2 })
check(r.ok, "convar_set uses the uncached GetConVar_Internal" .. (r.ok and "" or (" " .. tostring(r.error and r.error.message))))
local realm0 = A.realm A.realm = "menu"
r = call("status", {})
A.realm = realm0
check(r.ok and r.result.fps_max == 1, "status reads fps_max without the cached GetConVar" .. (r.ok and "" or (" " .. tostring(r.error and r.error.message))))

-- Job ids carry the realm's generation: a new Lua state restarts job_seq at 0, so "server-1" of map A and of map B
-- must never be the same id (lua_job_status {id} answered the wrong map's job and consumed its result).
local gen_a = call("job_start", { code = "return 1", async = true })
check(gen_a.ok and gen_a.result.id:match("^server%-g7%-%d+$") ~= nil, "job id carries the generation: " .. tostring(gen_a.ok and gen_a.result.id))

-- Pruning must not depend on the tick (the module stops ticking when nothing runs): finished jobs left uncollected
-- are dropped by age when a job is started, polled or listed.
local function age_all()
	for _, j in pairs(A.jobs) do
		if j.state ~= "running" then j.finished = SysTime() - 10000 end
	end
end
local function count_jobs() local n = 0 for _ in pairs(A.jobs) do n = n + 1 end return n end
for _ = 1, 50 do H.job_tick() end
age_all()
local before = count_jobs()
call("job_start", { code = "return 9", async = true })
check(before > 0 and count_jobs() == 1, "job_start prunes old finished jobs (" .. before .. " -> " .. count_jobs() .. ")")
for _ = 1, 5 do H.job_tick() end
age_all()
local ping = call("job_start", { code = "job:sleep(100)" })
age_all()
call("job_poll", { id = ping.result.id, peek = true })
check(count_jobs() == 1, "job_poll prunes old finished jobs (" .. count_jobs() .. ")")
call("job_cancel", { id = ping.result.id })
H.job_tick()
age_all()
local lst2 = call("job_list", {})
check(lst2.ok and #lst2.result.jobs == 0 and count_jobs() == 0, "job_list prunes old finished jobs (" .. count_jobs() .. ")")

-- Issue #35 (written without running it): once a delivered result is gone, asking says it was delivered (when, to whom)
-- instead of the bare "realm reloaded or result already collected", which read as "the job was lost". Issue #51: a delivered
-- result stays readable for 10 min, so these answers start after that (the clock is moved forward here).
do
	local real_clock, offset = SysTime, 0
	SysTime = function() return real_clock() + offset end
	local function expire() offset = offset + 601 end
	local function finish(code, by)
		local st = call("job_start", { code = code or "return 5", async = true })
		for _ = 1, 5 do H.job_tick() end
		local got = call("job_poll", { id = st.result.id, by = by })
		check(got.ok and got.result.state == "done", "tombstone: the result is delivered the first time")
		return st.result.id
	end
	local id1 = finish("return 5", "lua_job")
	expire()
	local again = call("job_poll", { id = id1 })
	local e = again.error or {}
	check(not again.ok and e.code == "not_found" and tostring(e.message):find("already delivered", 1, true) ~= nil, "tombstone: second poll says already delivered")
	check(type(e.details) == "table" and type(e.details.delivered_at) == "string" and e.details.delivered_at:match("^%d%d%d%d%-%d%d%-%d%dT%d%d:%d%d:%d%dZ$") ~= nil
		and e.details.delivered_by == "lua_job" and type(e.details.delivered_ago_s) == "number" and e.details.job_id == id1,
		"tombstone: details carry delivered_at (ISO UTC), delivered_by, delivered_ago_s, job_id")
	check(tostring(e.message):find("task notification", 1, true) ~= nil, "tombstone: a lua_job delivery names the task notification")
	local peek = call("job_poll", { id = id1, peek = true })
	check(not peek.ok and peek.error.code == "not_found" and peek.error.details and peek.error.details.delivered_at, "tombstone: a peek says it too")
	local id2 = finish("return 6", "lua_job_status")
	expire()
	local e2 = call("job_poll", { id = id2 }).error or {}
	check(e2.details and e2.details.delivered_by == "lua_job_status" and tostring(e2.message):find("earlier lua_job_status", 1, true) ~= nil,
		"tombstone: a lua_job_status delivery says so")
	-- A result delivered without `by` is still remembered.
	local id3 = finish("return 7", nil)
	expire()
	local e3 = call("job_poll", { id = id3 }).error or {}
	check(e3.details and e3.details.delivered_at and e3.details.delivered_by == nil, "tombstone: delivery without `by`")
	-- An id nobody knows (a realm reload starts with no tombstones) keeps the old wording.
	local unk = call("job_poll", { id = "server-g7-424242" })
	check(not unk.ok and unk.error.code == "not_found" and tostring(unk.error.message):find("realm reloaded or result already collected", 1, true) ~= nil
		and not tostring(unk.error.message):find("delivered", 1, true), "tombstone: an unknown id keeps the old message")
	-- A running job is not a tombstone.
	local run = call("job_start", { code = "job:sleep(100)" })
	check(call("job_poll", { id = run.result.id, peek = true }).ok, "tombstone: a running job is still polled")
	call("job_cancel", { id = run.result.id })
	H.job_tick()
	call("job_poll", { id = run.result.id })
	-- A result nobody collected in time is dropped: the answer says so.
	local old = call("job_start", { code = "return 8", async = true })
	for _ = 1, 5 do H.job_tick() end
	age_all()
	local dropped = call("job_poll", { id = old.result.id })
	check(not dropped.ok and dropped.error.code == "not_found" and tostring(dropped.error.message):find("dropped", 1, true) ~= nil
		and dropped.error.details and dropped.error.details.dropped_at, "tombstone: an uncollected result that was pruned says it was dropped")
	-- Bounded: at most 256 tombstones; the oldest go first.
	local first = finish("return 1", "lua_job")
	local last
	for _ = 1, 300 do last = finish("return 1", "lua_job") end
	local n = 0
	for _ in pairs(A.job_tombs) do n = n + 1 end
	check(n <= 256, "tombstone: bounded (" .. n .. ")")
	expire()
	check(call("job_poll", { id = last }).error.details.delivered_at ~= nil, "tombstone: the latest one is kept")
	local gone = call("job_poll", { id = first })
	check(not gone.ok and not tostring(gone.error.message):find("delivered", 1, true), "tombstone: the oldest was evicted (plain message again)")
	SysTime = real_clock
end

-- Issue #39: lua_job_status returns only the reports added since its previous call (a cursor kept per job, `incremental`), with
-- reports_from / reports_total and the count of the reports it did not return; `since` asks from a given index. A plain
-- job_poll (lua_job's own wait) is unchanged: every report, no cursor.
do
	local st = call("job_start", { code = "job:report('a') job:yield() job:report('b') job:report('c') job:yield() job:report('d') return 'end'", async = true })
	local id = st.result.id
	local function status(extra)
		local a = { id = id, incremental = true, by = "lua_job_status" }
		for k, v in pairs(extra or {}) do a[k] = v end
		local r = call("job_poll", a)
		return r.ok and r.result or { error = r.error }
	end
	H.job_tick()  -- reports a
	local plain = call("job_poll", { id = id })
	check(plain.ok and plain.result.state == "running" and plain.result.reports == nil and plain.result.reports_count == 1,
		"Issue #39: a plain poll of a running job returns no reports and moves no cursor")
	local s1 = status()
	check(s1.state == "running" and #s1.reports == 1 and s1.reports[1] == "a" and s1.reports_from == 0 and s1.reports_total == 1
		and s1.reports_already_delivered == nil, "Issue #39: the first status call returns the reports so far")
	local s2 = status()
	check(#s2.reports == 0 and s2.reports_from == 1 and s2.reports_total == 1 and s2.reports_already_delivered == 1,
		"Issue #39: a second call with nothing new returns no reports and counts the delivered one")
	H.job_tick()  -- reports b, c
	local s3 = status()
	check(#s3.reports == 2 and s3.reports[1] == "b" and s3.reports[2] == "c" and s3.reports_from == 1 and s3.reports_total == 3
		and s3.reports_already_delivered == 1, "Issue #39: only the reports added since the previous call")
	local s4 = status({ since = 0 })
	check(#s4.reports == 3 and s4.reports[1] == "a" and s4.reports_from == 0 and s4.reports_total == 3 and s4.reports_already_delivered == nil,
		"Issue #39: since 0 returns every report again")
	local s5 = status({ since = 2 })
	check(#s5.reports == 1 and s5.reports[1] == "c" and s5.reports_from == 2 and s5.reports_already_delivered == 2, "Issue #39: since N starts at that index")
	local s6 = status({ since = 99 })
	check(#s6.reports == 0 and s6.reports_from == 3 and s6.reports_total == 3, "Issue #39: since beyond the end returns nothing")
	local peek = call("job_poll", { id = id, peek = true })
	check(peek.ok and peek.result.reports == nil, "Issue #39: a peek moves no cursor")
	H.job_tick()  -- reports d, returns
	local fin = status()
	check(fin.state == "done" and fin.values[1] == "end" and #fin.reports == 1 and fin.reports[1] == "d" and fin.reports_from == 3
		and fin.reports_total == 4 and fin.reports_already_delivered == 3, "Issue #39: the final result leaves out what earlier calls delivered")
	local reread = status()  -- Issue #51: the finished job stays readable (it was forgotten before)
	check(reread.state == "done" and reread.reports_from == 3 and #reread.reports == 1 and reread.already_delivered ~= nil,
		"Issue #51: after the final status the same report window can be read again")
	-- A job nobody asked about: the final status call returns every report. A plain poll (lua_job) too.
	local st2 = call("job_start", { code = "job:report(1) job:report(2) return 0", async = true })
	for _ = 1, 3 do H.job_tick() end
	local all = call("job_poll", { id = st2.result.id, incremental = true, by = "lua_job_status" })
	check(all.ok and #all.result.reports == 2 and all.result.reports_from == 0 and all.result.reports_total == 2 and all.result.reports_already_delivered == nil,
		"Issue #39: a final status call with no earlier one returns every report")
	local st3 = call("job_start", { code = "job:report(1) job:report(2) return 0", async = true })
	for _ = 1, 3 do H.job_tick() end
	local lj = call("job_poll", { id = st3.result.id, by = "lua_job" })
	check(lj.ok and #lj.result.reports == 2 and lj.result.reports_from == nil, "Issue #39: lua_job's own poll still returns every report, unchanged")
	-- since 0 on a finished job (answer lost earlier is not possible once forgotten, but a finished uncollected job can be read whole).
	local st4 = call("job_start", { code = "job:report(1) job:report(2) job:report(3) job:yield() return 0", async = true })
	H.job_tick()
	call("job_poll", { id = st4.result.id, incremental = true })
	H.job_tick()
	local again = call("job_poll", { id = st4.result.id, incremental = true, since = 0, by = "lua_job_status" })
	check(again.ok and again.result.state == "done" and #again.result.reports == 3 and again.result.reports_from == 0,
		"Issue #39: since 0 on the final call returns all the kept reports")
end

-- Reports are bounded per item: depth 8, 5000 entries, 1 MiB strings; a cut is flagged. The count cap stays.
local rj = run_job({ code = [[
	job:report(string.rep("z", 2 * 1048576))
	local deep = {} local t = deep for i = 1, 30 do t.n = {} t = t.n end
	job:report(deep)
	local wide = {} for i = 1, 20000 do wide[i] = i end
	job:report(wide)
	job:report("small")
	return 1]] })
check(rj.ok and #rj.result.reports == 4, "reports kept")
local rep1, rep2, rep3, rep4 = rj.result.reports[1], rj.result.reports[2], rj.result.reports[3], rj.result.reports[4]
check(type(rep1) == "table" and rep1.truncated == true and #rep1.value == 1048576, "report string cut at 1 MiB")
local d, depth = rep2, 0
while type(d) == "table" and d.n do d = d.n depth = depth + 1 end
check(depth <= 9 and type(d) == "table" and d.truncated == true, "report depth bounded (reached " .. depth .. ")")
check(#rep3 <= 5001 and rep3[#rep3].__type == "truncated", "report array bounded to 5000 entries")
check(rep4 == "small", "small report untouched")
check(rj.result.reports_truncated == 3, "poll says how many reports were cut: " .. tostring(rj.result.reports_truncated))
-- A table the serializer refuses (too many nodes) must not break the job: the report is replaced by a marker.
local rk = run_job({ code = [[
	local big = {} for i = 1, 200 do local row = {} for j = 1, 200 do row[j] = { j } end big[i] = row end
	job:report(big)
	return 1]] })
check(rk.ok and rk.result.state == "done" and type(rk.result.reports[1]) == "table" and rk.result.reports_truncated == 1,
	"an oversized report is replaced by a marker, the job survives")
-- Count cap still holds.
local rc = run_job({ code = "for i = 1, 1100 do job:report(i) end return 1" })
check(rc.ok and #rc.result.reports == 1000 and rc.result.reports_dropped == 100, "report count cap")

-- Test client (launched by the bridge): the archived convars its command line changed (fps_max...) are given back to the
-- user's values, read from cfg/config.cfg at that moment, before a clean quit; a convar without a line there gets its default.
do
	local cfg_text = table.concat({
		"unbindall", 'bind "a" "+attack"', '// fps_max "1"', 'name "someone"', 'fps_max "240"', "FPS_MAX_NOFOCUS 60",
		'snd_mute_losefocus "1"', 'fps_max "144"', "" }, "\r\n")
	local m = A.parse_config_values(cfg_text)
	check(m.fps_max == "144", "config.cfg: the last line of a convar wins")
	check(m.fps_max_nofocus == "60" and m.snd_mute_losefocus == "1", "config.cfg: names are case-insensitive, unquoted values read")
	check(m.name == "someone" and m["//"] == nil and m.bind == nil, "config.cfg: comments and binds are not convars")
	check(next(A.parse_config_values("")) == nil and next(A.parse_config_values(nil)) == nil, "config.cfg: empty or missing file")

	local state = { fps_max = { "20", "300" }, fps_max_nofocus = { "20", "60" }, engine_no_focus_sleep = { "0", "50" },
		snd_mute_losefocus = { "0", "1" } }
	local function get(n) return state[n] and { current = state[n][1], default = state[n][2] } end
	local names = { "fps_max", "fps_max_nofocus", "engine_no_focus_sleep", "snd_mute_losefocus" }
	local plan = A.plan_convar_restore(names, 'fps_max "240"\nsnd_mute_losefocus "1"\nengine_no_focus_sleep "bad;x"\n', get)
	local got = {}
	for _, c in ipairs(plan) do got[c.name] = c.value end
	check(got.fps_max == "240" and got.snd_mute_losefocus == "1", "plan: the user's value from config.cfg")
	check(got.fps_max_nofocus == "60", "plan: no line in config.cfg: the convar's default")
	check(got.engine_no_focus_sleep == "50", "plan: an unsafe value in config.cfg is ignored, the default is used")
	check(#plan == 4, "plan: four changes")
	plan = A.plan_convar_restore({ "fps_max", "nope" }, 'fps_max "20"', get)
	check(#plan == 0, "plan: nothing to do when the convar already has the user's value; unknown convars skipped")

	-- Wiring: game_quit and console_exec quit/exit on a test client; nothing changes on a user's own game.
	local log, files = {}, { ["cfg/config.cfg"] = 'fps_max "240"\nsnd_mute_losefocus "1"\n' }
	local old_rcc, old_gci, old_cmd = RunConsoleCommand, GetConVar_Internal, game.ConsoleCommand
	RunConsoleCommand = function(...) log[#log + 1] = table.concat({ ... }, " ") end
	game.ConsoleCommand = function(c) log[#log + 1] = "GAME:" .. c end
	__mcpagent_native.user_config = function() return files["cfg/config.cfg"] end
	GetConVar_Internal = function(n)
		local st = state[n]
		if not st then return nil end
		return { GetString = function() return st[1] end, GetDefault = function() return st[2] end, GetName = function() return n end }
	end
	local q = call("quit", {})
	check(q.ok and #log == 1 and log[1] == "GAME:quit\n", "user's own game: quit only: " .. table.concat(log, "|"))
	log = {}
	__mcpagent_native.test_client = true
	q = call("quit", {})
	local joined = table.concat(log, "|")
	check(q.ok and q.result.restored == 4, "test client: quit reports the restored convars")
	check(log[#log] == "GAME:quit\n" and #log == 5, "test client: four restores, then quit: " .. joined)
	check(joined:find("fps_max 240", 1, true) and joined:find("fps_max_nofocus 60", 1, true)
		and joined:find("engine_no_focus_sleep 50", 1, true) and joined:find("snd_mute_losefocus 1", 1, true), "test client: the user's values: " .. joined)
	log = {}
	check(call("console_exec", { cmd = "quit" }).ok and log[#log] == "GAME:quit\n" and #log == 5, "console_exec quit restores first: " .. table.concat(log, "|"))
	log = {}
	call("console_exec", { cmd = "exit" })
	check(#log == 5 and log[#log] == "GAME:exit\n", "console_exec exit restores first")
	log = {}
	local rc = call("restore_convars", {})
	check(rc.ok and rc.result.restored == 4 and #log == 4, "restore_convars (window close) restores without quitting: " .. table.concat(log, "|"))
	-- The main menu's Quit button (RunGameUICommand "quit") on a test client.
	log = {}
	local old_gui, old_eng = RunGameUICommand, __mcpagent_native.engine_cmd
	RunGameUICommand = function(c) log[#log + 1] = "GUI:" .. tostring(c) end
	__mcpagent_native.engine_cmd = function(l) log[#log + 1] = "ENG:" .. l return true end
	check(A.wrap_menu_quit() and not A.wrap_menu_quit(), "menu quit: wrapped once")
	RunGameUICommand("quit")
	check(#log == 5 and log[1] == 'ENG:fps_max "240"' and log[5] == "ENG:quit", "menu quit button: restores, then quits through the console path: " .. table.concat(log, "|"))
	log = {}
	RunGameUICommand("openserverbrowser")
	check(#log == 1 and log[1] == "GUI:openserverbrowser", "other gameui commands pass through")
	RunGameUICommand, __mcpagent_native.engine_cmd, A.quit_wrapped = old_gui, old_eng, nil
	log = {}
	call("console_exec", { cmd = "echo hi" })
	check(#log == 1 and log[1] == "GAME:echo hi\n", "other commands do not restore")
	__mcpagent_native.test_client = nil
	__mcpagent_native.user_config = nil
	RunConsoleCommand, GetConVar_Internal, game.ConsoleCommand = old_rcc, old_gci, old_cmd
end

-- Linux finding LF-1: on srcds game.ConsoleCommand("quit") is blocked from server Lua (the engine's own blacklist), so
-- game_quit answered quitting:true and nothing quit. When the engine says `quit` is blocked, the runtime asks the module to
-- end the process (native.request_quit), and answers an error when there is no way to quit: never "requested" for nothing.
do
	local log = {}
	local old_cmd, old_blocked, old_req = game.ConsoleCommand, IsConCommandBlocked, __mcpagent_native.request_quit
	game.ConsoleCommand = function(c) log[#log + 1] = "GAME:" .. c end
	IsConCommandBlocked = function(c) return c == "quit" or c == "exit" end
	__mcpagent_native.request_quit = nil
	local q = call("quit", {})
	check(not q.ok and q.error.code == "blocked" and #log == 0, "quit blocked, no native way: an error, nothing sent: " .. J.encode(q))
	__mcpagent_native.request_quit = function(ms) log[#log + 1] = "SIG:" .. tostring(ms) return true end
	q = call("quit", {})
	check(q.ok and q.result.requested == true and q.result.via == "signal" and #log == 1 and log[1]:find("^SIG:") ~= nil,
		"quit blocked: the module ends the process: " .. J.encode(q) .. table.concat(log, "|"))
	log = {}
	__mcpagent_native.request_quit = function() log[#log + 1] = "SIG" return false end
	q = call("quit", {})
	check(not q.ok and q.error.code == "blocked" and #log == 1, "the module cannot quit: an error, not requested:true: " .. J.encode(q))
	log = {}
	IsConCommandBlocked = function() return false end
	q = call("quit", {})
	check(q.ok and q.result.via == "server" and #log == 1 and log[1] == "GAME:quit\n", "quit not blocked: console command as before")
	game.ConsoleCommand, IsConCommandBlocked, __mcpagent_native.request_quit = old_cmd, old_blocked, old_req
end

-- Issue #10: instances_launch {commands, launch_args, fps_max} can change any archived convar, not only the four the launch
-- itself sets. The bridge lists the names on the command line (-mcp_restore_convars a,b); the module hands the list to the
-- runtime as native.restore_convars and the restore covers them too.
do
	local base = A.test_client_convars
	__mcpagent_native.restore_convars = nil
	check(#A.test_client_convar_names() == #base, "Issue #10: no extra list: only the built-in convars")
	__mcpagent_native.restore_convars = "cl_showfps,FPS_MAX,bad name,cl_drawhud;x,mat_vsync,,CL_SHOWFPS"
	local names = A.test_client_convar_names()
	local seen = {}
	for _, n in ipairs(names) do seen[n] = (seen[n] or 0) + 1 end
	check(#names == #base + 2 and seen.cl_showfps == 1 and seen.mat_vsync == 1 and seen.fps_max == 1,
		"Issue #10: extra names are added once, lower case, the built-in ones stay: " .. table.concat(names, ","))
	check(not seen["bad name"] and not seen["cl_drawhud;x"], "Issue #10: a name that is not a plain convar name is dropped")
	check(#A.test_client_convars == #base, "Issue #10: the built-in list is not modified by the extras")

	-- Wiring: a convar listed by the bridge goes back to the user's value; one that is not archived is left alone.
	local log, files = {}, { ["cfg/config.cfg"] = 'cl_showfps "0"\nmat_vsync "1"\n' }
	local old_rcc, old_gci, old_cmd = RunConsoleCommand, GetConVar_Internal, game.ConsoleCommand
	local state = { cl_showfps = { "3", "0", 128 }, mat_vsync = { "1", "0", 128 }, sv_cheats = { "1", "0", 0 }, cl_drawhud = { "0", "1", 0 } }
	RunConsoleCommand = function(...) log[#log + 1] = table.concat({ ... }, " ") end
	game.ConsoleCommand = function(c) log[#log + 1] = "GAME:" .. c end
	__mcpagent_native.user_config = function() return files["cfg/config.cfg"] end
	GetConVar_Internal = function(n)
		local st = state[n]
		if not st then return nil end
		return { GetString = function() return st[1] end, GetDefault = function() return st[2] end, GetName = function() return n end,
			GetFlags = function() return st[3] end }
	end
	__mcpagent_native.test_client = true
	__mcpagent_native.restore_convars = "cl_showfps,mat_vsync,sv_cheats"
	local rc = call("restore_convars", {})
	local joined = table.concat(log, "|")
	check(rc.ok and rc.result.restored == 1 and log[1] == "cl_showfps 0", "Issue #10: the listed archived convar gets the user's value back: " .. joined)
	check(not joined:find("sv_cheats", 1, true) and not joined:find("mat_vsync", 1, true),
		"Issue #10: a convar that is not archived, or already at the user's value, is not touched: " .. joined)
	__mcpagent_native.test_client, __mcpagent_native.restore_convars, __mcpagent_native.user_config = nil, nil, nil
	RunConsoleCommand, GetConVar_Internal, game.ConsoleCommand = old_rcc, old_gci, old_cmd
end

-- Issue #9: lua_inspect of a function gives where it was defined (source, linedefined, lastlinedefined), so the C side
-- can add the real disk path and whether the file came from the mounted folder. A table or a C function gets no source.
do
	local chunk = assert(loadstring("local function f()\n  return 1\nend\nreturn f", "@lua/pba/sv_relay.lua"))
	__issue9_fn = chunk()
	local ri = call("lua_inspect", { expr = "__issue9_fn" })
	check(ri.ok and ri.result.type == "function", "Issue #9: inspect of a function: type")
	check(ri.ok and ri.result.source == "@lua/pba/sv_relay.lua" and ri.result.linedefined == 1 and ri.result.lastlinedefined == 3,
		"Issue #9: inspect of a function: source and lines")
	ri = call("lua_inspect", { expr = "print" })
	check(ri.ok and ri.result.source == nil, "Issue #9: a C function has no source")
	ri = call("lua_inspect", { expr = "{}" })
	check(ri.ok and ri.result.source == nil, "Issue #9: a table has no source")
	__issue9_fn = nil
end

-- A second Lua state (new map): reload the runtime with another generation. Its ids differ from the first state's.
local function new_state(generation)
	__mcpagent = {}
	__mcpagent_native.generation = generation
	for _, name in ipairs({ "00_json.lua", "10_core.lua", "20_lua.lua", "22_check.lua", "25_jobs.lua", "30_session.lua", "50_tests.lua" }) do
		assert(loadfile(dir .. "/" .. name))()
	end
	A, H, J = __mcpagent, __mcpagent.handlers, __mcpagent.json
end
local old_id = gen_a.result.id
new_state(8)
local gen_b = call("job_start", { code = "return 2", async = true })
check(gen_b.ok and gen_b.result.id:match("^server%-g8%-%d+$") ~= nil, "new state: id carries the new generation: " .. tostring(gen_b.result and gen_b.result.id))
check(gen_b.result.id ~= old_id, "same sequence number, different state: different ids")
local stale = call("job_poll", { id = old_id })
check(not stale.ok and stale.error.code == "not_found", "the new state does not know the old state's id")

-- Issue #11: RunConsoleCommand of a command the engine blocks from Lua does nothing without a word; lua_exec / lua_job
-- now report it (blocked_console_commands + warning), only for the commands that really are blocked.
local ran = {}
local real_rcc = function(cmd, ...) ran[#ran + 1] = cmd end
RunConsoleCommand = real_rcc
IsConCommandBlocked = function(c) return c == "fps_max" or c == "volume_sfx" end
r = call("lua_exec", { code = "RunConsoleCommand('fps_max', '30') RunConsoleCommand('sv_gravity', '500') RunConsoleCommand('fps_max', '40') return 1" })
check(r.ok and type(r.result.blocked_console_commands) == "table" and #r.result.blocked_console_commands == 1
	and r.result.blocked_console_commands[1] == "fps_max", "lua_exec reports the blocked command once")
check(r.ok and type(r.result.warning) == "string" and r.result.warning:find("fps_max", 1, true) and r.result.warning:find("console_exec", 1, true),
	"lua_exec warning names the command and the tool that works")
check(#ran == 3 and ran[2] == "sv_gravity", "the calls still reach RunConsoleCommand")
check(RunConsoleCommand == real_rcc, "RunConsoleCommand is put back after the call")
r = call("lua_exec", { code = "RunConsoleCommand('sv_gravity', '500') return 1" })
check(r.ok and r.result.blocked_console_commands == nil and r.result.warning == nil, "no field when nothing was blocked")
r = call("lua_exec", { code = "RunConsoleCommand('volume_sfx', '0') error('boom')" })
check(not r.ok and RunConsoleCommand == real_rcc, "RunConsoleCommand is put back after an error")
r = run_job({ code = "RunConsoleCommand('fps_max', '30') job:frames(1) RunConsoleCommand('volume_sfx', '1') RunConsoleCommand('fps_max', '30') return 1" })
check(r.ok and r.result.state == "done" and type(r.result.blocked_console_commands) == "table" and #r.result.blocked_console_commands == 2
	and type(r.result.warning) == "string" and r.result.warning:find("volume_sfx", 1, true), "lua_job reports the blocked commands of all its resumes")
check(RunConsoleCommand == real_rcc, "RunConsoleCommand is put back between a job's resumes")
r = run_job({ code = "RunConsoleCommand('sv_gravity', '1') return 1" })
check(r.ok and r.result.blocked_console_commands == nil, "lua_job: no field when nothing was blocked")
IsConCommandBlocked = nil
r = call("lua_exec", { code = "RunConsoleCommand('fps_max', '30') return 1" })
check(r.ok and r.result.blocked_console_commands == nil, "without IsConCommandBlocked (older game) nothing is claimed")

-- Issue #47: RunConsoleCommand and game.ConsoleCommand only queue the command (the engine runs it at the end of the frame and prints
-- a refusal then): lua_exec counts the ones its code queued, so the module can wait for the frame; nothing queued, no field.
do
	local gran = {}
	local old_gcc = game.ConsoleCommand
	local mine = function(s) gran[#gran + 1] = s end
	game.ConsoleCommand = mine
	r = call("lua_exec", { code = "RunConsoleCommand('ai_disable', '1') RunConsoleCommand('sv_cheats', '1') game.ConsoleCommand('ai_disable 1\\n') return 1" })
	check(r.ok and r.result.queued_console_commands == 3, "Issue #47: lua_exec counts the console commands it queued")
	check(#gran == 1 and gran[1] == "ai_disable 1\n", "Issue #47: game.ConsoleCommand still reaches the engine")
	check(RunConsoleCommand == real_rcc and game.ConsoleCommand == mine, "Issue #47: both functions are put back after the call")
	r = call("lua_exec", { code = "game.ConsoleCommand('x') error('boom')" })
	check(not r.ok and game.ConsoleCommand == mine, "Issue #47: game.ConsoleCommand is put back after an error")
	r = call("lua_exec", { code = "return 1" })
	check(r.ok and r.result.queued_console_commands == nil, "Issue #47: no field when nothing was queued")
	game.ConsoleCommand = old_gcc
end

-- Issue #3 (live fuzz): debug_draw had no "arrow" primitive. A.arrow_segments(from, to) is the shaft plus two head wings
-- as plain {x,y,z} pairs (the render hook turns them into lines): the shaft ends at the tip, the wings start at the tip
-- and lie behind it, a zero-length arrow has no head, and a vertical arrow still gets wings.
do
	local segs = A.arrow_segments({ x = 0, y = 0, z = 0 }, { x = 100, y = 0, z = 0 })
	check(type(segs) == "table" and #segs == 3, "arrow: shaft and two wings")
	local s0 = segs[1]
	check(s0.a.x == 0 and s0.b.x == 100 and s0.b.y == 0, "arrow: the shaft goes from the start to the tip")
	local w1, w2 = segs[2], segs[3]
	check(w1.a.x == 100 and w2.a.x == 100 and w1.b.x < 100 and w2.b.x < 100, "arrow: wings start at the tip and lie behind it")
	check(w1.b.y == -w2.b.y and w1.b.y ~= 0, "arrow: wings are symmetric around the shaft")
	local v = A.arrow_segments({ x = 0, y = 0, z = 0 }, { x = 0, y = 0, z = 100 })
	check(#v == 3 and (v[2].b.x ~= 0 or v[2].b.y ~= 0), "arrow: a vertical arrow still has a head")
	local z = A.arrow_segments({ x = 5, y = 5, z = 5 }, { x = 5, y = 5, z = 5 })
	check(#z == 1, "arrow: zero length has no head")
	local nan = A.arrow_segments({ x = 0, y = 0, z = 0 }, { x = 0 / 0, y = 0, z = 0 })
	check(#nan == 1, "arrow: a non-finite tip draws the shaft only")
end

-- Issue #3 (live fuzz): a clientside-only entity (ClientsideModel) has EntIndex -1 in ents_find, and ent_info refuses ids
-- below 0, so the agent had no handle: ents_find now says so in `note`. A non-finite number is written as JSON null.
do
	local fake_ents = {
		{ EntIndex = 5, class = "prop_physics" },
		{ EntIndex = -1, class = "class C_PhysPropClientside" },
	}
	local function mk(d)
		local e = { d = d }
		function e:EntIndex() return d.EntIndex end
		function e:GetClass() return d.class end
		function e:GetPos() return { x = 1, y = 2, z = 3 } end
		function e:GetAngles() return { p = 0, y = 0, r = 0 } end
		function e:GetModel() return "models/props_c17/oildrum001.mdl" end
		function e:IsPlayer() return false end
		function e:IsValid() return true end
		return e
	end
	IsValid = function(e) return e ~= nil end
	local list = {}
	for i, d in ipairs(fake_ents) do list[i] = mk(d) end
	ents = { GetAll = function() return list end }
	local f = assert(loadfile(dir .. "/60_world.lua"))
	f()
	r = call("ents_find", {})
	check(r.ok and r.result.count == 2 and r.result.entities[2].id == -1, "ents_find: a clientside entity has id -1")
	check(type(r.result.note) == "string" and r.result.note:find("clientside", 1, true) and r.result.note:find("-1", 1, true)
		and r.result.note:find("lua_exec", 1, true), "ents_find: id -1 is explained in a note (no ent_info handle)")
	r = call("ents_find", { class = "prop_physics" })
	check(r.ok and r.result.count == 1 and r.result.note == nil, "ents_find: no note when every entity has an index")
	-- A NaN or infinite number is written as null (the output schemas accept null for every number).
	local enc = J.encode({ pos = J.array({ 0 / 0, 1, math.huge, -math.huge }) })
	check(enc:find("null", 1, true) and not enc:find("nan", 1, true) and not enc:find("inf", 1, true), "non-finite numbers are written as null: " .. enc)
end
-- Issue #9 (chaos testing 2026-11-20): mount_probe asks the realm's own file system whether it finds files of the mounted
-- folder (file.Exists and file.Time with "LUA", which see the mounted folder): the module cannot know it from the folder alone.
file = { Exists = function(n, p) return p == "LUA" and n == "pba/a.lua" end,
	Time = function(n, p) if p == "LUA" and n == "pba/a.lua" then return 1234 end return 0 end }
r = call("mount_probe", { files = { { name = "pba/a.lua" }, { name = "zz/none.lua" } } })
check(r.ok and #r.result.answers == 2 and r.result.answers[1].exists == true and r.result.answers[1].time == 1234
	and r.result.answers[2].exists == false and r.result.answers[2].time == nil, "mount_probe answers exists and time per file, in order")
r = call("mount_probe", { files = "pba/a.lua" })
check(not r.ok and r.error.code == "invalid_params", "mount_probe: files must be a list")
r = call("mount_probe", { files = { { name = 5 } } })
check(not r.ok and r.error.code == "invalid_params", "mount_probe: a file name must be a string")
local many = {}
for i = 1, 40 do many[i] = { name = "x" .. i .. ".lua" } end
r = call("mount_probe", { files = many })
check(not r.ok and r.error.code == "invalid_params", "mount_probe: at most a few files (it runs on the main thread)")
file = nil
r = call("mount_probe", { files = { { name = "pba/a.lua" } } })
check(not r.ok, "mount_probe without a file library is an error, not a guess")

-- ui_click / ui_key: the state the DLL reads before it posts input (menu: game UI, loading, backbuffer size; client: cursor).
do
	local realm_before = A.realm
	local old = { gui = gui, vgui = vgui, ScrW = ScrW, ScrH = ScrH, IsInLoading = IsInLoading, IsInGame = IsInGame }
	ScrW, ScrH = function() return 1280 end, function() return 720 end
	gui = { IsGameUIVisible = function() return true end }
	vgui = { CursorVisible = function() return false end }
	IsInLoading, IsInGame = function() return false end, function() return true end
	A.realm = "menu"
	r = call("ui_state", {})
	check(r.ok and r.result.realm == "menu" and r.result.game_ui == true and r.result.loading == false and r.result.in_game == true
		and r.result.scr_w == 1280 and r.result.scr_h == 720 and r.result.cursor == nil, "ui_state (menu): game UI, loading, backbuffer size")
	gui = { IsGameUIVisible = function() return nil end }
	r = call("ui_state", {})
	check(r.ok and r.result.game_ui == false, "ui_state (menu): a nil from IsGameUIVisible is false")
	IsInLoading = function() return true end
	check(call("ui_state", {}).result.loading == true, "ui_state (menu): loading screen")
	A.realm = "client"
	r = call("ui_state", {})
	check(r.ok and r.result.cursor == false and r.result.game_ui == nil and r.result.scr_w == 1280, "ui_state (client): cursor hidden")
	vgui = { CursorVisible = function() return true end }
	check(call("ui_state", {}).result.cursor == true, "ui_state (client): cursor visible (a Derma popup is open)")
	-- An older build without these functions: no field, no error.
	gui, vgui, ScrW, ScrH, IsInLoading, IsInGame = nil, nil, nil, nil, nil, nil
	r = call("ui_state", {})
	check(r.ok and r.result.cursor == nil and r.result.scr_w == nil, "ui_state (client): missing APIs give no field")
	A.realm = "menu"
	r = call("ui_state", {})
	check(r.ok and r.result.game_ui == nil and r.result.loading == false and r.result.in_game == false, "ui_state (menu): missing APIs give no field")
	A.realm = realm_before
	gui, vgui, ScrW, ScrH, IsInLoading, IsInGame = old.gui, old.vgui, old.ScrW, old.ScrH, old.IsInLoading, old.IsInGame
end

-- tests_run (Issue #16, #21, #22, #26): the runner that `tests_run` drives, with test files given as source strings.
do
	local function run_tests(sources, extra)
		local files = {}
		for i, src in ipairs(sources) do files[i] = { name = "t" .. i .. ".lua", chunkname = "@t" .. i .. ".lua", source = src } end
		local args = { files = files, detail = "all" }  -- Issue #37: the default answer is compact; these checks read every case
		for k, v in pairs(extra or {}) do args[k] = v end
		if args.only_failures ~= nil and (extra or {}).detail == nil then args.detail = nil end
		local res = call("tests_run", args)
		if not res.ok then print("tests_run error", res.error and res.error.message) end
		return res.ok and res.result or res
	end
	local function case_of(res, fi, name)
		for _, c in ipairs(res.files[fi].cases) do if c.name == name then return c end end
	end

	-- Issue #16: a failing assertion reports its line (it was line: null), and its message is plain text.
	local res = run_tests({ "return { groupName = 'g', cases = {\n" ..
		"{ name = 'two', func = function()\n" ..          -- line 2
		"  expect(1).to.equal(1)\n" ..                    -- line 3
		"  expect(2).to.equal(3)\n" ..                    -- line 4 fails
		"end } } }" })
	local c = case_of(res, 1, "two")
	check(c and c.status == "fail" and c.message == "expected 2 to equal 3" and c.line == 4,
		"tests_run: a failed assertion reports its own line (got " .. tostring(c and c.line) .. ")")

	-- Issue #16 / #11: assert(ok, err) around expect() used to hide the message ("string expected, got table").
	res = run_tests({ "return { groupName = 'g', cases = { { name = 'wrapped', func = function()\n" ..
		"  local ok, err = pcall(function() expect(1).to.equal(2) end)\n" ..
		"  assert(ok, err)\n" ..
		"end } } }" })
	c = case_of(res, 1, "wrapped")
	check(c and c.status == "fail" and c.message == "expected 1 to equal 2", "tests_run: assert(ok, err) around expect() keeps the message and the fail status ("
		.. tostring(c and c.status) .. ": " .. tostring(c and c.message) .. ")")
	-- ...also through error(err) and a rethrow with a prefix
	res = run_tests({ "return { groupName = 'g', cases = { { name = 'rethrown', func = function()\n" ..
		"  local ok, err = pcall(function() expect(1).to.equal(2) end)\n" ..
		"  if not ok then error('context: ' .. err) end\n" ..
		"end } } }" })
	c = case_of(res, 1, "rethrown")
	check(c and c.status == "fail" and c.message == "expected 1 to equal 2", "tests_run: a rethrown assertion failure is still a failure")
	-- an expectation failure caught by the test is a string a test can match
	res = run_tests({ "return { groupName = 'g', cases = { { name = 'matched', func = function()\n" ..
		"  expect(function() expect(1).to.equal(2) end).to.errWith('expected 1 to equal 2')\n" ..
		"end } } }" })
	c = case_of(res, 1, "matched")
	check(c and c.status == "pass", "tests_run: errWith sees the text of an expectation failure")

	-- Issue #16: other error objects become text.
	res = run_tests({ "return { groupName = 'g', cases = {\n" ..
		"{ name = 'obj', func = function() error({ code = 5, message = 'boom obj' }) end },\n" ..
		"{ name = 'plain table', func = function() error({ 1, 2, x = 'y' }) end },\n" ..
		"{ name = 'string', func = function() error('plain', 0) end } } }" })
	c = case_of(res, 1, "obj")
	check(c and c.status == "error" and c.message == "boom obj", "tests_run: an error object with a message field reads as that message (" .. tostring(c and c.message) .. ")")
	c = case_of(res, 1, "plain table")
	check(c and c.status == "error" and c.message:find("error object", 1, true) and c.message:find('"x"', 1, true) and not c.message:find("table: 0x", 1, true),
		"tests_run: another error table is serialized, not 'table: 0x...' (" .. tostring(c and c.message) .. ")")
	c = case_of(res, 1, "string")
	check(c and c.status == "error" and c.message == "plain", "tests_run: a string error is unchanged")

	-- Issue #16: case filter (name substring, case-insensitive); beforeAll does not run for a file without a match.
	local filtered = "return { groupName = 'g', beforeAll = function() BEFORE_ALL_RUNS = (BEFORE_ALL_RUNS or 0) + 1 end, cases = {\n" ..
		"{ name = 'Alpha one', func = function() end },\n" ..
		"{ name = 'beta two', func = function() end },\n" ..
		"{ name = 'alpha three', func = function() error('x') end } } }"
	BEFORE_ALL_RUNS = nil
	res = run_tests({ filtered }, { case = "ALPHA" })
	check(#res.files[1].cases == 2 and res.totals.pass == 1 and res.totals.error == 1 and res.files[1].filtered == 1,
		"tests_run: `case` keeps the cases whose name contains it (case-insensitive) and counts what it left out")
	res = run_tests({ filtered }, { case = "nothing like this" })
	check(#res.files[1].cases == 0 and BEFORE_ALL_RUNS == 1 and res.ok == true, "tests_run: no case matches: nothing runs, beforeAll does not run, not a failure")
	BEFORE_ALL_RUNS = nil

	-- Issue #16: only_failures lists the fail/error cases only, with the counts of each file; totals count everything.
	res = run_tests({ filtered }, { only_failures = true })
	check(#res.files[1].cases == 1 and res.files[1].cases[1].name == "alpha three" and res.totals.pass == 2 and res.totals.error == 1
		and res.files[1].totals.pass == 2 and res.files[1].totals.error == 1, "tests_run: only_failures lists the failing cases only; totals stay whole")
	res = run_tests({ filtered })
	check(#res.files[1].cases == 3 and res.files[1].totals and res.files[1].totals.pass == 2, "tests_run: detail all lists every case, and each file has its counts")

	-- Issue #37: the DEFAULT answer is compact: totals, ok, only the files with something to read and only their non-green cases,
	-- and files_ok (the count of the fully green files) so that a green run is still visibly green.
	local green = "return { groupName = 'green', cases = { { name = 'a', func = function() end }, { name = 'b', func = function() end } } }"
	local mixed = "return { groupName = 'mixed', cases = {\n" ..
		"{ name = 'fine', func = function() end },\n" ..
		"{ name = 'broken', func = function() expect(1).to.equal(2) end },\n" ..
		"{ name = 'later', func = function() expect.skip('not now') end } } }"
	local after_bad = "return { groupName = 'afterbad', afterAll = function() error('cleanup failed') end, cases = { { name = 'p', func = function() end } } }"
	local setup_bad = "return { groupName = 'setupbad', beforeAll = function() error('no setup') end, cases = { { name = 'q', func = function() end } } }"
	local function default_run(sources, extra)
		local files = {}
		for i, src in ipairs(sources) do files[i] = { name = "d" .. i .. ".lua", chunkname = "@d" .. i .. ".lua", source = src } end
		local args = { files = files }
		for k, v in pairs(extra or {}) do args[k] = v end
		local r = call("tests_run", args)
		return r.ok and r.result or r
	end
	res = default_run({ green, mixed, green })
	check(#res.files == 1 and res.files[1].group == "mixed" and res.files_ok == 2 and res.ok == false,
		"tests_run default: only the file with a problem is listed, files_ok counts the green ones")
	check(res.totals.pass == 5 and res.totals.fail == 1 and res.totals.skip == 1 and res.files[1].totals.pass == 1 and res.files[1].totals.fail == 1,
		"tests_run default: totals (global and per file) still count every case")
	check(#res.files[1].cases == 2 and res.files[1].cases[1].name == "broken" and res.files[1].cases[1].message and res.files[1].cases[2].name == "later"
		and res.files[1].cases[2].status == "skip" and res.files[1].cases[2].message == "not now",
		"tests_run default: a file lists only its fail/error/skip cases, with their messages")
	res = default_run({ green, green })
	check(#res.files == 0 and res.files_ok == 2 and res.ok == true and res.totals.pass == 4 and J.encode(res.files) == "[]",
		"tests_run default: an all-green run lists no file (an empty array), files_ok says how many, ok is true")
	res = default_run({ after_bad, setup_bad, green })
	check(#res.files == 2 and res.files_ok == 1 and res.files[1].afterAll_error and res.files[2].setup_error,
		"tests_run default: a file with an afterAll or setup error is listed even if its cases passed")
	res = default_run({ "return { groupName = ", green })
	check(#res.files == 1 and res.files[1].error and res.files_ok == 1, "tests_run default: a file that does not load is listed")
	-- The old answer stays one argument away: detail "all", or only_failures = false (compatibility).
	res = default_run({ green, mixed }, { detail = "all" })
	check(#res.files == 2 and #res.files[1].cases == 2 and #res.files[2].cases == 3 and res.files_ok == nil, "tests_run detail all: every file, every case")
	res = default_run({ green, mixed }, { only_failures = false })
	check(#res.files == 2 and #res.files[1].cases == 2 and #res.files[2].cases == 3, "tests_run only_failures = false: the full answer (compatibility)")
	res = default_run({ green, mixed }, { only_failures = true })
	check(#res.files == 1 and res.files_ok == 1, "tests_run only_failures = true: the compact answer")
	res = default_run({ green, mixed }, { detail = "compact", only_failures = false })
	check(#res.files == 1 and res.files_ok == 1, "tests_run: detail wins over only_failures")

	-- Issue #21: what a case prints comes back as `output`: failing cases by default, all with output = "all", none with "none".
	local printing = "return { groupName = 'g', cases = {\n" ..
		"{ name = 'ok', func = function() print('seen', 1) end },\n" ..
		"{ name = 'bad', func = function() print('value', 42) MsgN('second') expect(1).to.equal(2) end },\n" ..
		"{ name = 'boom', func = function() print('before the error') error('x') end } } }"
	res = run_tests({ printing })
	check(case_of(res, 1, "ok").output == nil, "tests_run: a passing case has no output by default")
	check(case_of(res, 1, "bad").output == "value\t42\nsecond\n", "tests_run: print and MsgN of a failing case come back as output (" .. tostring(case_of(res, 1, "bad").output) .. ")")
	check(case_of(res, 1, "boom").output == "before the error\n", "tests_run: the output of an erroring case comes back")
	res = run_tests({ printing }, { output = "all" })
	check(case_of(res, 1, "ok").output == "seen\t1\n", "tests_run: output = all also gives the output of a passing case")
	res = run_tests({ printing }, { output = "none" })
	check(case_of(res, 1, "bad").output == nil, "tests_run: output = none gives no output")
	res = run_tests({ "return { groupName = 'g', cases = { { name = 'loud', func = function() for i = 1, 60 do print(string.rep('x', 100)) end error('x') end } } }" })
	local loud = case_of(res, 1, "loud").output
	check(loud and #loud < 5000 and loud:find("truncated", 1, true), "tests_run: a long output is cut, and says so")
	check(print == _G.print and type(print) == "function", "tests_run: print is put back after the run")

	-- Issue #16: skip markers: expect.skip(reason) at run time, skip = "reason" in the case.
	res = run_tests({ "return { groupName = 'g', cases = {\n" ..
		"{ name = 'runtime skip', func = function() expect.skip('player is dead') error('must not go on') end },\n" ..
		"{ name = 'static skip', skip = 'not on this map', func = function() error('must not run') end },\n" ..
		"{ name = 'when', when = false, func = function() error('must not run') end } } }" })
	c = case_of(res, 1, "runtime skip")
	check(c and c.status == "skip" and c.message == "player is dead" and res.totals.skip == 3 and res.ok == true, "tests_run: expect.skip(reason) marks the case skipped, with the reason")
	check(case_of(res, 1, "static skip").message == "not on this map", "tests_run: skip = 'reason' gives the reason")

	-- expect.skip(reason) in beforeAll skips every case of the file (it used to read as a setup error); afterAll does not run.
	AFTER_ALL_RAN = nil
	res = run_tests({ "return { groupName = 'g', beforeAll = function() expect.skip('no player') end,\n" ..
		"afterAll = function() AFTER_ALL_RAN = true end, cases = {\n" ..
		"{ name = 'a', func = function() error('must not run') end }, { name = 'b', func = function() error('must not run') end } } }" })
	check(res.totals.skip == 2 and res.totals.error == 0 and res.ok == true and res.files[1].setup_error == nil
		and res.files[1].cases[1].message == "no player" and AFTER_ALL_RAN == nil,
		"tests_run: expect.skip in beforeAll skips the whole file, with the reason")
	AFTER_ALL_RAN = nil

	-- A malformed entry of `cases` is an error result, not a crash that leaves `expect` replaced; `expect` is put back after a run.
	local expect_before = expect
	res = run_tests({ "return { groupName = 'g', cases = { 42, { name = 'fine', func = function() expect(1).to.equal(1) end } } }" })
	check(res.totals.error == 1 and res.totals.pass == 1 and res.files[1].cases[1].message:find("not a table", 1, true),
		"tests_run: a case that is not a table is reported as an error and the others still run")
	res = run_tests({ "return { groupName = 'g', cases = { 42 } }" }, { case = "x" })
	check(res.totals.error == 1, "tests_run: a case that is not a table is not hidden by a `case` filter")
	check(expect == expect_before, "tests_run: the global expect is put back after a run")

	-- Issue #26: `state` is one table per file, shared by every step and NOT reset between cases; files do not share it.
	local stateful = "return { groupName = 'g', beforeAll = function(state) state.all = 'set' end,\n" ..
		"beforeEach = function(state) state.n = (state.n or 0) + 1 end, cases = {\n" ..
		"{ name = 'one', func = function(state) state.from_one = true expect(state.n).to.equal(1) end },\n" ..
		"{ name = 'two', func = function(state) expect(state.from_one).to.beTrue() expect(state.all).to.equal('set') expect(state.n).to.equal(2) end } } }"
	res = run_tests({ stateful, stateful })
	check(res.totals.pass == 4 and res.ok, "tests_run: state is shared between a file's cases, not reset, and not shared between files")

	-- Issue #22: a count hook makes LuaJIT interpret (and not compile new code): a case that times something opts out.
	local hooks = "return { groupName = 'g', cases = {\n" ..
		"{ name = 'default', func = function() HOOK_DEFAULT = debug.gethook() ~= nil end },\n" ..
		"{ name = 'timing', timing = true, func = function() HOOK_TIMING = debug.gethook() ~= nil end },\n" ..
		"{ name = 'zero', timeout = 0, func = function() HOOK_ZERO = debug.gethook() ~= nil end } } }"
	res = run_tests({ hooks })
	check(HOOK_DEFAULT == true and HOOK_TIMING == false and HOOK_ZERO == false, "tests_run: `timing = true` and `timeout = 0` run a case with no hook; the default keeps one")
	HOOK_DEFAULT, HOOK_TIMING, HOOK_ZERO = nil, nil, nil
	res = run_tests({ hooks }, { budget = 0 })
	check(HOOK_DEFAULT == false and HOOK_TIMING == false and res.ok, "tests_run: budget 0 installs no hook anywhere")
	HOOK_DEFAULT, HOOK_TIMING, HOOK_ZERO = nil, nil, nil
	local tr, tres = A.run_budget(function() return debug.gethook() ~= nil end, 0)
	check(tr and tres[1] == false, "run_budget: a budget of 0 means no limit and no hook")
	tr, tres = A.run_budget(function() return debug.gethook() ~= nil end, 5)
	check(tr and tres[1] == true, "run_budget: a positive budget installs the hook")
	check(debug.gethook() == nil, "run_budget: the hook is gone afterwards")
end

-- Issue #15: hooks added by a lua_exec / lua_job chunk are guarded: after N identical errors in a row the hook is removed and a
-- line is logged; the hook keeps its identifier (hook.Remove still works); other hooks and other errors are left alone.
do
	local old_hook, old_MsgN, old_native_note = hook, MsgN, __mcpagent_native.hook_error
	local table_ = {}
	hook = {
		Add = function(ev, id, f) table_[ev] = table_[ev] or {} table_[ev][id] = f end,
		Remove = function(ev, id) if table_[ev] then table_[ev][id] = nil end end,
		GetTable = function() return table_ end,
	}
	assert(loadfile(dir .. "/40_hooks.lua"))()  -- hook_list (guard origin, Issue #34 added_by) is part of what this block checks
	local logged, noted = {}, {}
	MsgN = function(...) logged[#logged + 1] = table.concat({ ... }, " ") end
	__mcpagent_native.hook_error = function(ev, id, msg, stack) noted[#noted + 1] = { ev, id, msg, stack } end
	local function fire(ev, id, ...)  -- like hook.Call: errors propagate, the engine reports them
		local f = table_[ev] and table_[ev][id]
		if not f then return "gone" end
		return pcall(f, ...)
	end

	r = call("lua_exec", { code = "hook.Add('Think', 'bad', function() local x = nil; return x.y end) hook.Add('Think', 'good', function(a, b) return a + b, 'ok' end) return hook.Add == nil" })
	check(r.ok and r.result.values[1] == false, "guard: lua_exec still works with the guard on")
	check(table_.Think.bad ~= nil and table_.Think.good ~= nil, "guard: hooks keep their identifier")
	local ok1, a1, a2 = fire("Think", "good", 2, 3)
	check(ok1 and a1 == 5 and a2 == "ok", "guard: a guarded hook passes its arguments and results through")
	check(hook.Add ~= nil and select("#", pcall(hook.Add, "X", "y", function() end)) == 1, "guard: hook.Add is the original again after the chunk")
	local ok2, e2 = fire("Think", "bad")
	check(ok2 == false and tostring(e2):find("attempt to index", 1, true), "guard: the error still reaches the caller (the engine reports it)")
	check(#noted == 1 and noted[1][1] == "Think" and noted[1][2] == "bad" and tostring(noted[1][3]):find("attempt to index", 1, true), "guard: the first error of a hook is noted with its hook name")
	for i = 1, 400 do fire("Think", "bad") end
	check(table_.Think.bad == nil, "guard: removed after the default limit of identical errors")
	check(#logged == 1 and logged[1]:find("Think", 1, true) and logged[1]:find("bad", 1, true) and logged[1]:find("300", 1, true), "guard: exactly one line is logged on removal")
	check(table_.Think.good ~= nil, "guard: a hook that did not fail is left alone")

	-- The wrapper allocates nothing per call (it stays on hooks that run every frame): no closure, no table, no vararg pack.
	r = call("lua_exec", { code = "hook.Add('Alloc', 'a', function(a, b) return a + b, a end)" })
	local af = table_.Alloc.a
	for _ = 1, 1000 do af(1, 2) end  -- warm up (the JIT compiles its trace)
	collectgarbage("collect")
	collectgarbage("stop")
	local c0 = collectgarbage("count")
	for _ = 1, 200000 do af(1, 2) end
	local c1 = collectgarbage("count")
	collectgarbage("restart")
	check(c1 - c0 < 2, "guard: a successful hook call allocates nothing (grew " .. (c1 - c0) .. " KB over 200000 calls)")

	-- The error keeps the stack of the point it was raised at: the module's note carries it (errors_since shows it).
	r = call("lua_exec", { code = "hook.Add('T7', 'deep', function()\n\tlocal function inner() error('deep') end\n\tinner()\nend)" })
	local n_before = #noted
	local ok7, e7 = fire("T7", "deep")
	check(ok7 == false and tostring(e7):find("deep", 1, true), "guard: the error is still rethrown")
	local note7 = noted[n_before + 1]
	local frames7 = note7 and type(note7[4]) == "string" and J.decode(note7[4]) or nil
	check(type(frames7) == "table" and #frames7 >= 2, "guard: the note carries the stack of the error point")
	local lines7, has_core = {}, false
	for _, fr in ipairs(type(frames7) == "table" and frames7 or {}) do
		lines7[#lines7 + 1] = tostring(fr.line)
		if tostring(fr.file):find("10_core", 1, true) then has_core = true end
	end
	check(table.concat(lines7, ","):find("2", 1, true) and table.concat(lines7, ","):find("3", 1, true), "guard: the stack has the lines of inner (2) and of the hook function (3): " .. table.concat(lines7, ","))
	check(not has_core, "guard: the runtime's own frames are cut from the stack")

	-- The limit is an option; a different error resets the streak; a success resets it too.
	r = call("lua_exec", { code = "n = 0 hook.Add('T2', 'flip', function(k) if k == 'ok' then return 1 end n = n + 1 error('boom' .. (n % 2)) end)", hook_guard = 5 })
	for i = 1, 20 do fire("T2", "flip") end
	check(table_.T2.flip ~= nil, "guard: alternating messages never make a streak")
	for i = 1, 4 do fire("T2", "flip", "ok") end
	r = call("lua_exec", { code = "hook.Add('T3', 'same', function(k) if k ~= 'ok' then error('same') end end)", hook_guard = 5 })
	for i = 1, 4 do fire("T3", "same") end
	fire("T3", "same", "ok")
	for i = 1, 4 do fire("T3", "same") end
	check(table_.T3.same ~= nil, "guard: a success resets the streak")
	fire("T3", "same")
	check(table_.T3.same == nil, "guard: removed after hook_guard identical errors in a row")

	-- Messages that differ only by a hexadecimal address ("table: 0x...") are the same error: the streak counts them.
	r = call("lua_exec", { code = "hook.Add('T8', 'addr', function() error('bad ' .. tostring({})) end)", hook_guard = 4 })
	local n_noted = #noted
	for i = 1, 3 do fire("T8", "addr") end
	check(table_.T8.addr ~= nil and #noted == n_noted + 1, "guard: an error with a new address each time is noted once")
	fire("T8", "addr")
	check(table_.T8.addr == nil, "guard: removed after hook_guard errors that differ only by an address")

	-- A guarded hook that runs another guarded hook: the inner one is named, noted and removed; the outer is not judged for it.
	NEST_T = table_
	r = call("lua_exec", { code = "hook.Add('T9', 'inner', function() error('inner failed') end) hook.Add('T9', 'outer', function() NEST_T.T9.inner() end)", hook_guard = 3 })
	n_noted = #noted
	for i = 1, 3 do fire("T9", "outer") end
	check(#noted == n_noted + 1 and noted[n_noted + 1][2] == "inner", "guard: the error of a nested guarded hook is noted for the inner hook only")
	check(table_.T9.inner == nil and table_.T9.outer ~= nil, "guard: the inner hook is removed, the outer one is left alone")
	NEST_T = nil

	-- hook_list shows where the hook's own function was defined, not the guard's wrapper.
	r = call("lua_exec", { code = "\n\nhook.Add('T10', 'where', function() end)" })
	r = call("hook_list", { event = "T10" })
	local h10 = r.ok and r.result.hooks.T10 and r.result.hooks.T10[1]
	check(h10 and h10.line == 3 and not tostring(h10.source):find("10_core", 1, true), "guard: hook_list names the hook's own source line, not the wrapper's")

	-- hook_guard 0 turns it off: the hook added is the very function the chunk passed.
	r = call("lua_exec", { code = "G_F = function() error('x') end hook.Add('T4', 'raw', G_F)", hook_guard = 0 })
	check(table_.T4.raw == G_F, "guard: hook_guard 0 adds the hook unchanged")
	-- A hook added outside any chunk run (by the game itself) is never wrapped.
	local plain = function() end
	hook.Add("T5", "plain", plain)
	check(table_.T5.plain == plain, "guard: hooks added outside a run are not wrapped")

	-- A job: hooks added during a resume are guarded, also after a yield; others added meanwhile are not.
	local before = #logged
	local st = call("job_start", { code = "hook.Add('T6', 'j1', function() error('jerr') end) job:yield() hook.Add('T6', 'j2', function() error('jerr2') end) return 1", hook_guard = 3 })
	H.job_tick()
	local foreign = function() end
	hook.Add("T6", "foreign", foreign)  -- between two resumes: not the job's
	for _ = 1, 3 do H.job_tick() end
	check(table_.T6.foreign == foreign, "guard: a hook added between two resumes of a job is not wrapped")
	for i = 1, 3 do fire("T6", "j1") fire("T6", "j2") end
	check(table_.T6.j1 == nil and table_.T6.j2 == nil and #logged == before + 2, "guard: hooks added by a job (before and after a yield) are removed after hook_guard errors")
	check(hook.Add ~= nil, "guard: hook.Add restored after a job")
	call("job_poll", { id = st.result.id })

	-- Issue #33: the module asks for the guard for code the agent typed only. For a real file (lua_exec_file, lua_reload) it sends
	-- hook_guard 0 and the tool: the hook is exactly the file's function, not a wrapper, and the guard never judges it.
	r = call("lua_exec", { code = "FILE_F = function() error('file hook') end hook.Add('T11', 'file', FILE_F)", hook_guard = 0, tool = "lua_exec_file", chunkname = "@lua/addon/hooks.lua" })
	check(r.ok and table_.T11.file == FILE_F, "Issue #33: a hook added by a file (hook_guard 0, tool lua_exec_file) is the file's own function")
	for _ = 1, 400 do fire("T11", "file") end
	check(table_.T11.file == FILE_F, "Issue #33: an unwrapped hook is never removed by the guard")
	r = call("lua_exec", { code = "REL_F = function() end hook.Add('T11', 'reload', REL_F)", hook_guard = 0, tool = "lua_reload", chunkname = "@lua/addon/sh_core.lua" })
	check(r.ok and table_.T11.reload == REL_F, "Issue #33: a reloaded file's hook is the file's own function")
	-- A file that keeps `local hook_Add = hook.Add` must keep the game's function: an unguarded file run never replaces hook.Add.
	local add_before = hook.Add
	r = call("lua_exec", { code = "KEPT_ADD = hook.Add", hook_guard = 0, tool = "lua_reload", chunkname = "@lua/addon/sh_keep.lua" })
	check(r.ok and KEPT_ADD == add_before, "Issue #33: hook.Add is not replaced while a reloaded file runs (a cached hook.Add stays the game's)")
	KEPT_ADD = nil
	-- An explicit hook_guard above 0 on lua_exec_file opts in (the module passes it through).
	r = call("lua_exec", { code = "OPT_F = function() error('opt') end hook.Add('T11', 'optin', OPT_F)", hook_guard = 3, tool = "lua_exec_file", chunkname = "@lua/addon/opt.lua" })
	check(table_.T11.optin ~= OPT_F and mcpagent.unwrap(table_.T11.optin) == OPT_F, "Issue #33: hook_guard above 0 on lua_exec_file wraps again")
	for _ = 1, 3 do fire("T11", "optin") end
	check(table_.T11.optin == nil, "Issue #33: ...and removes it after that many identical errors")
	-- lua_exec {code} (no hook_guard sent) wraps, and mcpagent.unwrap gives the original function back.
	r = call("lua_exec", { code = "TYPED_F = function() end hook.Add('T11', 'typed', TYPED_F)", tool = "lua_exec" })
	check(table_.T11.typed ~= TYPED_F, "Issue #33: a hook added by lua_exec {code} is the guard's wrapper")
	check(mcpagent.unwrap(table_.T11.typed) == TYPED_F and mcpagent.unwrap(TYPED_F) == TYPED_F and mcpagent.unwrap(nil) == nil,
		"Issue #33: mcpagent.unwrap gives the original of a wrapped hook, and any other value as it is")

	-- Issue #34: hook_list says which tool added a hook, from which chunk and when; added_by filters.
	hook.Add("T11", "foreign", function() end)  -- added by the game, outside any chunk
	r = call("hook_list", { event = "T11" })
	local by_id = {}
	for _, h in ipairs(r.ok and r.result.hooks.T11 or {}) do by_id[h.id] = h end
	check(by_id.foreign and by_id.foreign.added_by == nil and by_id.foreign.added_at == nil, "Issue #34: a hook the game added has no added_by")
	check(by_id.file and by_id.file.added_by == "lua_exec_file" and by_id.file.chunk == "@lua/addon/hooks.lua" and type(by_id.file.added_at) == "number",
		"Issue #34: added_by, chunk and added_at of a file's hook")
	check(by_id.reload and by_id.reload.added_by == "lua_reload" and by_id.typed and by_id.typed.added_by == "lua_exec" and by_id.typed.chunk == "=mcpagent:server",
		"Issue #34: lua_reload and lua_exec are named, the default chunk name is shown")
	check(type(r.result.now) == "number" and by_id.file and r.result.now >= by_id.file.added_at, "Issue #34: now is on the clock of added_at")
	r = call("hook_list", { event = "T11", added_by = "mcp" })
	check(r.ok and r.result.count == 3 and #r.result.hooks.T11 == 3, "Issue #34: added_by mcp keeps the hooks the tools added and not the game's")
	r = call("hook_list", { event = "T11", added_by = "lua_reload" })
	check(r.ok and r.result.count == 1 and r.result.hooks.T11[1].id == "reload", "Issue #34: added_by with one tool's name")
	r = call("hook_list", { added_by = "mcp", name = "TYP" })
	check(r.ok and r.result.count == 1 and r.result.hooks.T11[1].id == "typed" and r.result.hooks.T10 == nil, "Issue #34: added_by combines with name (events left empty are omitted)")
	r = call("hook_list", { added_by = "bogus" })
	check(not r.ok and r.error.code == "invalid_params", "Issue #34: an unknown added_by is refused")
	-- A job: named lua_job with its own chunk name, also for a hook added after a yield.
	st = call("job_start", { code = "hook.Add('T12', 'jobhook', function() end) job:yield() hook.Add('T12', 'jobhook2', function() end) return 1", chunkname = "=my_job" })
	for _ = 1, 4 do H.job_tick() end
	r = call("hook_list", { event = "T12", added_by = "lua_job" })
	check(r.ok and r.result.count == 2 and r.result.hooks.T12[1].chunk == "=my_job", "Issue #34: the hooks of a job (before and after a yield) are named lua_job with its chunk")
	call("job_poll", { id = st.result.id })
	-- A hook the addon replaced since is not ours any more, one that was removed is gone; hook_guard 0 still records.
	r = call("lua_exec", { code = "hook.Add('T13', 'swapped', function() end) hook.Add('T13', 'gone', function() end)", hook_guard = 0 })
	hook.Add("T13", "swapped", function() end)  -- the addon registers the same identifier again with its own function
	hook.Remove("T13", "gone")
	r = call("hook_list", { event = "T13", added_by = "mcp" })
	check(r.ok and r.result.count == 0 and next(r.result.hooks) == nil, "Issue #34: a replaced hook and a removed hook are not reported as the tools'")
	r = call("hook_list", { event = "T13" })
	check(r.ok and r.result.count == 1, "Issue #34: the replacing hook is still listed, without added_by")
	-- Nothing stays replaced after a chunk, and a hook added outside a chunk is not recorded.
	hook.Add("T13", "plain2", function() end)
	r = call("hook_list", { event = "T13", added_by = "mcp" })
	check(r.ok and r.result.count == 0, "Issue #34: a hook added after the chunk is not recorded")
	-- The registry is bounded: 600 hooks of one chunk keep the newest, never more than 500 entries. With the guard on, hook.Add
	-- records them in the order they were added; with it off they are found by comparing the hook table after the chunk (no order
	-- among the hooks of one chunk), so there only the cap is checked.
	r = call("lua_exec", { code = "for i = 1, 600 do hook.Add('TB', 'h' .. i, function() end) end" })
	r = call("hook_list", { event = "TB", added_by = "mcp" })
	local have = {}
	for _, h in ipairs(r.ok and r.result.hooks.TB or {}) do have[h.id] = true end
	check(r.ok and r.result.count <= 500 and r.result.count >= 300 and have.h600 and not have.h1, "Issue #34: the registry is capped (" .. tostring(r.result and r.result.count) .. " entries), the oldest go first")
	table_.TB = nil  -- every hook gone: nothing is kept for them
	r = call("lua_exec", { code = "for i = 1, 600 do hook.Add('TB', 'h' .. i, function() end) end", hook_guard = 0, tool = "lua_reload" })
	r = call("hook_list", { event = "TB", added_by = "mcp" })
	check(r.ok and r.result.count <= 500 and r.result.count >= 300, "Issue #34: the registry is capped without the guard too (" .. tostring(r.result and r.result.count) .. " entries)")
	table_.TB = nil
	r = call("hook_list", { added_by = "mcp", event = "TB" })
	check(r.ok and r.result.count == 0, "Issue #34: hooks that are gone are not reported")

	-- A chunk that fails still restores hook.Add.
	local orig_add = hook.Add
	r = call("lua_exec", { code = "error('chunk failed')" })
	check(not r.ok and hook.Add == orig_add, "guard: hook.Add restored when the chunk fails")
	hook, MsgN, __mcpagent_native.hook_error = old_hook, old_MsgN, old_native_note
end

-- Issue #29: lua_exec says how long the compile took besides the run: a 28 KB file that only defines functions runs in
-- ~0.005 ms, which reads like an empty reload.
r = call("lua_exec", { code = "return 1" })
check(r.ok and type(r.result.compile_ms) == "number" and type(r.result.duration_ms) == "number", "lua_exec reports compile_ms and duration_ms")

-- Issue #28: assign_to keeps the first returned value in a global of the realm (a data file outside lua/ run by lua_exec_file).
_G.MCP_FIXTURE = nil
r = call("lua_exec", { code = "return { a = 1, list = { 1, 2, 3 } }, 'second'", assign_to = "MCP_FIXTURE" })
check(r.ok and type(MCP_FIXTURE) == "table" and MCP_FIXTURE.a == 1 and #MCP_FIXTURE.list == 3, "assign_to stores the returned table in the global")
check(r.ok and r.result.assigned_to == "MCP_FIXTURE" and r.result.assigned_type == "table", "assign_to is reported with the stored type")
r = call("lua_exec", { code = "local t = {} for i = 1, 100 do t[i] = i end return t", assign_to = "MCP_FIXTURE2" })
check(r.ok and type(MCP_FIXTURE2) == "table" and #MCP_FIXTURE2 == 100 and r.result.truncated ~= nil and #r.result.values[1] < 100, "assign_to: the answer is a short preview, the global is whole")
r = call("lua_exec", { code = "local t = {} for i = 1, 100 do t[i] = i end return t", assign_to = "MCP_FIXTURE2", limit = 500 })
check(r.ok and #r.result.values[1] == 100 and r.result.truncated == nil, "assign_to: an explicit limit is honoured")
MCP_FIXTURE = "keep"
r = call("lua_exec", { code = "return nil", assign_to = "MCP_FIXTURE" })
check(r.ok and MCP_FIXTURE == "keep" and r.result.assigned_to == nil and type(r.result.note) == "string" and r.result.note:find("MCP_FIXTURE", 1, true),
	"assign_to: a chunk that returns nothing leaves the global alone and says so")
r = call("lua_exec", { code = "return 1", assign_to = "not a name" })
check(not r.ok and r.error.code == "invalid_params", "assign_to: only a plain global name")
r = call("lua_exec", { code = "return 1", assign_to = "a.b" })
check(not r.ok and r.error.code == "invalid_params", "assign_to: no dotted path")
r = call("lua_exec", { code = "error('boom')", assign_to = "MCP_FIXTURE" })
check(not r.ok and MCP_FIXTURE == "keep", "assign_to: a failing chunk assigns nothing")
MCP_FIXTURE, MCP_FIXTURE2 = nil, nil

-- Issue #19: include() of a file that is not under lua/ returns false without a word. A chunk run by a tool now gets a warning
-- that names the path and the way around (lua_exec_file with an absolute path). The call itself is passed through.
do
	local real_include, real_file = include, file
	local seen = {}
	local present = { ["addon/ok.lua"] = true, ["addon/sub/sibling.lua"] = true }
	file = { Exists = function(p, id) return id == "LUA" and present[p] == true end }
	include = function(p, ...) seen[#seen + 1] = p return present[p] and "loaded" or false end
	r = call("lua_exec", { code = "return include('../../../dev/addon/file.lua')" })
	check(r.ok and r.result.values[1] == false and type(r.result.warning) == "string" and r.result.warning:find("../../../dev/addon/file.lua", 1, true)
		and r.result.warning:find("lua_exec_file", 1, true) and r.result.warning:find("lua/", 1, true), "failed include: warning names the path and lua_exec_file")
	check(type(r.result.include_failed) == "table" and r.result.include_failed[1] == "../../../dev/addon/file.lua", "failed include: listed in include_failed")
	check(include ~= real_include and seen[1] == "../../../dev/addon/file.lua", "the call reached the real include with the same path")
	r = call("lua_exec", { code = "return include('addon/ok.lua')" })
	check(r.ok and r.result.values[1] == "loaded" and r.result.include_failed == nil and r.result.warning == nil, "include of a file under lua/: no warning")
	r = call("lua_exec", { code = "include('nope.lua') include('nope.lua') include('other.lua') return 1" })
	check(r.ok and #r.result.include_failed == 2, "failed include: each path once")
	-- The real engine (2026.09 x64, checked in game) returns NO value for a file it cannot find, not false.
	include = function(p) seen[#seen + 1] = p if present[p] then return "loaded" end end
	r = call("lua_exec", { code = "include('../../../dev/addon/none.lua') return 1" })
	check(r.ok and type(r.result.include_failed) == "table" and r.result.include_failed[1] == "../../../dev/addon/none.lua",
		"failed include that returns nothing (the engine's way): listed in include_failed")
	present["addon/nothing.lua"] = true
	r = call("lua_exec", { code = "include('addon/nothing.lua') return 1" })
	check(r.ok and r.result.include_failed == nil, "include of an existing file that returns nothing: no warning")
	-- A file that really returns false is not a failure when it exists.
	present["addon/false.lua"] = true
	include = function(p) return false end
	r = call("lua_exec", { code = "return include('addon/false.lua')" })
	check(r.ok and r.result.include_failed == nil, "include of an existing file that returns false: no warning")
	-- Relative to the calling file: found in the caller's folder, not a failure.
	include = function(p) return false end
	r = call("lua_exec", { code = "local v = include('sibling.lua') return v", chunkname = "@lua/addon/sub/main.lua" })
	check(r.ok and r.result.include_failed == nil, "include relative to the calling file's folder: no warning")
	r = call("lua_exec", { code = "local v = include('missing.lua') return v", chunkname = "@lua/addon/sub/main.lua" })
	check(r.ok and r.result.include_failed ~= nil, "include relative to the calling file's folder, not found: warning")
	-- (unverified, written without running) "../" climbs out of the caller's folder, a gamemode file's siblings count, the list is capped.
	present["addon/shared.lua"], present["mygm/gamemode/shared.lua"] = true, true
	local seen_target
	include = function(p) seen_target = p return false end
	r = call("lua_exec", { code = "local v = include('../shared.lua') return v", chunkname = "@lua/addon/sub/main.lua" })
	check(r.ok and r.result.include_failed == nil and seen_target == "addon/shared.lua", "include '../x.lua' relative to the calling file's folder: resolved, no warning")
	r = call("lua_exec", { code = "local v = include('shared.lua') return v", chunkname = "@gamemodes/mygm/gamemode/init.lua" })
	check(r.ok and r.result.include_failed == nil and seen_target == "mygm/gamemode/shared.lua", "include relative to a gamemode file's folder: resolved, no warning")
	r = call("lua_exec", { code = "local v = include('../../../x.lua') return v", chunkname = "@lua/addon/sub/main.lua" })
	check(r.ok and r.result.include_failed ~= nil and seen_target == "../../../x.lua", "include that climbs out of lua/: passed as given, warned")
	r = call("lua_exec", { code = "for i = 1, 50 do include('nofile' .. i .. '.lua') end return 1" })
	check(r.ok and #r.result.include_failed == 20, "include_failed is capped at 20 paths")
	include = function(p) return false end
	-- The call passes errors and several returns through, and include is put back.
	include = function(p) error("inside " .. p) end
	r = call("lua_exec", { code = "return include('a.lua')" })
	check(not r.ok and r.error.message:find("inside a.lua", 1, true), "include errors pass through")
	include = function() return 1, 2, 3 end
	r = call("lua_exec", { code = "return include('addon/ok.lua')" })
	check(r.ok and r.result.n == 3, "include returns pass through")
	local mine = include
	call("lua_exec", { code = "return 1" })
	check(include == mine, "include is put back after the call")
	include = function(p) return false end
	r = run_job({ code = "include('a/x.lua') job:frames(1) include('a/y.lua') return 1" })
	check(r.ok and r.result.state == "done" and type(r.result.include_failed) == "table" and #r.result.include_failed == 2
		and r.result.warning:find("lua_exec_file", 1, true), "lua_job reports failed includes of all its resumes")
	include, file = real_include, real_file
end

-- Issue #23: convar_get says whether the convar is archived (FCVAR_ARCHIVE, 128) instead of leaving the agent to decode `flags`
-- (ConVar:IsFlagSet(FCVAR_ARCHIVE) is not reliable from Lua). A convar the game's config.cfg lists is archived too, even when its
-- flags lack the bit (a convar made by CreateClientConVar(..., true): live, GetFlags had no 128 and it was in config.cfg).
do
	local old_flags, old_name, old_cfg = fake_cv.GetFlags, fake_cv.GetName, A.native.user_config
	fake_cv.GetName = function() return "pba_arch" end
	fake_cv.GetFlags = function() return 128 + 8 end
	r = call("convar_get", { name = "pba_arch" })
	check(r.ok and r.result.archived == true and r.result.archived_from == "flags" and r.result.flags == 136, "convar_get: FCVAR_ARCHIVE in the flags -> archived true")
	fake_cv.GetFlags = function() return 268763144 end
	r = call("convar_get", { name = "pba_arch" })
	check(r.ok and r.result.archived == false and r.result.archived_from == nil and r.result.in_config_cfg == nil, "convar_get: no archive bit, no config.cfg -> archived false")
	A.native.user_config = function() return 'pba_other "1"\npba_arch "5"\n' end
	r = call("convar_get", { name = "pba_arch" })
	check(r.ok and r.result.archived == true and r.result.archived_from == "config.cfg" and r.result.in_config_cfg == true,
		"convar_get: no archive bit but listed in config.cfg -> archived true, from config.cfg")
	A.native.user_config = function() return 'pba_other "1"\n' end
	r = call("convar_get", { name = "pba_arch" })
	check(r.ok and r.result.archived == false and r.result.in_config_cfg == false, "convar_get: config.cfg readable and without the convar -> archived false, in_config_cfg false")
	A.native.user_config = function() error("boom") end
	r = call("convar_get", { name = "pba_arch" })
	check(r.ok and r.result.archived == false, "convar_get: an unreadable config.cfg does not break the call")
	fake_cv.GetFlags, fake_cv.GetName, A.native.user_config = old_flags, old_name, old_cfg
end

-- Issue #18 item 2: hook_list takes `name`, a case-insensitive part of the hook identifier, so "is my hook gone from Think?" does not
-- need the whole list. Events with no match are left out and `count` counts the matches.
do
	local f1, f2 = function() end, function() end
	hook = { GetTable = function() return { Think = { ["pba_tick"] = f1, ["Other_Tick"] = f2, ["x"] = f2 }, Tick = { ["PBA_other"] = f1 } } end }
	assert(loadfile(dir .. "/40_hooks.lua"))()
	r = call("hook_list", {})
	check(r.ok and r.result.count == 4, "hook_list: without a filter every hook")
	r = call("hook_list", { name = "pba" })
	check(r.ok and r.result.count == 2 and #r.result.hooks.Think == 1 and r.result.hooks.Think[1].id == "pba_tick"
		and #r.result.hooks.Tick == 1 and r.result.hooks.Tick[1].id == "PBA_other", "hook_list name: case-insensitive part of the id, in every event")
	r = call("hook_list", { name = "pba", event = "Think" })
	check(r.ok and r.result.count == 1 and r.result.hooks.Tick == nil and r.result.event == "Think", "hook_list name + event")
	r = call("hook_list", { name = "gone", event = "Think" })
	check(r.ok and r.result.count == 0 and next(r.result.hooks) == nil and r.result.known == true, "hook_list name: no match is an empty list, not an error")
	r = call("hook_list", { name = "a.b" })
	check(r.ok and r.result.count == 0, "hook_list name is plain text, not a pattern")
	hook = nil
end

-- Issue #18 item 4: ent_info tells what is knowable about the entity reaching the client: the server realm says whether the entity is
-- always sent and which players' PVS it is in; the client realm says whether it is dormant. Fields are absent when the API is.
do
	local function ent(extra)
		local e = { }
		function e:EntIndex() return 12 end
		function e:GetClass() return "npc_grenade_frag" end
		function e:GetPos() return { x = 0, y = 0, z = 0 } end
		function e:GetAngles() return { p = 0, y = 0, r = 0 } end
		function e:GetModel() return "" end
		function e:IsPlayer() return false end
		function e:GetVelocity() return { x = 0, y = 0, z = 0 } end
		function e:Health() return 0 end
		function e:GetMaxHealth() return 0 end
		function e:GetSolid() return 0 end
		function e:GetMoveType() return 0 end
		function e:GetCollisionGroup() return 0 end
		function e:OBBMins() return { x = 0, y = 0, z = 0 } end
		function e:OBBMaxs() return { x = 0, y = 0, z = 0 } end
		function e:GetParent() return nil end
		function e:GetOwner() return nil end
		function e:GetNWVarTable() return {} end
		function e:GetTable() return {} end
		function e:GetKeyValues() return {} end
		function e:GetNoDraw() return false end
		for k, v in pairs(extra or {}) do e[k] = v end
		return e
	end
	local realm0, server0, sv_ent = A.realm, SERVER, nil
	local players = { { id = 1 }, { id = 2 } }
	for _, p in ipairs(players) do function p:EntIndex() return p.id end function p:IsValid() return true end end
	player = { GetAll = function() return players end }
	Entity = function(i) if i == 12 then return sv_ent end end
	IsValid = function(e) return e ~= nil end
	game = game or {}
	game.GetWorld = game.GetWorld or function() return {} end
	assert(loadfile(dir .. "/60_world.lua"))()
	SERVER = true
	A.realm = "server"
	sv_ent = ent({ TestPVS = function(self, p) return p.id == 2 end, IsEFlagSet = function(self, f) return false end })
	EFL_FORCE_CHECK_TRANSMIT = 1
	r = call("ent_info", { id = 12 })
	check(r.ok and r.result.transmit and r.result.transmit.in_pvs_of[1] == 2 and #r.result.transmit.in_pvs_of == 1
		and r.result.transmit.always_sent == false and type(r.result.transmit.note) == "string" and r.result.transmit.note:find("client", 1, true),
		"ent_info (server): transmit lists the players whose PVS holds the entity, and points at the client realm")
	sv_ent = ent({ TestPVS = function() return false end, IsEFlagSet = function(self, f) return f == 1 end })
	r = call("ent_info", { id = 12 })
	check(r.ok and r.result.transmit.always_sent == true and #r.result.transmit.in_pvs_of == 0, "ent_info (server): FORCE_CHECK_TRANSMIT -> always_sent")
	sv_ent = ent({})
	r = call("ent_info", { id = 12 })
	check(r.ok and r.result.transmit and r.result.transmit.in_pvs_of == nil and r.result.transmit.always_sent == nil, "ent_info (server): no TestPVS / IsEFlagSet -> only the note")
	SERVER = nil
	A.realm = "client"
	sv_ent = ent({ IsDormant = function() return true end })
	r = call("ent_info", { id = 12 })
	check(r.ok and r.result.transmit and r.result.transmit.dormant == true and r.result.transmit.on_client == true
		and r.result.transmit.note:find("dormant", 1, true), "ent_info (client): dormant is reported and the entity exists on the client")
	sv_ent = ent({ IsDormant = function() return false end })
	r = call("ent_info", { id = 12 })
	check(r.ok and r.result.transmit.dormant == false, "ent_info (client): not dormant")
	SERVER, A.realm = server0, realm0
	EFL_FORCE_CHECK_TRANSMIT, player, Entity = nil, nil, nil
end

-- Issue #11 (comment): lua_check does not report the test runner's own globals (`expect`) in a file marked as a test file
-- (`test_file`, set by the tool from the path), but still reports every other unknown global there; a normal file still gets `expect`.
do
	local code = "local a = expect(1)\nlocal b = prnit(2)\nreturn a, b"
	r = call("lua_check", { items = { { file = "t.lua", chunk = "@t.lua", code = code, test_file = true } } })
	local names = {}
	for _, u in ipairs(r.result.unknown_globals or {}) do names[u.name] = true end
	check(r.ok and names.prnit and not names.expect, "lua_check: expect is known in a test file, a typo is still reported")
	check(type(r.result.notes) == "table" and tostring(r.result.notes[1]):find("expect", 1, true), "lua_check: a note says which test globals were not reported")
	r = call("lua_check", { items = { { file = "t.lua", chunk = "@t.lua", code = code } } })
	names = {}
	for _, u in ipairs(r.result.unknown_globals or {}) do names[u.name] = true end
	check(r.ok and names.prnit and names.expect and r.result.notes == nil, "lua_check: expect stays unknown in a normal file")
end

-- Issue #46: the benchmark mode's Lua side (85_bench.lua): the verdict of the speed check, and mcpagent.bench_mode's calls to the
-- module (stubbed natives) with the temporary check timer.
do
	local calls, refused, timers = {}, nil, {}
	local nat = A.native
	nat.bench_mode = function(on, keep, rest) calls[#calls + 1] = { on, keep, rest } return J.encode({ ok = true, on = on, stressbots_reset = not keep }) end
	nat.bench_refuse = function(why) refused = why end
	nat.frames = nat.frames or function() return 0 end
	local frame, clock, curtime, ticks = 0, 0, 0, 0
	local frames0, sys0, cur0, eng0, timer0, mcp_print = nat.frames, SysTime, CurTime, engine, timer, MsgN
	nat.frames = function() return frame end
	local cpu = 0
	nat.thread_cpu = function() return cpu end
	SysTime = function() return clock end
	CurTime = function() return curtime end
	engine = { TickCount = function() return ticks end, TickInterval = function() return 0.015 end }
	timer = { Create = function(n, d, r, f) timers[n] = f end, Remove = function(n) timers[n] = nil end, Simple = function() end }
	MsgN = function() end
	assert(loadfile(dir .. "/85_bench.lua"))()
	local V = A.bench_verdict
	local v = V(66, 66, 0.05, 0.99, 0.05)
	check(v.ok and not v.busy and math.abs(v.speed - 19.8) < 0.01, "bench verdict: 1 tick per frame, 20x real time is a pass")
	v = V(66, 66, 0.99, 0.99, 0.05)
	check(not v.ok and v.reason:find("frame limiter", 1, true), "bench verdict: 1x real time with an idle main thread = the limiter still waits")
	v = V(66, 132, 0.05, 1.98, 0.05)
	check(not v.ok and v.reason:find("2.00 ticks per frame", 1, true), "bench verdict: 2 ticks per frame is a failure")
	v = V(66, 66, 1.5, 0.99, 1.45)
	check(v.ok and v.busy, "bench verdict: slower than real time with a busy main thread is the CPU limit, not a failure")
	check(not V(66, 66, 0.99, 0.99, nil).ok, "bench verdict: 1x real time and no CPU figure is refused")
	check(not V(0, 0, 0, 0, 0).ok, "bench verdict: no frame is a failure")
	local r = mcpagent.bench_mode(true)
	check(r.ok and r.on and r.checking_frames == 66 and calls[1][1] == true and calls[1][2] == false, "bench_mode(true): the module is called, the check starts")
	check(timers.mcpagent_bench_check ~= nil, "bench_mode(true): a temporary check timer exists")
	-- 66 frames at 1 tick per frame, 20x real time: the timer removes itself, nothing refused.
	frame, ticks, clock, curtime = 66, 66, 0.05, 0.99
	timers.mcpagent_bench_check()
	check(timers.mcpagent_bench_check == nil and refused == nil and A.bench_status().check.ok, "bench check passes and removes its timer")
	-- A second run where the engine still waits for real time: refused through the module.
	frame, ticks, clock, curtime = 0, 0, 0, 0
	mcpagent.bench_mode(true)
	frame, ticks, clock, curtime, cpu = 66, 66, 0.99, 0.99, 0.02
	timers.mcpagent_bench_check()
	check(refused and refused:find("speed check failed", 1, true), "bench check failure turns the mode off through the module")
	r = mcpagent.bench_mode(false, {})
	check(r.ok and calls[#calls][1] == false and A.bench_status().check == nil, "bench_mode(false): off, no check left")
	mcpagent.bench_mode(true, { keep_stressbots = true })
	check(calls[#calls][2] == true, "bench_mode keep_stressbots is passed to the module")
	check(calls[#calls][3] == -1, "bench_mode without idle_s leaves the rest delay alone")
	for _, s in ipairs({ 0, 5, "7.5" }) do
		mcpagent.bench_mode(true, { idle_s = s })
		check(calls[#calls][3] == tonumber(s), "bench_mode idle_s is passed to the module: " .. tostring(s))
	end
	local before = #calls
	for _, s in ipairs({ -1, 0 / 0, math.huge, "x", true }) do
		r = mcpagent.bench_mode(true, { idle_s = s })
		check(not r.ok and r.error == "invalid_params" and #calls == before, "bench_mode refuses idle_s = " .. tostring(s) .. " and changes nothing")
	end
	nat.frames, SysTime, CurTime, engine, timer, MsgN = frames0, sys0, cur0, eng0, timer0, mcp_print
	nat.bench_mode, nat.bench_refuse, nat.thread_cpu = nil, nil, nil
end

-- Issue #51: a finished job's result can be read again for 10 minutes (real time) after its first delivery, marked
-- already_delivered so that nobody takes it for a new run. Bounded in count and in total bytes, the oldest dropped first.
do
	local real_clock, offset = SysTime, 0
	SysTime = function() return real_clock() + offset end
	local function ticks(n) for _ = 1, n or 6 do H.job_tick() end end
	local function start(code, extra)
		local a = { code = code, async = true }
		for k, v in pairs(extra or {}) do a[k] = v end
		return call("job_start", a).result.id
	end
	local function status(id, extra)
		local a = { id = id, incremental = true, by = "lua_job_status" }
		for k, v in pairs(extra or {}) do a[k] = v end
		return call("job_poll", a)
	end
	local function listed(key, id)
		for _, j in ipairs(call("job_list", {}).result[key] or {}) do if j.id == id then return j end end
	end

	local id = start("job:report('r1') print('out') return 41, { a = 1 }")
	ticks()
	local first = status(id)
	check(first.ok and first.result.state == "done" and first.result.already_delivered == nil, "Issue #51: the first delivery carries no mark")
	local second = status(id)
	local a, b = first.result, second.result or {}
	check(second.ok and b.state == "done" and b.n == 2 and b.values[1] == 41 and b.values[2].a == 1, "Issue #51: a second read returns the values again")
	check(second.ok and b.output == a.output and b.output:find("out", 1, true) ~= nil and #b.reports == 1 and b.reports[1] == "r1"
		and b.elapsed_s == a.elapsed_s and b.frames == a.frames and b.cpu_ms == a.cpu_ms and b.reports_from == a.reports_from,
		"Issue #51: output, reports, timing and report window are those of the first delivery")
	local m = b.already_delivered or {}
	check(type(m.at) == "string" and m.at:match("^%d%d%d%d%-%d%d%-%d%dT%d%d:%d%d:%d%dZ$") ~= nil and type(m.ago_s) == "number" and m.by == "lua_job_status",
		"Issue #51: the mark says when and to whom")
	local third = status(id)
	check(third.ok and third.result.already_delivered and third.result.already_delivered.at == m.at, "Issue #51: a third read too, with the first delivery's time")
	check(listed("jobs", id) == nil, "Issue #51: a delivered job is not listed with the running / uncollected ones")
	local kept = listed("delivered", id)
	check(kept and kept.state == "done" and type(kept.delivered_ago_s) == "number" and kept.delivered_by == "lua_job_status",
		"Issue #51: job_list lists it apart, as delivered")
	check(call("job_cancel", { id = id }).result.cancelled == false, "Issue #51: a delivered job cannot be cancelled")
	local peek = call("job_poll", { id = id, peek = true })
	check(peek.ok and peek.result.state == "done", "Issue #51: a peek sees it finished")
	check(status(id).ok, "Issue #51: still readable after a cancel and a peek")
	check(__mcpagent.job_kept[id].co == nil and __mcpagent.job_kept[id].args == nil, "Issue #51: the coroutine and the args of a kept job are released")

	-- A hook or timer of the script still holds `job` and reports after the delivery: the kept result does not change.
	local late = start("LATE_JOB = job job:report('in time') return 1")
	ticks()
	status(late)
	LATE_JOB:report("too late")
	LATE_JOB:progress(9, 9, "late")
	local lr = status(late).result or {}
	check(lr.reports and #lr.reports == 1 and lr.reports_total == 1 and lr.progress == nil, "Issue #51: a late report does not change the kept result")
	LATE_JOB = nil

	-- Delivered by lua_job's own wait (a sync call whose caller vanished): readable by lua_job_status, every report.
	local sid = call("job_start", { code = "job:report(1) job:report(2) return 'sync'" }).result.id
	ticks()
	local by_job = call("job_poll", { id = sid, by = "lua_job" })
	local re = status(sid)
	check(by_job.ok and re.ok and re.result.values[1] == "sync" and #re.result.reports == 2 and re.result.reports_from == 0
		and re.result.already_delivered and re.result.already_delivered.by == "lua_job", "Issue #51: a result delivered to lua_job is readable by lua_job_status")

	-- The report window of the lost delivery: earlier status calls had taken 'a'.
	local wid = start("job:report('a') job:yield() job:report('b') return 0")
	H.job_tick()
	status(wid)
	ticks()
	local lost = status(wid).result
	local again = status(wid).result or {}
	check(lost.reports_from == 1 and again.reports_from == 1 and again.reports_total == 2 and #again.reports == 1 and again.reports[1] == "b",
		"Issue #51: the re-read gives the report window of the lost delivery")
	local all = status(wid, { since = 0 }).result or {}
	check(all.reports and #all.reports == 2 and all.reports_from == 0, "Issue #51: since 0 on a re-read returns every report")
	local none = status(wid, { since = 99 }).result or {}
	check(none.reports and #none.reports == 0 and none.reports_from == 2, "Issue #51: since past the end on a re-read")
	check((status(wid).result or {}).reports_from == 1, "Issue #51: since does not move the window of the next plain re-read")

	-- Failed and cancelled jobs are read again too.
	local fid = start("job:report('x') error('bad thing')")
	ticks()
	local f1, f2 = status(fid).result, status(fid).result or {}
	check(f2.state == "failed" and f2.error and f2.error.message == f1.error.message and f2.traceback == f1.traceback and f2.already_delivered ~= nil,
		"Issue #51: a failed job is read again with its error and traceback")
	local cid = start("job:sleep(100)")
	call("job_cancel", { id = cid })
	ticks()
	status(cid)
	local c2 = status(cid).result or {}
	check(c2.state == "cancelled" and c2.already_delivered ~= nil, "Issue #51: a cancelled job is read again")

	-- 10 minutes from the FIRST delivery: a re-read does not extend it.
	local xid = start("return 1")
	ticks()
	status(xid)
	offset = offset + 599
	check(status(xid).ok, "Issue #51: readable at 599 s")
	offset = offset + 2
	local gone = status(xid)
	check(not gone.ok and gone.error.code == "not_found" and gone.error.details and gone.error.details.delivered_at
		and tostring(gone.error.message):find("already delivered", 1, true) ~= nil, "Issue #51: after 10 min the precise not_found")
	check(listed("delivered", xid) == nil and __mcpagent.job_kept[xid] == nil, "Issue #51: an expired result leaves the list and the memory")
	-- Uncollected results are still dropped as before, and never turn into delivered ones.
	local uid = start("return 1")
	ticks()
	offset = offset + 3601
	local dropped = status(uid)
	check(not dropped.ok and dropped.error.details and dropped.error.details.dropped_at, "Issue #51: an uncollected result is still dropped after 1 h")

	-- Count bound (32): the oldest delivered results are dropped first.
	local ids = {}
	for i = 1, 40 do
		ids[i] = start("return " .. i)
		ticks(2)
		status(ids[i])
	end
	local n = 0
	for _ in pairs(__mcpagent.job_kept) do n = n + 1 end
	check(n == 32, "Issue #51: at most 32 results kept (" .. n .. ")")
	check(not status(ids[8]).ok and status(ids[9]).ok and status(ids[40]).ok, "Issue #51: the 8 oldest were dropped, the newest are readable")
	check(tostring((status(ids[1]).error or {}).message):find("already delivered", 1, true) ~= nil, "Issue #51: an evicted result answers with its tombstone")

	-- Byte bound (64 MiB over all kept results): values, reports and output count.
	offset = offset + 601
	call("job_list", {})
	local function big(mib)
		local bid = start("return string.rep('x', " .. mib .. " * 1048576)")
		ticks(2)
		local r = status(bid)
		check(r.ok and r.result.state == "done", "Issue #51: a big result is delivered (" .. mib .. " MiB)")
		return bid
	end
	local b1, b2, b3 = big(30), big(30), big(30)
	check(not status(b1).ok and status(b2).ok and status(b3).ok, "Issue #51: past 64 MiB the oldest goes first")
	local rep = start("for i = 1, 30 do job:report(string.rep('y', 1048576)) end return 1")
	ticks(2)
	status(rep)
	check(not status(b2).ok and status(b3).ok and status(rep).ok, "Issue #51: the reports count in the bound")
	local num = start("for i = 1, 200 do local t = {} for k = 1, 5000 do t[k] = k end job:report(t) end return 1")
	ticks(2)
	check(status(num).ok, "Issue #51: many numeric reports are delivered")
	local kept_bytes = 0
	for _, j in pairs(__mcpagent.job_kept) do kept_bytes = kept_bytes + j.delivered.bytes end
	check(kept_bytes <= 64 * 1048576, "Issue #51: numbers count in the bound too (" .. kept_bytes .. ")")
	-- One result over the whole bound is not kept at all, and does not empty the others for nothing.
	local small = start("return 'small'")
	ticks(2)
	status(small)
	local huge = start("for i = 1, 30 do job:report(string.rep('z', 1048576)) end return string.rep('x', 40 * 1048576)")
	ticks(2)
	check(status(huge).ok, "Issue #51: a result over the bound is still delivered once")
	local h2 = status(huge)
	check(not h2.ok and h2.error.code == "not_found" and tostring(h2.error.message):find("too large", 1, true) ~= nil, "Issue #51: and says why it cannot be read again")
	check(status(small).ok, "Issue #51: the other kept results stay")
	SysTime = real_clock
	offset = 0
end

-- Issues #58 and #57: bots_add answers the count and the entity ids (summaries with verbose), and takes `count` for `n`.
do
	local saved = { player = player, game = game, IsValid = IsValid, ent = __mcpagent.ent_summary }
	local bots, slots, refuse = {}, 8, 0
	local function bot(i)
		return { valid = true, EntIndex = function() return i end, GetClass = function() return "player" end,
			GetPos = function() return Vector(1, 2, 3) end, GetAngles = function() return Angle(0, 90, 0) end,
			GetModel = function() return "models/player/kleiner.mdl" end, IsPlayer = function() return true end,
			Nick = function() return "mcpbot_" .. i end }
	end
	game = { MaxPlayers = function() return slots end, ConsoleCommand = function() end }
	player = {
		GetAll = function() return bots end, GetBots = function() return bots end,
		CreateNextBot = function()
			if refuse > 0 then refuse = refuse - 1 return { valid = false } end
			bots[#bots + 1] = bot(#bots + 2)
			return bots[#bots]
		end,
	}
	IsValid = function(e) return e ~= nil and e.valid == true end
	assert(loadfile(dir .. "/60_world.lua"))()
	local function add(a) return call("bots_add", a) end

	local r1 = add({ n = 2 })
	check(r1.ok and r1.result.count == 2 and r1.result.added == nil and r1.result.requested == nil, "Issue #58: bots_add answers a count, no summaries")
	check(r1.ok and r1.result.ids and #r1.result.ids == 2 and r1.result.ids[1] == 2 and r1.result.ids[2] == 3, "Issue #58: and the entity ids")
	local rv = add({ n = 1, verbose = true })
	check(rv.ok and rv.result.count == 1 and rv.result.ids[1] == 4 and rv.result.added and rv.result.added[1].id == 4 and rv.result.added[1].nick == "mcpbot_4"
		and rv.result.added[1].model ~= nil, "Issue #58: verbose: true gives the summaries too")
	local rc = add({ count = 2 })
	check(rc.ok and rc.result.count == 2, "Issue #57: count is read as n")
	check(add({ n = 1, count = 1 }).ok, "Issue #57: n and count with the same value")
	local both = add({ n = 1, count = 2 })
	check(not both.ok and both.error.code == "invalid_params" and both.error.message:find("count", 1, true) ~= nil, "Issue #57: n and count that disagree are refused")
	local none = add({})
	check(not none.ok and none.error.code == "invalid_params" and none.error.message:find("n", 1, true) ~= nil, "Issue #57: neither n nor count is refused")
	local before = #bots
	local full = add({ n = 100 })
	check(not full.ok and full.error.code == "no_slots" and #bots == before, "bots_add: not enough slots, nothing added")
	slots = #bots
	check(add({ n = 1 }).error.code == "no_slots", "bots_add: a full server")
	slots, refuse = 20, 1
	local part = add({ n = 3 })
	check(part.ok and part.result.count == 2 and part.result.requested == 3 and #part.result.ids == 2, "bots_add: fewer created than asked is said")
	player, game, IsValid, __mcpagent.ent_summary = saved.player, saved.game, saved.IsValid, saved.ent
end

print(string.format("runtime_test: %d passed, %d failed", passes, fails))
os.exit(fails == 0 and 0 or 1)
