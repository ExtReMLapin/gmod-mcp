-- gmod-mcp: lua_job runtime. A job is a coroutine resumed by the module once per frame (job_tick), so long work
-- spreads over many frames without freezing the game, and reports its progress while it runs.
local A = __mcpagent
local J = A.json
local H = A.handlers

A.jobs = A.jobs or {}
local jobs = A.jobs
A.job_seq = A.job_seq or 0

local MAX_REPORTS = 1000
local MAX_REPORT_BYTES = 33554432  -- strings kept in one job's reports (each item is already bounded)
local MAX_OUTPUT = 262144

-- Issue #35: a small bounded memory of the jobs whose result is gone, so that "unknown job" can say why. A tombstone is
-- written when a finished job's result is handed over (job_poll without peek: `by` says to whom) or dropped uncollected
-- (prune). It lives as long as the Lua state: a realm reload starts with none, and the plain message then applies.
-- While a delivered result is still kept (below), it is answered instead of the tombstone.
A.job_tombs = A.job_tombs or {}   -- id -> { wall = os.time(), t = SysTime(), by = string|nil, dropped = bool }
A.job_tomb_order = A.job_tomb_order or {}
local MAX_TOMBS = 256
local TOMB_TTL = 3600

local function add_tomb(id, by, dropped, too_large)
	local tombs, order = A.job_tombs, A.job_tomb_order
	if tombs[id] == nil then order[#order + 1] = id end
	tombs[id] = { wall = os.time(), t = SysTime(), by = by, dropped = dropped or false, too_large = too_large or false }
	while #order > MAX_TOMBS do
		tombs[table.remove(order, 1)] = nil
	end
end

local function iso_utc(wall) return os.date("!%Y-%m-%dT%H:%M:%SZ", wall) end

-- The not_found error of a job id: precise when the job's result was delivered or dropped, the plain text otherwise.
local function unknown_job(id)
	local tomb = A.job_tombs[id]
	if tomb and SysTime() - tomb.t <= TOMB_TTL then
		local ago = math.max(0, SysTime() - tomb.t)
		local at = iso_utc(tomb.wall)
		if tomb.dropped then
			A.fail("not_found", "job " .. tostring(id) .. ": its result was not collected in time and was dropped at " .. at ..
				" (" .. math.floor(ago) .. " s ago): run the job again", { job_id = id, dropped_at = at, dropped_ago_s = ago })
		end
		local who = tomb.by == "lua_job_status" and "an earlier lua_job_status call"
			or "the lua_job call that started it (when that call ran as a background task: the task notification)"
		local why = tomb.too_large and "it was too large to keep for a second read"
			or "it could be read again for 10 min and is no longer kept"
		A.fail("not_found", "job " .. tostring(id) .. ": its result was already delivered at " .. at .. " (" .. math.floor(ago) ..
			" s ago) to " .. who .. ". The job did not get lost, but " .. why .. ": run it again if that answer was lost",
			{ job_id = id, delivered_at = at, delivered_ago_s = ago, delivered_by = tomb.by })
	end
	A.fail("not_found", "unknown job " .. tostring(id) .. " (realm reloaded or result already collected)", { job_id = id })
end

-- Issue #51: a delivered result stays readable KEEP_TTL real seconds after its FIRST delivery, because a caller can lose the
-- answer (its call moved to the background, the script stopped) and the job may have run for minutes. Bounded in count
-- and in total bytes (the reports of one job can reach 32 MB), the oldest delivery dropped first.
A.job_kept = A.job_kept or {}              -- id -> finished job, with job.delivered = { t, wall, by, from, bytes }
A.job_kept_order = A.job_kept_order or {}  -- ids, oldest delivery first
A.job_kept_bytes = A.job_kept_bytes or 0
local KEEP_TTL = 600
local MAX_KEPT = 32
local MAX_KEPT_BYTES = 67108864
local NODE_BYTES = 32  -- rough cost of one value in a Lua table, next to the bytes of its strings

local function drop_kept(i)
	local id = table.remove(A.job_kept_order, i)
	local job = A.job_kept[id]
	if not job then return end
	A.job_kept_bytes = A.job_kept_bytes - job.delivered.bytes
	A.job_kept[id] = nil
end

local function result_bytes(job)
	local n = job._reports_bytes + job._reports_nodes * NODE_BYTES + job._output_size + (job._values_bytes or 0)
	if job.traceback then n = n + #job.traceback end
	if job.error then n = n + #tostring(job.error.message) end
	return n
end

-- The first delivery of a finished job: it leaves the running / uncollected jobs for the kept ones.
local function deliver(job, by, from)
	local jid, bytes = job.id, result_bytes(job)
	local too_large = bytes > MAX_KEPT_BYTES
	jobs[jid] = nil
	add_tomb(jid, by, false, too_large)  -- Issue #35
	if too_large then return end
	job.delivered = { t = SysTime(), wall = os.time(), by = by, from = from, bytes = bytes }
	job.co, job.args = nil, nil  -- the script, its locals and its arguments are not part of the result
	A.job_kept[jid] = job
	A.job_kept_order[#A.job_kept_order + 1] = jid
	A.job_kept_bytes = A.job_kept_bytes + bytes
	while #A.job_kept_order > MAX_KEPT or A.job_kept_bytes > MAX_KEPT_BYTES do drop_kept(1) end
end

-- Drops finished jobs nobody collected (5 min; async jobs 1 h) and delivered results past KEEP_TTL. Called from every entry
-- point, not only from the per-frame tick: the module stops ticking once no job runs, and the results would stay in memory
-- forever.
local function prune(now)
	now = now or SysTime()
	for id, job in pairs(jobs) do
		if job.state ~= "running" and now - (job.finished or now) > (job.async and 3600 or 300) then
			jobs[id] = nil
			add_tomb(id, nil, true)
		end
	end
	for i = #A.job_kept_order, 1, -1 do
		local job = A.job_kept[A.job_kept_order[i]]
		if not job or now - job.delivered.t > KEEP_TTL then drop_kept(i) end
	end
end

-- API available to the script as `job` (global inside the chunk, also passed as the chunk's first argument).
local Job = {}
Job.__index = Job

-- job:progress(done, total, message) / job:progress(message). total is optional (unknown).
function Job:progress(done, total, message)
	if self.delivered then return end  -- the result was handed over: a late call (from a hook or a timer) does not change it
	if type(done) == "string" and total == nil and message == nil then message, done = done, nil end
	local seq = (self._progress and self._progress.seq or 0) + 1
	self._progress = { done = tonumber(done), total = tonumber(total), message = message ~= nil and tostring(message) or nil, seq = seq }
end

-- job:report(value [, channel]): intermediate result, returned with the final result and readable live with
-- reports_read (default channel "job:<id>").
function Job:report(value, channel)
	local item, cut, bytes, nodes = A.serialize_report(value)
	if self.delivered then return A.send_report(channel or ("job:" .. self.id), item) end  -- the kept result stays as delivered
	if cut then self._reports_truncated = self._reports_truncated + 1 end
	if #self._reports < MAX_REPORTS and self._reports_bytes + bytes <= MAX_REPORT_BYTES then
		self._reports[#self._reports + 1] = item
		self._reports_bytes = self._reports_bytes + bytes
		self._reports_nodes = self._reports_nodes + (nodes or 0)
	else
		self._reports_dropped = self._reports_dropped + 1
	end
	A.send_report(channel or ("job:" .. self.id), item)
end

-- Issue #46: two clocks. "real" (SysTime) is the default; "game" (CurTime) stays valid when the server runs faster than real time
-- (benchmark mode: 15-50x). The menu realm has no game clock: the game helpers fail there with invalid_params. The resume-time
-- guard (resume_limit_s) and the slice (slice_ms) are always real time: they protect the real CPU.
local function need_game_clock(what)
	if A.realm == "menu" then A.fail("invalid_params", what .. ": the menu realm has no game clock (CurTime); run the job in the server or client realm") end
end
local function game_now() return CurTime() end
local function engine_ticks()
	if type(engine) ~= "table" or type(engine.TickCount) ~= "function" then A.fail("unsupported", "job:ticks: engine.TickCount is not available in this realm") end
	return engine.TickCount()
end

-- Yielding helpers: the job resumes on a later frame.
function Job:sleep(seconds)
	if self.clock == "game" then return self:sleep_game(seconds) end
	coroutine.yield("sleep", tonumber(seconds) or 0)
end
-- Resumes once CurTime() has advanced `seconds` (game time: stays valid when the server runs faster than real time).
function Job:sleep_game(seconds)
	need_game_clock("job:sleep_game")
	coroutine.yield("sleep_game", tonumber(seconds) or 0)
end
-- Resumes after `n` engine ticks (engine.TickCount()).
function Job:ticks(n)
	need_game_clock("job:ticks")
	coroutine.yield("ticks", math.max(1, math.floor(tonumber(n) or 1)))
end
function Job:frames(n) coroutine.yield("frames", math.max(1, math.floor(tonumber(n) or 1))) end
function Job:yield() coroutine.yield("frames", 1) end
-- Cheap to call in tight loops: yields only once the current frame's slice (slice_ms) is used up.
function Job:step()
	if SysTime() - self._resume_t0 >= self.slice then coroutine.yield("frames", 1) end
end
-- Waits until cond() returns true (checked once per frame). Returns false on timeout. `opts.game` (default: the job's clock
-- is "game"): the timeout counts game seconds (CurTime) instead of real ones.
function Job:wait(cond, timeout, opts)
	local game = self.clock == "game"
	if type(opts) == "table" and opts.game ~= nil then game = opts.game == true end
	if game then need_game_clock("job:wait {game = true}") end
	local now = game and game_now or SysTime
	local t0 = now()
	while not cond() do
		if timeout and now() - t0 > timeout then return false end
		coroutine.yield("frames", 1)
	end
	return true
end
-- Seconds since the job started: on the job's clock (real by default, game with clock = "game"). game_elapsed / real_elapsed are
-- explicit.
function Job:elapsed()
	if self.clock == "game" then return self:game_elapsed() end
	return SysTime() - self.started
end
function Job:real_elapsed() return SysTime() - self.started end
function Job:game_elapsed()
	need_game_clock("job:game_elapsed")
	return game_now() - self.started_game
end
-- Issue #31: seconds between the previous resume and this one (since the start on the first resume). FrameTime() is
-- the engine's tick step on the server, not the interval between two resumes of a job. Issue #46: game seconds under clock "game".
function Job:dt() return self._dt or 0 end

function H.job_start(args)
	if type(args.code) ~= "string" then A.fail("invalid_params", "code: expected a string") end
	-- Issue #46: the clock the plain helpers (sleep, elapsed, wait timeout, dt) count in.
	local clock = args.clock == nil and "real" or args.clock
	if clock ~= "real" and clock ~= "game" then A.fail("invalid_params", "clock: expected \"real\" or \"game\"") end
	if clock == "game" then need_game_clock("clock \"game\"") end
	local chunk = args.chunkname or ("=mcpagent:job:" .. A.realm)
	local fn, cerr = A.compile(args.code, chunk)
	if not fn then A.fail("lua_syntax_error", tostring(cerr), { chunkname = chunk, line = (A.compile_error_line(cerr)) }) end
	prune()
	A.job_seq = A.job_seq + 1
	-- The sequence restarts at 0 in every new Lua state (map change): the generation keeps ids unique across states.
	local id = A.realm .. "-g" .. A.generation .. "-" .. A.job_seq
	local job = setmetatable({
		id = id, args = args.args or {}, realm = A.realm, async = args.async == true,
		slice = (tonumber(args.slice_ms) or 8) / 1000,
		-- No resume limit unless asked: a resume that never yields freezes the game (the caller notices).
		limit = args.jit ~= true and tonumber(args.resume_limit_s) or nil,
		hook_guard = args.hook_guard, depth = tonumber(args.depth), items = tonumber(args.limit), maxstr = tonumber(args.max_string),
		started = SysTime(), clock = clock, started_game = A.realm ~= "menu" and CurTime() or nil, started_ticks = A.game_ticks(),
			_frames = 0, _resumes = 0, _cpu = 0, _blocked = {}, _blocked_seen = {}, _inc_failed = {}, _inc_seen = {},
		wake_t = 0, wake_frame = 0, state = "running",
		_reports = {}, _reports_dropped = 0, _reports_truncated = 0, _reports_bytes = 0, _reports_nodes = 0, _output = {}, _output_size = 0,
	}, Job)
	-- `job` and `args` (= job.args) are visible as globals inside the chunk. Other global reads go to _G; global writes
	-- go to _G too, unless fresh_env: they then stay in this job's own table (no leak into the next job).
	local env = { job = job, args = job.args }
	setfenv(fn, setmetatable(env, { __index = _G, __newindex = args.fresh_env and env or _G }))
	-- Other jobs still running in this realm: two runs on one instance mix their timings and state.
	local others = J.array({})
	for oid, o in pairs(jobs) do
		if o.state == "running" then others[#others + 1] = { id = oid, elapsed_s = SysTime() - o.started, chunkname = o.chunkname } end
	end
	job.chunkname = chunk
	-- With a resume limit, the script's own body runs interpreted so the count hook can stop its loops; the functions
	-- it defines always run compiled.
	if job.limit and jit and jit.off then pcall(jit.off, fn) end
	job.co = coroutine.create(function() return fn(job) end)
	jobs[id] = job
	return { id = id, generation = A.generation, other_jobs = #others > 0 and others or nil }
end

local function pack(...) return { n = select("#", ...), ... } end

local function add_output(job, s)
	if s == "" or job._output_size >= MAX_OUTPUT then return end
	job._output[#job._output + 1] = s
	job._output_size = job._output_size + #s
end

-- Issue #30: job:call(realm, code [, opts]) runs a chunk in another realm of this instance and returns its values.
-- The module crosses over (native.call_realm, on the same main thread, so nothing waits and no frame passes): the chunk
-- runs like lua_exec in that realm, with a budget (default 10 s, opts.budget) so a loop there cannot freeze the game.
-- opts: budget, depth, limit, max_string (as lua_exec). What the chunk printed is added to the job's output as "[realm] ...".
-- A failure (realm_unavailable, client_locked, lua_error...) raises a table {code, message, details}: catch it with pcall.
local REALMS = { client = true, server = true, menu = true }

-- What the other realm serialized, turned back into what the job can use: a Vector, Angle or Color is a real one again (the
-- serializer sends {__type = "Vector", x, y, z}: pos:Distance(...) or ply:SetPos(pos) on that table would fail) and the numbers
-- JSON cannot hold (nan, inf) are numbers again. Entities, functions and the like stay in their {__type = ...} form.
local function revive(v)
	if type(v) ~= "table" or v == J.null then return v end
	local t = v.__type
	if t == "Vector" and Vector and type(v.x) == "number" and type(v.y) == "number" and type(v.z) == "number" then return Vector(v.x, v.y, v.z) end
	if t == "Angle" and Angle and type(v.p) == "number" and type(v.y) == "number" and type(v.r) == "number" then return Angle(v.p, v.y, v.r) end
	if t == "Color" and Color and type(v.r) == "number" and type(v.g) == "number" and type(v.b) == "number" then return Color(v.r, v.g, v.b, tonumber(v.a) or 255) end
	if t == "number" then
		if v.value == "nan" then return 0 / 0 elseif v.value == "inf" then return math.huge elseif v.value == "-inf" then return -math.huge end
	end
	for k, x in pairs(v) do
		if type(x) == "table" then v[k] = revive(x) end  -- assigning to an existing key while traversing is allowed
	end
	return v
end

function Job:call(realm, code, opts)
	if type(realm) ~= "string" or not REALMS[realm] then A.fail("invalid_params", "job:call: realm must be \"client\", \"server\" or \"menu\"") end
	if realm == A.realm then A.fail("invalid_params", "job:call: this job already runs in the " .. realm .. " realm: run the code directly") end
	if type(code) ~= "string" then A.fail("invalid_params", "job:call: code must be a string") end
	if opts ~= nil and type(opts) ~= "table" then A.fail("invalid_params", "job:call: opts must be a table") end
	local native = A.native
	if type(native.call_realm) ~= "function" then A.fail("unsupported", "job:call needs a newer module (this one cannot cross realms)") end
	opts = opts or {}
	local o = { budget = tonumber(opts.budget) or 10, depth = tonumber(opts.depth), limit = tonumber(opts.limit), max_string = tonumber(opts.max_string) }
	local res = J.decode(native.call_realm(realm, code, J.encode(o), A.realm))
	local result = res.result
	-- A chunk that fails reports what it printed in the error's details, not in a result.
	local printed = type(result) == "table" and result.output
	if not printed and type(res.error) == "table" and type(res.error.details) == "table" then printed = res.error.details.output end
	if type(printed) == "string" and printed ~= "" then
		if printed:sub(-1) ~= "\n" then printed = printed .. "\n" end
		add_output(self, "[" .. realm .. "] " .. printed)
	end
	if not res.ok then
		local e = res.error or {}
		A.fail(e.code or "internal", "job:call(" .. realm .. "): " .. tostring(e.message), e.details)
	end
	-- What the other realm noted while the chunk ran (a RunConsoleCommand the engine blocked, an include() that loaded nothing)
	-- belongs to the job's own result, like what it printed.
	for _, c in ipairs(type(result.blocked_console_commands) == "table" and result.blocked_console_commands or {}) do
		if not self._blocked_seen[c] then self._blocked_seen[c] = true self._blocked[#self._blocked + 1] = c end
	end
	for _, p in ipairs(type(result.include_failed) == "table" and result.include_failed or {}) do
		if not self._inc_seen[p] then self._inc_seen[p] = true self._inc_failed[#self._inc_failed + 1] = p end
	end
	local values, n = result.values or {}, result.n or 0
	local unpacked = {}
	for i = 1, n do
		local v = values[i]
		if v == J.null then v = nil end
		unpacked[i] = revive(v)
	end
	return unpack(unpacked, 1, n)
end

-- Issue #46: the game clock and the engine ticks since the job started (nil in the menu realm), frozen when it ends, next to
-- elapsed_s: with a server that runs faster than real time, the ratio is the speed.
function A.game_ticks()
	if A.realm == "menu" or type(engine) ~= "table" or type(engine.TickCount) ~= "function" then return nil end
	return engine.TickCount()
end

local function stamp_finish(job)
	job.finished_game = job.started_game and CurTime() or nil
	job.finished_ticks = A.game_ticks()
end

local function add_timing(out, job)
	if job.started_game then out.game_elapsed_s = (job.finished_game or CurTime()) - job.started_game end
	local now = job.finished_ticks or A.game_ticks()
	if now and job.started_ticks then out.ticks = now - job.started_ticks end
	return out
end

local function resume(job)
	local t0 = SysTime()
	if job.clock == "game" then
		local g = CurTime()
		job._dt = g - (job._resume_g or job.started_game)
		job._resume_g = g
	else
		job._dt = t0 - (job._resume_t0 or job.started)
	end
	local deadline = t0 + (job.limit or 0)
	local oldf, oldmask, oldcount = debug.gethook()
	if job.limit then
		debug.sethook(function()
			if SysTime() > deadline then
				debug.sethook()
				error("lua_job: a single resume ran longer than " .. job.limit .. " s without yielding (call job:step() or job:yield() inside long loops)", 2)
			end
		end, "", 1000)
	end
	job._resume_t0 = t0
	A.capture_begin()
	A.guard_begin(job.hook_guard, "lua_job", job.chunkname)  -- Issue #15: only while this job runs, so another script's hooks are never wrapped
	local res = pack(coroutine.resume(job.co))
	A.guard_end()
	local out, blocked, failed_includes = A.capture_end()
	add_output(job, out)
	for _, p in ipairs(failed_includes or {}) do  -- issue #19: include() calls that failed, over all the resumes
		if not job._inc_seen[p] and #job._inc_failed < 20 then job._inc_seen[p] = true job._inc_failed[#job._inc_failed + 1] = p end
	end
	for _, c in ipairs(blocked or {}) do  -- issue #11: commands the engine blocked from Lua, over all the resumes
		if not job._blocked_seen[c] then job._blocked_seen[c] = true job._blocked[#job._blocked + 1] = c end
	end
	debug.sethook(oldf, oldmask or "", oldcount or 0)
	if not oldf then debug.sethook() end
	job._resumes = job._resumes + 1
	job._cpu = job._cpu + (SysTime() - t0)
	job.wake_t, job.wake_game, job.wake_ticks = 0, nil, nil
	if not res[1] then
		job.state = "failed"
		job.error = A.is_fail(res[2]) and res[2] or { code = "lua_error", message = tostring(res[2]) }
		job.traceback = A.trim_traceback(debug.traceback(job.co, tostring(res[2])))
		job.finished = SysTime()
		stamp_finish(job)
	elseif coroutine.status(job.co) == "dead" then
		job.state = "done"
		local r = { n = res.n - 1 }
		for i = 2, res.n do r[i - 1] = res[i] end
		local sopts = { depth = job.depth, limit = job.items, maxstr = job.maxstr }
		local o = A.serialize_values(r, sopts, {})
		job._values_bytes = (sopts.bytes or 0) + (sopts.nodes or 0) * NODE_BYTES
		job.values, job.n, job.truncated, job.truncated_note = o.values, o.n, o.truncated, o.truncated_note
		job.finished = SysTime()
		stamp_finish(job)
	else
		local kind, amount = res[2], res[3]
		if kind == "sleep" then job.wake_t = SysTime() + (amount or 0)
		elseif kind == "sleep_game" then job.wake_game = CurTime() + (amount or 0)
		elseif kind == "ticks" then job.wake_ticks = A.game_ticks() + (amount or 1)
		elseif kind == "frames" then job.wake_frame = job._frames + (amount or 1)
		else job.wake_frame = job._frames + 1 end  -- plain coroutine.yield(): next frame
	end
end

-- Called by the module once per frame while this realm has jobs. Returns the number of jobs still running.
function H.job_tick()
	local now, active = SysTime(), 0
	for id, job in pairs(jobs) do
		if job.state == "running" then
			job._frames = job._frames + 1
			if job._cancel then
				job.state, job.finished = "cancelled", now
				stamp_finish(job)
			elseif now >= job.wake_t and job._frames >= job.wake_frame
				and (not job.wake_game or CurTime() >= job.wake_game) and (not job.wake_ticks or A.game_ticks() >= job.wake_ticks) then
				resume(job)
			end
			if job.state == "running" then active = active + 1 end
		end
	end
	prune(now)  -- results never collected
	return { active = active }
end

-- Issue #39: `incremental` (lua_job_status): only the reports added since the previous incremental poll of this job (a cursor
-- kept per job), or from index `since` (0 = all again). reports_from is the index of the first one returned (0-based), so the
-- reports before it, delivered earlier or skipped with `since`, are counted by it. Plain polls (lua_job's own wait) and peeks
-- return every report and move no cursor.
local function take_reports(job, args, out)
	local total = #job._reports
	-- Issue #51: a result read again gives the report window of its first delivery, whose answer may be the lost one.
	local from = job.delivered and job.delivered.from or job._delivered or 0
	if args.since ~= nil then from = math.floor(tonumber(args.since) or 0) end
	from = math.max(0, math.min(from, total))
	local items = J.array({})
	for i = from + 1, total do items[#items + 1] = job._reports[i] end
	if not job.delivered then job._delivered = total end
	out.reports, out.reports_from, out.reports_total = items, from, total
	if from > 0 then out.reports_already_delivered = from end
end

-- State and progress. Reading a finished job's final state delivers its result; it stays readable for a while (Issue #51),
-- marked already_delivered = { at, ago_s, by }.
function H.job_poll(args)
	prune()
	local job = jobs[args.id] or A.job_kept[args.id]
	if not job then unknown_job(args.id) end
	if args.peek and job.state ~= "running" then
		return add_timing({ id = job.id, state = job.state, frames = job._frames, elapsed_s = (job.finished or SysTime()) - job.started, progress = job._progress }, job)
	end
	local out = {
		id = job.id, state = job.state, frames = job._frames, resumes = job._resumes,
		cpu_ms = job._cpu * 1000, elapsed_s = (job.finished or SysTime()) - job.started,
		progress = job._progress, reports_count = #job._reports, reports_dropped = job._reports_dropped, reports_truncated = job._reports_truncated,
		chunkname = job.chunkname, async = job.async, generation = A.generation,
	}
	add_timing(out, job)
	if args.incremental then take_reports(job, args, out) end
	if job.state ~= "running" then
		if not args.incremental then out.reports = J.array(job._reports) end
		out.output = table.concat(job._output)
		if job.state == "done" then
			out.values, out.n, out.truncated, out.truncated_note = job.values, job.n, job.truncated, job.truncated_note
			A.apply_capture_fields(out, job._blocked, job._inc_failed)
		end
		if job.state == "failed" then out.error, out.traceback = job.error, job.traceback end
		local kept = job.delivered
		if kept then
			out.already_delivered = { at = iso_utc(kept.wall), ago_s = math.max(0, SysTime() - kept.t), by = kept.by }
		else
			deliver(job, type(args.by) == "string" and args.by or nil, out.reports_from or 0)
		end
	end
	return out
end

function H.job_list(args)
	prune()
	local out = J.array({})
	for id, job in pairs(jobs) do
		out[#out + 1] = add_timing({ id = id, state = job.state, async = job.async, chunkname = job.chunkname, frames = job._frames,
			elapsed_s = (job.finished or SysTime()) - job.started, progress = job._progress }, job)
	end
	-- Delivered results are listed apart: they must not look like results nobody collected.
	local delivered = J.array({})
	for _, id in ipairs(A.job_kept_order) do
		local job = A.job_kept[id]
		delivered[#delivered + 1] = { id = id, state = job.state, chunkname = job.chunkname,
			delivered_ago_s = math.max(0, SysTime() - job.delivered.t), delivered_by = job.delivered.by }
	end
	return { jobs = out, delivered = #delivered > 0 and delivered or nil, generation = A.generation }
end

function H.job_cancel(args)
	local job = jobs[args.id]
	if job and job.state == "running" then job._cancel = true end
	return { cancelled = job ~= nil }
end
