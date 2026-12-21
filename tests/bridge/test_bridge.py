"""Tests of gmod-mcp-bridge, driven over stdio.

Cases (default: a f):
  a      nothing listening on the port
  f      a fake gmod-mcp server run by this script: progress order, cancellation of a silent stream, game dying
         mid-stream, rejected token, 8 MB result, 30 concurrent calls, non-ASCII header values, malformed input,
         stdin closed during a call, game appearing mid-session, version mismatch
  m      2026-07-28 client against the fake server: list_changed only on a subscriptions/listen stream (acknowledged
         first, carrying the subscription id), resource subscriptions relayed and reopened after a game restart,
         cancellation, required _meta fields, unsupported version, resultType on the bridge's own answers, tool
         annotations kept
  multi  6 bridges at once (one per client session) sharing the config folder: each is told when the game appears,
         the shared cache stays valid under concurrent writes, no temporary file left behind
  session the bridge's own tools: listed offline and live, default instance injected (and mirrored in the header),
         explicit instance wins, instances_close refuses what the session did not start, bad game_dir refused
  lua_mount_verify instances_launch {lua_mount}: the result reports the mount each engine really has (fake game server)
  early_lua instances_launch {early_lua} (Issue #20): command line, early Lua file, cleanup of its folder, the removed data_isolation/data_audit options refused
  launch_options instances_launch {fps_max, fps_max_nofocus, commands, launch_args} (Issue #10): command line, commands in
         order before the map, convars to restore listed for the module, bad options refused before anything starts
  handover Issue #6: the coordinator role moves to another game: calls wait for it and retry coordinator_changing, but
         never wait when no other instance is known to live (fake server)
  task_handover Issue #43: tasks/get, cancel... are retried while the coordinator role moves (fake server); never a bare "task not found"
  tasks_coordinator_live Issue #43 (live, not in the default list): a task of another instance survives the coordinator game closing
  launch_mount_first Issue #6: instances_launch checks (and re-applies) the lua_mount before any map loads, no map for a client
         without it, coordinator_changing waited out (fake server, stand-in game)
  close_coordinator Issue #6: instances_close of the coordinator says the role moved and to whom; instances_list warns beforehand
  chaos_health Issue #8 (chaos tests G1): instances_launch refuses (peer_unhealthy) while a running client is unresponsive or
         hung, unless ignore_unhealthy, and names the unhealthy peers when it times out (fake server, stand-in game)
  chaos_launch Issue #8 (chaos test G2): a launched client dies at startup while its sibling keeps running: the error names
         the survivor and warns it is not closed (stand-in game, fake game server)
  private_desktop Issue #14: instances_launch starts the test clients on a private Windows desktop (one per session, closed after), silent by default; desktop: "shared" is the old way
  module_check Issue #13: the module installed in the game against the shipped one before a launch (module_outdated, refusal, override)
  return_focus FO-6: instances_launch records the foreground window (-mcp_return_focus) and starts clients without activating them
  chaos_owner Issue #8 (chaos test G3): the owner label rides on the command line and in the heartbeat; instances_close {owner}
         closes keep:true test clients of another session that carry it (never a non-test client or an untagged one)
  chaos_memory Issue #8 (chaos test G4): low_memory counts the game processes of the game folder, registered or not, and reports
         both numbers (stand-in game processes started outside the bridge)
  lowmem instances_launch refuses under low free memory (low_memory), ignore_low_memory, free memory in a crash report
  crash  a client of the session crashed or quit (stand-in game with a crash mode and a fake dump folder): client_crashed
         with the dump name and exit code, instances_list shows it as crashed, a clean exit is not a crash, a map_load
         in flight when the client dies reports the crash, an old dump is not taken for its own (Windows)
  fp7137 launch / map_load lock shared by the bridges (FP7137, docs/FP7137.md): waits, expiry, dead bridge, kill switch
  unseen map loads the bridge does not see (issue #7, FP7137): a launch waits for a game that reports loading, fails at its
         timeout, obeys the kill switch; map_load lists the other games that were loading
  lua_mount instances_launch {lua_mount}: -mcp_lua_mount passed to the client (stand-in game), bad folders refused
  win64_layout instances_launch finds bin/win64/gmod.exe (no gmod_win64.exe at the root), starts it in the game folder
         (Issue #4)
  orphan the process that started the bridge dies without closing the pipe: the bridge exits (and stays with
         --no-parent-watch)
  fuzz   400 random messages (random JSON shapes, ids, params, invalid UTF-8): the bridge survives and still answers
  fslow  the fake server keeps a stream silent for 65 s (a client request has no idle limit)
  launch live: instances_launch of 2 light clients with a map, default instance, instances_close (Windows, Steam,
         no other game; the game saves their window size as its video setting)
  portconflict  a program that is not gmod-mcp holds the port (issue #5): port_conflict, names the port and the fix
  b      live game on 27080, read-only calls (needs the game and the user's token)
  c      the live game appears mid-session through a local HTTP relay (needs the game)
Cases a, f and fslow use a temporary config folder: the user's token and cache are not touched.

Usage: python test_bridge.py <path to gmod-mcp-bridge> [case ...]   (default: a f m multi session orphans lua_mount win64_layout lua_mount_verify crash lowmem fp7137 orphan portconflict unseen handover launch_mount_first close_coordinator fuzz)
Prints PASS/FAIL per check and exits non-zero on a failure."""
import atexit, base64, http.server, json, os, queue, random, select, shutil, socket, socketserver, struct, subprocess, sys, tempfile, threading, time
import urllib.error, urllib.request

# Linux finding LF-5: the cases make a temporary folder per bridge / fake game / config (3356 gmcp-* folders were left in %TEMP%
# by a few weeks of runs) and start stand-in processes. Every folder made through tempfile.mkdtemp and every process started
# through subprocess.Popen is recorded here and removed when a case ends and again when this process exits, whatever the case
# did (an exception, a check that failed before its own cleanup). Cases keep their own cleanup: this is the safety net.
_made_dirs, _made_procs, _made_lock = [], [], threading.Lock()
_real_mkdtemp, _RealPopen = tempfile.mkdtemp, subprocess.Popen


def _tracked_mkdtemp(*a, **k):
    d = _real_mkdtemp(*a, **k)
    with _made_lock: _made_dirs.append(d)
    return d


class _TrackedPopen(_RealPopen):
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        with _made_lock: _made_procs.append(self)


def cleanup_made():
    """Ends the stand-in processes still alive (with their children) and removes the recorded folders."""
    with _made_lock: procs, dirs = list(_made_procs), list(_made_dirs); _made_procs.clear(); _made_dirs.clear()
    for p in procs:
        try:
            if p.poll() is not None: continue
            if os.name == "nt": _RealPopen(["taskkill", "/F", "/T", "/PID", str(p.pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).wait()
            else: p.kill()
            p.wait(timeout=10)
        except Exception: pass
    for d in dirs:
        for _ in range(20):  # a just-killed process may still hold a file for a moment (Windows)
            shutil.rmtree(d, ignore_errors=True)
            if not os.path.exists(d): break
            time.sleep(0.25)


tempfile.mkdtemp, subprocess.Popen = _tracked_mkdtemp, _TrackedPopen
atexit.register(cleanup_made)

# The bridges these tests start must not refuse a launch because THIS machine is short of memory at that moment (issue #8's
# low_memory check measures the real machine): plenty of fake free memory by default. The cases about low memory set their
# own values explicitly, and a value already set in the environment is kept.
os.environ.setdefault("GMOD_MCP_FAKE_FREE_COMMIT_MB", "1000000")
os.environ.setdefault("GMOD_MCP_FAKE_FREE_RAM_MB", "1000000")

try: sys.stdout.reconfigure(errors="replace")  # failure details may hold non-ASCII paths
except Exception: pass
BRIDGE = os.path.abspath(sys.argv[1])
results = []
TOKEN = "test-token-0123456789abcdef0123456789abcdef"
MODERN = "2026-07-28"


def check(name, cond, info=""):
    results.append((name, bool(cond)))
    print(("PASS " if cond else "FAIL ") + name + ("" if cond else "  -> " + str(info)[:400]), flush=True)


def json_equal(text, value):
    """True when `text` is JSON that equals `value` (the text block of a result is the JSON of its structuredContent)."""
    try: return json.loads(text) == value
    except (ValueError, TypeError): return False


# Issue #3 (Code Mode): Claude Code turns an isError result into a thrown McpToolError whose `message` is the text blocks joined
# with a newline and whose `detail` is JSON.parse(message) only when the whole message starts with `{`. So the text of EVERY error
# result the bridge sends must be exactly one JSON object {"error": {"code", "message", ...}}. Every Bridge of every case feeds
# this audit; main() turns the tally into one check per case (so each error path a case drives is covered).
ERROR_AUDIT = {"seen": 0, "bad": [], "codes": set()}


def error_text_problem(res):
    """None when the isError result `res` is what code mode needs, else what is wrong."""
    texts = [c.get("text", "") for c in res.get("content", []) if isinstance(c, dict) and c.get("type") == "text"]
    if len(texts) != 1: return "%d text blocks (want exactly 1): %r" % (len(texts), texts)
    if not texts[0].startswith("{"): return "text does not start with '{': %r" % texts[0][:120]
    try: obj = json.loads(texts[0])
    except ValueError as e: return "text is not JSON (%s): %r" % (e, texts[0][:120])
    e = obj.get("error") if isinstance(obj, dict) else None
    if not (isinstance(e, dict) and isinstance(e.get("code"), str) and isinstance(e.get("message"), str)):
        return "no error.code / error.message: %r" % texts[0][:200]
    return None


def audit_error_result(m):
    res = m.get("result") if isinstance(m, dict) else None
    if not isinstance(res, dict) or res.get("isError") is not True: return
    ERROR_AUDIT["seen"] += 1
    problem = error_text_problem(res)
    code = ((res.get("structuredContent") or {}).get("error") or {}).get("code")
    if code: ERROR_AUDIT["codes"].add(code)
    if problem: ERROR_AUDIT["bad"].append(problem + " | " + json.dumps(res)[-700:])


def free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p


def isolated_config(with_token):
    d = tempfile.mkdtemp(prefix="gmcp-bridge-test-")
    os.makedirs(os.path.join(d, "gmod-mcp"))
    if with_token:
        with open(os.path.join(d, "gmod-mcp", "token"), "w") as f:
            f.write(TOKEN + "\n")
    env = dict(os.environ, APPDATA=d, XDG_CONFIG_HOME=d)
    env["_TEST_CONFIG_DIR"] = d
    return env


class Bridge:
    def __init__(self, port, env=None):
        self.p = subprocess.Popen([BRIDGE, "--port", str(port)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, env=env)  # buffered: unbuffered line reads go byte by byte
        self.lock = threading.Lock()
        self.by_id, self.notes, self.order = {}, [], []
        self.cv = threading.Condition(self.lock)
        threading.Thread(target=self._read, daemon=True).start()
        threading.Thread(target=lambda: [None for _ in self.p.stderr], daemon=True).start()
        self.n = 0

    def _read(self):
        for line in self.p.stdout:
            m = json.loads(line)
            audit_error_result(m)
            with self.cv:
                self.order.append(m)
                if "id" in m and "method" not in m: self.by_id[json.dumps(m["id"])] = m
                else: self.notes.append(m)
                self.cv.notify_all()

    def raw(self, text):
        try:
            self.p.stdin.write(text.encode() + b"\n"); self.p.stdin.flush()
        except OSError:
            pass  # the bridge died: the waits time out and the checks fail

    def send(self, m):
        self.raw(json.dumps(m))

    def start(self, method, params=None, rid=None, with_params=True):
        if rid is None:
            self.n += 1; rid = self.n
        m = {"jsonrpc": "2.0", "id": rid, "method": method}
        if with_params: m["params"] = params or {}
        self.send(m)
        return rid

    def wait(self, rid, timeout=15):
        key, end = json.dumps(rid), time.time() + timeout
        with self.cv:
            while key not in self.by_id:
                left = end - time.time()
                if left <= 0: return None
                self.cv.wait(left)
            return self.by_id[key]

    def req(self, method, params=None, timeout=15, **kw):
        return self.wait(self.start(method, params, **kw), timeout)

    def wait_notif(self, method, timeout):
        end = time.time() + timeout
        with self.cv:
            while not any(n.get("method") == method for n in self.notes):
                left = end - time.time()
                if left <= 0: return False
                self.cv.wait(left)
            return True

    def close(self):
        try: self.p.stdin.close()
        except OSError: pass
        try: self.p.wait(5)
        except subprocess.TimeoutExpired: self.p.kill()


INIT = {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "bridge-test", "version": "0"}}


def modern_meta():
    return {"io.modelcontextprotocol/protocolVersion": MODERN, "io.modelcontextprotocol/clientCapabilities": {},
            "io.modelcontextprotocol/clientInfo": {"name": "t", "version": "0"}}


def decode_header(v):
    if v and v.startswith("=?base64?") and v.endswith("?="):
        return base64.b64decode(v[9:-2]).decode("utf-8")
    return v


# --- Fake gmod-mcp server ---
class Fake(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a): pass

    def setup(self):
        super().setup()
        with self.server.lock: self.server.conns.append(self.connection)

    def reply_json(self, obj, status=200):
        data = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def sse_start(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True

    def sse(self, obj):
        self.wfile.write(b"event: message\ndata: " + json.dumps(obj).encode() + b"\n\n")
        self.wfile.flush()

    def client_gone(self, timeout):
        r, _, _ = select.select([self.connection], [], [], timeout)
        if not r: return False
        try: return self.connection.recv(1, socket.MSG_PEEK) == b""
        except OSError: return True

    def do_POST(self):
        srv = self.server
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        with srv.lock: srv.seen.append((body, dict(self.headers)))
        if self.headers.get("Authorization") != "Bearer " + srv.token:
            return self.reply_json({"error": {"code": "unauthorized", "message": "missing or invalid bearer token"}}, 401)
        if "id" not in body:
            self.send_response(202); self.send_header("Content-Length", "0"); self.end_headers(); return
        rid, method, params = body["id"], body.get("method"), body.get("params", {})
        res = lambda r: {"jsonrpc": "2.0", "id": rid, "result": r}
        if method == "initialize":
            return self.reply_json(res({"protocolVersion": params.get("protocolVersion", "2025-06-18"),
                                        "capabilities": {"tools": {"listChanged": False}},
                                        "serverInfo": {"name": "gmod-mcp", "version": srv.version},
                                        "instructions": srv.instructions}))
        if method == "ping": return self.reply_json(res({}))
        if method == "server/discover":
            return self.reply_json(res({"resultType": "complete", "supportedVersions": [MODERN, "2025-11-25"],
                                        "capabilities": {"tools": {"listChanged": False}, "resources": {"subscribe": True}},
                                        "serverInfo": {"name": "gmod-mcp", "version": srv.version},
                                        "instructions": "fake instructions"}))
        if method == "tools/list":
            tools = [{"name": n, "inputSchema": {"type": "object", "properties": {"instance": {"type": "string"}}}} for n in
                     ("echo", "progress", "idle", "nofinal", "huge", "silent_hang")]
            tools[0]["annotations"] = {"title": "Echo", "readOnlyHint": True, "destructiveHint": False,
                                       "idempotentHint": True, "openWorldHint": False}
            return self.reply_json(res({"tools": tools}))
        if method == "subscriptions/listen":
            asked = params.get("notifications", {}).get("resourceSubscriptions", [])
            honored = [u for u in asked if u.startswith("gmod://")]
            meta = {"io.modelcontextprotocol/subscriptionId": rid}
            self.sse_start()
            self.sse({"jsonrpc": "2.0", "method": "notifications/subscriptions/acknowledged",
                      "params": {"notifications": {"resourceSubscriptions": honored}, "_meta": meta}})
            with srv.lock: srv.listens += 1
            while True:
                if self.client_gone(0.3):
                    with srv.lock: srv.disconnects.append(time.time())
                    return
                if honored:
                    try: self.sse({"jsonrpc": "2.0", "method": "notifications/resources/updated",
                                   "params": {"uri": honored[0], "_meta": meta}})
                    except OSError:
                        with srv.lock: srv.disconnects.append(time.time())
                        return
        if method and method.startswith("tasks/") and srv.tasks_answer:  # Issue #43: the coordinator relays task requests to their owner
            with srv.lock: srv.task_calls.append((method, params))
            if srv.task_changing > 0:
                srv.task_changing -= 1
                sc = {"code": "coordinator_changing", "message": "the coordinator role just moved", "details": {"retry_after_s": 0.3}}
                return self.reply_json({"jsonrpc": "2.0", "id": rid, "error": {"code": -32603, "message": "coordinator_changing: the coordinator role just moved",
                                                                              "data": {"error": sc, "task_id": params.get("taskId")}}})
            return self.reply_json(res(srv.tasks_answer(method, params)))
        if method in ("tasks/get", "tasks/result"):  # Issue #41: the map_load tasks of the FP7137 scenarios (srv.map_hold)
            with srv.lock: t = srv.tasks.get(params.get("taskId"))
            if t is None: return self.reply_json({"jsonrpc": "2.0", "id": rid, "error": {"code": -32602, "message": "Task not found"}})
            if method == "tasks/result":  # legacy: blocks until the task is done
                time.sleep(max(0, t["end"] - time.time()))
                return self.reply_json(res(dict(t["result"], _meta={"io.modelcontextprotocol/related-task": {"taskId": params["taskId"]}})))
            done = time.time() >= t["end"]
            task = {"taskId": params["taskId"], "status": "completed" if done else "working", "statusMessage": "Completed" if done else "Running map_load"}
            if done and "io.modelcontextprotocol/protocolVersion" in params.get("_meta", {}): task["result"] = t["result"]  # modern: inline
            return self.reply_json(res(task))
        if method != "tools/call":
            return self.reply_json({"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": "unknown"}}, 404)
        name, args = params.get("name"), params.get("arguments", {})
        if name == "lua_job_status" and srv.job_hook:  # Issue #50: lua_jobs_wait polls and collects through lua_job_status
            sc, bad = srv.job_hook(args)
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc, "isError": bad}))
        text = lambda t: res({"content": [{"type": "text", "text": t}], "structuredContent": {"text": t}})
        token = params.get("_meta", {}).get("progressToken", "pt")
        prog = lambda i: {"jsonrpc": "2.0", "method": "notifications/progress",
                          "params": {"progressToken": token, "progress": i}}
        if name == "echo" and srv.changing > 0:  # Issue #6: the coordinator role is moving
            srv.changing -= 1
            sc = {"error": {"code": "coordinator_changing", "message": "the coordinator role just moved", "details": {"retry_after_s": 0.3}}}
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc, "isError": True}))
        if name == "game_terminate" and srv.terminate_hook:  # Issue #6
            srv.terminate_hook(args)
            return self.reply_json(text("terminating"))
        if name == "instances_list" and srv.old_module and "verbose" in args:  # a 0.3.10 module: unknown argument
            with srv.lock: srv.refused_verbose += 1
            sc = {"error": {"code": "invalid_params", "message": "invalid arguments: Unknown argument 'verbose'. Accepted arguments: instance, owner."}}
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc, "isError": True}))
        if name == "instances_list" and srv.instances_answer:  # Issue #6: the test decides what the directory says
            sc = srv.instances_answer()
            return self.reply_json(res({"content": [{"type": "text", "text": "instances"}], "structuredContent": sc}))
        if name == "jsonerr":  # Issue #3: an error result with no structuredContent whose text is the JSON error (e.g. a cancelled task)
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps({"error": {"code": "fake_error", "message": "fails on purpose", "details": {"n": 1}}})}], "isError": True}))
        if name == "errors_since" and srv.errors_answer is not None:  # Issue #15: what the game says about its Lua errors
            with srv.lock: srv.errors_calls.append(args)
            sc = srv.errors_answer
            r = {"content": [{"type": "text", "text": json.dumps(sc, separators=(",", ":"))}], "structuredContent": sc}
            if srv.err_meta is not None: r["_meta"] = {"gmod-mcp/lua_errors": dict(srv.err_meta)}
            return self.reply_json(res(r))
        if name in ("echo", "status_like") and srv.err_meta is not None:  # Issue #15: the module's _meta on every answer
            sc = {"args": args}
            if "own_warnings" in args: sc["warnings"] = args["own_warnings"]  # a tool that has warnings of its own (instances_list...)
            r = {"content": [{"type": "text", "text": json.dumps(sc, separators=(",", ":"))}], "structuredContent": sc,
                 "_meta": {"gmod-mcp/lua_errors": dict(srv.err_meta), "other": 1}}
            return self.reply_json(res(r))
        if name == "echo":
            h = {k.lower(): v for k, v in self.headers.items() if k.lower().startswith("mcp")}
            sc = {"args": args, "headers": h}  # like the module: the text is the JSON of structuredContent
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc, separators=(",", ":"))}],
                                        "structuredContent": sc}))
        if name == "progress":
            self.sse_start()
            for i in range(1, 4): self.sse(prog(i)); time.sleep(0.05)
            return self.sse(text("done"))
        if name == "idle":
            self.sse_start(); self.sse(prog(1)); time.sleep(args.get("s", 1)); return self.sse(text("woke up"))
        if name == "nofinal":
            self.sse_start(); self.sse(prog(1)); return  # stream ends without the response (game crashed)
        if name == "huge":
            if args.get("single"):  # one copy of the text (a message of n bytes), not content plus structuredContent
                return self.reply_json(res({"content": [{"type": "text", "text": "x" * args.get("n", 8 << 20)}]}))
            return self.reply_json(text("x" * args.get("n", 8 << 20)))
        if name == "instances_list" and srv.pid_file:
            # The stand-in game (GMCP_FAKE_PID) wrote its pid: the fake module lists it as a registered instance.
            try: pid = int(open(srv.pid_file).read().strip() or 0)
            except (OSError, ValueError): pid = 0
            sc = {"instances": [{"id": "fake-%d" % pid, "pid": pid, "port": 1, "mode": "client"}] if pid else []}
            return self.reply_json(res({"content": [{"type": "text", "text": "instances"}], "structuredContent": sc}))
        if name == "map_load" and srv.map_load_hook:
            srv.map_load_hook(args)  # blocks until the test lets the client die: then the connection is cut, no answer
            self.close_connection = True
            return
        if name == "instances_list" and srv.pid_dir:  # FP7137 tests: one pid file per stand-in game
            pids = []
            for f in os.listdir(srv.pid_dir):
                try: pids.append(int(open(os.path.join(srv.pid_dir, f)).read().strip()))
                except (OSError, ValueError): pass
            sc = {"instances": [{"id": "fake-%d" % p, "pid": p, "port": 1, "mode": "client"} for p in pids] + [dict(e) for e in srv.extra_instances]}
            return self.reply_json(res({"content": [{"type": "text", "text": "instances"}], "structuredContent": sc}))
        if name == "map_load" and srv.map_hold is not None and "task" in params:  # Issue #41: the same, run as an MCP task
            hold = srv.map_hold.get(args.get("map"), srv.map_hold.get("*", 0.5))
            tid, t0 = "task-%d" % len(srv.tasks), time.time()
            sc = {"map": args.get("map"), "duration_s": hold}  # the game's own time (its answer says nothing of any wait)
            with srv.lock:
                srv.tasks[tid] = {"end": t0 + hold, "result": {"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc, "isError": False}}
                srv.order.append(("map_load", args.get("map"))); srv.map_log.append([args.get("map"), t0, t0 + hold])
            task = {"taskId": tid, "status": "working", "statusMessage": "Running map_load"}
            if "io.modelcontextprotocol/protocolVersion" in params.get("_meta", {}): return self.reply_json(res(dict(task, resultType="task")))
            return self.reply_json(res({"task": task}))
        if name == "map_load" and srv.map_hold is not None:  # FP7137 tests: a map load that takes srv.map_hold[map] s
            t0 = time.time()
            with srv.lock:
                srv.order.append(("map_load", args.get("map")))
                srv.map_active += 1; srv.map_max = max(srv.map_max, srv.map_active); srv.map_log.append([args.get("map"), t0, None])
                entry = srv.map_log[-1]
            time.sleep(srv.map_hold.get(args.get("map"), srv.map_hold.get("*", 0.5)))
            with srv.lock:
                srv.map_active -= 1; entry[2] = time.time()
            sc = {"map": args.get("map"), "duration_s": time.time() - t0}
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc, "isError": False}))
        if name == "bots_add":  # Issue #47: instances_launch {kind: srcds, bots}
            with srv.lock: srv.bots_calls.append(args)
            sc = {"added": [{"index": i} for i in range(args.get("n", 0))], "count": args.get("n", 0)}
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc}))
        if name == "console_exec" and srv.exec_answer:  # Issue #10: instances_launch {commands}
            with srv.lock:
                srv.exec_calls.append(args); srv.order.append(("console_exec", args.get("cmd")))
            sc = srv.exec_answer(args)
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc,
                                        "isError": "error" in sc}))
        if name == "status" and srv.status_answer:  # chaos tests (issues #6/#8): instances_launch polls a client whose map_load answer was lost
            sc = srv.status_answer(args)
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc, "isError": False}))
        if name == "lua_mount" and srv.lua_mount_answer:
            with srv.lock: srv.lua_mount_calls.append(args)
            sc = srv.lua_mount_answer(args)
            return self.reply_json(res({"content": [{"type": "text", "text": json.dumps(sc)}], "structuredContent": sc,
                                        "isError": "error" in sc}))
        if name == "silent_hang":
            self.sse_start()
            t0 = time.time()
            while time.time() - t0 < 30:
                if self.client_gone(0.1):
                    with srv.lock: srv.disconnects.append(time.time())
                    return
            return self.sse(text("never cancelled"))
        return self.reply_json(text("unknown tool"))


class FakeServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 128  # like the module (cpp-httplib listen backlog)

    def __init__(self, port, version="0.2.0", token=TOKEN):
        super().__init__(("127.0.0.1", port), Fake)
        self.lock, self.seen, self.disconnects, self.listens, self.conns = threading.Lock(), [], [], 0, []
        self.version, self.token = version, token
        self.instructions = "fake instructions"
        self.pid_file, self.lua_mount_answer, self.lua_mount_calls = None, None, []
        self.changing, self.terminate_hook, self.instances_answer = 0, None, None  # Issue #6
        self.map_load_hook = None
        self.tasks_answer, self.task_changing, self.task_calls = None, 0, []  # Issue #43: tasks/* answers, how many answer coordinator_changing, the requests seen
        self.err_meta, self.errors_answer, self.errors_calls = None, None, []  # Issue #15: _meta of the answers, errors_since's answer, its calls
        self.job_hook = None  # Issue #50: lua_job_status of the games
        self.old_module, self.refused_verbose = False, 0  # instances_list of a module that does not know `verbose`
        self.status_answer = None  # chaos tests: what `status` says ({map, loading}), a function of the arguments
        self.exec_answer, self.exec_calls, self.order = None, [], []  # Issue #10: console_exec answers and the order of console_exec / map_load calls
        self.pid_dir, self.map_hold, self.map_log, self.map_active, self.map_max = None, None, [], 0, 0  # FP7137 tests
        self.bots_calls = []  # Issue #47: the bots_add calls of instances_launch {kind: srcds, bots}
        self.tasks = {}  # Issue #41: map_load run as a task: id -> {end, result}
        self.extra_instances = []  # FP7137 tests (issue #7): games the bridge never started, as instances_list shows them (with "loading")
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def handle_error(self, request, client_address):
        pass  # connections cut on purpose (cancellation, stop) are expected

    def stop(self):
        """Like the game closing: stop listening and cut every open connection."""
        self.shutdown(); self.server_close()
        with self.lock: conns = list(self.conns)
        for c in conns:
            try: c.shutdown(socket.SHUT_RDWR)
            except OSError: pass


def bridge_version():
    out = subprocess.run([BRIDGE, "--version"], capture_output=True, text=True).stdout.split()
    return out[-1] if out else "?"


def case_a():
    print("== A: nothing listening", flush=True)
    b = Bridge(free_port(), isolated_config(with_token=False))
    r = b.req("initialize", INIT)
    res = (r or {}).get("result", {})
    check("A initialize answered", res.get("protocolVersion") == "2025-06-18", r)
    ins = res.get("instructions", "")
    check("A offline instructions: the module's guide, prefixed by 'not running', no machine path", ins.startswith("The game is not running") and "Realms:" in ins and "<game folder>" in ins, ins[:200])
    check("A tools.listChanged true", res.get("capabilities", {}).get("tools", {}).get("listChanged") is True, res)
    b.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    r = b.req("tools/list")
    names = [t["name"] for t in (r or {}).get("result", {}).get("tools", [])]
    check("A never saw the game, no cache: the full tool list from the embedded snapshot", len(names) > 40 and "lua_exec" in names and "status" in names, names[:5])
    # Tool-description audit (TDQS), on the snapshot the bridge serves (module tools and the bridge's own three).
    tl = {t["name"]: t for t in (r or {}).get("result", {}).get("tools", [])}
    nodesc = ["%s.%s" % (n, k) for n, t in tl.items() for k, v in t.get("inputSchema", {}).get("properties", {}).items() if not str(v.get("description", "")).strip()]
    check("A TDQS every input property of every tool has a description", len(tl) > 60 and not nodesc, nodesc[:10])
    check("A TDQS the obsolete `jit` argument is not advertised (lua_exec, lua_exec_file, lua_reload, lua_job)",
          all(n in tl and "jit" not in tl[n]["inputSchema"]["properties"] for n in ("lua_exec", "lua_exec_file", "lua_reload", "lua_job")), None)
    notdecl = [n for n, t in tl.items() if not t.get("annotations", {}).get("readOnlyHint") and "destructiveHint" not in t.get("annotations", {})]
    check("A TDQS every tool that is not read-only says whether it is destructive", not notdecl, notdecl)
    an = lambda n, h: tl.get(n, {}).get("annotations", {}).get(h)
    check("A TDQS lua_job_status not read-only, not destructive", an("lua_job_status", "readOnlyHint") is False and an("lua_job_status", "destructiveHint") is False, tl.get("lua_job_status", {}).get("annotations"))
    check("A TDQS wait_for, lua_inspect, lua_function_source run caller Lua: not read-only, destructive",
          all(an(n, "readOnlyHint") is not True and an(n, "destructiveHint") is True for n in ("wait_for", "lua_inspect", "lua_function_source")), None)
    check("A TDQS lua_file_write, ui_click, ui_key destructive", all(an(n, "destructiveHint") is True for n in ("lua_file_write", "ui_click", "ui_key")), None)
    r = b.req("prompts/list")
    check("A prompts from the snapshot", len((r or {}).get("result", {}).get("prompts", [])) >= 1, r)
    r = b.req("resources/list")
    check("A resources from the snapshot", "mcpagent://guide" in json.dumps(r), r)
    r = b.req("tools/call", {"name": "status", "arguments": {}})
    res = (r or {}).get("result", {})
    check("A tools/call says not running", res.get("isError") and "game_not_running" in json.dumps(res), r)
    # Issue #3: the same JSON error shape as the module (what Claude Code shows the model on isError is the text only).
    texts = [c.get("text", "") for c in res.get("content", []) if c.get("type") == "text"]
    err = (res.get("structuredContent") or {}).get("error", {})
    check("A (issue 3) game_not_running: the only text block is the JSON of structuredContent", len(texts) == 1 and json_equal(texts[0], res.get("structuredContent")), texts)
    check("A (issue 3) game_not_running error carries code, message with what to do, and details naming the port and why",
          err.get("code") == "game_not_running" and "-mcp" in err.get("message", "") and
          err.get("details", {}).get("port") and err.get("details", {}).get("reason"), err)
    check("A ping ok", (b.req("ping") or {}).get("result") == {}, r)
    b.close()


def case_f(slow=False):
    print("== F: fake server" + (" (slow)" if slow else ""), flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    if slow:
        srv = FakeServer(port, version=bridge_version()); b = Bridge(port, env)
        b.req("initialize", INIT)
        t0 = time.time()
        r = b.req("tools/call", {"name": "idle", "arguments": {"s": 65}}, timeout=90)
        check("F stream silent for 65 s still delivers its result",
              r and r.get("result", {}).get("structuredContent", {}).get("text") == "woke up", r)
        print("   (took %.0f s)" % (time.time() - t0))
        b.close(); srv.stop(); return

    # Game appears mid-session: list while nothing listens, then start the fake.
    b = Bridge(port, env)
    r = b.req("initialize", INIT)
    check("F initialize while closed", r and "result" in r, r)
    b.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    r = b.req("tools/list")
    check("F fallback list while closed", r and r["result"]["tools"][0]["name"] == "status", r)
    srv = FakeServer(port, version=bridge_version())
    check("F list_changed within 5 s of the game appearing", b.wait_notif("notifications/tools/list_changed", 5))
    r = b.req("tools/list")
    check("F live list afterwards", r and "echo" in [t["name"] for t in r["result"]["tools"]], r)

    # Progress notifications come before the result, in order.
    rid = b.start("tools/call", {"name": "progress", "arguments": {}, "_meta": {"progressToken": "p"}})
    r = b.wait(rid)
    with b.lock:
        idx = next(i for i, m in enumerate(b.order) if m.get("id") == rid)
        progs = [m["params"]["progress"] for m in b.order[:idx]
                 if m.get("method") == "notifications/progress" and m["params"]["progressToken"] == "p"]
    check("F 3 progress notifications, in order, before the result", progs == [1, 2, 3] and r["result"]["structuredContent"]["text"] == "done", (progs, r))

    # Cancelling a silent stream closes the connection at once and sends no response.
    rid = b.start("tools/call", {"name": "silent_hang", "arguments": {}})
    time.sleep(0.5)
    t_cancel = time.time()
    b.send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": rid}})
    time.sleep(1.5)
    with srv.lock: gone = [t - t_cancel for t in srv.disconnects]
    check("F cancel closes the silent stream within 1 s", gone and gone[0] < 1.0, gone)
    check("F no response for a cancelled request", b.wait(rid, 0.5) is None)
    with srv.lock:
        fwd = any(s[0].get("method") == "notifications/cancelled" for s in srv.seen)
    check("F notifications/cancelled forwarded to the game", fwd)

    # The game dies mid-stream: an error, not silence.
    r = b.req("tools/call", {"name": "nofinal", "arguments": {}})
    check("F stream ending without a response -> JSON-RPC error", r and "error" in r, r)

    # 8 MB result.
    # The duration is printed: well under a second when the reader is buffered (it took 20 s byte by byte).
    t0 = time.time()
    r = b.req("tools/call", {"name": "huge", "arguments": {"single": True}}, timeout=60)
    dt = time.time() - t0
    check("F 8 MB result intact (%.1f s)" % dt, r and len(r["result"]["content"][0]["text"]) == 8 << 20, "no answer after %.0f s" % dt)

    # Issue #17: a client drops the whole connection when one message passes 16 MB (a full-window PNG did). Whatever the game
    # sends, the bridge never writes a message above its safe limit: the call gets a result_too_large error and the bridge lives on.
    r = b.req("tools/call", {"name": "huge", "arguments": {"n": 14 << 20, "single": True}}, timeout=60)
    res = (r or {}).get("result", {})
    sc = res.get("structuredContent", {})
    check("F Issue #17: a 14 MB result becomes an isError result_too_large, not a 14 MB line",
          r and res.get("isError") is True and sc.get("error", {}).get("code") == "result_too_large"
          and len(json.dumps(r)) < 100000 and "result_too_large" in res["content"][0]["text"], str(r)[:300])
    check("F Issue #17: the bridge still answers after it", (b.req("ping") or {}).get("result") == {})
    r = b.req("tools/call", {"name": "huge", "arguments": {"n": 11 << 20, "single": True}}, timeout=60)
    check("F Issue #17: 11 MB (under the limit) still goes through", r and len(r["result"]["content"][0]["text"]) == 11 << 20, str(r)[:200])

    # 30 concurrent calls with string ids.
    ids = ["c-%d" % i for i in range(30)]
    for i, rid in enumerate(ids): b.start("tools/call", {"name": "echo", "arguments": {"i": i}}, rid=rid)
    got = [b.wait(rid, 20) for rid in ids]
    ok = all(g and g.get("result", {}).get("structuredContent", {}).get("args", {}).get("i") == i for i, g in enumerate(got))
    check("F 30 concurrent calls: every id gets its own answer", ok, [g for g in got if not (g and "args" in g.get("result", {}).get("structuredContent", {}))][:2])

    # Non-ASCII values in the 2026-07-28 headers.
    inst = "inst-é漢 "
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": inst}, "_meta": modern_meta()})
    h = (r or {}).get("result", {}).get("structuredContent", {}).get("headers", {})
    check("F modern headers: version, method, name", h.get("mcp-protocol-version") == MODERN and h.get("mcp-method") == "tools/call" and h.get("mcp-name") == "echo", h)
    check("F non-ASCII Mcp-Param-Instance sent base64 and decodes back", h.get("mcp-param-instance", "").startswith("=?base64?") and decode_header(h.get("mcp-param-instance")) == inst, h)
    # Issue #35: the bridge names itself to the game (the game keys a request's cancellation by this tag and the JSON-RPC id, so a
    # cancel sent through another session's bridge cannot reach this one's request with the same id). Written without running.
    with srv.lock:
        tags = {{k.lower(): v for k, v in hd.items()}.get("x-gmod-mcp-client") for body, hd in srv.seen if body.get("method") == "tools/call"}
    check("F Issue #35: every call carries one X-Gmod-Mcp-Client tag of this bridge",
          len(tags) == 1 and None not in tags and str(next(iter(tags))).startswith("bridge-"), tags)
    r = b.req("tools/call", {"name": "echo", "arguments": {}, "_meta": {"io.modelcontextprotocol/protocolVersion": 5}})
    check("F non-string version in _meta: answered (legacy), bridge alive", r and "result" in r, r)

    # Malformed input.
    b.raw("this is not json")
    b.raw("[1, 2]")
    b.raw("")
    time.sleep(0.5)
    with b.lock: errs = [m["error"]["code"] for m in b.order if m.get("id") is None and "error" in m]
    check("F invalid JSON -> -32700, batch -> -32600, blank line ignored", errs[-2:] == [-32700, -32600], errs)
    r = b.req("initialize", None, with_params=False)
    check("F initialize without params answered", r and "result" in r, r)
    check("F still alive after malformed input", (b.req("ping") or {}).get("result") == {})

    # stdin closed while a call is in flight: the bridge exits.
    b.start("tools/call", {"name": "idle", "arguments": {"s": 20}})
    time.sleep(0.3)
    t0 = time.time(); b.p.stdin.close()
    try: b.p.wait(3); exited = time.time() - t0
    except subprocess.TimeoutExpired: exited = None; b.p.kill()
    check("F exits within 3 s of stdin closing, call in flight", exited is not None, exited)
    srv.stop()

    # Rejected token.
    srv = FakeServer(port, token="another-token")
    b = Bridge(port, env)
    b.req("initialize", INIT)
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    check("F rejected token: game_not_running naming the token", r and "rejected the token" in json.dumps(r), r)
    b.close(); srv.stop()

    # Version mismatch between the module and the bridge.
    srv = FakeServer(port, version="9.9.9")
    b = Bridge(port, env)
    r = b.req("initialize", INIT)
    check("F version mismatch announced in the instructions", r and r["result"]["instructions"].startswith("Version mismatch") and "9.9.9" in r["result"]["instructions"], r)
    b.close(); srv.stop()


class Foreign(socketserver.ThreadingMixIn, http.server.HTTPServer):
    """A program that is not gmod-mcp holding the port: answers every POST with a fixed status and body."""
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, port, status=404, body=b"<html>not found</html>", ctype="text/html", headers=None):
        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            def log_message(self, *a): pass
            def do_POST(self):
                self.rfile.read(int(self.headers.get("Content-Length") or 0))
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                for k, v in (headers or {}).items(): self.send_header(k, v)
                self.end_headers()
                self.wfile.write(body)
        super().__init__(("127.0.0.1", port), H)
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def stop(self):
        self.shutdown(); self.server_close()


def two_free_ports():
    while True:
        p = free_port()
        s = socket.socket()
        try: s.bind(("127.0.0.1", p + 1))
        except OSError: continue
        finally: s.close()
        return p


def case_portconflict():
    # Issue #5: a foreign program on the base port was reported as "the game is not running" / "rejected the token".
    print("== PORT_CONFLICT: a program that is not gmod-mcp holds the port", flush=True)
    for label, kw in (("404 html", dict(status=404)),
                      ("403 empty", dict(status=403, body=b"", ctype="text/plain")),
                      ("401 of another program", dict(status=401, body=b'{"error":"unauthorized"}', ctype="application/json"))):
        port, env = free_port(), isolated_config(with_token=True)
        foreign = Foreign(port, **kw)
        b = Bridge(port, env)
        r = b.req("initialize", INIT)
        ins = (r or {}).get("result", {}).get("instructions", "")
        check("PORT_CONFLICT [%s] instructions do not say the game is not running" % label, ins.startswith("port_conflict") and "not running right now" not in ins and "GMOD_MCP_PORT" in ins, ins[:300])
        r = b.req("tools/call", {"name": "status", "arguments": {}})
        res = (r or {}).get("result", {})
        err = res.get("structuredContent", {}).get("error", {})
        msg = err.get("message", "")
        check("PORT_CONFLICT [%s] tool error port_conflict (not game_not_running, not the token)" % label,
              res.get("isError") and err.get("code") == "port_conflict" and "rejected the token" not in json.dumps(res), r)
        check("PORT_CONFLICT [%s] the message names the port, the fix and how to find the program" % label,
              str(port) in msg and "GMOD_MCP_PORT" in msg and "Get-NetTCPConnection" in msg and "ss -ltnp" in msg and "another program" in msg, msg)
        r = mreq(b, "tools/call", {"name": "status", "arguments": {}})
        check("PORT_CONFLICT [%s] same error for a 2026-07-28 client" % label, "port_conflict" in json.dumps(r), r)
        r = b.req("tools/call", {"name": "instances_list", "arguments": {}})
        check("PORT_CONFLICT [%s] instances_list note names the conflict" % label, "port_conflict" in json.dumps(r) or "another program" in json.dumps(r), r)
        b.close(); foreign.stop()

    # A foreign 401 and the module's own 401 (0.3.6 body, no signature header) stay apart.
    port, env = free_port(), isolated_config(with_token=True)
    old = Foreign(port, status=401, ctype="application/json", body=json.dumps({"error": {"code": "unauthorized", "message": "x"}}).encode())
    b = Bridge(port, env); b.req("initialize", INIT)
    r = b.req("tools/call", {"name": "status", "arguments": {}})
    check("PORT_CONFLICT a gmod-mcp 0.3.6 401 (no signature header) is still 'rejected the token'", "rejected the token" in json.dumps(r) and "port_conflict" not in json.dumps(r), r)
    b.close(); old.stop()

    # A real gmod-mcp on the next port: the message names it.
    port, env = two_free_ports(), isolated_config(with_token=True)
    foreign = Foreign(port); game = FakeServer(port + 1, version=bridge_version())
    b = Bridge(port, env); b.req("initialize", INIT)
    msg = ""
    for _ in range(12):  # the next ports are probed in the background (a refused loopback connection is slow on Windows)
        r = b.req("tools/call", {"name": "status", "arguments": {}})
        msg = (r or {}).get("result", {}).get("structuredContent", {}).get("error", {}).get("message", "")
        if "GMOD_MCP_PORT=%d" % (port + 1) in msg: break
        time.sleep(1)
    check("PORT_CONFLICT the message names the gmod-mcp instance found on the next port", "port_conflict" in json.dumps(r) and "GMOD_MCP_PORT=%d" % (port + 1) in msg, msg)
    # The foreign program leaves, the game takes the port: back to normal with no restart.
    foreign.stop(); game.stop(); game = FakeServer(port, version=bridge_version())
    time.sleep(2.5)
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    check("PORT_CONFLICT the port is freed and taken by the game: calls work again", "port_conflict" not in json.dumps(r) and "error" not in (r or {}).get("result", {}).get("structuredContent", {"error": 1}) and not (r or {}).get("result", {}).get("isError"), r)
    b.close(); game.stop()


def mreq(b, method, params=None, timeout=15, meta=None):
    p = dict(params or {})
    p["_meta"] = meta if meta is not None else modern_meta()
    return b.req(method, p, timeout)


def case_m():
    print("== M: 2026-07-28 client, fake server", flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    b = Bridge(port, env)
    # Game closed: the bridge answers like a 2026-07-28 server.
    r = mreq(b, "server/discover")
    res = (r or {}).get("result", {})
    check("M offline discover: resultType, serverInfo, versions", res.get("resultType") == "complete" and MODERN in res.get("supportedVersions", []) and "io.modelcontextprotocol/serverInfo" in res.get("_meta", {}), r)
    r = mreq(b, "tools/list")
    res = (r or {}).get("result", {})
    st = res.get("tools", [{}])[0]
    check("M offline list: resultType complete, ttlMs 0", res.get("resultType") == "complete" and res.get("ttlMs") == 0, r)
    check("M fallback status tool is annotated read-only", st.get("annotations", {}).get("readOnlyHint") is True, st)
    r = mreq(b, "tools/call", {"name": "status", "arguments": {}})
    check("M offline call: resultType complete + game_not_running", r and r["result"].get("resultType") == "complete" and "game_not_running" in json.dumps(r), r)
    r = mreq(b, "ping")
    check("M ping (removed in 2026-07-28) -> -32601", r and r.get("error", {}).get("code") == -32601, r)
    bad = modern_meta(); del bad["io.modelcontextprotocol/clientCapabilities"]
    r = mreq(b, "tools/list", meta=bad)
    check("M missing clientCapabilities -> -32602", r and r.get("error", {}).get("code") == -32602, r)
    old = modern_meta(); old["io.modelcontextprotocol/protocolVersion"] = "1999-01-01"
    r = mreq(b, "tools/list", meta=old)
    check("M unsupported version -> -32022 with the supported list", r and r.get("error", {}).get("code") == -32022 and MODERN in r["error"].get("data", {}).get("supported", []), r)

    # Subscriptions while closed: acknowledged first, with the subscription id.
    sub = b.start("subscriptions/listen", {"_meta": modern_meta(), "notifications": {"toolsListChanged": True, "promptsListChanged": True}})
    time.sleep(0.5)
    with b.lock: acks = [n for n in b.notes if n.get("method") == "notifications/subscriptions/acknowledged"]
    ok = acks and acks[0]["params"]["_meta"].get("io.modelcontextprotocol/subscriptionId") == sub and acks[0]["params"]["notifications"] == {"toolsListChanged": True, "promptsListChanged": True}
    check("M listen acknowledged first, with subscription id and honored filter", ok, acks)
    srv = FakeServer(port, version=bridge_version())
    got = b.wait_notif("notifications/tools/list_changed", 6)
    time.sleep(0.3)
    with b.lock:
        lc = [n for n in b.notes if n.get("method", "").endswith("list_changed")]
    on_sub = all(n.get("params", {}).get("_meta", {}).get("io.modelcontextprotocol/subscriptionId") == sub for n in lc)
    kinds = sorted(n["method"] for n in lc)
    check("M game appears: tools and prompts list_changed on the subscription only", got and on_sub and kinds == ["notifications/prompts/list_changed", "notifications/tools/list_changed"], lc)
    r = mreq(b, "tools/list")
    tools = {t["name"]: t for t in (r or {}).get("result", {}).get("tools", [])}
    check("M live list keeps the game's annotations", tools.get("echo", {}).get("annotations", {}).get("idempotentHint") is True, tools.get("echo"))
    b.send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": sub}})
    time.sleep(0.3)
    check("M cancelled subscription: no response", b.wait(sub, 0.5) is None)

    # Resource subscription relayed to the game, reopened after a restart, ended by cancel.
    sub2 = b.start("subscriptions/listen", {"_meta": modern_meta(), "notifications": {"resourceSubscriptions": ["gmod://errors", "file:///nope"]}})
    time.sleep(1.5)
    with b.lock:
        ack2 = [n for n in b.notes if n.get("method") == "notifications/subscriptions/acknowledged" and n["params"]["_meta"].get("io.modelcontextprotocol/subscriptionId") == sub2]
        upd = [n for n in b.notes if n.get("method") == "notifications/resources/updated" and n["params"]["_meta"].get("io.modelcontextprotocol/subscriptionId") == sub2]
    check("M resource subscription: only the game's URIs honored", ack2 and ack2[0]["params"]["notifications"].get("resourceSubscriptions") == ["gmod://errors"], ack2)
    check("M resources/updated relayed with the subscription id", len(upd) >= 2 and upd[0]["params"]["uri"] == "gmod://errors", upd[:2])
    srv.stop()
    time.sleep(1)
    srv = FakeServer(port, version=bridge_version())
    with b.lock: n_before = len([n for n in b.notes if n.get("method") == "notifications/resources/updated"])
    time.sleep(4)
    with b.lock: n_after = len([n for n in b.notes if n.get("method") == "notifications/resources/updated"])
    check("M game restarted: the resource subscription is reopened", n_after > n_before and srv.listens >= 1, (n_before, n_after, srv.listens))
    b.send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": sub2}})
    time.sleep(1)
    with b.lock: n_cancel = len([n for n in b.notes if n.get("method") == "notifications/resources/updated"])
    time.sleep(1.5)
    with b.lock: n_later = len([n for n in b.notes if n.get("method") == "notifications/resources/updated"])
    check("M cancelled resource subscription: the game stream is closed, nothing more arrives", n_later == n_cancel and len(srv.disconnects) >= 1, (n_cancel, n_later, srv.disconnects))
    with b.lock: unsolicited = [n for n in b.notes if n.get("method", "").endswith("list_changed") and "_meta" not in n.get("params", {})]
    check("M no list_changed outside a subscription for a 2026-07-28 client", not unsolicited, unsolicited)

    # Cancelling a 2026-07-28 call: the stream is closed, no notification is forwarded.
    with srv.lock: srv.seen.clear()
    rid = b.start("tools/call", {"name": "silent_hang", "arguments": {}, "_meta": modern_meta()})
    time.sleep(0.5)
    b.send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": rid}})
    time.sleep(1.2)
    with srv.lock: fwd = [x[0] for x in srv.seen if x[0].get("method") == "notifications/cancelled"]
    check("M cancel of a 2026-07-28 call closes the stream without forwarding the notification", not fwd and b.wait(rid, 0.3) is None, fwd)
    b.close(); srv.stop()


def case_multi():
    print("== MULTI: 6 bridges sharing one config folder", flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    bs = [Bridge(port, env) for _ in range(6)]
    for i, b in enumerate(bs):
        if i % 2:  # a 2026-07-28 session (lists, then subscribes): told through its subscription
            mreq(b, "tools/list")
            b.start("subscriptions/listen", {"_meta": modern_meta(), "notifications": {"toolsListChanged": True}})
        else:  # a legacy session: told with a plain notification
            b.req("initialize", INIT); b.req("tools/list")
    srv = FakeServer(port, version=bridge_version())
    told = [b.wait_notif("notifications/tools/list_changed", 8) for b in bs]
    check("MULTI every bridge (legacy and 2026-07-28 sessions) is told the game appeared", all(told), told)
    # Concurrent cache writes: every bridge stores the live lists and descriptions at the same time.
    threads = []
    for b in bs:
        for m in ("tools/list", "prompts/list", "resources/list"):
            t = threading.Thread(target=b.req, args=(m, {"_meta": modern_meta()} if bs.index(b) % 2 else None))
            t.start(); threads.append(t)
    for t in threads: t.join(20)
    folder = os.path.join(env["_TEST_CONFIG_DIR"], "gmod-mcp")
    try:
        cache = json.load(open(os.path.join(folder, "bridge-cache.json")))
        ok = "tools/list|legacy" in cache and "tools/list|modern" in cache
    except Exception as e:
        cache, ok = str(e), False
    check("MULTI shared cache valid JSON with the entries of both eras", ok, sorted(cache) if isinstance(cache, dict) else cache)
    leftovers = [f for f in os.listdir(folder) if f.endswith(".tmp")]
    check("MULTI no temporary file left behind", not leftovers, leftovers)
    for b in bs: b.close()
    srv.stop()


def alive(pid):
    if os.name == "nt":
        import ctypes
        k = ctypes.windll.kernel32
        h = k.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not h: return False
        code = ctypes.c_ulong()
        k.GetExitCodeProcess(h, ctypes.byref(code)); k.CloseHandle(h)
        return code.value == 259  # STILL_ACTIVE
    try:
        os.kill(pid, 0); return True
    except OSError:
        return False


# The launcher lives half a second, like any real client that started the bridge (not microseconds).
LAUNCHER = """import subprocess, sys, time
p = subprocess.Popen(sys.argv[1:], stdin=sys.stdin, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
print(p.pid, flush=True)
time.sleep(0.5)
"""


def orphan_run(extra):
    env = isolated_config(with_token=False)
    l = subprocess.Popen([sys.executable, "-c", LAUNCHER, BRIDGE, "--port", str(free_port())] + extra,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
    pid = int(l.stdout.readline())
    l.wait(5)  # the launcher is gone; this script still holds the bridge's stdin: no end-of-file
    end = time.time() + 5
    while time.time() < end and alive(pid): time.sleep(0.2)
    still = alive(pid)
    if still and os.name == "nt": subprocess.run(["taskkill", "/F", "/PID", str(pid)], capture_output=True)
    elif still: os.kill(pid, 9)
    l.stdin.close()
    return still


def case_orphan():
    print("== ORPHAN: the process that started the bridge dies", flush=True)
    check("ORPHAN bridge exits within 5 s of its parent dying (pipe still open)", not orphan_run([]))
    check("ORPHAN with --no-parent-watch it stays (control)", orphan_run(["--no-parent-watch"]))


def case_fuzz():
    print("== FUZZ: 400 random messages", flush=True)
    rnd = random.Random(1234)
    port, env = free_port(), isolated_config(with_token=True)
    srv = FakeServer(port, version=bridge_version())
    b = Bridge(port, env)
    methods = ["initialize", "server/discover", "tools/list", "tools/call", "prompts/get", "resources/read",
               "subscriptions/listen", "notifications/cancelled", "ping", "completion/complete", "nope", "", None, 7]
    def junk(depth=0):
        k = rnd.randrange(8 if depth < 3 else 5)
        if k == 0: return None
        if k == 1: return rnd.random() < 0.5
        if k == 2: return rnd.randint(-2**63, 2**63)
        if k == 3: return rnd.random() * 1e308
        if k == 4: return "x" * rnd.randrange(50)
        if k == 5: return [junk(depth + 1) for _ in range(rnd.randrange(4))]
        if k == 6:
            keys = ["_meta", "name", "arguments", "requestId", "notifications", "io.modelcontextprotocol/protocolVersion", "a"]
            return {rnd.choice(keys): junk(depth + 1) for _ in range(rnd.randrange(4))}
        return {"_meta": {"io.modelcontextprotocol/protocolVersion": rnd.choice([MODERN, "2025-06-18", 5, None]),
                          "io.modelcontextprotocol/clientCapabilities": junk(depth + 1)}}
    for i in range(400):
        r = rnd.random()
        if r < 0.1:
            b.p.stdin.write(bytes(rnd.randrange(256) for _ in range(rnd.randrange(1, 60))).replace(b"\n", b" ") + b"\n")
            b.p.stdin.flush()
            continue
        m = {"jsonrpc": rnd.choice(["2.0", "1.0", None])}
        if rnd.random() < 0.8: m["method"] = rnd.choice(methods)
        if rnd.random() < 0.7: m["id"] = rnd.choice([i, "s%d" % i, None, 1.5, [1], {"a": 1}])
        if rnd.random() < 0.8: m["params"] = junk()
        b.raw(json.dumps(m))
    time.sleep(2)
    r = b.req("ping", timeout=10)
    check("FUZZ bridge alive and answering after 400 random messages", r is not None and b.p.poll() is None, r)
    r = b.req("tools/call", {"name": "echo", "arguments": {"ok": 1}}, timeout=10)
    check("FUZZ still relays to the game", r and r.get("result", {}).get("structuredContent", {}).get("args", {}).get("ok") == 1, r)
    with b.lock: bad = [m for m in b.order if not isinstance(m, dict) or m.get("jsonrpc") != "2.0"]
    check("FUZZ every line written to stdout is a JSON-RPC 2.0 message", not bad, bad[:2])
    b.close(); srv.stop()


def case_session():
    print("== SESSION: the bridge's own tools (no game launched)", flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    b = Bridge(port, env)
    r = b.req("tools/list")
    names = [t["name"] for t in (r or {}).get("result", {}).get("tools", [])]
    check("SESSION offline list has instances_launch, instances_close, instance_select", all(n in names for n in ("instances_launch", "instances_close", "instance_select")), names[-4:])
    srv = FakeServer(port, version=bridge_version())
    b.wait_notif("notifications/tools/list_changed", 6)
    r = b.req("tools/list")
    names = [t["name"] for t in (r or {}).get("result", {}).get("tools", [])]
    check("SESSION live list = game tools + bridge tools", "echo" in names and "instances_launch" in names, names)
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    check("SESSION no default: nothing injected", r and "instance" not in r["result"]["structuredContent"]["args"], r)
    r = b.req("tools/call", {"name": "instance_select", "arguments": {"instance": "client-42"}})
    check("SESSION instance_select answers", r and r["result"]["structuredContent"].get("default_instance") == "client-42", r)
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    check("SESSION default injected into calls without instance", r and r["result"]["structuredContent"]["args"].get("instance") == "client-42", r)
    r = b.req("tools/call", {"name": "echo", "arguments": {}, "_meta": modern_meta()})
    h = (r or {}).get("result", {}).get("structuredContent", {})
    check("SESSION 2026-07-28: injected value mirrored in Mcp-Param-Instance", h.get("args", {}).get("instance") == "client-42" and h.get("headers", {}).get("mcp-param-instance") == "client-42", h)
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-7"}})
    check("SESSION an explicit instance wins over the default", r and r["result"]["structuredContent"]["args"].get("instance") == "client-7", r)
    r = b.req("tools/call", {"name": "instance_select", "arguments": {"instance": None}})
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    check("SESSION null clears the default", r and "instance" not in r["result"]["structuredContent"]["args"], r)
    # Issue #3 (live fuzz): instance_select {instance: "nosuch"} was accepted silently and every later call failed. When the
    # directory answers, an id it does not list is refused (unknown_instance) and the default stays as it was; a listed
    # id is accepted; when the directory cannot be read the id is accepted with a warning.
    srv.instances_answer = lambda: {"instances": [{"id": "client-1", "state": "running", "mode": "client"}]}
    r = b.req("tools/call", {"name": "instance_select", "arguments": {"instance": "nosuch"}})
    res = (r or {}).get("result", {})
    check("SESSION instance_select with an unknown id -> unknown_instance, listing the known ones",
          res.get("isError") and res["structuredContent"]["error"]["code"] == "unknown_instance" and "client-1" in json.dumps(res["structuredContent"]), r)
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    check("SESSION a refused instance_select leaves no default", r and "instance" not in r["result"]["structuredContent"]["args"], r)
    r = b.req("tools/call", {"name": "instance_select", "arguments": {"instance": "client-1"}})
    check("SESSION instance_select with a listed id is accepted", r and not r["result"].get("isError") and r["result"]["structuredContent"].get("default_instance") == "client-1", r)
    b.req("tools/call", {"name": "instance_select", "arguments": {"instance": None}})
    srv.instances_answer = None
    r = b.req("tools/call", {"name": "instance_select", "arguments": {"instance": "client-9"}})
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("SESSION instance_select when the directory cannot be read: accepted, with a warning", sc.get("default_instance") == "client-9" and "not checked" in sc.get("warning", ""), r)
    b.req("tools/call", {"name": "instance_select", "arguments": {"instance": None}})
    r = b.req("tools/call", {"name": "instances_close", "arguments": {"instances": ["client-1234"]}})
    check("SESSION instances_close refuses an instance this session did not start", r and r["result"].get("isError") and "client-1234" in json.dumps(r["result"]["structuredContent"].get("refused")), r)
    r = b.req("tools/call", {"name": "instances_close", "arguments": {}})
    check("SESSION instances_close without targets -> invalid_params", r and "invalid_params" in json.dumps(r), r)
    r = b.req("tools/call", {"name": "instances_launch", "arguments": {"game_dir": "C:/definitely/not/here"}})
    check("SESSION instances_launch with a wrong game_dir -> game_not_found, nothing started", r and "game_not_found" in json.dumps(r) or "unsupported" in json.dumps(r), r)
    b.close(); srv.stop()


def case_orphans():
    """instances_launch with a stand-in game in which gmod-mcp never loads (RETEX 2026-11-13: such clients could only
    be killed by hand): the timeout lists their pids, instances_close closes them by pid and by owner label."""
    print("== ORPHANS: clients that never answer, closed by pid and by owner", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("ORPHANS stand-in game built next to the bridge", False, fake)
        return
    import shutil
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    port, env = free_port(), isolated_config(with_token=True)
    b = Bridge(port, env)
    r = b.req("tools/call", {"name": "instances_launch", "arguments": {"count": 3, "owner": "fork-a", "timeout_s": 10, "game_dir": game}}, 40)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    pids = sc.get("silent_pids", [])
    check("ORPHANS timeout names the silent clients' pids", r and r["result"].get("isError") and len(pids) == 3 and all(alive(p) for p in pids), sc)
    check("ORPHANS timeout says which clients answered (none here)", sc.get("answered") == [], sc)
    # instances_list while no game answers (SW2: it said "not reachable"; SB1: the silent clients were invisible).
    r = b.req("tools/call", {"name": "instances_list", "arguments": {}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    silent = sc.get("launched_not_answering", [])
    check("ORPHANS instances_list without a game: no error, no instance, a clear note",
          r and not r["result"].get("isError") and sc.get("instances") == [] and "no game instance" in sc.get("note", ""), sc)
    check("ORPHANS instances_list lists the launched clients that never answered, with their owner",
          sorted(x.get("pid") for x in silent) == sorted(pids) and all(x.get("owner") == "fork-a" for x in silent), silent)
    r = b.req("tools/call", {"name": "instances_list", "arguments": {"owner": "fork-b"}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("ORPHANS instances_list {owner} filters by owner", r and not sc.get("launched_not_answering"), sc)
    r = b.req("tools/call", {"name": "instances_close", "arguments": {"pids": [pids[0] if pids else 0, 4]}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("ORPHANS close by pid: closed, and a pid this session did not start is refused",
          [c.get("pid") for c in sc.get("closed", [])] == pids[:1] and sc.get("refused") == [4], sc)
    time.sleep(1)
    check("ORPHANS the closed one is gone, the others still run", pids and not alive(pids[0]) and all(alive(p) for p in pids[1:]), [alive(p) for p in pids])
    r = b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "nobody"}}, 20)
    check("ORPHANS an unknown owner closes nothing", r and r["result"].get("isError") and not r["result"]["structuredContent"].get("closed"), r)
    r = b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "fork-a"}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("ORPHANS close by owner closes the rest, labelled", sorted(c.get("pid") for c in sc.get("closed", [])) == sorted(pids[1:]) and all(c.get("owner") == "fork-a" for c in sc.get("closed", [])), sc)
    time.sleep(1)
    check("ORPHANS no stand-in left running", not any(alive(p) for p in pids), [p for p in pids if alive(p)])
    r = b.req("tools/call", {"name": "instances_list", "arguments": {}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("ORPHANS closed clients no longer listed", r and not sc.get("launched_not_answering"), sc)
    b.close()
    shutil.rmtree(game, ignore_errors=True)


def case_win64_layout():
    """Issue #4: the current x86-64 install has bin/win64/gmod.exe and no gmod_win64.exe (its root gmod.exe is 32-bit).
    instances_launch must find the game there, start it with the game folder as working directory, and say which two
    paths it looked for when there is none."""
    print("== WIN64_LAYOUT: instances_launch finds bin/win64/gmod.exe (Issue #4)", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("WIN64_LAYOUT stand-in game built next to the bridge", False, fake)
        return
    import shutil
    work = tempfile.mkdtemp(prefix="gmcp-layout-")

    def pe32(path):  # just a PE header saying "32-bit x86": the game's root gmod.exe
        b = bytearray(0x100)
        b[0:2] = b"MZ"
        b[0x3C] = 0x80
        b[0x80:0x84] = b"PE\0\0"
        b[0x84], b[0x85] = 0x4C, 0x01
        with open(path, "wb") as f: f.write(bytes(b))

    game = os.path.join(work, "cur game")
    os.makedirs(os.path.join(game, "bin", "win64"))
    os.makedirs(os.path.join(game, "garrysmod"))
    pe32(os.path.join(game, "gmod.exe"))
    shutil.copy(fake, os.path.join(game, "bin", "win64", "gmod.exe"))
    only32 = os.path.join(work, "only32")
    os.makedirs(os.path.join(only32, "garrysmod"))
    pe32(os.path.join(only32, "gmod.exe"))
    argv_file, cwd_file = os.path.join(work, "argv.txt"), os.path.join(work, "cwd.txt")
    port, env = free_port(), isolated_config(with_token=True)
    env["GMCP_FAKE_ARGV"] = argv_file
    env["GMCP_FAKE_CWD"] = cwd_file
    b = Bridge(port, env)

    def launch(game_dir, timeout=40):
        r = b.req("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "owner": "lay", "timeout_s": 10, "game_dir": game_dir}}, timeout)
        return (r or {}).get("result", {})

    res = launch(only32)
    sc = res.get("structuredContent", {})
    msg = json.dumps(sc)
    check("WIN64_LAYOUT a folder with only the 32-bit gmod.exe is refused, naming both paths",
          res.get("isError") and "game_not_found" in msg and "gmod_win64.exe" in msg and "win64" in msg and "gmod.exe" in msg and not os.path.exists(argv_file), sc)
    res = launch(game)
    sc = res.get("structuredContent", {})
    pids = sc.get("silent_pids", [])
    check("WIN64_LAYOUT bin/win64/gmod.exe is found and started (no gmod_win64.exe at the root)", len(pids) == 1 and all(alive(p) for p in pids) and os.path.exists(argv_file), sc)
    line = open(argv_file, encoding="utf-8", errors="replace").read() if os.path.exists(argv_file) else ""
    exe_in_line = line.lower().replace("/", "\\").lstrip().startswith('"' + os.path.join(game, "bin", "win64", "gmod.exe").lower().replace("/", "\\") + '"')
    check("WIN64_LAYOUT the started file is bin/win64/gmod.exe of the game folder", exe_in_line, line)
    cwd = open(cwd_file, encoding="utf-8", errors="replace").read().strip() if os.path.exists(cwd_file) else ""
    check("WIN64_LAYOUT the game starts with the game folder as working directory", cwd != "" and os.path.normcase(os.path.realpath(cwd)) == os.path.normcase(os.path.realpath(game)), cwd)
    b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "lay"}}, 20)
    time.sleep(1)
    check("WIN64_LAYOUT stand-in closed", not any(alive(p) for p in pids), pids)
    # game_dir may also be the garrysmod folder inside the game folder (what the module reports).
    for f in (argv_file, cwd_file):
        if os.path.exists(f): os.remove(f)
    res = launch(os.path.join(game, "garrysmod"))
    sc = res.get("structuredContent", {})
    pids = sc.get("silent_pids", [])
    check("WIN64_LAYOUT game_dir = <game>/garrysmod works with the new layout too", len(pids) == 1 and os.path.exists(argv_file), sc)
    b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "lay"}}, 20)
    b.close()
    shutil.rmtree(work, ignore_errors=True)


def case_lua_mount():
    """instances_launch {lua_mount} (B1): the client starts with -mcp_lua_mount "<folder>", a path with spaces stays one
    argument; a folder without lua/, a relative path or a quote is refused before anything starts."""
    print("== LUA_MOUNT: instances_launch passes the mounted folder to the client", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("LUA_MOUNT stand-in game built next to the bridge", False, fake)
        return
    import shutil
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    work = tempfile.mkdtemp(prefix="gmcp-mount-")
    wt = os.path.join(work, "my addon wt")
    os.makedirs(os.path.join(wt, "lua", "autorun"))
    os.makedirs(os.path.join(work, "nolua"))
    wt_u = os.path.join(work, "ov A \u00e9 \u0436\u4e2d")  # accent, Cyrillic and CJK: not in any single ANSI code page
    os.makedirs(os.path.join(wt_u, "lua"))
    argv_file = os.path.join(work, "argv.txt")
    port, env = free_port(), isolated_config(with_token=True)
    env["GMCP_FAKE_ARGV"] = argv_file
    b = Bridge(port, env)

    def launch(mount_dir, timeout=40):
        r = b.req("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "owner": "ov", "timeout_s": 10, "game_dir": game, "lua_mount": mount_dir}}, timeout)
        return (r or {}).get("result", {})

    for bad, word in ((os.path.join(work, "nolua"), "lua"), ("relative/dir", "absolute"), (wt + '"', "character"), (os.path.join(work, "missing"), "not found")):
        res = launch(bad)
        sc = res.get("structuredContent", {})
        check("LUA_MOUNT refused before starting anything: " + word, res.get("isError") and word in json.dumps(sc) and not sc.get("silent_pids") and not os.path.exists(argv_file), sc)
    res = launch(os.path.join(wt, "lua"))
    sc = res.get("structuredContent", {})
    pids = sc.get("silent_pids", [])
    line = open(argv_file, encoding="utf-8", errors="replace").read() if os.path.exists(argv_file) else ""
    check("LUA_MOUNT the client got -mcp_lua_mount with the addon root, quoted (spaces kept)", ('-mcp_lua_mount "%s"' % wt) in line, line)
    check("LUA_MOUNT the timeout answer names the mounted folder", sc.get("lua_mount") == wt, sc)
    check("LAUNCH_VIDEO the client got -dxlevel 95 (the engine then neither reads nor writes the user's video settings)", " -dxlevel 95" in line and " -w 640 -h 360" in line, line)
    check("TEST_CLIENT the client got -mcp_test_client (the module then restores the archived convars before a clean quit)", " -mcp_test_client " in line, line)
    b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "ov"}}, 20)
    time.sleep(1)
    check("LUA_MOUNT stand-in closed", not any(alive(p) for p in pids), pids)
    # A non-ASCII folder: the game's file system lists it but loads none of its files (seen live 2026-11-14), so it is
    # refused before anything starts, with the way out (an ASCII junction).
    os.remove(argv_file)
    res = launch(wt_u)
    sc = res.get("structuredContent", {})
    pids = sc.get("silent_pids", [])
    check("LUA_MOUNT non-ASCII folder refused before launching, with the way out",
          res.get("isError") and "ASCII" in json.dumps(sc) and "mklink" in json.dumps(sc) and not os.path.exists(argv_file), sc)
    # Issue #9 (chaos testing 2026-11-20): a UNC share, an extended-length path and a root passing MAX_PATH were accepted and
    # reported active while no file loaded. Refused before anything starts, with the reason.
    for bad, word in ((r"\\localhost" + "\\" + wt.replace(":", "$", 1), "UNC"), (r"\\?" + "\\" + wt, "extended-length"), ("D:\\" + "a" * 250, "too long")):
        if os.path.exists(argv_file): os.remove(argv_file)
        res = launch(bad)
        sc = res.get("structuredContent", {})
        check("LUA_MOUNT Issue #9 refused before launching: " + word, res.get("isError") and word in json.dumps(sc) and not os.path.exists(argv_file), sc)
    # Issue #9 (chaos testing 2026-11-20, F3): a folder with lua/includes/init.lua replaced the game's base Lua and the client hung
    # in its load. Refused before anything starts unless allow_shadow is passed (then the module is told not to refuse it either).
    base_lua = os.path.join(game, "garrysmod", "lua", "includes")
    os.makedirs(base_lua)
    open(os.path.join(base_lua, "init.lua"), "w").write("return 1\n")
    shadow = os.path.join(work, "shadowing")
    os.makedirs(os.path.join(shadow, "lua", "includes"))
    open(os.path.join(shadow, "lua", "includes", "init.lua"), "w").write("return 2\n")
    if os.path.exists(argv_file): os.remove(argv_file)
    res = launch(shadow)
    sc = res.get("structuredContent", {})
    check("LUA_MOUNT Issue #9 a folder shadowing the base Lua is refused before launching, files listed",
          res.get("isError") and "shadows_base_lua" in json.dumps(sc) and "includes/init.lua" in json.dumps(sc) and "allow_shadow" in json.dumps(sc) and not os.path.exists(argv_file), sc)
    r = b.req("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "owner": "ov", "timeout_s": 10, "game_dir": game, "lua_mount": shadow, "allow_shadow": True}}, 40)
    sc = ((r or {}).get("result", {})).get("structuredContent", {})
    line = open(argv_file, encoding="utf-8", errors="replace").read() if os.path.exists(argv_file) else ""
    check("LUA_MOUNT Issue #9 allow_shadow launches it, and the client is told (-mcp_lua_mount_allow_shadow)",
          ('-mcp_lua_mount "%s"' % shadow) in line and " -mcp_lua_mount_allow_shadow" in line, line or sc)
    b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "ov"}}, 20)
    b.close()
    shutil.rmtree(game, ignore_errors=True)
    shutil.rmtree(work, ignore_errors=True)


def case_lua_mount_verify():
    """instances_launch {lua_mount} (B2): the launch result says what each client's engine really has, from the game's
    own lua_mount answer. A mount that is not active (folder missing from the answer, error, base Lua missing) is a
    top-level warning naming the instances and isError, never a silent success."""
    print("== LUA_MOUNT_VERIFY: the launch reports the mount the engine has, not the one requested", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("LUA_MOUNT_VERIFY stand-in game built next to the bridge", False, fake)
        return
    import shutil
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    work = tempfile.mkdtemp(prefix="gmcp-mount-")
    wt = os.path.join(work, "ov A wt")
    os.makedirs(os.path.join(wt, "lua"))
    pid_file = os.path.join(work, "pid.txt")
    port, env = free_port(), isolated_config(with_token=True)
    env["GMCP_FAKE_PID"] = pid_file
    srv = FakeServer(port, version=bridge_version())
    srv.pid_file = pid_file
    b = Bridge(port, env)
    answers = {}
    srv.lua_mount_answer = lambda a: answers["now"](a)

    def launch(mount):
        if os.path.exists(pid_file): os.remove(pid_file)
        args = {"count": 1, "owner": "ovv", "timeout_s": 20, "game_dir": game}
        if mount: args["lua_mount"] = mount
        r = b.req("tools/call", {"name": "instances_launch", "arguments": args}, 60)
        res = (r or {}).get("result", {})
        b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "ovv"}}, 20)
        return res, res.get("structuredContent", {})

    # 1. the engine has the folder: active, no warning.
    answers["now"] = lambda a: {"lua_mount": wt.replace("\\", "/"), "base_lua_mounted": True}
    res, sc = launch(wt)
    inst = (sc.get("instances") or [{}])[0]
    check("LUA_MOUNT_VERIFY the launch asked the game with lua_mount and no path", srv.lua_mount_calls and "path" not in srv.lua_mount_calls[-1] and srv.lua_mount_calls[-1].get("instance") == inst.get("instance"), srv.lua_mount_calls)
    m = inst.get("lua_mount") or {}
    check("LUA_MOUNT_VERIFY active only because the game says so (requested, active, base_lua_mounted)",
          not res.get("isError") and m.get("active") is True and m.get("requested") == wt and m.get("base_lua_mounted") is True and "warning" not in sc, sc)
    # 2. the game answers without the folder (module ignored it): clear warning, isError.
    answers["now"] = lambda a: {"lua_mount": None, "base_lua_mounted": True}
    res, sc = launch(wt)
    inst = (sc.get("instances") or [{}])[0]
    m = inst.get("lua_mount") or {}
    check("LUA_MOUNT_VERIFY the game has no mount: not active, isError, warning names the instance",
          res.get("isError") and m.get("active") is False and m.get("requested") == wt and inst.get("instance") in sc.get("warning", "") and "NOT" in sc.get("warning", ""), sc)
    # Issue #3: the fix named in the warning is also data.
    check("LUA_MOUNT_VERIFY (issue 3) not active: next_call is lua_mount {path, instance} for the client that lacks it",
          sc.get("next_call") == {"tool": "lua_mount", "arguments": {"path": wt, "instance": inst.get("instance")}}
          and json_equal(res["content"][0]["text"], sc), sc.get("next_call"))
    # 3. another folder mounted: not active.
    answers["now"] = lambda a: {"lua_mount": "D:\\other", "base_lua_mounted": True}
    res, sc = launch(wt)
    m = ((sc.get("instances") or [{}])[0]).get("lua_mount") or {}
    check("LUA_MOUNT_VERIFY a different folder mounted: not active", res.get("isError") and m.get("active") is False, sc)
    # 4. the game errors.
    answers["now"] = lambda a: {"error": {"code": "unsupported_platform", "message": "nope"}}
    res, sc = launch(wt)
    m = ((sc.get("instances") or [{}])[0]).get("lua_mount") or {}
    check("LUA_MOUNT_VERIFY the game answers an error: not active, the error is reported",
          res.get("isError") and m.get("active") is False and "nope" in json.dumps(m.get("error")), sc)
    # 5. folder mounted but the base Lua is missing: unusable client, said clearly.
    answers["now"] = lambda a: {"lua_mount": wt, "base_lua_mounted": False}
    res, sc = launch(wt)
    m = ((sc.get("instances") or [{}])[0]).get("lua_mount") or {}
    check("LUA_MOUNT_VERIFY base Lua missing: isError and warning", res.get("isError") and m.get("base_lua_mounted") is False and "base" in sc.get("warning", "").lower(), sc)
    check("LUA_MOUNT_VERIFY (issue 3) base Lua missing: next_call removes the mount (path null) from that client",
          sc.get("next_call") == {"tool": "lua_mount", "arguments": {"path": None, "instance": ((sc.get("instances") or [{}])[0]).get("instance")}}, sc.get("next_call"))
    # Issue #9 (chaos testing 2026-11-20): the engine lists the folder but its file system serves none of the files (a path it
    # cannot read): the mount is not effective, whatever the module's bookkeeping says.
    answers["now"] = lambda a: {"lua_mount": wt, "base_lua_mounted": True, "engine_serves_folder": False, "engine_serves": {"server": False}}
    res, sc = launch(wt)
    inst = (sc.get("instances") or [{}])[0]
    m = inst.get("lua_mount") or {}
    check("LUA_MOUNT_VERIFY Issue #9 engine_serves_folder false: not active, mount_not_effective, isError, warning",
          res.get("isError") and m.get("active") is False and m.get("error_code") == "mount_not_effective" and "mount_not_effective" in m.get("error", "")
          and m.get("engine_serves_folder") is False and inst.get("instance") in sc.get("warning", "") and "NOT" in sc.get("warning", ""), sc)
    answers["now"] = lambda a: {"lua_mount": wt, "base_lua_mounted": True, "folder_missing": True}
    res, sc = launch(wt)
    m = ((sc.get("instances") or [{}])[0]).get("lua_mount") or {}
    check("LUA_MOUNT_VERIFY Issue #9 folder_missing: not active, mount_folder_missing, isError",
          res.get("isError") and m.get("active") is False and m.get("error_code") == "mount_folder_missing" and "NOT" in sc.get("warning", ""), sc)
    for served in (True, None):
        answers["now"] = lambda a, served=served: {"lua_mount": wt, "base_lua_mounted": True, "engine_serves_folder": served}
        res, sc = launch(wt)
        m = ((sc.get("instances") or [{}])[0]).get("lua_mount") or {}
        check("LUA_MOUNT_VERIFY Issue #9 engine_serves_folder %s: still active" % served, not res.get("isError") and m.get("active") is True and "warning" not in sc, sc)
    # 6. no mount requested: the game is not asked.
    n = len(srv.lua_mount_calls)
    answers["now"] = lambda a: {"lua_mount": None, "base_lua_mounted": True}
    res, sc = launch(None)
    check("LUA_MOUNT_VERIFY no lua_mount requested: no check, no warning", not res.get("isError") and len(srv.lua_mount_calls) == n and "warning" not in sc, sc)
    b.close(); srv.stop()
    shutil.rmtree(game, ignore_errors=True)
    shutil.rmtree(work, ignore_errors=True)


def case_launch_options():
    """Issue #10: instances_launch {fps_max, fps_max_nofocus, commands, launch_args}. The stand-in game records its command
    line, the fake game server records the console_exec and map_load calls. Bad options are refused before anything starts."""
    print("== LAUNCH_OPTIONS: instances_launch passes fps_max, extra options and startup commands (Issue #10)", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("LAUNCH_OPTIONS stand-in game built next to the bridge", False, fake)
        return
    import shutil
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    work = tempfile.mkdtemp(prefix="gmcp-opts-")
    pid_file, argv_file = os.path.join(work, "pid.txt"), os.path.join(work, "argv.txt")
    port, env = free_port(), isolated_config(with_token=True)
    env.update(GMCP_FAKE_PID=pid_file, GMCP_FAKE_ARGV=argv_file, GMOD_MCP_FP7137_WORKAROUND="0")  # no 15 s settle delay before the map
    srv = FakeServer(port, version=bridge_version())
    srv.pid_file = pid_file
    srv.map_hold = {"*": 0.1}
    srv.exec_answer = lambda a: {"cmd": a.get("cmd"), "realm": "menu", "via": "menu"}
    b = Bridge(port, env)

    def launch(extra, timeout=60):
        for f in (pid_file, argv_file):
            if os.path.exists(f): os.remove(f)
        args = {"count": 1, "owner": "opts", "timeout_s": 20, "game_dir": game, "verbose": True}  # Issue #58: fps_note
        args.update(extra)
        r = b.req("tools/call", {"name": "instances_launch", "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        line = open(argv_file, encoding="utf-8", errors="replace").read() if os.path.exists(argv_file) else ""
        b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "opts"}}, 20)
        return res, res.get("structuredContent", {}), line

    # 1. no option: the preset's frame cap, nothing else added, the game is not asked for anything.
    res, sc, line = launch({})
    check("LAUNCH_OPTIONS default: +fps_max 20 +fps_max_nofocus 20, no restore list, no command", " +fps_max 20 +fps_max_nofocus 20" in line and "-mcp_restore_convars" not in line and not srv.exec_calls and sc.get("fps_max") == 20, (line, sc))
    # 2. fps_max alone: the unfocused cap follows it; the result says what the clients run at.
    res, sc, line = launch({"preset": "normal", "fps_max": 120})
    check("LAUNCH_OPTIONS fps_max 120 overrides the preset, fps_max_nofocus follows", " +fps_max 120 +fps_max_nofocus 120" in line and "+fps_max 30" not in line and sc.get("fps_max") == 120 and sc.get("fps_max_nofocus") == 120, (line, sc))
    check("LAUNCH_OPTIONS the fps_note names the value", "120" in sc.get("fps_note", ""), sc.get("fps_note"))
    # 3. both, 0 = no cap.
    res, sc, line = launch({"fps_max": 300, "fps_max_nofocus": 0})
    check("LAUNCH_OPTIONS fps_max 300 and fps_max_nofocus 0 (no cap when unfocused)", " +fps_max 300 +fps_max_nofocus 0" in line and sc.get("fps_max") == 300 and sc.get("fps_max_nofocus") == 0, (line, sc))
    res, sc, line = launch({"fps_max": 0})
    check("LAUNCH_OPTIONS fps_max 0 = no cap, reported as such", " +fps_max 0 +fps_max_nofocus 0" in line and sc.get("fps_max") == 0 and "no cap" in sc.get("fps_note", "").lower(), (line, sc))
    # 4. launch_args and commands: argv, restore list, commands in order, before the map.
    srv.exec_calls.clear(); srv.order.clear()
    res, sc, line = launch({"launch_args": ["-noborder", "+cl_showfps", "1"], "commands": ["fps_max 240", "toggle snd_mute_losefocus; echo hi"], "map": "gm_construct"}, 90)
    check("LAUNCH_OPTIONS launch_args come after the fixed options, one token each", " -dxlevel 95 -noborder +cl_showfps 1" in line.replace(" -nosound", ""), line)
    check("LAUNCH_OPTIONS the convars the options may change are listed for the module (-mcp_restore_convars)", " -mcp_restore_convars fps_max,snd_mute_losefocus,echo,cl_showfps" in line + " ", line)
    inst = (sc.get("instances") or [{}])[0]
    check("LAUNCH_OPTIONS the commands ran on the client, one statement each, in order", [c.get("cmd") for c in srv.exec_calls] == ["fps_max 240", "toggle snd_mute_losefocus", "echo hi"] and all(c.get("instance") == inst.get("instance") for c in srv.exec_calls), srv.exec_calls)
    check("LAUNCH_OPTIONS the commands ran before the map load", [o[0] for o in srv.order] == ["console_exec"] * 3 + ["map_load"], srv.order)
    check("LAUNCH_OPTIONS the result lists the commands and the arguments", [c.get("cmd") for c in inst.get("commands", [])] == ["fps_max 240", "toggle snd_mute_losefocus", "echo hi"] and all(c.get("ok") for c in inst.get("commands", [])) and sc.get("launch_args") == ["-noborder", "+cl_showfps", "1"] and not res.get("isError"), sc)
    # 5. a command the game rejects: reported on the instance, the others still run, isError.
    srv.exec_calls.clear()
    srv.exec_answer = lambda a: {"error": {"code": "not_found", "message": "unknown"}} if a.get("cmd") == "nope 1" else {"cmd": a.get("cmd"), "realm": "menu"}
    res, sc, line = launch({"commands": ["nope 1", "echo after"]})
    inst = (sc.get("instances") or [{}])[0]
    cmds = inst.get("commands", [])
    check("LAUNCH_OPTIONS a failed command is reported, the next one still runs, isError", res.get("isError") and len(cmds) == 2 and cmds[0].get("ok") is False and "unknown" in json.dumps(cmds[0]) and cmds[1].get("ok") is True and len(srv.exec_calls) == 2, sc)
    srv.exec_answer = lambda a: {"cmd": a.get("cmd"), "realm": "menu"}
    # 6. refused before anything starts: invalid_params naming the option.
    bad = [({"fps_max": 5}, "fps_max"), ({"fps_max_nofocus": 5000}, "fps_max_nofocus"), ({"fps_max": "fast"}, "fps_max"),
           ({"commands": ["quit"]}, 'quit'), ({"commands": ["echo ok", "connect 8.8.8.8"]}, 'connect'), ({"commands": ["map gm_flatgrass"]}, "map option"),
           ({"launch_args": ["-multirun"]}, "-multirun"), ({"launch_args": ["-mcpport", "1"]}, "-mcpport"), ({"launch_args": ["-w", "1920"]}, '-w'),
           ({"launch_args": ["-dxlevel", "81"]}, "-dxlevel"), ({"launch_args": ["+connect", "1.2.3.4"]}, "+connect"), ({"launch_args": ["+map", "gm_x"]}, "map option"),
           ({"launch_args": ["-mcp_test_client"]}, "-mcp_test_client"), ({"launch_args": ["-windowed"]}, "-windowed"), ({"launch_args": ["-a b"]}, "launch_args"),
           ({"launch_args": ["-condebug"]}, "-condebug")]
    for extra, word in bad:
        res, sc, line = launch(extra)
        err = sc.get("error", {})
        check("LAUNCH_OPTIONS refused before starting anything: %s" % json.dumps(extra), res.get("isError") and (err.get("code") == "invalid_params" or "invalid" in json.dumps(res).lower()) and word in json.dumps(sc) and not line, sc)
    check("LAUNCH_OPTIONS the refused launches never reached the game", not srv.exec_calls[2:], srv.exec_calls)
    # 7. the tool description says where the options are listed.
    r = b.req("tools/list", {})
    tool = next((t for t in (r or {}).get("result", {}).get("tools", []) if t["name"] == "instances_launch"), {})
    d = tool.get("description", "")
    props = tool.get("inputSchema", {}).get("properties", {})
    check("LAUNCH_OPTIONS the schema offers fps_max, fps_max_nofocus, commands, launch_args", all(k in props for k in ("fps_max", "fps_max_nofocus", "commands", "launch_args")), list(props))
    check("LAUNCH_OPTIONS the description points at the option and command lists", "developer.valvesoftware.com/wiki/Command_line_options" in d and "concommand_list" in d and "api_search" in d, d[-600:])
    b.close(); srv.stop()
    shutil.rmtree(game, ignore_errors=True)
    shutil.rmtree(work, ignore_errors=True)


def case_early_lua():
    """Issue #20: instances_launch {early_lua}: Lua that runs in the client and server realms before any addon's file. The data/
    isolation that came with it was removed (it replaced the game's file.* functions for the whole life of the client). The stand-in
    game records its command line. Checks the option, the command line, the early Lua file, the cleanup of its temporary folder, that
    the removed options are refused and gone from the tool list, and the removal of early folders of clients that are gone."""
    print("== EARLY_LUA: Lua before the addons, no data/ isolation (Issue #20)", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("EARLY_LUA stand-in game built next to the bridge", False, fake)
        return
    import shutil, re as _re
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    data = os.path.join(game, "garrysmod", "data")
    os.makedirs(data)
    work = tempfile.mkdtemp(prefix="gmcp-early-")
    tmp = os.path.join(work, "tmp")  # the bridge's temporary folder: the early folders go to <tmp>/gmod-mcp-early
    os.makedirs(tmp)
    early_base = os.path.join(tmp, "gmod-mcp-early")
    pid_file, argv_file = os.path.join(work, "pid.txt"), os.path.join(work, "argv.txt")
    port, env = free_port(), isolated_config(with_token=True)
    env.update(GMCP_FAKE_PID=pid_file, GMCP_FAKE_ARGV=argv_file, GMOD_MCP_FP7137_WORKAROUND="0", TMP=tmp, TEMP=tmp)
    srv = FakeServer(port, version=bridge_version())
    srv.pid_file = pid_file
    b = Bridge(port, env)

    def launch(extra, close=True, timeout=60):
        for f in (pid_file, argv_file):
            if os.path.exists(f): os.remove(f)
        args = {"count": 1, "owner": "eal", "timeout_s": 20, "game_dir": game}
        args.update(extra)
        r = b.req("tools/call", {"name": "instances_launch", "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        line = open(argv_file, encoding="utf-8", errors="replace").read() if os.path.exists(argv_file) else ""
        closed = None
        if close:
            closed = b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "eal"}}, 20)
            closed = (closed or {}).get("result", {}).get("structuredContent", {})
        return res, res.get("structuredContent", {}), line, closed

    # 1. no option: nothing on the command line, no early folder, nothing about early_lua in the result.
    res, sc, line, _ = launch({})
    check("EARLY_LUA default: no early or data option on the command line", "-mcp_early_dir" not in line and "-mcp_data" not in line and "early_lua" not in json.dumps(sc.get("instances")), line)
    check("EARLY_LUA default: no early folder created", not os.path.exists(early_base) or not os.listdir(early_base))
    # 2. early_lua: the source is written for the module, no data mode, the result says so.
    res, sc, line, _ = launch({"early_lua": "MyAddon = { disabled = true }"}, close=False)
    m = _re.search(r" -mcp_early_dir \"([^\"]+)\"", line)
    src = os.path.join(m.group(1), "early.lua") if m else ""
    check("EARLY_LUA early_lua: early.lua written in the early folder, no data option on the command line", m is not None and "-mcp_data" not in line and os.path.exists(src) and open(src).read() == "MyAddon = { disabled = true }", line)
    inst = (sc.get("instances") or [{}])[0]
    check("EARLY_LUA early_lua: the result says so and names no data folder", inst.get("early_lua") is True and "data_isolation" not in inst and "data_isolation" not in json.dumps(sc), sc)
    check("EARLY_LUA the user's data/ got no folder", os.listdir(data) == [], os.listdir(data))
    closed = b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "eal"}}, 20)
    cc = ((closed or {}).get("result", {}).get("structuredContent", {}).get("closed") or [{}])[0]
    check("EARLY_LUA closing removes the early folder and reports no data_changes", m is not None and not os.path.exists(m.group(1)) and "data_changes" not in cc, (m and m.group(1), cc))
    # 3. refused before anything starts: a bad early_lua, and the removed options (an unknown argument is invalid_params).
    for extra, word in (({"early_lua": "x" * 16385}, "early_lua"), ({"data_isolation": True}, "data_isolation"), ({"data_audit": True}, "data_audit")):
        res, sc, line, _ = launch(extra)
        check("EARLY_LUA refused before starting anything: %s" % json.dumps(extra)[:40], res.get("isError") and word in json.dumps(sc) and not line, sc)
        if word != "early_lua":
            check("EARLY_LUA %s is an invalid_params error (unknown argument)" % word, "invalid_params" in json.dumps(sc), sc)
    # 4. early folders left by a client that is long gone are removed by the next launch; a young one stays.
    for name in ("oldfolder", "younger"):
        os.makedirs(os.path.join(early_base, name), exist_ok=True)
        open(os.path.join(early_base, name, "early.lua"), "w").write("x = 1")
    old = time.time() - 80 * 3600
    for rel in ("oldfolder/early.lua", "oldfolder"):
        os.utime(os.path.join(early_base, *rel.split("/")), (old, old))
    launch({"early_lua": "y = 2"})
    check("EARLY_LUA the next launch removes an early folder nothing wrote to for 3 days, keeps a young one", not os.path.exists(os.path.join(early_base, "oldfolder")) and os.path.exists(os.path.join(early_base, "younger")), os.listdir(early_base))
    # 5. the tool list and the descriptions.
    r = b.req("tools/list", {})
    tools = {t["name"]: t for t in (r or {}).get("result", {}).get("tools", [])}
    props = tools.get("instances_launch", {}).get("inputSchema", {}).get("properties", {})
    d = tools.get("instances_launch", {}).get("description", "")
    check("EARLY_LUA the schema offers early_lua and neither data_isolation nor data_audit", "early_lua" in props and "data_isolation" not in props and "data_audit" not in props, list(props))
    check("EARLY_LUA the launch description says the clients share the user's data/ and points to early_lua", "share the user's real data/" in d and "early_lua" in d and "data_isolation" not in d and "data_audit" not in d and "instances_data_changes" not in d, d[:900])
    check("EARLY_LUA instances_data_changes is gone from the tool list", "instances_data_changes" not in tools, [n for n in tools if "data" in n])
    b.close(); srv.stop()
    shutil.rmtree(game, ignore_errors=True)
    shutil.rmtree(work, ignore_errors=True)


def synthetic_minidump():
    """Issue #8: a minidump built by hand (x64 layouts, as tests/native/mdmp_builder.h): an access violation in engine.dll+0x2069e0, a stack
    with client.dll+0x1234 and lua_shared.dll+0x5555 on it. Returns the bytes."""
    import struct
    eng, cli, lua, stack = 0x7ff800000000, 0x7ff900000000, 0x7ffa00000000, 0x7f00000000
    b = bytearray(0x1600)
    def put(fmt, off, *v): struct.pack_into(fmt, b, off, *v)
    put("<IIII", 0, 0x504d444d, 0xa793, 4, 32)
    for i, (t, sz, rva) in enumerate(((3, 52, 0x100), (4, 328, 0x200), (5, 20, 0x700), (6, 168, 0x400))): put("<III", 32 + 12 * i, t, sz, rva)
    put("<I", 0x100, 1); put("<I", 0x104, 7); put("<QII", 0x104 + 24, stack, 0x400, 0x1200)       # thread list: the faulting thread and its stack
    put("<I", 0x200, 3)
    for i, (base, name) in enumerate(((eng, "C:" + chr(92) + "x" + chr(92) + "bin" + chr(92) + "engine.dll"), (cli, "client.dll"), (lua, "lua_shared.dll"))):
        o = 0x204 + 108 * i
        put("<QI", o, base, 0x400000); put("<I", o + 20, 0x800 + 0x100 * i)
        raw = name.encode("utf-16-le"); put("<I", 0x800 + 0x100 * i, len(raw)); b[0x804 + 0x100 * i:0x804 + 0x100 * i + len(raw)] = raw
    put("<I", 0x400, 7); put("<I", 0x408, 0xC0000005); put("<Q", 0x408 + 16, eng + 0x2069e0); put("<II", 0x400 + 160, 0x4D0, 0x600)
    put("<Q", 0x600 + 0x98, stack + 0x20)
    put("<I", 0x700, 1); put("<QII", 0x704, 0x6000000000, 16, 0x1100)
    put("<QQQ", 0x1200 + 0x20, 0, cli + 0x1234, lua + 0x5555)
    return bytes(b)


def case_crash():
    """Crash report (B6): a client this session launched that crashed is reported as client_crashed (dump name, exit code),
    shown by instances_list as crashed, and told apart from a clean exit. The stand-in game ends on a trigger file with a
    chosen exit code and writes a fake .mdmp into <game>/crashes first; the fake game server plays the module."""
    print("== CRASH: client_crashed, dump match, clean exit is not a crash", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("CRASH stand-in game built next to the bridge", False, fake)
        return
    import shutil

    def run(tag, exit_code, dump, old_dump=False, map_name=None, cut_first=False, inflight=False, dump_src=None):
        game = tempfile.mkdtemp(prefix="gmcp-crash-game-")
        shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
        os.makedirs(os.path.join(game, "garrysmod")); crashes = os.path.join(game, "crashes"); os.makedirs(crashes)
        if old_dump:  # another game's dump, from before this one even started
            old = os.path.join(crashes, "gmod_win64_20200101_000000_1_crash.mdmp")
            open(old, "wb").write(b"MDMP"); os.utime(old, (time.time() - 3600, time.time() - 3600))
        work = tempfile.mkdtemp(prefix="gmcp-crash-"); pid_file, trigger = os.path.join(work, "pid.txt"), os.path.join(work, "go")
        port, env = free_port(), isolated_config(with_token=True)
        env.update(GMCP_FAKE_PID=pid_file, GMCP_FAKE_TRIGGER=trigger, GMCP_FAKE_CRASH_DIR=crashes,
                   GMCP_FAKE_EXIT=str(exit_code), GMCP_FAKE_DUMP="1" if dump else "0")
        if cut_first: env["GMCP_FAKE_EXIT_DELAY_MS"] = "800"  # Issue #8: the connection breaks, the process object is signalled later
        if dump_src:  # Issue #8: the stand-in writes this file's bytes as its dump
            src = os.path.join(work, "dump_src.mdmp"); open(src, "wb").write(dump_src); env["GMCP_FAKE_DUMP_SRC"] = src
        srv = FakeServer(port, version=bridge_version()); srv.pid_file = pid_file
        b = Bridge(port, env)
        out = {"game": game}
        def pid_now():
            try: return int(open(pid_file).read().strip() or 0)
            except (OSError, ValueError): return 0
        def go(): open(trigger, "w").close()
        args = {"count": 1, "owner": tag, "timeout_s": 30, "game_dir": game}
        if map_name:
            started = threading.Event()
            def hook(a):
                started.set(); go()
                if cut_first: return  # Issue #8: the answer is cut at once, the process is still there for a moment
                for _ in range(100):
                    if not alive(pid_now()): break
                    time.sleep(0.1)
            srv.map_load_hook = hook
            args["map"] = map_name
            r = b.req("tools/call", {"name": "instances_launch", "arguments": args}, 90)
            out["launch"] = (r or {}).get("result", {}).get("structuredContent", {})
            out["pid"] = pid_now()
        else:
            r = b.req("tools/call", {"name": "instances_launch", "arguments": args}, 60)
            sc = (r or {}).get("result", {}).get("structuredContent", {})
            inst = (sc.get("instances") or [{}])[0]
            out["launch"], out["pid"], out["id"] = sc, pid_now(), inst.get("instance")
            if inflight:
                # Issue #8: a call waits on the client (the fake game server holds it open, like a game that does not answer) when
                # the client dies: the answer must come at once, not when the call times out.
                box = {}
                def call(): box["r"] = b.req("tools/call", {"name": "silent_hang", "arguments": {"instance": out["id"]}}, 60)
                th = threading.Thread(target=call); th.start()
                time.sleep(1.0)
                t0 = time.time(); go()
                th.join(45)
                out["inflight"] = (box.get("r") or {}).get("result", {}).get("structuredContent", {})
                out["inflight_s"] = time.time() - t0
            else:
                go()
            for _ in range(100):
                if not alive(out["pid"]): break
                time.sleep(0.1)
        srv.stop()  # the module is gone with the game: nothing answers any more
        time.sleep(0.3)
        r = b.req("tools/call", {"name": "instances_list", "arguments": {}}, 20)
        out["list"] = (r or {}).get("result", {}).get("structuredContent", {})
        r = b.req("tools/call", {"name": "status", "arguments": {"instance": out.get("id") or "x"}}, 20)
        out["status"] = (r or {}).get("result", {}).get("structuredContent", {})
        b.req("tools/call", {"name": "instances_close", "arguments": {"owner": tag}}, 20)
        b.close()
        shutil.rmtree(game, ignore_errors=True); shutil.rmtree(work, ignore_errors=True)
        return out

    DUMP = "gmod_win64_20261114_120000_1_accessviolation.mdmp"
    # 1. an access violation with a dump written just before.
    o = run("c1", 0xC0000005, True, dump_src=synthetic_minidump())
    e = o["status"].get("error", {})
    check("CRASH access violation with a dump: client_crashed", e.get("code") == "client_crashed", o["status"])
    # Issue #8 (live verification of 0.3.7): the answer says where the exception happened and the callers on the stack, read from the dump.
    check("CRASH details.fault names the faulting module and offset read from the dump, the message says it too",
          e.get("details", {}).get("fault") == "engine.dll+0x2069e0" and "engine.dll+0x2069e0" in e.get("message", ""), e)
    check("CRASH details.stack_candidates lists the module+offset words of the faulting thread's stack", e.get("details", {}).get("stack_candidates") == ["client.dll+0x1234", "lua_shared.dll+0x5555"], e)
    check("CRASH the answer names the dump file, the exit code, the pid and says to relaunch",
          DUMP in e.get("message", "") and "0xC0000005" in e.get("message", "") and str(o["pid"]) in e.get("message", "") and "instances_launch" in e.get("message", ""), e)
    check("CRASH details: instance, pid, dump, exit_code, evidence", e.get("details", {}).get("dump") == DUMP and e["details"].get("exit_code") == 0xC0000005
          and e["details"].get("pid") == o["pid"] and e["details"].get("instance") == o["id"] and e["details"].get("evidence"), e)
    crashed = [i for i in o["list"].get("instances", []) if i.get("state") == "crashed"]
    check("CRASH instances_list shows it as crashed with the dump, the owner and the pid",
          len(crashed) == 1 and crashed[0].get("pid") == o["pid"] and crashed[0].get("crash", {}).get("dump") == DUMP and crashed[0].get("owner") == "c1"
          and crashed[0]["crash"].get("exit_code") == 0xC0000005, o["list"])
    check("CRASH the instances_list entry carries the fault and the stack candidates too", crashed and crashed[0]["crash"].get("fault") == "engine.dll+0x2069e0" and crashed[0]["crash"].get("stack_candidates") == ["client.dll+0x1234", "lua_shared.dll+0x5555"], o["list"])
    check("CRASH it is no longer 'launched_not_answering'", not o["list"].get("launched_not_answering"), o["list"])
    # 2. a crash that wrote no dump, with an old dump of another game in the folder: the old one is not taken.
    o = run("c2", 0xC0000005, False, old_dump=True)
    e = o["status"].get("error", {})
    check("CRASH access violation without a dump (an hour-old dump in the folder): client_crashed, dump null",
          e.get("code") == "client_crashed" and e.get("details", {}).get("dump") is None and "No crash dump" in e.get("message", "") and "gmod_win64_2020" not in e.get("message", ""), e)
    check("CRASH without a dump there is no fault and no stack in the details", "fault" not in e.get("details", {}) and "stack_candidates" not in e.get("details", {}), e)
    # 3. abnormal exit without any dump.
    o = run("c3", 1, False)
    e = o["status"].get("error", {})
    check("CRASH exit code 1 without a dump: client_crashed, says it may have been killed from outside",
          e.get("code") == "client_crashed" and "killed" in e.get("message", ""), e)
    # 4. a clean exit.
    o = run("c4", 0, False)
    e = o["status"].get("error", {})
    check("CRASH exit code 0: instance_gone, not a crash", e.get("code") == "instance_gone" and "crash" not in e.get("message", "").lower(), e)
    check("CRASH a clean exit is not listed as crashed", not [i for i in o["list"].get("instances", []) if i.get("state") == "crashed"], o["list"])
    # 5. a map_load in flight when the client dies.
    o = run("c5", 0xC0000005, True, map_name="gm_construct")
    inst = (o["launch"].get("instances") or [{}])[0]
    me = inst.get("map_error", {})
    check("CRASH map_load in flight when the client crashed: map_error is client_crashed with the dump",
          me.get("code") == "client_crashed" and DUMP in me.get("message", "") and me.get("details", {}).get("dump") == DUMP, o["launch"])
    # 6. Issue #8: the map_load connection breaks first and the process object is signalled 0.8 s later (a real crash closes the
    # sockets before the process is signalled): map_error was game_not_running, with no crash entry.
    o = run("c6", 0xC0000005, True, map_name="gm_construct", cut_first=True)
    inst = (o["launch"].get("instances") or [{}])[0]
    me = inst.get("map_error", {})
    check("CRASH Issue #8: a client that dies during its map load (connection cut before the process ends): map_error is client_crashed with the dump, not game_not_running",
          me.get("code") == "client_crashed" and DUMP in me.get("message", "") and me.get("details", {}).get("dump") == DUMP, o["launch"])
    # 7. Issue #8: a call in flight on a client that dies is answered at once.
    o = run("c7", 0xC0000005, True, inflight=True)
    fl = o.get("inflight", {}).get("error", {})
    check("CRASH Issue #8: a call in flight when the client crashes answers client_crashed with the dump",
          fl.get("code") == "client_crashed" and DUMP in fl.get("message", "") and fl.get("details", {}).get("dump") == DUMP, o.get("inflight"))
    check("CRASH Issue #8: ... within a few seconds (the call itself would have waited 30 s)", o.get("inflight_s", 99) < 6, o.get("inflight_s"))
    # 8. the same with a clean exit: not a crash, still answered at once.
    o = run("c8", 0, False, inflight=True)
    fl = o.get("inflight", {}).get("error", {})
    check("CRASH Issue #8: a call in flight when the client quits cleanly answers instance_gone, not client_crashed",
          fl.get("code") == "instance_gone" and o.get("inflight_s", 99) < 6, o.get("inflight"))
def case_lowmem():
    """Issue #8: instances_launch refuses to start games when the free memory does not cover them (low_memory, with the figures),
    unless ignore_low_memory; a crash report carries the free memory. The free memory is given by GMOD_MCP_FAKE_FREE_COMMIT_MB /
    GMOD_MCP_FAKE_FREE_RAM_MB (the bridge measures the machine otherwise); stand-in game, fake game server, Windows."""
    print("== LOWMEM: low_memory before any game starts, ignore_low_memory, free memory in a crash report", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("LOWMEM stand-in game built next to the bridge", False, fake)
        return
    import shutil

    def session(commit, ram, args, crash=False, others=0):
        game = tempfile.mkdtemp(prefix="gmcp-mem-game-")
        shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
        os.makedirs(os.path.join(game, "garrysmod")); crashes = os.path.join(game, "crashes"); os.makedirs(crashes)
        work = tempfile.mkdtemp(prefix="gmcp-mem-"); pid_dir, trigger = os.path.join(work, "pids"), os.path.join(work, "go")
        os.makedirs(pid_dir)
        port, env = free_port(), isolated_config(with_token=True)
        env.update(GMCP_FAKE_PID_DIR=pid_dir, GMCP_FAKE_TRIGGER=trigger, GMCP_FAKE_CRASH_DIR=crashes, GMCP_FAKE_EXIT="3221225477",
                   GMOD_MCP_FAKE_FREE_COMMIT_MB=str(commit), GMOD_MCP_FAKE_FREE_RAM_MB=str(ram))
        srv = FakeServer(port, version=bridge_version()); srv.pid_dir = pid_dir
        srv.extra_instances = [{"id": "other-%d" % i, "pid": 4000000 + i, "port": 1, "mode": "client", "state": "running"} for i in range(others)]
        b = Bridge(port, env)
        a = {"count": 1, "owner": "mem", "timeout_s": 30, "game_dir": game}
        a.update(args)
        r = b.req("tools/call", {"name": "instances_launch", "arguments": a}, 90)
        out = {"launch": (r or {}).get("result", {}).get("structuredContent", {}), "is_error": (r or {}).get("result", {}).get("isError")}
        out["started"] = len(os.listdir(pid_dir))
        if crash:
            open(trigger, "w").close()
            for _ in range(100):
                if not any(alive(int(open(os.path.join(pid_dir, f)).read() or 0)) for f in os.listdir(pid_dir)): break
                time.sleep(0.1)
            inst = (out["launch"].get("instances") or [{}])[0]
            srv.stop(); time.sleep(0.3)
            r = b.req("tools/call", {"name": "status", "arguments": {"instance": inst.get("instance", "x")}}, 20)
            out["status"] = (r or {}).get("result", {}).get("structuredContent", {})
            r = b.req("tools/call", {"name": "instances_list", "arguments": {}}, 20)
            out["list"] = (r or {}).get("result", {}).get("structuredContent", {})
        else:
            srv.stop()
        b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "mem"}}, 20)
        b.close()
        shutil.rmtree(game, ignore_errors=True); shutil.rmtree(work, ignore_errors=True)
        return out

    # 1. The report of the issue: 11 clients run, 1.8 GB of commit is free, one more client is asked for.
    o = session(1780, 6000, {}, others=11)
    e = o["launch"].get("error", {})
    d = e.get("details", {})
    check("LOWMEM free commit 1780 MB, 11 clients running: low_memory, isError, nothing started", e.get("code") == "low_memory" and o["is_error"] is True and o["started"] == 0, o)
    check("LOWMEM details: free_commit_mb, free_ram_mb, running_clients, per_client_mb, count, needed_commit_mb",
          d.get("free_commit_mb") == 1780 and d.get("free_ram_mb") == 6000 and d.get("running_clients") == 11 and d.get("per_client_mb") == 1600
          and d.get("count") == 1 and d.get("needed_commit_mb", 0) > 1780, e)
    check("LOWMEM the message says how to go on (instances_close, ignore_low_memory)", "instances_close" in e.get("message", "") and "ignore_low_memory" in e.get("message", "") and "Nothing was started" in e.get("message", ""), e)
    # 2. ignore_low_memory starts anyway.
    o = session(1780, 6000, {"ignore_low_memory": True}, others=11)
    check("LOWMEM ignore_low_memory: the client starts", o["started"] == 1 and not o["launch"].get("error"), o)
    # 3. plenty of memory.
    o = session(100000, 60000, {})
    check("LOWMEM plenty of memory: the client starts", o["started"] == 1 and not o["launch"].get("error"), o)
    # 4. free RAM alone is too low.
    o = session(100000, 500, {})
    check("LOWMEM free RAM 500 MB: low_memory", o["launch"].get("error", {}).get("code") == "low_memory" and o["started"] == 0, o)
    # 5. the need grows with the count: 3 clients fit in 6000 MB of commit, 4 do not.
    o = session(6000, 60000, {"count": 3})
    check("LOWMEM 3 clients with 6000 MB of commit: they start", o["started"] == 3, o)
    o = session(6000, 60000, {"count": 4})
    check("LOWMEM 4 clients with 6000 MB of commit: low_memory, none started", o["launch"].get("error", {}).get("code") == "low_memory" and o["started"] == 0, o)
    # 6. a crash report names the free memory.
    o = session(1800, 900, {"ignore_low_memory": True}, crash=True)
    e = o.get("status", {}).get("error", {})
    check("LOWMEM client_crashed carries the free memory in details.memory and says memory is low",
          e.get("code") == "client_crashed" and e.get("details", {}).get("memory", {}).get("free_commit_mb") == 1800
          and e["details"]["memory"].get("free_ram_mb") == 900 and "Memory is low" in e.get("message", ""), e)
    crashed = [i for i in o.get("list", {}).get("instances", []) if i.get("state") == "crashed"]
    check("LOWMEM instances_list crash entry carries the memory too", len(crashed) == 1 and crashed[0].get("crash", {}).get("memory", {}).get("free_commit_mb") == 1800, o.get("list"))
    # 7. plenty of memory at the crash: the figures, no hint.
    o = session(60000, 30000, {}, crash=True)
    e = o.get("status", {}).get("error", {})
    check("LOWMEM a crash with plenty of memory: the figures without the low-memory sentence",
          e.get("code") == "client_crashed" and e.get("details", {}).get("memory", {}).get("free_commit_mb") == 60000 and "Memory is low" not in e.get("message", ""), e)


# --- FP7137: the launch / map_load lock shared by every bridge (docs/FP7137.md). Removed with the workaround. ---
def fp_setup(settle_ms=2500, workaround=None, hold=None):
    """A fake game server, a config folder shared by the bridges of the scenario, a folder where each stand-in game
    drops its pid file."""
    env = isolated_config(with_token=True)
    env["GMOD_MCP_FP7137_SETTLE_MS"] = str(settle_ms)
    if workaround is not None: env["GMOD_MCP_FP7137_WORKAROUND"] = workaround
    port = free_port()
    srv = FakeServer(port, version=bridge_version())
    srv.map_hold = hold or {"*": 0.5}
    srv.pid_dir = tempfile.mkdtemp(prefix="gmcp-fp-pids-")
    env["GMCP_FAKE_PID_DIR"] = srv.pid_dir
    return port, env, srv


def fp_state_file(env):
    return os.path.join(env["_TEST_CONFIG_DIR"], "gmod-mcp", "fp7137.state")


def fp_seed(env, entries, last_start=0):
    """entries: (kind, pid, seconds until expiry, tag). The bridge's own state file format (src/bridge/fp7137.h)."""
    lines = ["S %d" % last_start] + ["E %s %d 0 %d %s" % (k, pid, int(time.time() * 1000) + int(sec * 1000), tag) for k, pid, sec, tag in entries]
    with open(fp_state_file(env), "w") as f: f.write("\n".join(lines) + "\n")


def fp_call(b, tool, args, timeout, token=None):
    params = {"name": tool, "arguments": args}
    if token: params["_meta"] = {"progressToken": token}
    return b.start("tools/call", params)


def fp_result(b, rid, timeout):
    r = b.wait(rid, timeout)
    res = (r or {}).get("result", {})
    return res, res.get("structuredContent", {})


def nowait(sc):
    """Issue #41: a call that waited for nothing still says so: waited_s 0 and waited_reason null (the keys are there)."""
    return sc.get("waited_s") == 0 and "waited_reason" in sc and sc["waited_reason"] is None


def fp_dead_pid():
    p = subprocess.Popen([sys.executable, "-c", "pass"]); p.wait()
    return p.pid


def fp_progress(b, token):
    with b.lock: return [m["params"].get("message", "") for m in b.notes if m.get("method") == "notifications/progress" and m["params"].get("progressToken") == token]


def case_fp7137():
    """FP7137 (B4): launch and map_load wait for each other through a state shared by every bridge of the user. Pieces
    that need no game run everywhere (seeded state file); the real launches use the stand-in game (Windows)."""
    print("== FP7137: launch / map_load lock shared by the bridges", flush=True)
    import shutil
    me = os.getpid()
    # 1. A launch in progress (seeded, owner alive): map_load waits, says so, goes ahead when it ends.
    port, env, srv = fp_setup()
    b = Bridge(port, env)
    fp_seed(env, [("L", me, 60, "launch")])
    t0 = time.time()
    rid = fp_call(b, "map_load", {"map": "gm_a", "timeout_s": 30}, 30, token="P1")
    time.sleep(1.5)
    with b.lock: early = json.dumps(rid) in b.by_id
    check("FP7137 map_load waits while a launch is in progress (nothing sent to the game)", not early and not srv.map_log, srv.map_log)
    check("FP7137 the wait is reported as progress notifications", any("waiting" in m and "launch" in m for m in fp_progress(b, "P1")), fp_progress(b, "P1"))
    os.remove(fp_state_file(env))
    res, sc = fp_result(b, rid, 10)
    check("FP7137 once the launch ends, map_load goes ahead and reports waited_s and the reason",
          not res.get("isError") and sc.get("map") == "gm_a" and sc.get("waited_s", 0) >= 1.0 and "launch" in sc.get("waited_reason", "")
          and json.loads(res["content"][0]["text"]).get("waited_s") == sc.get("waited_s"), res)
    check("FP7137 the game saw the load only after the wait", srv.map_log and srv.map_log[0][1] - t0 >= 1.3, srv.map_log)
    # 2. The wait would outlast the call's timeout: clean error, the game is never asked.
    fp_seed(env, [("L", me, 60, "launch")])
    t1 = time.time()
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_never", "timeout_s": 5}, 5), 30)
    check("FP7137 a wait longer than timeout_s fails with launch_in_progress and waited_s",
          res.get("isError") and sc.get("error", {}).get("code") == "launch_in_progress" and 4 <= sc.get("waited_s", 0) <= 9 and time.time() - t1 < 12, sc)
    check("FP7137 ... and the game was never asked", all(m[0] != "gm_never" for m in srv.map_log), srv.map_log)
    # Issue #3: the retry is data too: the same call a little later, with more room to wait (and the text stays the JSON).
    nc = sc.get("error", {}).get("next_call", {})
    check("FP7137 (issue 3) launch_in_progress carries next_call: the same map_load, after_s, a larger timeout_s",
          nc.get("tool") == "map_load" and nc.get("arguments", {}).get("map") == "gm_never" and nc.get("arguments", {}).get("timeout_s", 0) > 5
          and nc.get("after_s", 0) > 0 and json_equal(res["content"][0]["text"], sc), nc)
    # 3. The bridge that held the lock is gone (pid does not exist), expiry far away: no deadlock, no wait.
    fp_seed(env, [("L", fp_dead_pid(), 3600, "launch"), ("M", fp_dead_pid(), 3600, "map:ghost")])
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_b", "timeout_s": 30}, 30), 10)
    check("FP7137 an entry of a dead bridge is ignored: no wait (waited_s 0, waited_reason null)", not res.get("isError") and sc.get("map") == "gm_b" and nowait(sc), sc)
    check("FP7137 ... and it is removed from the shared state", "ghost" not in open(fp_state_file(env)).read(), open(fp_state_file(env)).read())
    # 4. An entry of a live process past its expiry does not count.
    fp_seed(env, [("L", me, -5, "launch")])
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_c", "timeout_s": 30}, 30), 10)
    check("FP7137 an expired entry is ignored", not res.get("isError") and nowait(sc), sc)
    b.close(); srv.stop()
    # 5. Settle delay longer than timeout_s: refused at once instead of waiting in vain.
    port, env, srv = fp_setup(settle_ms=8000)
    b = Bridge(port, env)
    fp_seed(env, [], last_start=int(time.time() * 1000))
    t1 = time.time()
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_d", "timeout_s": 5}, 5), 20)
    check("FP7137 a game started 0 s ago and settle 8 s > timeout_s 5: refused at once", res.get("isError") and sc.get("error", {}).get("code") == "launch_in_progress" and time.time() - t1 < 3, sc)
    b.close(); srv.stop()
    # 6. Settle delay shorter than the timeout: waits for it, then loads.
    port, env, srv = fp_setup(settle_ms=2500)
    b = Bridge(port, env)
    fp_seed(env, [], last_start=int(time.time() * 1000))
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_e", "timeout_s": 30}, 30), 20)
    check("FP7137 map_load waits for the settle delay after the last start", not res.get("isError") and 1.5 <= sc.get("waited_s", 0) <= 4, sc)
    b.close(); srv.stop()
    # 7. Kill switch: GMOD_MCP_FP7137_WORKAROUND=0 -> no wait whatever the state says.
    port, env, srv = fp_setup(workaround="0")
    b = Bridge(port, env)
    fp_seed(env, [("L", me, 60, "launch")], last_start=int(time.time() * 1000))
    t1 = time.time()
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_f", "timeout_s": 30}, 30), 10)
    check("FP7137 kill switch off: no wait (waited_s 0, waited_reason null)", not res.get("isError") and nowait(sc) and time.time() - t1 < 2, sc)
    b.close(); srv.stop()
    # 7b. Issue #41: the wait and the game's own time are always in the result, at the same place: waited_s (0 when nothing was
    # waited), waited_reason (null then), duration_s (the whole call) and load_s (the part that was the game's own load).
    # The fake game answers a load after 0.5 s and says duration_s 0.5 (the game's own time, it knows nothing of the wait).
    def twin(res, sc): return json_equal(res["content"][0]["text"], sc)
    port, env, srv = fp_setup(hold={"*": 0.5})
    b = Bridge(port, env)
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_n1", "timeout_s": 30}, 30), 15)
    check("FP7137 (issue 41) map_load that waited for nothing: waited_s 0, waited_reason null, load_s = duration_s, text = JSON of structuredContent",
          not res.get("isError") and nowait(sc) and abs(sc.get("load_s", -1) - 0.5) < 0.05 and sc.get("duration_s") == sc.get("load_s") and twin(res, sc), sc)
    fp_seed(env, [("L", me, 60, "launch")])
    rid = fp_call(b, "map_load", {"map": "gm_n2", "timeout_s": 30}, 30)
    time.sleep(1.5)
    os.remove(fp_state_file(env))
    res, sc = fp_result(b, rid, 15)
    check("FP7137 (issue 41) map_load that waited: waited_s and waited_reason, load_s = the game's 0.5 s, duration_s = load_s + waited_s",
          not res.get("isError") and sc.get("waited_s", 0) >= 1.0 and "launch" in (sc.get("waited_reason") or "") and abs(sc.get("load_s", -1) - 0.5) < 0.05
          and abs(sc.get("duration_s", -1) - (sc.get("load_s", 0) + sc.get("waited_s", 0))) < 0.15 and twin(res, sc), sc)
    # As an MCP task, legacy shape (params.task, result.task, blocking tasks/result): the wait goes in the task's statusMessage,
    # and the final result (tasks/result) carries the same fields as a direct call.
    res, sc = fp_result(b, b.start("tools/call", {"name": "map_load", "arguments": {"map": "gm_n3", "timeout_s": 30}, "task": {"ttl": 60000}}), 15)
    task = res.get("task", {})
    check("FP7137 (issue 41) task that waited for nothing: statusMessage says waited 0 s", task.get("taskId") and task.get("statusMessage", "").startswith("waited 0 s"), res)
    res, sc = fp_result(b, b.start("tasks/result", {"taskId": task.get("taskId")}), 15)
    check("FP7137 (issue 41) task result: waited_s 0, waited_reason null, load_s = duration_s, text twin", not res.get("isError") and nowait(sc) and abs(sc.get("load_s", -1) - 0.5) < 0.05
          and sc.get("duration_s") == sc.get("load_s") and twin(res, sc), res)
    fp_seed(env, [("L", me, 60, "launch")])
    rid = b.start("tools/call", {"name": "map_load", "arguments": {"map": "gm_n4", "timeout_s": 30}, "task": {"ttl": 60000}})
    time.sleep(1.5)
    os.remove(fp_state_file(env))
    r = b.wait(rid, 15) or {}
    task = r.get("result", {}).get("task", {})
    check("FP7137 (issue 41) task that waited: the creation answer's statusMessage names the wait and the reason", "waited" in task.get("statusMessage", "") and "launch" in task.get("statusMessage", ""), r)
    r = b.req("tasks/get", {"taskId": task.get("taskId")}, 15) or {}
    check("FP7137 (issue 41) tasks/get keeps the wait in the statusMessage (the game's own message replaced it)", "waited" in r.get("result", {}).get("statusMessage", "") and "launch" in r.get("result", {}).get("statusMessage", ""), r)
    res, sc = fp_result(b, b.start("tasks/result", {"taskId": task.get("taskId")}), 15)
    check("FP7137 (issue 41) task result after a wait: waited_s, waited_reason, load_s = the game's 0.5 s, duration_s = load_s + waited_s, text twin",
          not res.get("isError") and sc.get("waited_s", 0) >= 1.0 and "launch" in (sc.get("waited_reason") or "") and abs(sc.get("load_s", -1) - 0.5) < 0.05
          and abs(sc.get("duration_s", -1) - (sc.get("load_s", 0) + sc.get("waited_s", 0))) < 0.15 and twin(res, sc), res)
    # Modern shape: the creation answer is the task, tasks/get carries the final result inline once it is done.
    mt = {"_meta": modern_meta(), "task": {}}
    rid = b.start("tools/call", dict({"name": "map_load", "arguments": {"map": "gm_n5", "timeout_s": 30}}, **mt))
    r = b.wait(rid, 15) or {}
    tid = r.get("result", {}).get("taskId")
    check("FP7137 (issue 41) modern task that waited for nothing: statusMessage says waited 0 s", tid and r["result"].get("statusMessage", "").startswith("waited 0 s"), r)
    time.sleep(1.2)
    r = b.req("tasks/get", {"taskId": tid, "_meta": modern_meta()}, 15) or {}
    inner = r.get("result", {}).get("result", {})
    sc = inner.get("structuredContent", {})
    check("FP7137 (issue 41) modern tasks/get: the inline final result has waited_s 0, waited_reason null, load_s, duration_s and the text twin",
          nowait(sc) and abs(sc.get("load_s", -1) - 0.5) < 0.05 and sc.get("duration_s") == sc.get("load_s") and twin(inner, sc), r)
    b.close(); srv.stop()

    if os.name != "nt":
        print("   (the launch scenarios are Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("FP7137 stand-in game built next to the bridge", False, fake)
        return
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    launch_args = lambda **kw: dict({"count": 1, "owner": "fp", "timeout_s": 40, "game_dir": game}, **kw)

    def pid_times(srv):
        return sorted(os.path.getmtime(os.path.join(srv.pid_dir, f)) for f in os.listdir(srv.pid_dir))

    # 8. Two bridges: B loads a map, A launches meanwhile -> the launch waits for the load; then B loads again right
    # after the launch -> that load waits for the settle delay.
    port, env, srv = fp_setup(hold={"*": 3.0})
    a, b = Bridge(port, env), Bridge(port, env)
    rid_b = fp_call(b, "map_load", {"map": "gm_g", "timeout_s": 60}, 60)
    end = time.time() + 10
    while not srv.map_log and time.time() < end: time.sleep(0.05)
    check("FP7137 the first load reached the game", bool(srv.map_log))
    rid_a = fp_call(a, "instances_launch", launch_args(), 60, token="L1")
    res_a, sc_a = fp_result(a, rid_a, 60)
    res_b, sc_b = fp_result(b, rid_b, 10)
    load_end = srv.map_log[0][2] or 0
    first_pid = (pid_times(srv) or [0])[0]
    check("FP7137 a launch waits for a map load running in another bridge", not res_a.get("isError") and first_pid >= load_end - 0.05 and sc_a.get("waited_s", 0) >= 1.5 and "map" in sc_a.get("waited_reason", ""),
          {"first_pid": first_pid, "load_end": load_end, "sc": sc_a})
    check("FP7137 the wait was reported as progress", any("waiting" in m for m in fp_progress(a, "L1")), fp_progress(a, "L1"))
    check("FP7137 the load itself was not delayed", not res_b.get("isError") and nowait(sc_b), sc_b)
    res_b, sc_b = fp_result(b, fp_call(b, "map_load", {"map": "gm_h", "timeout_s": 60}, 60), 30)
    last_pid = (pid_times(srv) or [0])[-1]
    start_h = [m for m in srv.map_log if m[0] == "gm_h"]
    check("FP7137 a map_load right after a launch waits for the settle delay (2.5 s here)", not res_b.get("isError") and start_h and start_h[0][1] - last_pid >= 2.2 and sc_b.get("waited_s", 0) > 0.3 and "started" in sc_b.get("waited_reason", ""),
          {"last_pid": last_pid, "h": start_h, "sc": sc_b})
    a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
    a.close(); b.close(); srv.stop()
    # 9. A bridge dies while its map load runs: the other bridge's launch is not blocked.
    port, env, srv = fp_setup(hold={"*": 30.0})
    a, b = Bridge(port, env), Bridge(port, env)
    fp_call(a, "map_load", {"map": "gm_i", "timeout_s": 60}, 60)
    end = time.time() + 10
    while not srv.map_log and time.time() < end: time.sleep(0.05)
    a.p.kill()  # no clean exit: nothing releases its slot
    t1 = time.time()
    res_b, sc_b = fp_result(b, fp_call(b, "instances_launch", launch_args(timeout_s=20), 30), 30)
    check("FP7137 a dead bridge's map load never blocks a launch", not res_b.get("isError") and time.time() - t1 < 15 and nowait(sc_b), {"took": time.time() - t1, "sc": sc_b})
    b.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
    b.close(); srv.stop()
    # 10. A launch that would wait longer than its timeout fails cleanly, nothing is started.
    port, env, srv = fp_setup(hold={"*": 40.0})
    a, b = Bridge(port, env), Bridge(port, env)
    fp_call(b, "map_load", {"map": "gm_j", "timeout_s": 60}, 60)
    end = time.time() + 10
    while not srv.map_log and time.time() < end: time.sleep(0.05)
    t1 = time.time()
    res_a, sc_a = fp_result(a, fp_call(a, "instances_launch", launch_args(timeout_s=10), 30), 30)
    check("FP7137 a launch blocked past timeout_s fails with map_load_in_progress and waited_s", res_a.get("isError") and sc_a.get("error", {}).get("code") == "map_load_in_progress" and 8 <= sc_a.get("waited_s", 0) <= 14, sc_a)
    check("FP7137 ... and no game was started", not os.listdir(srv.pid_dir), os.listdir(srv.pid_dir))
    nc = sc_a.get("error", {}).get("next_call", {})
    check("FP7137 (issue 3) map_load_in_progress carries next_call: the same instances_launch, after_s, a larger timeout_s",
          nc.get("tool") == "instances_launch" and nc.get("arguments", {}).get("count") == launch_args().get("count") and nc.get("arguments", {}).get("timeout_s", 0) > 10
          and nc.get("after_s", 0) > 0 and json_equal(res_a["content"][0]["text"], sc_a), nc)
    a.close(); b.close(); srv.stop()
    # 11. Kill switch: the same two bridges, no wait either way.
    port, env, srv = fp_setup(workaround="0", hold={"*": 3.0})
    a, b = Bridge(port, env), Bridge(port, env)
    rid_b = fp_call(b, "map_load", {"map": "gm_k", "timeout_s": 60}, 60)
    end = time.time() + 10
    while not srv.map_log and time.time() < end: time.sleep(0.05)
    res_a, sc_a = fp_result(a, fp_call(a, "instances_launch", launch_args(), 60), 60)
    done_b = srv.map_log[0][2]
    check("FP7137 kill switch off: the launch does not wait for the load", not res_a.get("isError") and nowait(sc_a) and (done_b is None or (pid_times(srv) or [0])[0] < done_b), {"sc": sc_a, "done_b": done_b})
    res_b, sc_b = fp_result(b, rid_b, 10)
    res_b, sc_b = fp_result(b, fp_call(b, "map_load", {"map": "gm_l", "timeout_s": 60}, 60), 20)
    check("FP7137 kill switch off: map_load right after a launch does not wait", nowait(sc_b) and not res_b.get("isError"), sc_b)
    a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
    a.close(); b.close(); srv.stop()
    # 12. FP7137 (B5): instances_launch {map} loads after the settle delay and at most 2 maps at a time; with the kill
    # switch off all 3 at once and no wait.
    for off in (False, True):
        port, env, srv = fp_setup(workaround="0" if off else None, hold={"*": 1.2})
        a = Bridge(port, env)
        res_a, sc_a = fp_result(a, fp_call(a, "instances_launch", launch_args(count=3, map="gm_m", timeout_s=60), 90), 90)
        ins = sc_a.get("instances", [])
        last_pid = (pid_times(srv) or [0])[-1]
        first_load = min([m[1] for m in srv.map_log] or [0])
        tag = "FP7137 kill switch off: " if off else "FP7137 "
        check(tag + "instances_launch {map, count 3}: all three loaded", not res_a.get("isError") and len(ins) == 3 and all(i.get("map") == "gm_m" for i in ins) and len(srv.map_log) == 3, sc_a)
        if off:
            check(tag + "the three loads overlap (3 at once) and nobody waited", srv.map_max == 3 and all(nowait(i) for i in ins), {"max": srv.map_max, "ins": ins})
        else:
            check(tag + "at most 2 maps load at the same time", srv.map_max == 2, srv.map_max)
            check(tag + "no load starts before the settle delay (2.5 s here) after the last process start", first_load - last_pid >= 2.0, {"gap": first_load - last_pid})
        a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
        a.close(); srv.stop()
    # 13. Issue #41: instances_launch always says what it waited (waited_s 0 / waited_reason null when nothing), how long the call took
    # (duration_s) and how long the games took to start (load_s); with a map each instance has its own waited_s / waited_reason / load_s.
    port, env, srv = fp_setup(hold={"*": 1.2})
    a = Bridge(port, env)
    res, sc = fp_result(a, fp_call(a, "instances_launch", launch_args(), 60), 60)
    check("FP7137 (issue 41) instances_launch without a map, nothing waited: waited_s 0, waited_reason null, load_s > 0, duration_s >= load_s, text twin",
          not res.get("isError") and nowait(sc) and sc.get("load_s", 0) > 0 and sc.get("duration_s", 0) >= sc.get("load_s", 1e9) and json_equal(res["content"][0]["text"], sc), sc)
    check("FP7137 (issue 41) ... and no per-instance wait fields without a map", all("waited_s" not in i and "load_s" not in i for i in sc.get("instances", [])), sc.get("instances"))
    a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
    a.close(); srv.stop()
    for off in (False, True):
        port, env, srv = fp_setup(workaround="0" if off else None, hold={"*": 1.2})
        a = Bridge(port, env)
        res, sc = fp_result(a, fp_call(a, "instances_launch", launch_args(count=2, map="gm_o", timeout_s=60), 90), 90)
        ins = sc.get("instances", [])
        tag = "FP7137 (issue 41) kill switch off: " if off else "FP7137 (issue 41) "
        check(tag + "instances_launch {map, count 2}: top level waited_s 0 / waited_reason null, load_s > 0, duration_s covers load_s and the map loads",
              not res.get("isError") and len(ins) == 2 and nowait(sc) and sc.get("load_s", 0) > 0 and sc.get("duration_s", 0) >= sc.get("load_s", 1e9) + 1.0 and json_equal(res["content"][0]["text"], sc), sc)
        check(tag + "each instance has waited_s, waited_reason and load_s (the game's 1.2 s)",
              all("waited_s" in i and "waited_reason" in i and abs(i.get("load_s", -1) - 1.2) < 0.2 for i in ins), ins)
        if off:
            check(tag + "no instance waited: 0 and null", all(nowait(i) for i in ins), ins)
        else:
            waited = [i for i in ins if i.get("waited_s", 0) > 0.3]
            check(tag + "an instance that waited for the settle delay says so: waited_s > 0 and a reason (the others 0 and null)",
                  waited and all(i.get("waited_reason") for i in waited) and all(nowait(i) for i in ins if i not in waited), ins)
        a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
        a.close(); srv.stop()
    # A launch that waited for a map load of another bridge: the wait is the call's (top level), the games' own start is load_s.
    port, env, srv = fp_setup(hold={"*": 3.0})
    a, b = Bridge(port, env), Bridge(port, env)
    rid_b = fp_call(b, "map_load", {"map": "gm_p", "timeout_s": 60}, 60)
    end = time.time() + 10
    while not srv.map_log and time.time() < end: time.sleep(0.05)
    res_a, sc_a = fp_result(a, fp_call(a, "instances_launch", launch_args(), 60), 60)
    fp_result(b, rid_b, 10)
    check("FP7137 (issue 41) a launch that waited: waited_s >= 1.5 and its reason at the top, duration_s >= waited_s + load_s",
          not res_a.get("isError") and sc_a.get("waited_s", 0) >= 1.5 and "map" in (sc_a.get("waited_reason") or "")
          and sc_a.get("duration_s", 0) >= sc_a.get("waited_s", 0) + sc_a.get("load_s", 1e9) - 0.2 and json_equal(res_a["content"][0]["text"], sc_a), sc_a)
    a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
    a.close(); b.close(); srv.stop()
    shutil.rmtree(game, ignore_errors=True)



def case_unseen_loads():
    """Issue #7 (FP7137): a map load the bridge does not see (console `map`, Lua, a script talking HTTP to the game) is
    known from the games' heartbeat (`loading` in instances_list). instances_launch waits for it (reason
    map_load_outside_bridge, waited_s), fails cleanly at its timeout, obeys the kill switch; map_load lists the other
    games that were loading. The fake game server plays the games; the launches use the stand-in game (Windows)."""
    print("== UNSEEN: map loads the bridge does not see (issue #7)", flush=True)
    import shutil
    hand = lambda loading: {"id": "by-hand", "pid": 1, "port": 1, "mode": "client", "state": "running", "loading": loading}
    # Issue #7: map_load says which other games were loading (it does not wait for them: only launches matter).
    port, env, srv = fp_setup()
    b = Bridge(port, env)
    srv.extra_instances = [hand(True)]
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_a", "timeout_s": 30}, 30), 15)
    check("UNSEEN map_load lists the other game that was loading, and does not wait for it",
          not res.get("isError") and sc.get("other_games_loading") == ["by-hand"] and nowait(sc)
          and json.loads(res["content"][0]["text"]).get("other_games_loading") == ["by-hand"], res)
    srv.extra_instances = [hand(False)]
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_b", "timeout_s": 30}, 30), 15)
    check("UNSEEN map_load: no other game loading, nothing reported", not res.get("isError") and "other_games_loading" not in sc, sc)
    srv.extra_instances = [hand(True)]
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_c", "instance": "by-hand", "timeout_s": 30}, 30), 15)
    check("UNSEEN map_load targeting the game that loads does not list it as another game", not res.get("isError") and "other_games_loading" not in sc, sc)
    b.close(); srv.stop()
    port, env, srv = fp_setup(workaround="0")
    b = Bridge(port, env)
    srv.extra_instances = [hand(True)]
    res, sc = fp_result(b, fp_call(b, "map_load", {"map": "gm_d", "timeout_s": 30}, 30), 15)
    check("UNSEEN kill switch off: map_load reports nothing", not res.get("isError") and "other_games_loading" not in sc, sc)
    b.close(); srv.stop()

    if os.name != "nt":
        print("   (the launch scenarios are Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("UNSEEN stand-in game built next to the bridge", False, fake)
        return
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    launch_args = lambda **kw: dict({"count": 1, "owner": "unseen", "timeout_s": 40, "game_dir": game}, **kw)
    pid_times = lambda srv: sorted(os.path.getmtime(os.path.join(srv.pid_dir, f)) for f in os.listdir(srv.pid_dir))

    # Issue #7: a game loads a map the bridge never saw: the launch waits until it is over, then starts.
    port, env, srv = fp_setup()
    a = Bridge(port, env)
    srv.extra_instances = [hand(True)]
    t0 = time.time()
    rid = fp_call(a, "instances_launch", launch_args(), 60, token="U1")
    time.sleep(2.0)
    check("UNSEEN the launch waits while a game loads outside the bridge (no game started yet)", not os.listdir(srv.pid_dir), os.listdir(srv.pid_dir))
    check("UNSEEN the wait is reported as progress", any("map_load_outside_bridge" in m for m in fp_progress(a, "U1")), fp_progress(a, "U1"))
    srv.extra_instances = [hand(False)]
    flipped = time.time()
    res, sc = fp_result(a, rid, 60)
    first_pid = (pid_times(srv) or [0])[0]
    check("UNSEEN once the load is over the launch goes ahead, with waited_s and waited_reason",
          not res.get("isError") and first_pid >= flipped - 0.1 and sc.get("waited_s", 0) >= 1.5 and "map_load_outside_bridge" in sc.get("waited_reason", "") and "by-hand" in sc.get("waited_reason", ""),
          {"first_pid": first_pid, "flipped": flipped, "sc": sc})
    # No game loading: no wait.
    a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
    res, sc = fp_result(a, fp_call(a, "instances_launch", launch_args(), 60), 60)
    check("UNSEEN no game loading: no wait", not res.get("isError") and nowait(sc), sc)
    a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
    a.close(); srv.stop()
    # Issue #7: a load that never ends: the launch fails at its timeout, nothing is started.
    port, env, srv = fp_setup()
    a = Bridge(port, env)
    srv.extra_instances = [hand(True)]
    t1 = time.time()
    res, sc = fp_result(a, fp_call(a, "instances_launch", launch_args(timeout_s=10), 30), 30)
    check("UNSEEN a launch blocked past timeout_s fails with map_load_in_progress and waited_s",
          res.get("isError") and sc.get("error", {}).get("code") == "map_load_in_progress" and 8 <= sc.get("waited_s", 0) <= 14
          and "map_load_outside_bridge" in sc.get("waited_reason", "") and time.time() - t1 < 18, sc)
    check("UNSEEN ... and no game was started", not os.listdir(srv.pid_dir), os.listdir(srv.pid_dir))
    a.close(); srv.stop()
    # Issue #7: the game that answers instances_list is the bridge's own client loading through the bridge: that load
    # is the bridge's (a seeded entry), the reason is the registered one, not "outside".
    port, env, srv = fp_setup()
    a = Bridge(port, env)
    srv.extra_instances = [hand(True)]
    fp_seed(env, [("M", os.getpid(), 60, "map:gm_mine")])
    res, sc = fp_result(a, fp_call(a, "instances_launch", launch_args(timeout_s=10), 30), 30)
    check("UNSEEN a load registered by a bridge keeps the registered reason", res.get("isError") and "map:gm_mine" in sc.get("waited_reason", "") and "map_load_outside_bridge" not in sc.get("waited_reason", ""), sc)
    a.close(); srv.stop()
    # Issue #7: kill switch.
    port, env, srv = fp_setup(workaround="0")
    a = Bridge(port, env)
    srv.extra_instances = [hand(True)]
    res, sc = fp_result(a, fp_call(a, "instances_launch", launch_args(), 60), 60)
    check("UNSEEN kill switch off: the launch does not wait", not res.get("isError") and nowait(sc), sc)
    a.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 20)
    a.close(); srv.stop()
    shutil.rmtree(game, ignore_errors=True)


def case_launch():
    """Live (Windows, Steam running, no other game): starts 2 light clients with a map, uses the default instance,
    closes them. Note: the game saves their window size as its video setting (documented)."""
    print("== LAUNCH: instances_launch / instance_select / instances_close (live)", flush=True)
    b = Bridge(27080)
    rid = b.start("tools/call", {"name": "instances_launch", "arguments": {"count": 2, "map": "gm_construct"}, "_meta": {"progressToken": "L"}})
    r = b.wait(rid, 300)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    ins = sc.get("instances", [])
    check("LAUNCH 2 clients answered with ids, pids and ports", len(ins) == 2 and all(i.get("instance") and i.get("pid") for i in ins), sc)
    check("LAUNCH map loaded on both", all(i.get("map") == "gm_construct" for i in ins), ins)
    with b.lock: progs = [m for m in b.notes if m.get("method") == "notifications/progress" and m["params"]["progressToken"] == "L"]
    check("LAUNCH progress reported", len(progs) >= 2, len(progs))
    if len(ins) == 2:
        target = ins[1]["instance"]
        b.req("tools/call", {"name": "instance_select", "arguments": {"instance": target}})
        r = b.req("tools/call", {"name": "status", "arguments": {}}, 20)
        check("LAUNCH a call without instance reaches the default one", r and r["result"]["structuredContent"].get("answered_by") == target, r)
        r = b.req("tools/call", {"name": "lua_exec", "arguments": {"realm": "client", "code": "return ScrW(), ScrH()"}}, 20)
        check("LAUNCH light preset window is 640x360", r and r["result"]["structuredContent"].get("values") == [640, 360], r)
    pids = [i.get("pid") for i in ins]
    r = b.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 30)
    check("LAUNCH instances_close all closes both", r and len(r["result"]["structuredContent"].get("closed", [])) == 2, r)
    time.sleep(2)
    check("LAUNCH their processes are gone", not any(alive(p) for p in pids if p), [p for p in pids if p and alive(p)])
    b.close()


def case_b():
    print("== B: live game on 27080 (read-only)", flush=True)
    b = Bridge(27080)
    r = b.req("initialize", INIT)
    res = (r or {}).get("result", {})
    check("B initialize from game", "gmod" in json.dumps(res.get("serverInfo", {})).lower() and len(res.get("instructions", "")) > 200, res.get("serverInfo"))
    b.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    r = b.req("tools/list")
    tools = [t["name"] for t in (r or {}).get("result", {}).get("tools", [])]
    check("B tools/list live (>40 tools)", len(tools) > 40, tools[:5])
    r = b.req("tools/call", {"name": "instances_list", "arguments": {}})
    check("B instances_list", r and not r["result"].get("isError") and "instances" in r["result"]["structuredContent"], r)
    me = next(i["id"] for i in r["result"]["structuredContent"]["instances"] if i.get("self"))
    rid = b.start("tools/call", {"name": "wait_frames", "arguments": {"n": 240, "instance": me}, "_meta": {"progressToken": "p1"}})
    r = b.wait(rid, 30)
    check("B wait_frames result", r and not r["result"].get("isError"), r)
    with b.lock: progs = [m for m in b.notes if m.get("method") == "notifications/progress"]
    check("B progress notifications relayed", len(progs) > 0)
    r = b.req("server/discover", {"_meta": modern_meta()})
    check("B server/discover", r and MODERN in r["result"].get("supportedVersions", []), r)
    r = b.req("tools/call", {"name": "status", "arguments": {"instance": me}, "_meta": modern_meta()})
    res = (r or {}).get("result", {})
    check("B modern tools/call status", res.get("resultType") == "complete" and not res.get("isError"), r)
    r = b.req("tools/call", {"name": "console_exec", "arguments": {"command": "echo hi"}, "_meta": modern_meta()})
    check("B bad argument -> invalid_params", "invalid_params" in json.dumps((r or {}).get("result", {})), r)
    sub = b.start("subscriptions/listen", {"_meta": modern_meta(), "notifications": {"toolsListChanged": True, "resourceSubscriptions": ["gmod://console", "gmod://nope"]}})
    time.sleep(1.5)
    with b.lock: ack = [n for n in b.notes if n.get("method") == "notifications/subscriptions/acknowledged"]
    hon = ack[0]["params"]["notifications"] if ack else {}
    check("B listen: the game's resource subscriptions honored through the bridge", hon.get("resourceSubscriptions") == ["gmod://console"] and hon.get("toolsListChanged") is True, ack)
    b.send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": sub}})
    check("B cancelled listen: no response", b.wait(sub, 1.0) is None)
    b.close()


class Relay(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        h = {k: v for k, v in self.headers.items() if k.lower() not in ("host", "content-length", "connection")}
        req = urllib.request.Request("http://127.0.0.1:27080/mcp", data=body, headers=h, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                data, code, ct = r.read(), r.status, r.headers.get("Content-Type", "application/json")
        except urllib.error.HTTPError as e:
            data, code, ct = e.read(), e.code, e.headers.get("Content-Type", "application/json")
        self.send_response(code); self.send_header("Content-Type", ct); self.send_header("Content-Length", str(len(data)))
        self.end_headers(); self.wfile.write(data)

    def log_message(self, *a): pass


def case_c():
    print("== C: live game appears mid-session", flush=True)
    port = free_port()
    b = Bridge(port)
    b.req("initialize", INIT)
    b.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    r = b.req("tools/list")
    check("C tools/list while down", r and "result" in r, r)
    srv = socketserver.ThreadingTCPServer(("127.0.0.1", port), Relay)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    check("C list_changed sent when the game appears", b.wait_notif("notifications/tools/list_changed", 10))
    r = b.req("tools/list")
    check("C tools/list now live", r and len(r["result"]["tools"]) > 40, r)
    srv.shutdown(); srv.server_close()
    r = b.req("tools/call", {"name": "status", "arguments": {}})
    check("C call after the game left says not running", r and "game_not_running" in json.dumps(r), r)
    b.close()

    print("== C2: live game appears mid-session, 2026-07-28 client", flush=True)
    port = free_port()
    b = Bridge(port)
    sub = b.start("subscriptions/listen", {"_meta": modern_meta(), "notifications": {"toolsListChanged": True}})
    r = b.req("tools/list", {"_meta": modern_meta()})
    check("C2 offline list", r and r["result"].get("resultType") == "complete", r)
    srv = socketserver.ThreadingTCPServer(("127.0.0.1", port), Relay)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    ok = b.wait_notif("notifications/tools/list_changed", 10)
    with b.lock: lc = [n for n in b.notes if n.get("method") == "notifications/tools/list_changed"]
    check("C2 list_changed on the subscription", ok and lc[0]["params"]["_meta"].get("io.modelcontextprotocol/subscriptionId") == sub, lc)
    r = b.req("tools/list", {"_meta": modern_meta()})
    check("C2 live list", r and len(r["result"].get("tools", [])) > 40, r)
    srv.shutdown(); srv.server_close()
    b.close()


def case_retex():
    """Live (one game with gmod-mcp on 27080, a map loaded; give `instance` with RETEX_INSTANCE if several run):
    the 2026-11-14 field feedback changes that need parameters older clients do not send."""
    print("== RETEX: live checks of the 2026-11-14 field feedback changes", flush=True)
    b = Bridge(27080)
    inst = os.environ.get("RETEX_INSTANCE")

    def call(tool, args, timeout=60):
        a = dict(args)
        if inst: a["instance"] = inst
        r = b.req("tools/call", {"name": tool, "arguments": a}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), bool(res.get("isError"))

    def ex(code, **kw):
        return call("lua_exec", dict(kw, realm=kw.get("realm", "server"), code=code))

    srcds = call("status", {"fields": ["mode"]})[0].get("mode") == "srcds"

    sc, err = ex("return string.rep('x', 70000)", max_string=100)
    check("RETEX explicit max_string cuts and says truncated", not err and sc.get("truncated") == 1 and sc["values"][0].get("length") == 70000, sc)
    sc, err = ex("return {{{{1}}}}", depth=2)
    check("RETEX explicit depth cuts and says truncated", not err and sc.get("truncated") == 1, sc)
    sc, err = ex("return debug.getinfo(1, 'S').short_src", chunkname="@addons/pba/lua/pba/x.lua")
    check("RETEX chunkname is the source", sc.get("values") == ["addons/pba/lua/pba/x.lua"], sc)
    sc, err = ex("local t = {} for i = 1, 3000000 do t[i] = i end return t", timeout_s=60)
    check("RETEX a result of 3 million values fails with result_too_large", err and "result_too_large" in json.dumps(sc), str(sc)[:300])
    # lua_job: async, status, concurrent, cancel, fresh_env.
    sc, err = call("lua_job", {"realm": "server", "async": True, "code": "job:sleep(1) return args.v", "args": {"v": 7}})
    jid = sc.get("job_id")
    check("RETEX async lua_job returns its id at once", not err and jid and sc.get("state") == "running", sc)
    sc2, _ = call("lua_job", {"realm": "server", "async": True, "code": "job:sleep(30) return 1"})
    check("RETEX a second job in the same realm reports the first in concurrent_jobs",
          any(c.get("id") == jid for c in sc2.get("concurrent_jobs", [])), sc2)
    sc, err = call("lua_job_status", {})
    check("RETEX lua_job_status without id lists both", {jid, sc2.get("job_id")} <= {j.get("id") for j in sc.get("jobs", [])}, sc)
    sc, err = call("lua_job_status", {"id": jid, "wait_s": 10})
    check("RETEX lua_job_status waits for the end and returns the result", not err and sc.get("values") == [7], sc)
    sc, err = call("lua_job_status", {"id": jid})
    check("RETEX a collected job can be read again, marked (issue #51)", not err and sc.get("values") == [7] and sc.get("already_delivered"), sc)
    sc, err = call("lua_job_cancel", {"id": sc2.get("job_id")})
    check("RETEX lua_job_cancel stops a sleeping job", not err and sc.get("cancelled") is True, sc)
    sc, err = call("lua_job_status", {"id": sc2.get("job_id"), "wait_s": 5})
    check("RETEX the cancelled job ends as cancelled", err and "cancelled" in json.dumps(sc), sc)
    call("lua_job", {"realm": "server", "fresh_env": True, "code": "__RETEX_FRESH = 1 return 1"})
    sc, err = ex("return __RETEX_FRESH == nil")
    check("RETEX fresh_env keeps the job's globals out of _G", sc.get("values") == [True], sc)
    call("lua_job", {"realm": "server", "code": "__RETEX_SHARED = 1 return 1"})
    sc, err = ex("local v = __RETEX_SHARED __RETEX_SHARED = nil return v")
    check("RETEX without fresh_env the global lands in _G", sc.get("values") == [1], sc)
    # Files: absolute path, chunk name, fields.
    tmp = os.path.join(tempfile.mkdtemp(prefix="gmcp-retex-"), "verdict.lua")
    with open(tmp, "w") as f: f.write("return { pass = 3, fails = 0, big = string.rep('z', 1000), src = debug.getinfo(1, 'S').short_src }\n")
    sc, err = call("lua_exec_file", {"realm": "server", "path": tmp, "chunkname": "@addons/x/lua/verdict.lua", "fields": ["pass", "fails", "src"]})
    v = (sc.get("values") or [{}])[0]
    check("RETEX lua_exec_file: absolute path, chunkname, fields", not err and v == {"pass": 3, "fails": 0, "src": "addons/x/lua/verdict.lua"}, sc)
    # Issue #36: `fields` with no key of the returned table: the values come back whole (never {}), with a note; same for the three tools.
    sc, err = ex("return { total = 5, failed = 2 }", fields=["pass", "fails"])
    check("Issue #36 lua_exec: fields without a matching key returns the table whole", not err and sc.get("values") == [{"total": 5, "failed": 2}]
          and "total" in sc.get("fields_note", ""), sc)
    sc, err = call("lua_exec_file", {"realm": "server", "path": tmp, "fields": ["nothing", "here"]})
    check("Issue #36 lua_exec_file: fields without a matching key returns the table whole", not err and (sc.get("values") or [{}])[0].get("pass") == 3
          and "fields_note" in sc, sc)
    sc, err = call("lua_job", {"realm": "server", "code": "return { total = 5, failed = 2 }", "fields": ["pass", "fails"]})
    check("Issue #36 lua_job: fields without a matching key returns the table whole", not err and sc.get("values") == [{"total": 5, "failed": 2}]
          and "fields_note" in sc, sc)
    # Errors of the current map only.
    ex("timer.Simple(0, function() error('retex current map error') end)")
    time.sleep(1)
    sc, err = call("errors_since", {"cursor": 0, "since_map_load": True, "group_by": "none"})
    errs = sc.get("errors", [])
    check("RETEX errors_since since_map_load: current map's errors, tagged", errs and all(e.get("map_load") == sc.get("map_load") for e in errs)
          and any("retex current map error" in e.get("message", "") for e in errs), sc)
    # status fields.
    sc, err = call("status", {"fields": ["map", "fps_max", "host_timescale"]})
    check("RETEX status fields keeps only those keys", set(sc) - {"answered_by", "relayed_by"} == {"map", "fps_max", "host_timescale", "projected"}, sc)
    # console_exec: regex filter, unknown command, archived convar warning (read only: no value given).
    # (echo is blocked from server Lua, and srcds has no engine path: use two convars.)
    sc, err = call("console_exec", {"realm": "server", "cmd": "sv_gravity 600; sv_friction 8", "regex": "sv_friction"})
    check("RETEX console_exec runs both statements, regex keeps one line",
          not err and len(sc.get("statements", [])) == 2 and len(sc.get("output", [])) <= 1
          and all("sv_friction" in l["text"] for l in sc.get("output", [])) and set(sc.get("convars", {})) == {"sv_gravity", "sv_friction"}, sc)
    sc, err = call("console_exec", {"realm": "server", "cmd": "retex_typo_cmd 1"})
    check("RETEX unknown command is an error", err and "unknown_command" in json.dumps(sc), sc)
    if not srcds:  # an archived client convar, read only (no value given)
        sc, err = call("console_exec", {"realm": "menu", "cmd": "fov_desired"})
        c = sc.get("convars", {}).get("fov_desired", {})
        check("RETEX naming an archived convar reads it back with a warning", not err and c.get("number") is not None and "ARCHIVE" in c.get("warning", ""), sc)
    sc, err = call("convar_get", {"name": "sv_gravity", "realm": "server"})
    check("RETEX convar_get gives the number", sc.get("number") == 600, sc)
    b.close()


def case_lua_mount_live():
    """Live (Windows, Steam running, no other game): O-6 two clients launched with two different mounted folders and one
    without; O-8 same file name and time in the game and the mounted folder, with and without empty_cache. Folders come from
    LUA_MOUNT_A / LUA_MOUNT_B (each holds lua/mcpagent_tmp/ovtest_shared.lua returning its own tag) and the game's
    lua/mcpagent_tmp/ovtest_shared.lua returns "main"."""
    print("== LUA_MOUNT LIVE: per-instance mounted folders (O-6, O-8)", flush=True)
    a, bdir = os.environ["LUA_MOUNT_A"], os.environ["LUA_MOUNT_B"]
    b = Bridge(27080)

    def call(tool, args, timeout=300):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), bool(res.get("isError"))

    ids = {}
    for tag, ov in (("A", a), ("B", bdir), ("none", None)):
        args = {"count": 1, "map": "gm_construct", "owner": "mount-live", "sound": False}
        if ov: args["lua_mount"] = ov
        sc, err = call("instances_launch", args)
        ins = sc.get("instances", [])
        check("MOUNTLIVE client %s launched with map" % tag, not err and len(ins) == 1 and ins[0].get("map") == "gm_construct", sc)
        if ins: ids[tag] = ins[0]["instance"]
    expect = {"A": "branch", "B": "branch2", "none": "main"}
    for tag, inst in ids.items():
        sc, err = call("lua_exec", {"instance": inst, "realm": "server", "code": "return include('mcpagent_tmp/ovtest_shared.lua'), OVTEST_AUTORUN"})
        check("MOUNTLIVE client %s runs its own copy (%s)" % (tag, expect[tag]), sc.get("values", [None])[0] == expect[tag], sc)
        sc, err = call("lua_exec", {"instance": inst, "realm": "client", "code": "return OVTEST_AUTORUN"})
        check("MOUNTLIVE client %s client realm" % tag, (sc.get("values") or [None])[0] == ({"A": "client from mounted folder", "B": "client from mounted folder 2"}.get(tag)), sc)
    # O-8: same name and time in the game and mounted folder A: which copy does include() return?
    if "A" in ids:
        game_copy = os.path.join(os.environ["GMOD_LUA_TMP"], "ovtest_shared.lua")
        ov_copy = os.path.join(a, "lua", "mcpagent_tmp", "ovtest_shared.lua")
        st = os.stat(game_copy)
        os.utime(ov_copy, (st.st_atime, st.st_mtime))
        for ec in (False, True):
            call("lua_mount", {"instance": ids["A"], "path": a, "empty_cache": ec})
            sc, err = call("lua_exec", {"instance": ids["A"], "realm": "server", "code": "return include('mcpagent_tmp/ovtest_shared.lua')"})
            print("   O-8 same mtime, empty_cache=%s -> include returns %r" % (ec, sc.get("values")), flush=True)
            check("MOUNTLIVE O-8 same name and time, empty_cache=%s: the mounted folder copy wins" % ec, sc.get("values") == ["branch"], sc)
    call("instances_close", {"owner": "mount-live"}, 60)
    b.close()


def case_edge_live():
    """Live edge cases (Windows, Steam running, no other game): async jobs and map loads, cancel twice, yield inside
    pcall, 100 async jobs, mounted folder switch / removal / deleted folder / accented path, closing a client while it loads."""
    print("== EDGE LIVE: corner cases against a real client", flush=True)
    import shutil
    b = Bridge(27080)

    def call(tool, args, timeout=300):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), bool(res.get("isError"))

    sc, err = call("instances_launch", {"count": 1, "map": "gm_construct", "owner": "edge-live", "sound": False})
    inst = (sc.get("instances") or [{}])[0].get("instance")
    check("EDGE client launched", not err and inst, sc)
    if not inst:
        b.close(); return
    I = {"instance": inst}

    # Jobs.
    sc, err = call("lua_job", dict(I, realm="server", code="local ok, v = pcall(function() job:frames(3) return 7 end) return ok, v"))
    check("EDGE job:frames inside pcall resumes and returns", not err and sc.get("values") == [True, 7], sc)
    sc, err = call("lua_job", dict(I, realm="server", **{"async": True}, code="job:sleep(60) return 1"))
    jid = sc.get("job_id")
    sc1, err1 = call("lua_job_cancel", dict(I, id=jid))
    sc2, err2 = call("lua_job_cancel", dict(I, id=jid))
    check("EDGE cancel twice: both answer, no crash", not err1 and not err2, [sc1, sc2])
    ids = []
    for k in range(100):
        sc, err = call("lua_job", dict(I, realm="server", **{"async": True}, code="job:frames(1 + args.k % 5) return args.k", args={"k": k}), 30)
        ids.append(sc.get("job_id"))
    vals = []
    for jid2 in ids:
        sc, err = call("lua_job_status", dict(I, id=jid2, wait_s=20), 40)
        vals.append((sc.get("values") or [None])[0])
    check("EDGE 100 async jobs all return their own value", vals == list(range(100)), vals[:10])
    sc, err = call("lua_job", dict(I, realm="server", **{"async": True}, code="job:sleep(120) return 1"))
    jid3 = sc.get("job_id")
    call("map_load", dict(I, map="gm_construct", timeout_s=120), 180)
    sc, err = call("lua_job_status", dict(I, id=jid3))
    check("EDGE async job of a realm destroyed by map_load: a clear error", err and ("not_found" in json.dumps(sc) or "realm" in json.dumps(sc)), sc)

    # Mounted folder corner cases.
    base = tempfile.mkdtemp(prefix="gmcp-edge-")
    ova = os.path.join(base, "ov A")
    ovb = os.path.join(base, "ovB")
    for d, tag in ((ova, "edgeA"), (ovb, "edgeB")):
        os.makedirs(os.path.join(d, "lua", "mcpagent_tmp"))
        with open(os.path.join(d, "lua", "mcpagent_tmp", "edge_ov.lua"), "w", encoding="utf-8") as f:
            f.write("return '%s'\n" % tag)
    sc, err = call("lua_mount", dict(I, path=None))
    check("EDGE removing a mounted folder when none is set is fine", not err, sc)
    sc, err = call("lua_mount", dict(I, path=ova))
    check("EDGE mounted folder with spaces and an accent in the path", not err and sc.get("mount_hook") is True, sc)
    sc, err = call("lua_mount", dict(I, path=ovb))
    check("EDGE switching A -> B without a map load: A removed", not err and sc.get("removed", {}).get("lsv:lua") is True, sc)
    call("map_load", dict(I, map="gm_construct", timeout_s=120), 180)
    sc, err = call("lua_exec", dict(I, realm="server", code="return include('mcpagent_tmp/edge_ov.lua')"))
    check("EDGE after the map load B is served, not A", sc.get("values") == ["edgeB"], sc)
    shutil.rmtree(ovb, ignore_errors=True)
    call("map_load", dict(I, map="gm_construct", timeout_s=120), 180)
    sc, err = call("lua_exec", dict(I, realm="server", code="return GAMEMODE ~= nil, file.Exists('mcpagent_tmp/edge_ov.lua', 'LUA')"))
    check("EDGE mounted folder deleted while set: the map still loads, the file is just gone", sc.get("values") == [True, False], sc)
    sc, err = call("lua_mount", dict(I))
    check("EDGE mounted folder status still answers (base Lua mounted)", not err and sc.get("base_lua_mounted") is True, sc)
    call("lua_mount", dict(I, path=None))
    shutil.rmtree(base, ignore_errors=True)

    # Close a client while it is still loading its map.
    rid = b.start("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "map": "gm_construct", "owner": "edge-loading", "sound": False}})
    time.sleep(8)
    sc, err = call("instances_close", {"owner": "edge-loading"}, 60)
    r = b.wait(rid, 300)
    check("EDGE closing a client by owner while instances_launch waits: the launch call ends (no hang)", r is not None, r)
    time.sleep(2)
    sc, err = call("instances_list", {"owner": "edge-loading"})
    check("EDGE the closed loading client is gone", not sc.get("instances") and not sc.get("launched_not_answering"), sc)

    call("instances_close", {"owner": "edge-live"}, 60)
    b.close()


def case_lua_mount_ecosystem():
    """Live (Windows, Steam running, no other game): every way Lua is loaded, with a mounted Lua folder holding an
    addon that exists nowhere else (autorun + shared + server + client files)."""
    print("== LUA_MOUNT ECOSYSTEM: the Lua tools and engine paths with a mounted folder", flush=True)
    base = tempfile.mkdtemp(prefix="gmcp-ovx-")
    ov = os.path.join(base, "my addon wt")
    files = {
        "lua/autorun/ovx_init.lua": 'AddCSLuaFile()\nAddCSLuaFile("ovx/sh.lua")\nAddCSLuaFile("ovx/cl.lua")\ninclude("ovx/sh.lua")\n'
                                    'if SERVER then include("ovx/sv.lua") else include("ovx/cl.lua") end\n',
        "lua/ovx/sh.lua": 'OVX = OVX or {}\nfunction OVX.Shared() return "sh v1" end\n',
        "lua/ovx/sv.lua": 'function OVX.Server() return "sv v1" end\n',
        "lua/ovx/cl.lua": 'function OVX.Client() return "cl v1" end\n',
        "gamemodes/ovxgm/gamemode/shared.lua": 'return "gm from the mounted folder"\n',
    }
    for rel, text in files.items():
        os.makedirs(os.path.dirname(os.path.join(ov, rel)), exist_ok=True)
        with open(os.path.join(ov, rel), "w", encoding="utf-8") as f: f.write(text)
    b = Bridge(27080)

    def call(tool, args, timeout=300):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), bool(res.get("isError"))

    sc, err = call("instances_launch", {"count": 1, "map": "gm_construct", "owner": "ovx", "sound": False, "lua_mount": ov})
    inst = (sc.get("instances") or [{}])[0].get("instance")
    check("OVX client launched with the folder from its first map", not err and inst and sc.get("lua_mount"), sc)
    if not inst:
        b.close(); return
    I = {"instance": inst}
    sc, err = call("lua_exec", dict(I, realm="server", code="return OVX.Shared(), OVX.Server(), debug.getinfo(OVX.Shared, 'S').source"))
    check("OVX server: autorun, include, engine name @lua/...", sc.get("values") == ["sh v1", "sv v1", "@lua/ovx/sh.lua"], sc)
    sc, err = call("lua_exec", dict(I, realm="client", code="return OVX.Shared(), OVX.Client(), OVX.Server == nil"))
    check("OVX client realm: AddCSLuaFile copies from the folder, server file not sent", sc.get("values") == ["sh v1", "cl v1", True], sc)
    sc, err = call("lua_exec", dict(I, realm="server", code="local f = CompileFile('ovxgm/gamemode/shared.lua') return file.Exists('ovxgm/gamemode/shared.lua', 'LUA'), f and f()"))
    check("OVX <folder>/gamemodes/ is searched too (gamemode files by their gamemodes-relative path)",
          sc.get("values") == [True, "gm from the mounted folder"], sc)
    sc, err = call("lua_function_source", dict(I, realm="server", expr="OVX.Shared"))
    check("OVX lua_function_source finds the folder's file, matches", sc.get("matches_disk") is True and "my addon wt" in sc.get("file", ""), sc)
    sc, err = call("lua_check", dict(I, realm="server", path="ovx"))
    check("OVX lua_check of a folder that only exists in the mounted folder", not err and sc.get("ok") is True, sc)
    sc, err = call("lua_exec_file", dict(I, realm="server", path="ovx/sv.lua"))
    check("OVX lua_exec_file finds it and names it like the engine", not err and sc.get("chunkname") == "@lua/ovx/sv.lua", sc)
    sc, err = call("lua_job", dict(I, realm="server", path="ovx/sh.lua"))
    check("OVX lua_job {path} finds it", not err, sc)
    sc, err = call("console_exec", dict(I, realm="server", cmd="lua_openscript ovx/sv.lua"))
    check("OVX console lua_openscript finds it", not err and any("ovx/sv.lua" in l["text"] for l in sc.get("output", [])), sc)
    # Edit: no autorefresh; lua_function_source says the running code is stale; lua_reload runs the folder's copy.
    with open(os.path.join(ov, "lua/ovx/sh.lua"), "w", encoding="utf-8") as f:
        f.write('OVX = OVX or {}\nfunction OVX.Shared() return "sh v2" end\n')
    time.sleep(3)
    sc, err = call("lua_exec", dict(I, realm="server", code="return OVX.Shared()"))
    check("OVX no autorefresh: still the old code after an edit", sc.get("values") == ["sh v1"], sc)
    sc, err = call("lua_function_source", dict(I, realm="server", expr="OVX.Shared"))
    check("OVX lua_function_source reports the edit (matches_disk false)", sc.get("matches_disk") is False, sc)
    sc, err = call("lua_reload", dict(I, path="ovx/sh.lua"))
    check("OVX lua_reload runs the folder's copy in server and client", not err and sc.get("ok") is True and "my addon wt" in sc.get("file", ""), sc)
    sc, err = call("lua_exec", dict(I, realm="server", code="return OVX.Shared()"))
    sc2, err2 = call("lua_exec", dict(I, realm="client", code="return OVX.Shared()"))
    check("OVX after lua_reload both realms run v2", sc.get("values") == ["sh v2"] and sc2.get("values") == ["sh v2"], [sc, sc2])
    sc, err = call("lua_function_source", dict(I, realm="server", expr="OVX.Shared"))
    check("OVX lua_function_source matches again", sc.get("matches_disk") is True, sc)
    # Removal: from the next map load the addon is gone (it exists nowhere else).
    call("lua_mount", dict(I, path=None))
    call("map_load", dict(I, map="gm_construct", timeout_s=120), 180)
    sc, err = call("lua_exec", dict(I, realm="server", code="return OVX == nil"))
    check("OVX removed: the next map load runs without it", sc.get("values") == [True], sc)
    sc, err = call("lua_reload", dict(I, path="ovx/sh.lua"))
    check("OVX removed: lua_reload no longer finds the folder's files", err and "not_found" in json.dumps(sc), sc)
    call("instances_close", {"owner": "ovx"}, 60)
    b.close()
    import shutil
    shutil.rmtree(base, ignore_errors=True)


def case_edge():
    """Edge cases of the bridge's own tools, no game (2026-11-14): nothing launched, unicode owners, wrong argument
    types, a mounted folder inside the game folder."""
    print("== EDGE: bridge tools with odd input (no game)", flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    b = Bridge(port, env)

    def call(tool, args, timeout=20):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        if r is None: return None, None
        if "error" in r: return r["error"], True  # JSON-RPC level error (schema)
        res = r.get("result", {})
        return res.get("structuredContent", {}), bool(res.get("isError"))

    sc, err = call("instances_close", {"owner": "nobody"})
    check("EDGE close by owner with nothing launched: an error, nothing closed", err and not (sc or {}).get("closed"), sc)
    sc, err = call("instances_list", {"owner": "équipe-中文"})
    check("EDGE instances_list with a unicode owner and no game: empty, no error", err is False and sc.get("instances") == [] and sc.get("owner_filter") == "équipe-中文", sc)
    # game_dir points nowhere: even if a check regressed, no real game could start from this test.
    nowhere = os.path.join(tempfile.gettempdir(), "gmcp-no-game-here")
    for tool, args, key in (("instances_launch", {"count": "two"}, "count"), ("instances_launch", {"count": 0}, "count"),
                            ("instances_launch", {"count": 99}, "count"), ("instances_launch", {"lua_mount": 5}, "lua_mount"),
                            ("instances_launch", {"preset": "turbo"}, "preset"), ("instances_launch", {"sound": "no"}, "sound"),
                            ("instances_launch", {"map": "../../etc"}, "map"), ("instances_launch", {"bogus": 1}, "bogus"),
                            ("instances_close", {"pids": "abc"}, "pids"), ("instances_close", {"pids": [-1]}, None),
                            ("instances_close", {"owner": 12}, "owner"), ("instances_close", {"instances": "client-1"}, "instances"),
                            ("instance_select", {"instance": 5}, "instance")):
        if tool == "instances_launch": args = dict(args, game_dir=nowhere)
        sc, err = call(tool, args)
        check("EDGE %s %s refused, naming the argument" % (tool, json.dumps(args)),
              err is True and (key is None or key in json.dumps(sc)), sc)
    sc, err = call("instances_launch", {"lua_mount": "relative/path", "game_dir": nowhere})
    check("EDGE lua_mount relative path refused before launching",
          err and ("absolute" in json.dumps(sc) or (os.name != "nt" and "unsupported" in json.dumps(sc))), sc)
    if os.name == "nt":
        import shutil
        game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
        fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
        if os.path.exists(fake): shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
        inside = os.path.join(game, "garrysmod", "addons", "myaddon")
        os.makedirs(os.path.join(inside, "lua"))
        sc, err = call("instances_launch", {"lua_mount": inside, "game_dir": game, "timeout_s": 10}, 30)
        check("EDGE lua_mount inside the game folder refused before launching", err and "inside the game folder" in json.dumps(sc), sc)
        shutil.rmtree(game, ignore_errors=True)
    r = b.req("ping", {}, 5)
    check("EDGE bridge still answers after the odd calls", r is not None and "result" in r, r)
    b.close()


def case_version():
    """Version mismatch between the bridge (the plugin, updated by Claude Code) and the module in the game (not
    updated): the agent must be told on every tool result, even when the game starts after Claude Code connected."""
    print("== VERSION: module in the game older than the bridge", flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    b = Bridge(port, env)
    b.req("initialize", INIT)
    b.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    fake = FakeServer(port, version="0.0.1")   # the game starts AFTER Claude Code connected
    time.sleep(5)                               # the bridge's probe sees it (every 2 s)
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    res = (r or {}).get("result", {})
    sc = res.get("structuredContent", {})
    texts = [c.get("text", "") for c in res.get("content", []) if c.get("type") == "text"]
    first = texts[0] if texts else ""
    bv = bridge_version()
    check("VERSION every tool result carries version_warning naming both versions",
          "0.0.1" in sc.get("version_warning", "") and bv in sc.get("version_warning", ""), sc)
    # Issue #3: no prose block next to the JSON; the warning is a field of the JSON and the text stays the JSON of
    # structuredContent (code-mode hosts parse it), with the warning as its first key so it is read first.
    check("VERSION (issue 3) one text block, the JSON of structuredContent, version_warning first, with what to do",
          len(texts) == 1 and first.startswith('{"version_warning":"') and json_equal(first, sc) and "0.0.1" in first and "skill" in first, texts)
    # Issue #3 (Code Mode): an error result WITHOUT structuredContent whose text is the JSON error: the warning goes into that JSON,
    # no prose block in front of it (Claude Code only sets e.detail when the whole message starts with `{`).
    r = b.req("tools/call", {"name": "jsonerr", "arguments": {}})
    res = (r or {}).get("result", {})
    texts_e = [c.get("text", "") for c in res.get("content", []) if c.get("type") == "text"]
    try: obj_e = json.loads(texts_e[0])
    except (ValueError, IndexError): obj_e = None
    check("VERSION (issue 3 code mode) an error without structuredContent: one text block, still a JSON object starting with `{`, error intact, version_warning inside",
          res.get("isError") is True and len(texts_e) == 1 and texts_e[0].startswith("{") and isinstance(obj_e, dict) and
          obj_e.get("error") == {"code": "fake_error", "message": "fails on purpose", "details": {"n": 1}} and
          "0.0.1" in obj_e.get("version_warning", "") and error_text_problem(res) is None, res)
    check("VERSION the tool's own answer is still there", sc.get("args") == {} and "args" in first, res)
    # The bridge's own tools too (seen in a real update, 2026-11-14: "launch an instance" went through instances_launch
    # and the agent never saw the warning).
    for name, args in (("instance_select", {"instance": None}), ("instances_close", {"owner": "nobody"})):
        r = b.req("tools/call", {"name": name, "arguments": args})
        res = (r or {}).get("result", {})
        t0 = (res.get("content") or [{}])[0].get("text", "")
        check("VERSION the bridge's own %s carries the warning too" % name,
              t0.startswith('{"version_warning":"') and json_equal(t0, res.get("structuredContent")) and "0.0.1" in res.get("structuredContent", {}).get("version_warning", ""), res)
    check("VERSION the warning explains tools missing from the list", "listed" in first or "list" in first, first[:400])
    fake.stop(); b.close()
    # Same version: no warning.
    port, env = free_port(), isolated_config(with_token=True)
    fake = FakeServer(port, version=bv)
    b = Bridge(port, env)
    b.req("initialize", INIT)
    time.sleep(3)
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    res = (r or {}).get("result", {})
    check("VERSION same version: no warning", "version_warning" not in res.get("structuredContent", {}) and
          "version_warning" not in (res.get("content") or [{}])[0].get("text", ""), res)
    fake.stop(); b.close()


def case_errwarn():
    """Issue #15: the bridge (one per caller) turns the game's Lua error figures (_meta on every answer) into a `warnings` entry when
    the game was flooded with errors since this caller's last call; the private _meta key never reaches the client."""
    print("== ERRWARN: Lua error spam warnings (issue 15)", flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    bv = bridge_version()
    fake = FakeServer(port, version=bv)
    b = Bridge(port, env)
    b.req("initialize", INIT)
    time.sleep(3)
    spam = {"count": 300, "message": "lua/x.lua:59: attempt to call method 'GetWeaponSelect' (a nil value)", "source": "lua/x.lua:59",
            "first_time": 100.0, "last_time": 103.0, "hook": "StartCommand / SELJ_sc", "realms": ["client"], "stack": []}
    fake.errors_answer = {"groups": [spam, {"count": 12, "message": "other", "first_time": 101.0, "last_time": 102.0}], "groups_total": 2, "next_cursor": 400, "lost": 0}

    def echo(meta):
        fake.err_meta = meta
        r = b.req("tools/call", {"name": "echo", "arguments": {}})
        res = (r or {}).get("result", {})
        texts = [c.get("text", "") for c in res.get("content", []) if c.get("type") == "text"]
        return res, res.get("structuredContent", {}), texts

    res, sc, texts = echo({"instance": "g1", "cursor": 100, "recent": 0})
    check("ERRWARN a calm game: no warnings, and the private _meta key is gone", "warnings" not in sc and
          "gmod-mcp/lua_errors" not in res.get("_meta", {}), res)
    check("ERRWARN other _meta keys of the module are kept", res.get("_meta", {}).get("other") == 1, res)
    res, sc, texts = echo({"instance": "g1", "cursor": 400, "recent": 300})
    w = sc.get("warnings") or []
    check("ERRWARN a flood since the last call: one lua_error_spam warning per top message, with count, seconds, message, source, hook",
          len(w) == 2 and w[0].get("code") == "lua_error_spam" and w[0].get("count") == 300 and w[0].get("seconds") == 3.0 and
          "GetWeaponSelect" in w[0].get("message", "") and w[0].get("source") == "lua/x.lua:59" and w[0].get("hook") == "StartCommand / SELJ_sc" and
          w[0].get("instance") == "g1" and w[0].get("errors_since_your_last_call") == 300 and "hook.Remove" in w[0].get("text", ""), sc)
    check("ERRWARN the text block stays the JSON of structuredContent, warnings first (Code Mode parses it)",
          len(texts) == 1 and texts[0].startswith('{"warnings":[') and json_equal(texts[0], sc), texts)
    check("ERRWARN no _meta key of ours left", "gmod-mcp/lua_errors" not in res.get("_meta", {}), res)
    with fake.lock: calls = list(fake.errors_calls)
    check("ERRWARN the bridge asked the game for the errors since the caller's last answer, grouped, for that instance",
          len(calls) == 1 and calls[0].get("cursor") == 100 and calls[0].get("group_by") == "message" and calls[0].get("instance") == "g1", calls)
    res, sc, texts = echo({"instance": "g1", "cursor": 400, "recent": 300})
    check("ERRWARN nothing new since: no second warning (it is per caller, per call)", "warnings" not in sc, sc)
    res, sc, texts = echo({"instance": "g1", "cursor": 410, "recent": 10})
    check("ERRWARN a trickle (under 20 in 5 s) is not a spam", "warnings" not in sc, sc)
    with fake.lock: n_before = len(fake.errors_calls)
    fake.err_meta = {"instance": "g1", "cursor": 900, "recent": 400}
    r = b.req("tools/call", {"name": "errors_since", "arguments": {"cursor": 0}})
    sc2 = (r or {}).get("result", {}).get("structuredContent", {})
    check("ERRWARN no warning on errors_since itself (the caller is reading them)", "warnings" not in sc2, sc2)
    res, sc, texts = echo({"instance": "g1", "cursor": 900, "recent": 400})
    check("ERRWARN ... and what it read is not warned about afterwards", "warnings" not in sc, sc)
    # A game this caller has not met: the burst only, the history before it does not count.
    with fake.lock: fake.errors_calls.clear()
    res, sc, texts = echo({"instance": "g2", "cursor": 5000, "recent": 40})
    with fake.lock: calls = list(fake.errors_calls)
    check("ERRWARN a first contact with a flooded game warns, asking for the burst only (cursor - recent)",
          sc.get("warnings") and len(calls) == 1 and calls[0].get("cursor") == 4960 and calls[0].get("instance") == "g2", (sc, calls))
    # A tool that already has warnings keeps them: ours go after, and the text block holds the key once.
    fake.err_meta = {"instance": "g3", "cursor": 300, "recent": 300}
    r = b.req("tools/call", {"name": "echo", "arguments": {"own_warnings": [{"code": "lua_errors_lost"}]}})
    res = (r or {}).get("result", {})
    sc = res.get("structuredContent", {})
    w = sc.get("warnings") or []
    texts = [c.get("text", "") for c in res.get("content", []) if c.get("type") == "text"]
    check("ERRWARN the tool's own warnings are kept, ours appended after them, one warnings key in the text",
          len(w) >= 2 and w[0] == {"code": "lua_errors_lost"} and w[1].get("code") == "lua_error_spam" and
          len(texts) == 1 and texts[0].count('"warnings"') == 1 and json_equal(texts[0], sc), res)
    # An answer that is an error is served too: an error result carries warnings like the rest.
    fake.stop(); b.close()
    # With a version mismatch both fields are there, the version warning stays first.
    port, env = free_port(), isolated_config(with_token=True)
    b = Bridge(port, env)
    b.req("initialize", INIT)
    b.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    fake = FakeServer(port, version="0.0.1")
    fake.errors_answer = {"groups": [spam], "groups_total": 1, "next_cursor": 400, "lost": 0}
    time.sleep(5)
    fake.err_meta = {"instance": "g1", "cursor": 100, "recent": 0}
    b.req("tools/call", {"name": "echo", "arguments": {}})
    fake.err_meta = {"instance": "g1", "cursor": 400, "recent": 300}
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    res = (r or {}).get("result", {})
    sc = res.get("structuredContent", {})
    t0 = (res.get("content") or [{}])[0].get("text", "")
    check("ERRWARN with a version mismatch both are there, version_warning first, one JSON text",
          bool(sc.get("warnings")) and "version_warning" in sc and t0.startswith('{"version_warning":"') and json_equal(t0, sc) and len(res.get("content", [])) == 1, res)
    fake.stop(); b.close()


def case_version_live():
    """Live (Windows, Steam running, no other game; the game's module must be OLDER than this bridge, e.g. the previous
    release's DLL put back in garrysmod/lua/bin): a client launched by this bridge, then any tool result warns."""
    print("== VERSION LIVE: an older module in the game", flush=True)
    b = Bridge(27080)
    r = b.req("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "owner": "version-live", "sound": False}}, 300)
    ins = ((r or {}).get("result", {}).get("structuredContent", {}).get("instances") or [{}])
    inst = ins[0].get("instance")
    check("VERSION LIVE client launched", inst, r)
    lres = (r or {}).get("result", {})
    check("VERSION LIVE the instances_launch answer itself starts with the warning",
          (lres.get("content") or [{}])[0].get("text", "").startswith('{"version_warning":"'), str(lres)[:300])
    time.sleep(4)
    r = b.req("tools/call", {"name": "status", "arguments": {"instance": inst} if inst else {}}, 30)
    res = (r or {}).get("result", {})
    first = (res.get("content") or [{}])[0].get("text", "")
    sc = res.get("structuredContent", {})
    print("   module", sc.get("agent_version"), "| bridge", bridge_version(), flush=True)
    check("VERSION LIVE the result starts with the warning naming both versions",
          first.startswith('{"version_warning":"') and str(sc.get("agent_version")) in first and bridge_version() in first, first[:300])
    b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "version-live"}}, 60)
    b.close()


def case_observe():
    """Live observations (no pass/fail on behaviour, printed for the docs): client include() of an edited file in
    singleplayer and listen server, convar_set of a server convar from the default realm, what sound_trace sees, an
    unknown ent_fire input, bots across a map load, door states."""
    print("== OBSERVE: facts for the tool descriptions", flush=True)
    b = Bridge(27080)

    def call(tool, args, timeout=300):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), bool(res.get("isError"))

    def show(label, v): print("   %s: %s" % (label, json.dumps(v, ensure_ascii=False)[:600]), flush=True)
    sc, err = call("instances_launch", {"count": 1, "map": "gm_construct", "owner": "observe", "sound": True})
    inst = (sc.get("instances") or [{}])[0].get("instance")
    check("OBSERVE client launched", inst, sc)
    if not inst: b.close(); return
    I = {"instance": inst}
    tmp = os.path.join(os.environ["GMOD_LUA_TMP"], "incq.lua")
    def put(v):
        with open(tmp, "w") as f: f.write("return '%s'\n" % v)
    for mode, mp in (("singleplayer", 1), ("listen", 2)):
        put("v1")
        call("map_load", dict(I, map="gm_construct", maxplayers=mp, timeout_s=120), 180)
        c1, _ = call("lua_exec", dict(I, realm="client", code="return include('mcpagent_tmp/incq.lua')"))
        put("v2"); time.sleep(1)
        c2, _ = call("lua_exec", dict(I, realm="client", code="return include('mcpagent_tmp/incq.lua')"))
        s2, _ = call("lua_exec", dict(I, realm="server", code="return include('mcpagent_tmp/incq.lua')"))
        show("Q1 %s client include before/after edit, server after" % mode, [c1.get("values") or c1, c2.get("values") or c2, s2.get("values") or s2])
    # Q5 bots across a map load (listen server is up now).
    sc, err = call("bots_add", dict(I, n=1)); show("Q5 bots_add", sc)
    sc, _ = call("players_list", I); show("Q5 players before map_load", [p.get("name") for p in sc.get("players", [])])
    call("map_load", dict(I, map="gm_construct", maxplayers=2, timeout_s=120), 180)
    sc, _ = call("players_list", I); show("Q5 players after map_load", [p.get("name") for p in sc.get("players", [])])
    # Q2 convar_set of a server convar from the default realm.
    sc, err = call("convar_set", dict(I, name="sv_gravity", value=555)); show("Q2 convar_set sv_gravity default realm", [err, sc])
    sc, _ = call("lua_exec", dict(I, realm="server", code="return GetConVar('sv_gravity'):GetString()")); show("Q2 server sees", sc.get("values"))
    call("convar_set", dict(I, name="sv_gravity", value=600, realm="server"))
    # Q3 what sound_trace sees.
    rid = b.start("tools/call", {"name": "sound_trace", "arguments": dict(I, duration_s=4, realm="server")})
    time.sleep(1)
    call("lua_exec", dict(I, realm="server", code="sound.Play('buttons/button14.wav', Vector(0,0,0)) Entity(1):EmitSound('buttons/button15.wav') return true"))
    call("lua_exec", dict(I, realm="client", code="surface.PlaySound('buttons/button16.wav') LocalPlayer():EmitSound('buttons/button17.wav') return true"))
    r = b.wait(rid, 30)
    calls = (r or {}).get("result", {}).get("structuredContent", {}).get("calls", [])
    show("Q3 server sound_trace saw", [c.get("sound", {}).get("name") for c in calls])
    rid = b.start("tools/call", {"name": "sound_trace", "arguments": dict(I, duration_s=4, realm="client")})
    time.sleep(1)
    call("lua_exec", dict(I, realm="server", code="sound.Play('buttons/button14.wav', Vector(0,0,0)) Entity(1):EmitSound('buttons/button15.wav') return true"))
    call("lua_exec", dict(I, realm="client", code="surface.PlaySound('buttons/button16.wav') LocalPlayer():EmitSound('buttons/button17.wav') return true"))
    r = b.wait(rid, 30)
    calls = (r or {}).get("result", {}).get("structuredContent", {}).get("calls", [])
    show("Q3 client sound_trace saw", [c.get("sound", {}).get("name") for c in calls])
    # Q4 unknown ent_fire input.
    sc, err = call("ent_fire", dict(I, id=1, input="BogusInputXyz")); show("Q4 ent_fire unknown input", [err, sc])
    time.sleep(1)
    sc, _ = call("console_read", dict(I, regex="BogusInputXyz|unhandled input|Bogus", limit=5)); show("Q4 console", [l.get("text") for l in sc.get("lines", [])])
    # Q6 door states.
    sc, _ = call("ent_spawn", dict(I, **{"class": "prop_door_rotating", "pos": [0, 0, 100], "model": "models/props_c17/door01_left.mdl",
                                   "keyvalues": {"hardware": "1", "distance": "90", "speed": "100"}}))
    did = sc.get("id") or (sc.get("entity") or {}).get("id")
    show("Q6 spawned door", sc)
    if did:
        sc, _ = call("ent_info", dict(I, id=did)); show("Q6 door closed", sc.get("door"))
        call("ent_fire", dict(I, id=did, input="Open")); time.sleep(0.3)
        sc, _ = call("ent_info", dict(I, id=did)); show("Q6 door opening", sc.get("door"))
        time.sleep(2)
        sc, _ = call("ent_info", dict(I, id=did)); show("Q6 door open", sc.get("door"))
    sc, _ = call("ents_find", dict(I, **{"class": "func_door*", "limit": 3})); show("Q6 func_door on the map", sc)
    call("instances_close", {"owner": "observe"}, 60)
    os.remove(tmp)
    b.close()


def case_codemode_tasks():
    """Issue #3 (Claude Code Code Mode): GMOD_MCP_TASKS=off. The bridge then removes the Tasks extension from the client
    capabilities it forwards to the game, so that the game never answers a call with a task (the script of a Code Mode
    call would only get a stub). Default / auto: forwarded untouched."""
    print("== CODEMODE_TASKS: GMOD_MCP_TASKS=off keeps the Tasks extension away from the game", flush=True)
    ext = "io.modelcontextprotocol/tasks"
    other = "io.example/other"
    def forwarded(value):
        port, env = free_port(), isolated_config(with_token=True)
        if value is not None: env["GMOD_MCP_TASKS"] = value
        fake = FakeServer(port, version=bridge_version())
        b = Bridge(port, env)
        meta = modern_meta()
        meta["io.modelcontextprotocol/clientCapabilities"] = {"extensions": {ext: {}, other: {"x": 1}}, "elicitation": {}}
        meta["claudecode/toolUseId"] = "repl_toolu_01abc"
        r = mreq(b, "tools/call", {"name": "echo", "arguments": {"k": 1}}, meta=meta)
        with fake.lock: seen = [m for m, _ in fake.seen if m.get("method") == "tools/call"]
        b.close(); fake.stop()
        caps = (seen[-1]["params"]["_meta"].get("io.modelcontextprotocol/clientCapabilities") if seen else None)
        return r, caps, (seen[-1]["params"]["_meta"] if seen else {})
    r, caps, m = forwarded(None)
    check("CODEMODE_TASKS default: the Tasks extension is forwarded as the client sent it", caps and ext in caps.get("extensions", {}), caps)
    r, caps, m = forwarded("auto")
    check("CODEMODE_TASKS auto: the Tasks extension is forwarded", caps and ext in caps.get("extensions", {}), caps)
    r, caps, m = forwarded("off")
    check("CODEMODE_TASKS off: the Tasks extension is not forwarded; the other capabilities and extensions are kept",
          caps is not None and ext not in caps.get("extensions", {}) and caps["extensions"].get(other) == {"x": 1} and "elicitation" in caps, caps)
    check("CODEMODE_TASKS off: the call still works, and the other _meta keys (toolUseId) are untouched",
          r and not r["result"].get("isError") and m.get("claudecode/toolUseId") == "repl_toolu_01abc", (r, m))
    r, caps, m = forwarded("OFF")
    check("CODEMODE_TASKS off is case-insensitive", caps is not None and ext not in caps.get("extensions", {}), caps)
    r, caps, m = forwarded("bogus")
    check("CODEMODE_TASKS an unknown value keeps the default", caps and ext in caps.get("extensions", {}), caps)


def case_feedback():
    """The plugin option feedback_offers (Claude Code userConfig, passed to the bridge as GMOD_MCP_FEEDBACK_OFFERS):
    on by default, the instructions ask agents to offer friction reports and say how to turn that off; off, the
    paragraph is gone and agents are told not to offer."""
    print("== FEEDBACK: the option that turns friction-report offers off", flush=True)
    def instructions(env_value, live):
        port, env = free_port(), isolated_config(with_token=True)
        if env_value is not None: env["GMOD_MCP_FEEDBACK_OFFERS"] = env_value
        fake = None
        if live:
            fake = FakeServer(port, version=bridge_version())
            fake.instructions = "fake instructions\nFeedback: while you work, note the frictions you meet with gmod-mcp itself."
        b = Bridge(port, env)
        r = b.req("initialize", INIT)
        b.close()
        if fake: fake.stop()
        return (r or {}).get("result", {}).get("instructions", "")
    for live in (False, True):
        where = "live" if live else "offline"
        on = instructions(None, live)
        check("FEEDBACK %s default: agents are asked to offer reports" % where, "Feedback: while you work" in on, on[-500:])
        check("FEEDBACK %s default: they are told how to turn it off" % where, "feedback_offers" in on and "plugin configure" in on, on[-500:])
        # Issue #38 (written, not run): Claude Code cuts the server instructions at 4096 characters; every variant stays under 3,800
        # and the offer starts early, so it is never what a cut loses.
        check("FEEDBACK %s default: instructions <= 3800 characters, the offer starts in the first 400" % where,
              len(on) <= 3800 and 0 <= on.find("Feedback: while you work") < 400, (len(on), on.find("Feedback: while you work")))
        for v in ("false", "0"):
            off = instructions(v, live)
            check("FEEDBACK %s option %s: no offer paragraph, a clear 'turned off'" % (where, v),
                  "Feedback: while you work" not in off and "turned off" in off, off[-500:])
            check("FEEDBACK %s option %s: instructions <= 3800 characters" % (where, v), len(off) <= 3800, len(off))
        on2 = instructions("true", live)
        check("FEEDBACK %s option true: same as default" % where, "Feedback: while you work" in on2, on2[-300:])


def case_convar_crash():
    """Live regression (crash seen in 0.3.2, RETEX 2026-11-14): console_exec / convar_get from the MENU realm on
    convars that an addon creates at every map load. The menu's GetConVar cache kept the old ConVar object, freed at
    the map change, and the next call crashed the game (call to address 0)."""
    print("== CONVAR CRASH: menu-side convar queries across map loads", flush=True)
    base = tempfile.mkdtemp(prefix="gmcp-cvcrash-")
    for rel, text in (("lua/autorun/client/mcp_regress_cv.lua", 'CreateClientConVar("mcp_regress_cl", "0", true)\n'),
                      ("lua/autorun/server/mcp_regress_cv.lua", 'CreateConVar("mcp_regress_sv", "0")\n')):
        os.makedirs(os.path.dirname(os.path.join(base, rel)), exist_ok=True)
        with open(os.path.join(base, rel), "w") as f: f.write(text)
    b = Bridge(27080)

    def call(tool, args, timeout=300):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), bool(res.get("isError")), r

    sc, err, _ = call("instances_launch", {"count": 1, "map": "gm_construct", "owner": "cvcrash", "sound": False, "lua_mount": base})
    inst = (sc.get("instances") or [{}])[0].get("instance")
    pid = (sc.get("instances") or [{}])[0].get("pid")
    check("CVCRASH client launched", inst, sc)
    if not inst: b.close(); return
    I = {"instance": inst}
    alive_all = True
    for k in range(3):
        for cmd in ("mcp_regress_cl %d" % (k + 1), "mcp_regress_sv %d" % (k + 1)):
            call("console_exec", dict(I, realm="menu", cmd=cmd), 60)
            call("convar_get", dict(I, realm="menu", name=cmd.split()[0]), 60)
        call("map_load", dict(I, map="gm_construct", timeout_s=120), 180)
        time.sleep(1)
        if pid and not alive(pid):
            alive_all = False
            break
    sc, err, _ = call("console_exec", dict(I, realm="menu", cmd="mcp_regress_cl 9"), 60)
    check("CVCRASH the game survives menu-side queries of addon convars across 3 map loads",
          alive_all and pid and alive(pid), {"alive": alive(pid) if pid else None})
    check("CVCRASH and the value still reads back", sc.get("convars", {}).get("mcp_regress_cl", {}).get("value") == "9", sc)
    call("instances_close", {"owner": "cvcrash"}, 60)
    b.close()
    import shutil
    shutil.rmtree(base, ignore_errors=True)


def case_fixes_live():
    """Live checks of the review fixes (Windows, Steam running, no other game): connect not alone refused; Lua errors
    raised by autorun files while a map loads belong to that map (since_map_load); async job ids after a map change;
    a lua_mount folder with non-ASCII characters is really active."""
    print("== FIXES LIVE: review fixes in a real game", flush=True)
    import shutil
    base = tempfile.mkdtemp(prefix="gmcp-fixes-")
    mount = os.path.join(base, "wt fixes")
    for rel, text in (("lua/autorun/zz_mcp_err.lua", 'error("mcp shared autorun error")\n'),
                      ("lua/autorun/server/zz_mcp_err.lua", 'error("mcp server autorun error")\n'),
                      ("lua/autorun/server/aaa_mcp_err.lua", 'error("mcp early server autorun error")\n')):
        os.makedirs(os.path.dirname(os.path.join(mount, rel)), exist_ok=True)
        with open(os.path.join(mount, rel), "w") as f: f.write(text)
    b = Bridge(27080)

    def call(tool, args, timeout=300):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), bool(res.get("isError"))

    # A non-ASCII folder: the engine lists it but loads none of its files (seen live), so it is refused up front.
    odd = os.path.join(base, "wt é ж中")
    os.makedirs(os.path.join(odd, "lua"))
    sc, err = call("instances_launch", {"count": 1, "owner": "fixes", "lua_mount": odd})
    check("FIXES a non-ASCII lua_mount folder is refused before launching, with the way out",
          err and "ASCII" in json.dumps(sc) and not sc.get("instances"), sc)
    sc, err = call("instances_launch", {"count": 1, "map": "gm_construct", "owner": "fixes", "sound": False, "lua_mount": mount})
    ins = (sc.get("instances") or [{}])[0]
    inst = ins.get("instance")
    check("FIXES client launched with the lua_mount folder, reported active", inst and (ins.get("lua_mount") or {}).get("active") is True, sc)
    if not inst: b.close(); return
    I = {"instance": inst}
    sc, err = call("console_exec", dict(I, cmd="echo x; connect 127.0.0.1:27016"))
    check("FIXES 'echo x; connect ...' refused, nothing sent", err and "connect must be alone" in json.dumps(sc), sc)
    sc, err = call("status", dict(I, fields=["map"]))
    check("FIXES still on its map after the refused connect", sc.get("map") == "gm_construct", sc)
    # Errors of the first map load, then a second load: since_map_load keeps the autorun errors of the current map.
    call("map_load", dict(I, map="gm_construct", timeout_s=120), 180)
    con, _ = call("console_read", dict(I, regex="mcp .*autorun|not loaded|mcpagent", limit=40))
    print("   console:", [l.get("text") for l in con.get("lines", [])][-12:], flush=True)
    sc, err = call("errors_since", dict(I, cursor=0, since_map_load=True, group_by="none"))
    msgs = [e.get("message", "") for e in sc.get("errors", [])]
    cur = sc.get("map_load")
    check("FIXES since_map_load lists the autorun errors raised while this map loaded",
          all(any(t in m for m in msgs) for t in ("mcp shared autorun error", "mcp server autorun error", "mcp early server autorun error"))
          and all(e.get("map_load") == cur for e in sc.get("errors", [])), {"map_load": cur, "messages": msgs})
    sc_all, _ = call("errors_since", dict(I, cursor=0, group_by="none"))
    n_all = len([e for e in sc_all.get("errors", []) if "mcp server autorun error" in e.get("message", "")])
    n_cur = len([m for m in msgs if "mcp server autorun error" in m])
    check("FIXES the previous map's copy of the error is not in since_map_load", n_all >= 2 and n_cur == 1, {"all": n_all, "current": n_cur})
    # Async job ids across a map change.
    sc, err = call("lua_job", dict(I, realm="server", code="job:sleep(600) return 1", **{"async": True}))
    old = sc.get("job_id", "")
    check("FIXES async job id carries the generation", "-g" in old, sc)
    call("map_load", dict(I, map="gm_construct", timeout_s=120), 180)
    sc, err = call("lua_job", dict(I, realm="server", code="return 2", **{"async": True}))
    new = sc.get("job_id", "")
    check("FIXES the new map's first job has another id", new and new != old, [old, new])
    sc, err = call("lua_job_status", dict(I, id=old))
    check("FIXES the old id answers realm_reset", err and "realm_reset" in json.dumps(sc), sc)
    sc, err = call("lua_job_cancel", dict(I, id=old))
    check("FIXES cancelling the old id answers realm_reset too", err and "realm_reset" in json.dumps(sc), sc)
    sc, err = call("lua_job_status", dict(I, id=new, wait_s=10))
    check("FIXES the new job is untouched and returns", sc.get("values") == [2], sc)
    call("instances_close", {"owner": "fixes"}, 60)
    b.close()
    shutil.rmtree(base, ignore_errors=True)


def tool_names(srv):
    with srv.lock: return [b["params"]["name"] for b, _ in srv.seen if b.get("method") == "tools/call"]


def case_handover():
    """Issue #6: the coordinator role moves (the game on the base port ends, another takes over a few seconds later).
    The bridge rides it out instead of answering game_not_running / the raw coordinator_changing, but only when other
    instances are known to live (it never makes a call wait when the only game is closed)."""
    print("== HANDOVER: a call survives the coordinator role moving to another game", flush=True)
    cluster = live_cluster(os.getpid())  # the member's process lives (the bridge checks it before it waits for a hand-over)
    env0 = isolated_config(with_token=True)
    env0["GMOD_MCP_HANDOVER_WAIT_S"] = "4"  # the real wait is 10 s: the tests that give up do not need that long
    # 1. Nothing else known to live: the game closes, the next call says game_not_running at once (no wait added).
    port = free_port()
    srv = FakeServer(port, version=bridge_version())
    b = Bridge(port, env0)
    r = b.req("tools/call", {"name": "echo", "arguments": {}})
    check("HANDOVER a call is answered while the game runs", r and not r["result"].get("isError"), r)
    srv.stop()
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {}}, 20)
    check("HANDOVER the only game closed: game_not_running at once, no wait",
          r and "game_not_running" in json.dumps(r) and time.time() - t0 < 2.5, (time.time() - t0, r))
    b.close()
    # 1b. Issue #6 (live, 10 s lost per call): a call that names the only game itself (`instance` = the coordinator, answered
    # without `relayed_by`) is not a sign of other games. Agents always pass `instance`: after closing that game, every call
    # waited 10 s for a hand-over that could not happen (coordinator_changing), and the next instances_launch started 10 s late.
    port = free_port()
    srv = FakeServer(port, version=bridge_version())
    b = Bridge(port, env0)
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-1"}})
    check("HANDOVER a call naming the only game is answered", r and not r["result"].get("isError"), r)
    srv.stop()
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {}}, 20)
    check("HANDOVER the only game, named by `instance`, closed: game_not_running at once, no wait",
          r and "game_not_running" in json.dumps(r) and time.time() - t0 < 2.5, (time.time() - t0, r))
    b.close()
    # 2. Several instances live (the bridge saw them in instances_list): the coordinator ends, another takes the port 2 s later.
    port = free_port()
    srv = FakeServer(port, version=bridge_version()); srv.instances_answer = cluster
    b = Bridge(port, env0)
    r = b.req("tools/call", {"name": "instances_list", "arguments": {}})
    check("HANDOVER instances_list answers with the coordinator named", r and r["result"]["structuredContent"].get("coordinator_id") == "client-1", r)
    srv.stop()
    new = {}
    threading.Thread(target=lambda: (time.sleep(2.0), new.setdefault("srv", FakeServer(port, version=bridge_version()))), daemon=True).start()
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-2"}}, 25)
    took = time.time() - t0
    check("HANDOVER a call for another instance waits for the new coordinator and succeeds",
          r and not r["result"].get("isError") and r["result"]["structuredContent"]["args"].get("instance") == "client-2" and 1.5 < took < 4, (took, r))
    # 3. The new coordinator says coordinator_changing twice (members not registered yet): retried, the answer is the real one.
    if "srv" not in new:  # the bridge answered before the new coordinator existed (red run): bring it up anyway
        time.sleep(2.5); new["srv"] = new.get("srv") or FakeServer(port, version=bridge_version())
    new["srv"].changing = 2
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-2"}}, 25)
    check("HANDOVER coordinator_changing is retried, the caller gets the real answer",
          r and not r["result"].get("isError") and r["result"]["structuredContent"]["args"].get("instance") == "client-2" and new["srv"].changing == 0, (time.time() - t0, r))
    # 4. It never recovers: the caller gets the retryable coordinator_changing (with a delay), not game_not_running.
    new["srv"].changing = 10 ** 6
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-2"}}, 25)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("HANDOVER still changing after the wait: the retryable coordinator_changing, relayed",
          r and r["result"].get("isError") and sc.get("error", {}).get("code") == "coordinator_changing" and 3 < time.time() - t0 < 12, (time.time() - t0, r))
    new["srv"].stop()
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-2"}}, 25)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("HANDOVER nobody takes the role over: coordinator_changing with retry_after_s after the wait (not game_not_running)",
          r and r["result"].get("isError") and sc.get("error", {}).get("code") == "coordinator_changing" and sc["error"].get("details", {}).get("retry_after_s", 0) > 0
          and 3 < time.time() - t0 < 12, (time.time() - t0, r))
    b.close()


def case_task_handover():
    """Issue #43: a task lives in the game that runs the call, and the coordinator relays task requests to it. While the coordinator
    role moves, a tasks/get (or result, cancel...) is retried like a tool call: the bridge answers once the new coordinator relays
    it, instead of handing the client coordinator_changing (or, worse, "task not found"). Nothing is waited for when no other game
    is known to live. The map_load slot poll (FP7137) does not give up on coordinator_changing either."""
    print("== TASK_HANDOVER: task requests survive the coordinator role moving", flush=True)
    cluster = live_cluster(os.getpid())
    env0 = isolated_config(with_token=True)
    env0["GMOD_MCP_HANDOVER_WAIT_S"] = "4"
    tid = "client-2.0123456789abcdef0123456789abcdef"
    answer = lambda method, params: {"taskId": params.get("taskId"), "status": "working", "pollInterval": 1000}
    # 1. Several games known: coordinator_changing answered twice, the third try gives the task.
    port = free_port()
    srv = FakeServer(port, version=bridge_version()); srv.instances_answer = cluster; srv.tasks_answer = answer
    b = Bridge(port, env0)
    b.req("tools/call", {"name": "instances_list", "arguments": {}})
    r = b.req("tasks/get", {"taskId": tid})
    check("TASK_HANDOVER tasks/get is answered while the coordinator is stable", r and r.get("result", {}).get("taskId") == tid, r)
    srv.task_changing = 2
    t0 = time.time()
    r = b.req("tasks/get", {"taskId": tid}, 25)
    with srv.lock: n = len([c for c in srv.task_calls if c[0] == "tasks/get"])
    check("TASK_HANDOVER coordinator_changing on tasks/get is retried, the client gets the task",
          r and r.get("result", {}).get("status") == "working" and srv.task_changing == 0 and n == 4, (time.time() - t0, n, r))
    srv.task_changing = 1
    r = b.req("tasks/cancel", {"taskId": tid}, 25)
    check("TASK_HANDOVER tasks/cancel is retried too", r and r.get("result", {}).get("taskId") == tid and srv.task_changing == 0, r)
    # 2. It never recovers: the client gets the retryable error (JSON-RPC), with the relay's code in data, after the wait.
    srv.task_changing = 10 ** 6
    t0 = time.time()
    r = b.req("tasks/get", {"taskId": tid}, 25)
    e = (r or {}).get("error", {})
    check("TASK_HANDOVER still changing after the wait: a JSON-RPC error that carries coordinator_changing, not 'task not found'",
          e and e.get("data", {}).get("error", {}).get("code") == "coordinator_changing" and "not found" not in e.get("message", "") and 3 < time.time() - t0 < 12, (time.time() - t0, r))
    # 3. The coordinator ends while the task is polled and another takes the port 2 s later: the poll waits for it.
    srv.stop()
    new = {}
    def later():
        time.sleep(2.0)
        s2 = FakeServer(port, version=bridge_version()); s2.tasks_answer = answer; new["srv"] = s2
    threading.Thread(target=later, daemon=True).start()
    t0 = time.time()
    r = b.req("tasks/get", {"taskId": tid}, 25)
    check("TASK_HANDOVER the base port is empty for 2 s: tasks/get waits for the new coordinator and succeeds",
          r and r.get("result", {}).get("taskId") == tid and 1.5 < time.time() - t0 < 6, (time.time() - t0, r))
    if "srv" in new: new["srv"].stop()
    b.close()
    # 4. Nothing else known to live: no waiting added, the error is the plain one.
    port = free_port()
    srv = FakeServer(port, version=bridge_version()); srv.tasks_answer = answer
    b = Bridge(port, env0)
    r = b.req("tasks/get", {"taskId": tid})
    check("TASK_HANDOVER a call is answered while the only game runs", r and r.get("result", {}).get("taskId") == tid, r)
    srv.stop()
    t0 = time.time()
    r = b.req("tasks/get", {"taskId": tid}, 20)
    check("TASK_HANDOVER the only game closed: tasks/get fails at once, no hand-over wait", r and "error" in r and time.time() - t0 < 2.5, (time.time() - t0, r))
    b.close()


def case_tasks_coordinator_live():
    """Issue #43, live (NOT in DEFAULT: two real game clients, Windows, Steam running, nothing else using the base port 27080).
    A task started for a client instance lives in that client: closing the coordinator game while it runs leaves the task alive.

    Steps (by hand, from an MCP session, or run this case):
      1. instances_launch {count: 2, owner: "task43", map: "gm_construct"}  -> instances A (the coordinator, the first one) and B.
      2. lua_job {instance: B, realm: "server", timeout_s: 120, code: "job:sleep(60) return 'done'"} as a task (an MCP client that
         supports tasks, or send tools/call with params.task = {} to the bridge): the answer carries a task id "<B>.<hex>".
      3. instances_close {instance: A}  (A is the coordinator): the role moves to B within about 3 s.
      4. tasks/get {taskId} on the same id: status "working" (before the fix: -32602 "task not found"). During the 3 s a
         coordinator_changing error may come back, never "task not found".
      5. When the job ends, tasks/result (or tasks/get with the 2026-07-28 extension) delivers {values: ["done"]}.
      6. Second run, with a lua_job of 60 s on B and B closed (instances_close {instance: B}) while A is the coordinator: tasks/get
         answers instance_gone / client_crashed with the reason (never "task not found").
      7. instances_close {owner: "task43"}.
    Expected: steps 4 and 5 succeed, step 6 names why the task ended."""
    print("== TASKS_COORDINATOR LIVE: a task survives the coordinator game closing", flush=True)
    b = Bridge(27080)

    def rpc(method, params, timeout=300):
        return b.req(method, params, timeout)

    def call(tool, args, timeout=300, task=False):
        p = {"name": tool, "arguments": args}
        if task: p["task"] = {}
        r = rpc("tools/call", p, timeout)
        return r or {}

    def sc_of(r):
        return r.get("result", {}).get("structuredContent", {})
    r = call("instances_launch", {"count": 2, "owner": "task43", "map": "gm_construct", "sound": False})
    ins = sc_of(r).get("instances") or []
    check("TASKS_COORDINATOR_LIVE two clients launched", len(ins) == 2, r)
    if len(ins) != 2:
        b.close(); return
    A, B = ins[0]["instance"], ins[1]["instance"]
    r = call("lua_job", {"instance": B, "realm": "server", "timeout_s": 120, "code": "job:sleep(60) return 'done'"}, task=True)
    tid = r.get("result", {}).get("task", {}).get("taskId", "")
    check("TASKS_COORDINATOR_LIVE the task id names the instance that runs it", tid.startswith(B + "."), r)
    call("instances_close", {"instance": A}, 60)
    status, t0 = "", time.time()
    while time.time() - t0 < 30 and status != "working":
        g = rpc("tasks/get", {"taskId": tid}, 30)
        status = (g or {}).get("result", {}).get("status", "")
        err = (g or {}).get("error", {})
        check("TASKS_COORDINATOR_LIVE no 'task not found' while the coordinator moves", "not found" not in err.get("message", ""), g)
        if not status: time.sleep(0.5)
    check("TASKS_COORDINATOR_LIVE the task is still working after the coordinator game closed", status == "working", status)
    r = rpc("tasks/result", {"taskId": tid}, 120)
    check("TASKS_COORDINATOR_LIVE the result comes back from the owner", "done" in json.dumps(r), r)
    r = call("lua_job", {"instance": B, "realm": "server", "timeout_s": 120, "code": "job:sleep(60) return 'x'"}, task=True)
    tid2 = r.get("result", {}).get("task", {}).get("taskId", "")
    call("instances_close", {"instance": B}, 60)
    time.sleep(2)
    g = rpc("tasks/get", {"taskId": tid2}, 30)
    msg = json.dumps(g)
    check("TASKS_COORDINATOR_LIVE the owner closed: the task says why (instance_gone / client_crashed), not 'task not found'",
          ("instance_gone" in msg or "client_crashed" in msg) and "not found" not in msg, g)
    call("instances_close", {"owner": "task43"}, 60)
    b.close()


def case_launch_mount_first():
    """Issue #6: instances_launch never leaves a client without the requested lua_mount. The mount is checked (and
    re-applied when it is missing) BEFORE any map loads; a client that still has none gets no map and a clear error;
    a hand-over answer while checking is waited out."""
    print("== LAUNCH_MOUNT_FIRST: the mount is checked before the map loads", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("LAUNCH_MOUNT_FIRST stand-in game built next to the bridge", False, fake)
        return
    import shutil
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    work = tempfile.mkdtemp(prefix="gmcp-mount-")
    wt = os.path.join(work, "wt")
    os.makedirs(os.path.join(wt, "lua"))
    pid_file = os.path.join(work, "pid.txt")
    port, env = free_port(), isolated_config(with_token=True)
    env["GMCP_FAKE_PID"] = pid_file
    srv = FakeServer(port, version=bridge_version())
    srv.pid_file = pid_file
    srv.map_hold = {"*": 0.1}
    b = Bridge(port, env)
    state, answers = {"m": None, "seq": 0}, {}
    srv.lua_mount_answer = lambda a: answers["now"](a)

    def launch():
        if os.path.exists(pid_file): os.remove(pid_file)
        with srv.lock: del srv.seen[:]
        state["seq"] = 0
        r = b.req("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "owner": "lmf", "timeout_s": 20, "game_dir": game,
                                                                          "lua_mount": wt, "map": "gm_test"}}, 60)
        res = (r or {}).get("result", {})
        b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "lmf"}}, 20)
        sc = res.get("structuredContent", {})
        return res, sc, (sc.get("instances") or [{}])[0], tool_names(srv)

    # 1. The client has no mount (the module did not apply it): re-applied with lua_mount {path}, then the map loads.
    def missing_then_ok(a):
        if "path" in a: state["m"] = a["path"]
        return {"lua_mount": state["m"], "base_lua_mounted": True}
    answers["now"] = missing_then_ok
    res, sc, inst, names = launch()
    check("LAUNCH_MOUNT_FIRST a missing mount is re-applied and verified before the map loads",
          not res.get("isError") and inst.get("lua_mount", {}).get("active") is True and inst.get("lua_mount", {}).get("reapplied") is True
          and inst.get("map") == "gm_test" and names.index("lua_mount") < names.index("map_load"), (names, sc))
    # 2. Every check says "no mount" and the re-apply fails: no map is loaded, the client says why.
    state["m"] = None
    answers["now"] = lambda a: ({"error": {"code": "unsupported_platform", "message": "cannot mount"}} if "path" in a else {"lua_mount": None, "base_lua_mounted": True})
    res, sc, inst, names = launch()
    check("LAUNCH_MOUNT_FIRST a mount that cannot be applied: no map_load at all, clear error, isError",
          res.get("isError") and "map_load" not in names and inst.get("lua_mount", {}).get("active") is False and inst.get("map") is None
          and inst.get("map_error", {}).get("code") == "lua_mount_not_active" and wt in inst.get("map_error", {}).get("message", ""), (names, sc))
    # 3. The coordinator is changing while the mount is checked: waited out, the mount counts as active, nothing re-applied.
    state["m"] = wt
    seq = {"n": 0}
    def changing_twice(a):
        seq["n"] += 1
        if seq["n"] <= 2: return {"error": {"code": "coordinator_changing", "message": "moving", "details": {"retry_after_s": 0.2}}}
        return {"lua_mount": state["m"], "base_lua_mounted": True}
    answers["now"] = changing_twice
    res, sc, inst, names = launch()
    paths = [c for c in srv.lua_mount_calls if "path" in c]
    check("LAUNCH_MOUNT_FIRST coordinator_changing while checking: retried, mount active, map loaded, nothing re-applied",
          not res.get("isError") and inst.get("lua_mount", {}).get("active") is True and inst.get("map") == "gm_test" and not any(c.get("path") == wt and c.get("instance") for c in paths[2:]), (names, sc, paths))
    b.close(); srv.stop()
    shutil.rmtree(game, ignore_errors=True)
    shutil.rmtree(work, ignore_errors=True)


def case_close_coordinator():
    """Issue #6: instances_close on a client that is the coordinator while other instances live says so and reports the
    instance that took the role; instances_list warns about it beforehand."""
    print("== CLOSE_COORDINATOR: closing the coordinator says the role moves", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("CLOSE_COORDINATOR stand-in game built next to the bridge", False, fake)
        return
    import shutil
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    work = tempfile.mkdtemp(prefix="gmcp-cc-")
    pid_file = os.path.join(work, "pid.txt")
    port, env = free_port(), isolated_config(with_token=True)
    env["GMCP_FAKE_PID"] = pid_file
    srv = FakeServer(port, version=bridge_version())
    srv.pid_file = pid_file
    st = {"closed": False, "others": True}

    def directory():
        pid = int(open(pid_file).read().strip() or 0)
        me = "fake-%d" % pid
        other = {"id": "other-1", "pid": 4242, "port": 27082, "mode": "client", "state": "running", "role": "member", "self": False}
        if not st["closed"]:
            ents = [{"id": me, "pid": pid, "port": 27081, "mode": "client", "state": "running", "role": "coordinator", "self": True}]
            ents += [other] if st["others"] else []
            return {"instances": ents, "coordinator_id": me}
        other.update(role="coordinator", self=True)
        return {"instances": [other], "coordinator_id": "other-1"}
    srv.instances_answer = directory
    srv.terminate_hook = lambda a: st.update(closed=True)
    b = Bridge(port, env)
    r = b.req("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "owner": "cc", "timeout_s": 20, "game_dir": game}}, 60)
    check("CLOSE_COORDINATOR launched", r and not r["result"].get("isError"), r)
    r = b.req("tools/call", {"name": "instances_list", "arguments": {}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    # Issue #59: relaying costs under a millisecond and a killed coordinator loses no job: the warning is noise in an ordinary list.
    check("CLOSE_COORDINATOR an ordinary instances_list carries no coordinator warning", sc.get("instances") and "coordinator_warning" not in sc, sc)
    r = b.req("tools/call", {"name": "instances_list", "arguments": {"verbose": True}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("CLOSE_COORDINATOR instances_list {verbose: true} warns that a client of this session (owner cc) is the coordinator",
          "coordinator" in sc.get("coordinator_warning", "") and "cc" in sc.get("coordinator_warning", "") and "instances_close" in sc.get("coordinator_warning", ""), sc)
    r = b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "cc"}}, 40)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    c = (sc.get("closed") or [{}])[0]
    check("CLOSE_COORDINATOR instances_close names the role move and the instance that took it over",
          c.get("was_coordinator") is True and c.get("coordinator_moved_to") == "other-1" and "coordinator" in sc.get("warning", ""), sc)
    # Alone: closing the coordinator says nothing (nothing to hand over).
    st.update(closed=False, others=False)
    r = b.req("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "owner": "cc2", "timeout_s": 20, "game_dir": game}}, 60)
    r = b.req("tools/call", {"name": "instances_list", "arguments": {}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    r = b.req("tools/call", {"name": "instances_list", "arguments": {"verbose": True}}, 20)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("CLOSE_COORDINATOR alone: no coordinator warning, even verbose", sc.get("instances") and "coordinator_warning" not in sc, sc)
    # A 0.3.10 module does not know `verbose` and refuses it: the bridge asks again without it, the caller never sees that.
    srv.old_module = True
    st.update(others=True)
    r = b.req("tools/call", {"name": "instances_list", "arguments": {"verbose": True}}, 20)
    res = (r or {}).get("result", {})
    sc = res.get("structuredContent", {})
    check("CLOSE_COORDINATOR verbose with an old module: answered (no invalid_params), with the warning",
          not res.get("isError") and sc.get("instances") and "coordinator" in sc.get("coordinator_warning", "") and srv.refused_verbose == 1, (res, srv.refused_verbose))
    srv.old_module = False
    st.update(others=False)
    r = b.req("tools/call", {"name": "instances_close", "arguments": {"owner": "cc2"}}, 40)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    c = (sc.get("closed") or [{}])[0]
    check("CLOSE_COORDINATOR alone: closing it says nothing about the role", "was_coordinator" not in c and "warning" not in sc, sc)
    b.close(); srv.stop()
    shutil.rmtree(game, ignore_errors=True)
    shutil.rmtree(work, ignore_errors=True)


def lines_of(path, at_least=0, timeout=10.0):
    """The lines of a file the stand-in game appends to, waiting (up to timeout) until it holds at_least lines: the game writes
    them once it has started, which can be after instances_launch has answered."""
    deadline = time.time() + timeout
    while True:
        try: ls = open(path, encoding="utf-8").read().splitlines()
        except OSError: ls = []
        if len(ls) >= at_least or time.time() >= deadline: return ls
        time.sleep(0.1)


# --- Issue #8 (chaos tests): instances_launch and instances_close around unhealthy, crashed and foreign clients. ---
def chaos_session(extra_env=None, extra_instances=None, with_pid_dir=True):
    """A bridge, a fake game server and a temporary game folder holding the stand-in game. Returns a dict with call(tool, args)."""
    import shutil
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    game = tempfile.mkdtemp(prefix="gmcp-chaos-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    os.makedirs(os.path.join(game, "garrysmod")); crashes = os.path.join(game, "crashes"); os.makedirs(crashes)
    work = tempfile.mkdtemp(prefix="gmcp-chaos-"); pid_dir = os.path.join(work, "pids"); os.makedirs(pid_dir)
    port, env = free_port(), isolated_config(with_token=True)
    env.update(GMCP_FAKE_CRASH_DIR=crashes, GMCP_FAKE_ARGV=os.path.join(work, "argv.txt"), GMOD_MCP_FP7137_WORKAROUND="0",
               GMOD_MCP_FAKE_FREE_COMMIT_MB="100000", GMOD_MCP_FAKE_FREE_RAM_MB="100000")
    if with_pid_dir: env["GMCP_FAKE_PID_DIR"] = pid_dir
    env.update(extra_env or {})
    srv = FakeServer(port, version=bridge_version()); srv.pid_dir = pid_dir
    srv.extra_instances = [dict(e) for e in (extra_instances or [])]
    b = Bridge(port, env)
    S = {"game": game, "work": work, "pid_dir": pid_dir, "srv": srv, "b": b, "crashes": crashes, "port": port}
    def call(tool, args, timeout=90):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), res.get("isError")
    S["call"] = call
    def started(): return [int(open(os.path.join(pid_dir, f)).read() or 0) for f in os.listdir(pid_dir)]
    S["started"] = started
    def close():
        try: call("instances_close", {"all": True}, 30)
        except Exception: pass
        b.close(); srv.stop()
        shutil.rmtree(game, ignore_errors=True); shutil.rmtree(work, ignore_errors=True)
    S["close"] = close
    return S


def case_chaos_health():
    """Issue #8 (chaos test G1): a launch while a running client is frozen (unresponsive or hung) would time out with `0 of 1
    clients answered` (a frozen client blocks a new one from registering, FP7137 handshake): it is refused up front with
    peer_unhealthy unless ignore_unhealthy, and a timeout names the unhealthy peers seen meanwhile."""
    print("== CHAOS_HEALTH: peer_unhealthy before a launch, unhealthy peers named at a timeout", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("CHAOS_HEALTH stand-in game built next to the bridge", False)
        return
    me = os.getpid()
    # 1. A frozen client (unresponsive) is running: the launch is refused, nothing started, the error names it and the way out.
    S = chaos_session(extra_instances=[{"id": "frozen-1", "pid": me, "port": 1, "mode": "client", "state": "unresponsive", "stalled_s": 25.0}])
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "g1", "timeout_s": 30, "game_dir": S["game"]})
    e, d = sc.get("error", {}), sc.get("error", {}).get("details", {})
    check("CHAOS_HEALTH an unresponsive client running: peer_unhealthy, isError, nothing started", e.get("code") == "peer_unhealthy" and err is True and S["started"]() == [], sc)
    check("CHAOS_HEALTH the message names the instance, its pid and state, and the way out (instances_close, game_terminate, ignore_unhealthy)",
          all(w in e.get("message", "") for w in ("frozen-1", str(me), "unresponsive", "instances_close", "game_terminate", "ignore_unhealthy")), e)
    check("CHAOS_HEALTH details.unhealthy lists {instance, pid, state}", d.get("unhealthy") == [{"instance": "frozen-1", "pid": me, "state": "unresponsive"}], d)
    # 2. ignore_unhealthy: true starts anyway.
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "g1", "timeout_s": 30, "game_dir": S["game"], "ignore_unhealthy": True})
    check("CHAOS_HEALTH ignore_unhealthy: the client starts and answers", len(S["started"]()) == 1 and not sc.get("error"), sc)
    S["close"]()
    # 3. A hung client counts too; a healthy one (running) and a crashed one do not.
    S = chaos_session(extra_instances=[{"id": "hung-1", "pid": me, "port": 1, "mode": "client", "state": "hung", "stalled_s": 100.0},
                                       {"id": "ok-1", "pid": me + 1, "port": 1, "mode": "client", "state": "running"},
                                       {"id": "dead-1", "pid": me + 2, "port": 1, "mode": "client", "state": "crashed"}])
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "g1", "timeout_s": 30, "game_dir": S["game"]})
    d = sc.get("error", {}).get("details", {})
    check("CHAOS_HEALTH a hung client is refused too; only it is named (not the running or the crashed one)", sc.get("error", {}).get("code") == "peer_unhealthy" and [u["instance"] for u in d.get("unhealthy", [])] == ["hung-1"], sc)
    S["close"]()
    S = chaos_session(extra_instances=[{"id": "ok-1", "pid": me + 1, "port": 1, "mode": "client", "state": "running"},
                                       {"id": "dead-1", "pid": me + 2, "port": 1, "mode": "client", "state": "crashed"}])
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "g1", "timeout_s": 30, "game_dir": S["game"]})
    check("CHAOS_HEALTH only healthy and crashed peers: the launch goes ahead", len(S["started"]()) == 1 and not sc.get("error"), sc)
    S["close"]()
    # 4. A peer freezes while the launch waits for its client (which never answers): the timeout names it.
    S = chaos_session(extra_instances=[{"id": "soon-frozen", "pid": me, "port": 1, "mode": "client", "state": "running"}], with_pid_dir=False)
    def freeze():
        time.sleep(3)
        S["srv"].extra_instances[0].update(state="unresponsive", stalled_s=12.0)
    threading.Thread(target=freeze, daemon=True).start()
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "g1", "timeout_s": 10, "game_dir": S["game"]}, 60)
    e = sc.get("error", {})
    check("CHAOS_HEALTH timeout: 0 of 1 clients answered, and the unhealthy peer seen meanwhile is named in details and message",
          e.get("code") == "timeout" and e.get("details", {}).get("unhealthy_peers") == [{"instance": "soon-frozen", "pid": me, "state": "unresponsive"}]
          and "soon-frozen" in e.get("message", "") and "unresponsive" in e.get("message", ""), sc)
    S["close"]()


def case_chaos_launch():
    """Issue #8 (chaos test G2): instances_launch {count: 2} where the first process dies ~1 s after it was spawned (before it
    registered) while the second keeps starting: the error must name the sibling that still runs (pid, instance if known) and
    carry a warning, so the caller does not leak it (stand-in game with GMCP_FAKE_DIE_ONCE)."""
    print("== CHAOS_LAUNCH: a client dies during startup while its sibling keeps running", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("CHAOS_LAUNCH stand-in game built next to the bridge", False)
        return
    work = tempfile.mkdtemp(prefix="gmcp-chaos-once-")
    S = chaos_session(extra_env={"GMCP_FAKE_DIE_ONCE": os.path.join(work, "claimed"), "GMCP_FAKE_EXIT": "3221225477"})
    sc, err = S["call"]("instances_launch", {"count": 2, "owner": "g2", "timeout_s": 40, "game_dir": S["game"]})
    e = sc.get("error", {})
    alive_pids = [p for p in S["started"]() if alive(p)]
    check("CHAOS_LAUNCH the dead first client is reported (client_crashed, isError)", e.get("code") == "client_crashed" and err is True, sc)
    sib = (e.get("details") or {}).get("still_running") or []
    check("CHAOS_LAUNCH details.still_running names the sibling that keeps running (pid, state, instance when it answered)",
          len(alive_pids) == 1 and [x.get("pid") for x in sib] == alive_pids and all(x.get("state") in ("answering", "still starting") for x in sib)
          and (sib[0].get("state") != "answering" or sib[0].get("instance") == "fake-%d" % alive_pids[0]), {"alive": alive_pids, "sc": sc})
    w = sc.get("warning", "")
    check("CHAOS_LAUNCH a warning says the sibling is NOT closed and how (pid, instances_close)",
          bool(alive_pids) and str(alive_pids[0]) in w and "instances_close" in w and "g2" in w and "not closed" in w.lower(), sc)
    sc2, _ = S["call"]("instances_close", {"owner": "g2"}, 30)
    check("CHAOS_LAUNCH the sibling is still closable by owner", bool(alive_pids) and alive_pids[0] in [c.get("pid") for c in sc2.get("closed", [])], sc2)
    S["close"]()
    import shutil; shutil.rmtree(work, ignore_errors=True)


def case_chaos_final():
    """Issue #5 (last findings of the live verification of 0.3.7): instances_launch while a program that is not gmod-mcp holds the
    base port. The bridge knew (every other call said port_conflict) but the launch waited its whole budget and failed `timeout`
    "gmod-mcp did not load in them" while the client was up on the next port."""
    print("== CHAOS_FINAL: instances_launch under a foreign-held base port", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("CHAOS_FINAL stand-in game built next to the bridge", False)
        return
    import shutil
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    def session(next_game, foreign_after=None):
        game = tempfile.mkdtemp(prefix="gmcp-final-game-")
        shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
        os.makedirs(os.path.join(game, "garrysmod"))
        work = tempfile.mkdtemp(prefix="gmcp-final-"); pid_dir = os.path.join(work, "pids"); os.makedirs(pid_dir)
        port, env = two_free_ports(), isolated_config(with_token=True)
        env.update(GMCP_FAKE_PID_DIR=pid_dir, GMOD_MCP_FP7137_WORKAROUND="0", GMOD_MCP_FAKE_FREE_COMMIT_MB="100000", GMOD_MCP_FAKE_FREE_RAM_MB="100000")
        S = {"port": port, "game": game, "work": work, "pid_dir": pid_dir, "foreign": None, "srv": None, "next": None}
        if foreign_after is None: S["foreign"] = Foreign(port)
        else: S["srv"] = FakeServer(port, version=bridge_version())  # a game answers at first (nothing registered), a foreign program takes the port later
        if next_game: S["next"] = FakeServer(port + 1, version=bridge_version())
        S["b"] = Bridge(port, env)
        S["b"].req("initialize", INIT)
        def call(tool, args, timeout=90):
            r = S["b"].req("tools/call", {"name": tool, "arguments": args}, timeout)
            res = (r or {}).get("result", {})
            return res.get("structuredContent", {}), res.get("isError")
        S["call"] = call
        S["started"] = lambda: [int(open(os.path.join(pid_dir, f)).read() or 0) for f in os.listdir(pid_dir)]
        def close():
            S["b"].close()
            for k in ("foreign", "srv", "next"):
                if S[k]:
                    try: S[k].stop()
                    except Exception: pass
            for p in S["started"]():
                try: os.kill(p, 9)
                except Exception: pass
            shutil.rmtree(game, ignore_errors=True); shutil.rmtree(work, ignore_errors=True)
        S["close"] = close
        return S
    # 1. A foreign program on the base port, no game anywhere: refused up front, nothing started, the fix is named.
    S = session(False)
    S["call"]("status", {})  # the bridge learns of the conflict, as it does from any first call
    t0 = time.time()
    sc, err = S["call"]("instances_launch", {"count": 1, "timeout_s": 20, "game_dir": S["game"]}, 40)
    took = time.time() - t0
    e = sc.get("error", {})
    check("CHAOS_FINAL foreign base port: instances_launch answers port_conflict at once (not `timeout` after the budget)", e.get("code") == "port_conflict" and err is True and took < 12, [took, sc])
    check("CHAOS_FINAL the message names GMOD_MCP_PORT, the port, and says nothing was started", "GMOD_MCP_PORT" in e.get("message", "") and str(S["port"]) in e.get("message", "") and "nothing was started" in e.get("message", "").lower(), e)
    check("CHAOS_FINAL no client was started", S["started"]() == [], S["started"]())
    S["close"]()
    # 2. The same with a game already up on the next port (what the live run had): the message names it.
    S = session(True)
    S["call"]("status", {})
    sc, err = S["call"]("instances_launch", {"count": 1, "timeout_s": 20, "game_dir": S["game"]}, 40)
    e = sc.get("error", {})
    check("CHAOS_FINAL a gmod-mcp on the next port: port_conflict names GMOD_MCP_PORT=%d" % (S["port"] + 1), e.get("code") == "port_conflict" and "GMOD_MCP_PORT=%d" % (S["port"] + 1) in e.get("message", ""), sc)
    check("CHAOS_FINAL ... and still starts nothing", S["started"]() == [], S["started"]())
    S["close"]()
    # 3. The port is taken by a foreign program while the launch waits (the clients start, they cannot be reached): the launch gives up
    # after a few seconds instead of waiting its whole budget, and the error names the conflict and the next port.
    S = session(True, foreign_after=1)
    def swap():
        time.sleep(1.5)
        S["srv"].stop(); S["srv"] = None
        S["foreign"] = Foreign(S["port"])
    threading.Thread(target=swap, daemon=True).start()
    t0 = time.time()
    sc, err = S["call"]("instances_launch", {"count": 1, "timeout_s": 40, "game_dir": S["game"]}, 60)
    took = time.time() - t0
    e = sc.get("error", {})
    check("CHAOS_FINAL the port taken mid-launch: gives up within ~20 s (not the 40 s budget) with a `timeout` that names the port conflict", e.get("code") == "timeout" and "port_conflict" in e.get("message", "") and "GMOD_MCP_PORT" in e.get("message", "") and took < 25, [took, sc])
    check("CHAOS_FINAL ... and the message says where the gmod-mcp on the next port is", "GMOD_MCP_PORT=%d" % (S["port"] + 1) in e.get("message", ""), e)
    check("CHAOS_FINAL ... the clients that were started are named (silent_pids) so they can be closed", len(sc.get("silent_pids") or []) == 1, sc)
    S["close"]()


def case_chaos_nogame():
    """Live verification of 0.3.7: `map_load` with no game answered game_not_running after about 3 s, `status` after 1 s. Before it reaches the
    game, map_load asks the directory which other games are loading (to report them), which is a second refused connection (about 1 s each
    on Windows) when nothing listens. With no game that is already known, nothing is asked."""
    print("== CHAOS_NOGAME: map_load with no game is as quick as status", flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    b = Bridge(port, env); b.req("initialize", INIT)
    def timed(tool, args):
        t0 = time.time()
        r = b.req("tools/call", {"name": tool, "arguments": args}, 30)
        return time.time() - t0, (r or {}).get("result", {}).get("structuredContent", {}).get("error", {}).get("code")
    ts, cs = timed("status", {})
    tm, cm = timed("map_load", {"map": "gm_flatgrass"})
    tm2, cm2 = timed("map_load", {"map": "gm_flatgrass"})
    check("CHAOS_NOGAME status and map_load both answer game_not_running", cs == "game_not_running" and cm == "game_not_running" and cm2 == "game_not_running", [cs, cm, cm2])
    check("CHAOS_NOGAME map_load with no game answers about as fast as status (one refused connection, not two)", tm < ts + 0.6 and tm2 < ts + 0.6, [round(ts, 2), round(tm, 2), round(tm2, 2)])
    b.close()


def case_chaos_owner():
    """Issue #8 (chaos test G3): the owner label survives the bridge session that launched the client. instances_launch passes it
    on the command line (-mcp_owner, encoded), the module sends it in its heartbeat (instances_list shows `owner` for every
    instance), and instances_close {owner} closes keep:true TEST clients of another session carrying that tag, never a game that
    is not a test client, never one without the tag (fake game server, stand-in game, Windows)."""
    print("== CHAOS_OWNER: owner on the command line, in instances_list, closing foreign test clients by owner", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("CHAOS_OWNER stand-in game built next to the bridge", False)
        return
    S = chaos_session()
    def argv_lines(n=0): return lines_of(os.path.join(S["work"], "argv.txt"), n)
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "fork-a", "timeout_s": 30, "game_dir": S["game"]})
    import re
    check("CHAOS_OWNER the owner label is on the client's command line (-mcp_owner fork-a)", any(re.search(r" -mcp_owner fork-a(\s|$)", l) for l in argv_lines(1)), argv_lines())
    # A bridge on another base port (GMOD_MCP_PORT / --port) starts its clients on that port: without -mcpport they register on 27080,
    # where this bridge cannot see them, and join whatever cluster runs there (an isolated test cluster was impossible).
    check("LAUNCH_PORT a bridge on base port %d passes -mcpport %d to its clients" % (S["port"], S["port"]),
          any(re.search(r" -mcpport %d(\s|$)" % S["port"], l) for l in argv_lines(1)), argv_lines())
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "my task; \"x\"", "timeout_s": 30, "game_dir": S["game"]})
    check("CHAOS_OWNER a label with spaces and quotes is encoded (no space, quote or ';' reaches the command line)",
          any("-mcp_owner my%20task%3B%20%22x%22" in l for l in argv_lines(2)), argv_lines())
    sc, err = S["call"]("instances_launch", {"count": 1, "timeout_s": 30, "game_dir": S["game"]})
    check("CHAOS_OWNER no owner: no -mcp_owner option", sum("-mcp_owner" in l for l in argv_lines(3)) == 2, argv_lines())
    S["close"]()

    # A keep:true client of an earlier bridge session: not in this bridge's table. Its module says owner and test_client.
    import subprocess as sp
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    procs = [sp.Popen([fake], stdout=sp.DEVNULL, stderr=sp.DEVNULL) for _ in range(6)]
    keep1, user1, other2, notag, crashed, local_pid = [p.pid for p in procs]
    try:
        S = chaos_session(extra_instances=[
            {"id": "keep-1", "pid": keep1, "port": 1, "mode": "client", "state": "running", "owner": "fork-a", "test_client": True},
            {"id": "user-1", "pid": user1, "port": 1, "mode": "client", "state": "running", "owner": "fork-a", "test_client": False},
            {"id": "other-2", "pid": other2, "port": 1, "mode": "client", "state": "running", "owner": "fork-b", "test_client": True},
            {"id": "notag-1", "pid": notag, "port": 1, "mode": "client", "state": "running", "test_client": True},
            {"id": "dead-1", "pid": crashed, "port": 1, "mode": "client", "state": "crashed", "owner": "fork-a", "test_client": True}])
        sc, _ = S["call"]("instances_list", {"owner": "fork-a"}, 20)
        ids = sorted(e.get("id") for e in sc.get("instances", []))
        check("CHAOS_OWNER instances_list shows the owner of instances another session launched, and the owner filter finds them",
              ids == ["dead-1", "keep-1", "user-1"] and all(e.get("owner") == "fork-a" for e in sc.get("instances", [])), sc)
        sc, err = S["call"]("instances_close", {"owner": "fork-a"}, 40)
        closed = sc.get("closed", [])
        check("CHAOS_OWNER instances_close {owner} closes the keep:true test client of another session (pid, instance, owner, launched_by_other_session)",
              [(c.get("pid"), c.get("instance"), c.get("owner")) for c in closed] == [(keep1, "keep-1", "fork-a")] and closed[0].get("launched_by_other_session") is True, sc)
        time.sleep(0.5)
        check("CHAOS_OWNER that process ended; the game that is not a test client (same owner), the other owner, the untagged one and the crashed one are untouched",
              not alive(keep1) and all(alive(p) for p in (user1, other2, notag, crashed)), {"alive": [alive(p) for p in (keep1, user1, other2, notag, crashed)]})
        check("CHAOS_OWNER the refusal says which instance is not a test client and why", "user-1" in json.dumps(sc.get("refused", [])) and "test client" in sc.get("why_refused", ""), sc)
        sc, err = S["call"]("instances_close", {"pids": [notag], "instances": ["notag-1", "other-2"]}, 30)
        check("CHAOS_OWNER an instance of another session without this owner tag is still refused (by pid and by id), and stays alive",
              err is True and sc.get("closed") == [] and alive(notag) and alive(other2), sc)
        sc, err = S["call"]("instances_close", {"owner": "nobody"}, 30)
        check("CHAOS_OWNER an owner nobody carries: refused, error", err is True and "owner:nobody" in sc.get("refused", []), sc)
        sc, err = S["call"]("instances_close", {"all": True}, 30)
        check("CHAOS_OWNER all: true never reaches another session's clients", sc.get("closed") == [] and alive(other2) and alive(notag), sc)
        S["close"]()
    finally:
        for p in procs:
            try: p.kill()
            except OSError: pass


def case_return_focus():
    """FO-6 (live finding, x86-64 branch): a test client took the foreground window and kept it. instances_launch records the foreground
    window before each start and passes it as `-mcp_return_focus <decimal handle>` (the module gives the foreground back to it), and
    starts the client with a window shown without activation (STARTF_USESHOWWINDOW + SW_SHOWNOACTIVATE). Stand-in game, Windows."""
    print("== RETURN_FOCUS: -mcp_return_focus and the no-activate start", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("RETURN_FOCUS stand-in game built next to the bridge", False)
        return
    import ctypes, re
    user32 = ctypes.windll.user32
    startup = os.path.join(tempfile.mkdtemp(prefix="gmcp-focus-"), "startup.txt")
    S = chaos_session(extra_env={"GMCP_FAKE_STARTUP": startup})
    def lines(name, n=0): return lines_of(startup if name == "startup.txt" else os.path.join(S["work"], name), n)
    fg_before = user32.GetForegroundWindow()
    sc, err = S["call"]("instances_launch", {"count": 2, "timeout_s": 30, "game_dir": S["game"], "desktop": "shared"})  # Issue #14: on the private desktop no focus is handed back
    fg_after = user32.GetForegroundWindow()
    argv = lines("argv.txt", 2)
    handles = [re.search(r" -mcp_return_focus (\S+)", l) for l in argv]
    values = [m.group(1) if m else None for m in handles]
    if fg_before and fg_before == fg_after:
        check("RETURN_FOCUS every client of a launch carries the foreground window the user had (decimal handle)", len(argv) == 2 and values == [str(fg_before)] * 2, (argv, fg_before))
    else:
        check("RETURN_FOCUS (the foreground changed during the test: only the form is checked) the option is a valid decimal handle or absent", all(v is None or (v.isdigit() and not v.startswith("0") and 0 < int(v) <= 0xFFFFFFFF) for v in values), (argv, fg_before, fg_after))
    check("RETURN_FOCUS the option comes after the fixed options and nothing else follows it but the owner/restore options",
          all(m is None or "-mcp_test_client" in l[:m.start()] for l, m in zip(argv, handles)), argv)
    st = lines("startup.txt", 2)
    check("RETURN_FOCUS clients start with a window shown without activation (SW_SHOWNOACTIVATE = 4, STARTF_USESHOWWINDOW)", len(st) == 2 and all(x == "show=4 uses_show=1" for x in st), st)
    S["close"]()


def fake_module(path, version):
    """A stand-in module file: junk bytes around the marker the real module carries (`GMCP_MODULE_VERSION=<version>`). version None: no marker."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(b"MZ\x90\x00junk" + (b"GMCP_MODULE_VERSION=" + version.encode() + b"\x00" if version else b"") + b"tail")


def case_private_desktop():
    """Issue #14: instances_launch starts the test clients on a private Windows desktop of the bridge session (one per session, kept
    while its clients run, closed after), so that they never find the user's game windows to send them the engine's "release your GPU
    resources" message. They are silent by default (nobody can see or close them by hand); desktop: "shared" is the old behaviour.
    Stand-in game that records the name of the desktop it runs on."""
    print("== PRIVATE_DESKTOP: test clients on a private desktop (Issue #14)", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("PRIVATE_DESKTOP stand-in game built next to the bridge", False)
        return
    import ctypes, re
    user32 = ctypes.windll.user32
    user32.OpenDesktopW.restype = ctypes.c_void_p
    def desktop_exists(name):
        h = user32.OpenDesktopW(name, 0, False, 0x0040)  # DESKTOP_ENUMERATE
        if h: user32.CloseDesktop(ctypes.c_void_p(h))
        return bool(h)
    ddir = tempfile.mkdtemp(prefix="gmcp-desk-")
    S = chaos_session(extra_env={"GMCP_FAKE_DESKTOP_DIR": ddir})
    def desk(pid):
        for _ in range(50):
            try: return open(os.path.join(ddir, "%d.desktop" % pid), encoding="utf-8").read()
            except OSError: time.sleep(0.1)
        return None
    def argv_lines(n=0): return lines_of(os.path.join(S["work"], "argv.txt"), n)
    def alive(pid):
        h = ctypes.windll.kernel32.OpenProcess(0x00100000, False, pid)
        if not h: return False
        r = ctypes.windll.kernel32.WaitForSingleObject(h, 0) == 0x102; ctypes.windll.kernel32.CloseHandle(h); return r
    try:
        # 1. The default: a private desktop, no -mcp_return_focus (the client never takes the user's foreground), silent.
        sc, err = S["call"]("instances_launch", {"count": 2, "owner": "pd", "timeout_s": 30, "game_dir": S["game"], "verbose": True})
        ins = sc.get("instances", [])
        names = [desk(i["pid"]) for i in ins]
        check("PRIVATE_DESKTOP default: both clients run on a desktop that is not the user's (named gmod-mcp-<pid>), the same one for both",
              len(ins) == 2 and names[0] and names[0] == names[1] and re.fullmatch(r"gmod-mcp-\d+", names[0]) is not None, (sc, names))
        name = names[0]
        check("PRIVATE_DESKTOP the result says desktop private and names it", sc.get("desktop") == "private" and sc.get("desktop_name") == name and "desktop_note" in sc, sc)
        check("PRIVATE_DESKTOP the desktop exists while the clients run", name and desktop_exists(name), name)
        lines = argv_lines(2)
        check("PRIVATE_DESKTOP no -mcp_return_focus (nothing to give back: the client is not in front of the user)", len(lines) == 2 and all("-mcp_return_focus" not in l for l in lines), lines)
        check("PRIVATE_DESKTOP silent by default: -nosound, and the result says sound false", len(lines) == 2 and all("-nosound" in l for l in lines) and sc.get("sound") is False, (lines, sc.get("sound")))
        lst, _ = S["call"]("instances_list", {})
        mine = [e for e in lst.get("instances", []) if e.get("launched_by_this_session")]
        check("PRIVATE_DESKTOP instances_list marks the clients of the session with their desktop (private)", len(mine) == 2 and all(e.get("desktop") == "private" for e in mine), lst)
        # 2. A second launch of the same session reuses the desktop.
        sc2, err = S["call"]("instances_launch", {"count": 1, "owner": "pd", "timeout_s": 30, "game_dir": S["game"], "sound": True})
        ins2 = sc2.get("instances", [])
        check("PRIVATE_DESKTOP a second launch of the session uses the same desktop", len(ins2) == 1 and desk(ins2[0]["pid"]) == name and sc2.get("desktop_name") == name, (sc2, name))
        check("PRIVATE_DESKTOP sound: true keeps the audio engine (no -nosound)", len(argv_lines(3)) == 3 and "-nosound" not in argv_lines()[2] and sc2.get("sound") is True, argv_lines())
        # 3. instances_close of one client leaves the desktop (the others still use it); the last one closes it.
        pids = [i["pid"] for i in ins + ins2]
        S["call"]("instances_close", {"pids": [pids[0], pids[1]]}, 30)
        for _ in range(50):  # the processes end shortly after the answer
            if not alive(pids[0]) and not alive(pids[1]): break
            time.sleep(0.1)
        check("PRIVATE_DESKTOP closing two of three clients: they are gone, the desktop stays for the third", not alive(pids[0]) and not alive(pids[1]) and alive(pids[2]) and desktop_exists(name), [alive(p) for p in pids])
        S["call"]("instances_close", {"all": True}, 30)
        gone = False
        for _ in range(50):
            gone = not alive(pids[2]) and not desktop_exists(name)
            if gone: break
            time.sleep(0.1)
        check("PRIVATE_DESKTOP closing the last client closes the desktop", gone, (alive(pids[2]), desktop_exists(name)))
        # 4. A later launch makes a desktop again.
        sc3, err = S["call"]("instances_launch", {"count": 1, "owner": "pd", "timeout_s": 30, "game_dir": S["game"]})
        i3 = sc3.get("instances", [{}])[0]
        n3 = desk(i3.get("pid", 0))
        check("PRIVATE_DESKTOP a launch after the desktop was closed creates it again", n3 and desktop_exists(n3), (sc3, n3))
        # 5. The session ends: the client and its desktop go.
        S["b"].close()
        time.sleep(1.5)
        check("PRIVATE_DESKTOP the session ends: the client is closed and the desktop is gone", not alive(i3.get("pid", 0)) and not desktop_exists(n3), (alive(i3.get("pid", 0)), n3))
    finally:
        S["close"]()
    # 6. desktop: "shared" is the old behaviour: the user's desktop, sound on by default, the foreground handed back.
    ddir2 = tempfile.mkdtemp(prefix="gmcp-desk-")
    S = chaos_session(extra_env={"GMCP_FAKE_DESKTOP_DIR": ddir2})
    try:
        sc, err = S["call"]("instances_launch", {"count": 1, "owner": "pd", "timeout_s": 30, "game_dir": S["game"], "desktop": "shared"})
        i = sc.get("instances", [{}])[0]
        d2 = None
        for _ in range(50):
            try: d2 = open(os.path.join(ddir2, "%d.desktop" % i.get("pid", 0)), encoding="utf-8").read(); break
            except OSError: time.sleep(0.1)
        lines = argv_lines(1)
        check("PRIVATE_DESKTOP desktop shared: the client is on the desktop the bridge runs on", d2 is not None and not d2.startswith("gmod-mcp-"), d2)
        check("PRIVATE_DESKTOP desktop shared: result says shared, no desktop_name, sound on by default", sc.get("desktop") == "shared" and "desktop_name" not in sc and sc.get("sound") is True and all("-nosound" not in l for l in lines), (sc, lines))
    finally:
        S["close"]()
    # 7. A wrong value is refused before anything starts.
    S = chaos_session()
    try:
        sc, err = S["call"]("instances_launch", {"count": 1, "game_dir": S["game"], "desktop": "hidden"})
        check("PRIVATE_DESKTOP desktop: \"hidden\" is refused (invalid_params), nothing started", sc.get("error", {}).get("code") == "invalid_params" and S["started"]() == [], sc)
    finally:
        S["close"]()


def case_module_check():
    """Issue #13: the module installed in the game folder is compared with the one the bridge ships (--module-dir) BEFORE a launch: an older
    one refuses the launch with the update steps (ignore_outdated_module overrides), and `module_outdated` is in instances_list and in the
    game_not_running error while no game runs. Files only (a marker string in each module file); the stand-in game, no real game."""
    print("== MODULE_CHECK: installed module vs shipped module (Issue #13)", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("MODULE_CHECK stand-in game built next to the bridge", False)
        return
    dll = "gmsv_mcpagent_win64.dll"
    shipped = tempfile.mkdtemp(prefix="gmcp-shipped-")
    fake_module(os.path.join(shipped, "garrysmod", "lua", "bin", dll), "0.9.0")
    S = chaos_session(extra_env={"GMOD_MCP_MODULE_DIR": shipped})
    inst = os.path.join(S["game"], "garrysmod", "lua", "bin", dll)
    def launch(**kw):
        return S["call"]("instances_launch", dict({"count": 1, "owner": "mc", "timeout_s": 30, "game_dir": S["game"]}, **kw))
    try:
        fake_module(inst, "0.1.0")
        sc, err = launch()
        e = sc.get("error", {})
        check("MODULE_CHECK older module: the launch is refused (module_outdated), nothing started", e.get("code") == "module_outdated" and err is True and S["started"]() == [], sc)
        check("MODULE_CHECK the refusal names the one command that updates every place", "--update-modules" in e.get("message", ""), e)
        check("MODULE_CHECK ... the message names both versions, says nothing was started, and gives the update steps (--module-dir, quit, copy)",
              all(x in e.get("message", "") for x in ("0.1.0", "0.9.0", "--module-dir", "ignore_outdated_module")) and "nothing was started" in e.get("message", "").lower(), e)
        check("MODULE_CHECK ... details carry installed, shipped and the file", e.get("details", {}).get("installed") == "0.1.0" and e.get("details", {}).get("shipped") == "0.9.0" and "installed_file" in e.get("details", {}), e)
        sc, err = launch(ignore_outdated_module=True)
        check("MODULE_CHECK ignore_outdated_module: the client starts, and the result still says the module is outdated", not err and len(sc.get("instances", [])) == 1 and sc.get("module", {}).get("state") == "outdated" and "outdated" in sc.get("warning", ""), sc)
        S["call"]("instances_close", {"all": True}, 30)
        fake_module(inst, None)
        n_before = len(S["started"]())  # the client of the previous step left its pid file
        sc, err = launch()
        check("MODULE_CHECK a module without marker (built before the check existed) counts as older: refused, nothing started", sc.get("error", {}).get("code") == "module_outdated" and len(S["started"]()) == n_before, sc)
        fake_module(inst, "0.9.0")
        sc, err = launch()
        check("MODULE_CHECK same version: starts, nothing said of the module (Issue #58), no warning", not err and len(sc.get("instances", [])) == 1 and "module" not in sc and "warning" not in sc, sc)
        S["call"]("instances_close", {"all": True}, 30)
        fake_module(inst, "1.0.0")
        sc, err = launch()
        check("MODULE_CHECK newer version (a development build): starts, not outdated", not err and len(sc.get("instances", [])) == 1 and sc.get("module", {}).get("state") == "newer", sc)
        S["call"]("instances_close", {"all": True}, 30)
        os.remove(inst)
        sc, err = launch()
        check("MODULE_CHECK no module file in the game folder: starts (an addon may carry it), module.state missing, and says so", not err and sc.get("module", {}).get("state") == "missing" and "missing" in json.dumps(sc.get("module", {})) , sc)
        S["call"]("instances_close", {"all": True}, 30)
    finally:
        S["close"]()
    # The shipped module cannot be read (a development checkout): nothing is compared, nothing is refused.
    S = chaos_session(extra_env={"GMOD_MCP_MODULE_DIR": os.path.join(shipped, "nowhere")})
    try:
        fake_module(os.path.join(S["game"], "garrysmod", "lua", "bin", dll), "0.1.0")
        sc, err = S["call"]("instances_launch", {"count": 1, "owner": "mc", "timeout_s": 30, "game_dir": S["game"]})
        check("MODULE_CHECK no shipped module to compare with: no refusal, module.state unknown (Issue #58: shown when unknown)", not err and len(sc.get("instances", [])) == 1 and sc.get("module", {}).get("state") == "unknown" and "warning" not in sc, sc)
    finally:
        S["close"]()
    # No game runs: instances_list and the game_not_running error carry module_outdated (the game folder is the one the bridge remembers).
    def offline(installed):
        game = tempfile.mkdtemp(prefix="gmcp-modgame-")
        shutil.copy(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe"), os.path.join(game, "gmod_win64.exe"))
        if installed != "absent": fake_module(os.path.join(game, "garrysmod", "lua", "bin", dll), installed)
        env = isolated_config(with_token=True)
        env["GMOD_MCP_MODULE_DIR"] = shipped
        with open(os.path.join(env["_TEST_CONFIG_DIR"], "gmod-mcp", "bridge-cache.json"), "w") as f: json.dump({"game_root": game}, f)
        b = Bridge(free_port(), env)
        def call(tool):
            r = b.req("tools/call", {"name": tool, "arguments": {}}, 20)
            return (r or {}).get("result", {}).get("structuredContent", {})
        out = (call("instances_list"), call("status"))
        b.close(); shutil.rmtree(game, ignore_errors=True)
        return out
    lst, st = offline("0.1.0")
    check("MODULE_CHECK no game: instances_list says module_outdated true and names both versions", lst.get("module_outdated") is True and lst.get("module_check", {}).get("installed") == "0.1.0" and lst.get("module_check", {}).get("shipped") == "0.9.0", lst)
    check("MODULE_CHECK no game: the game_not_running error of status carries module_outdated true", st.get("error", {}).get("code") == "game_not_running" and st.get("error", {}).get("details", {}).get("module_outdated") is True, st)
    lst, st = offline("0.9.0")
    check("MODULE_CHECK no game, current module: module_outdated false", lst.get("module_outdated") is False and st.get("error", {}).get("details", {}).get("module_outdated") is False, (lst, st))
    lst, st = offline("absent")
    check("MODULE_CHECK no game, no module file: module_outdated is not claimed (missing)", "module_outdated" not in lst and lst.get("module_check", {}).get("state") == "missing", lst)
    shutil.rmtree(shipped, ignore_errors=True)



def case_chaos_memory():
    """Issue #8 (chaos test G4): low_memory counts the game processes of this game folder, not only the registered instances and
    this bridge's own clients: clients another session started that have not registered yet are running too. Both numbers are
    reported (stand-in game processes started outside the bridge, fake game server)."""
    print("== CHAOS_MEMORY: low_memory counts unregistered game processes", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("CHAOS_MEMORY stand-in game built next to the bridge", False)
        return
    import subprocess as sp
    S = chaos_session(extra_env={"GMOD_MCP_FAKE_FREE_COMMIT_MB": "1780", "GMOD_MCP_FAKE_FREE_RAM_MB": "6000"})
    exe = os.path.join(S["game"], "gmod_win64.exe")
    procs = []
    try:
        # Nothing runs: running_clients 0, game_processes 0.
        sc, err = S["call"]("instances_launch", {"count": 1, "owner": "g4", "timeout_s": 30, "game_dir": S["game"]})
        d = sc.get("error", {}).get("details", {})
        check("CHAOS_MEMORY nothing runs: low_memory with running_clients 0, registered_clients 0, game_processes 0",
              sc.get("error", {}).get("code") == "low_memory" and d.get("running_clients") == 0 and d.get("registered_clients") == 0 and d.get("game_processes") == 0, sc)
        # Three game processes started by other sessions, not registered (still starting); one of them is registered after all, plus a registered fake.
        # Issue #8 (live chaos test): every game starts about 2 helper processes of the same executable; they are not games (stand-ins
        # started with GMCP_FAKE_CHILDREN=2 do the same: 3 games, 6 helpers).
        procs = [sp.Popen([exe], stdout=sp.DEVNULL, stderr=sp.DEVNULL, env=dict(os.environ, GMCP_FAKE_CHILDREN="2")) for _ in range(3)]
        time.sleep(1.5)
        S["srv"].extra_instances = [{"id": "reg-1", "pid": procs[0].pid, "port": 1, "mode": "client", "state": "running"},
                                    {"id": "reg-2", "pid": 4000001, "port": 1, "mode": "client", "state": "running"}]
        sc, err = S["call"]("instances_launch", {"count": 1, "owner": "g4", "timeout_s": 30, "game_dir": S["game"]})
        e = sc.get("error", {}); d = e.get("details", {})
        check("CHAOS_MEMORY 3 unregistered-or-not game processes + 1 fake registered one: running_clients 4 (union), registered_clients 2, game_processes 3",
              e.get("code") == "low_memory" and d.get("running_clients") == 4 and d.get("registered_clients") == 2 and d.get("game_processes") == 3, sc)
        check("CHAOS_MEMORY the helper processes a game starts (same executable, parent is a game) are not counted: 3 games with 6 helpers read 3",
              d.get("game_processes") == 3, d)
        check("CHAOS_MEMORY the message gives both numbers", "2 registered" in e.get("message", "") and "3 game processes" in e.get("message", ""), e)
        check("CHAOS_MEMORY nothing started", S["started"]() == [], S["started"]())
    finally:
        for p in procs:
            sp.run(["taskkill", "/F", "/T", "/PID", str(p.pid)], capture_output=True)  # the helpers too (a killed game leaves them)
        S["close"]()


def live_cluster(member_pid, coordinator_pid=1):
    """What a fake coordinator answers to instances_list: two games, one of them the coordinator. `member_pid` should be a
    process that really lives (or does not, to play a member that died): the bridge checks it before it waits for a hand-over."""
    return lambda: {"instances": [{"id": "client-1", "pid": coordinator_pid, "port": 27081, "mode": "client", "state": "running", "role": "coordinator", "self": True},
                                  {"id": "client-2", "pid": member_pid, "port": 27082, "mode": "client", "state": "running", "role": "member"}],
                    "coordinator_id": "client-1"}


class DyingListener:
    """What a coordinator's listener does in its last moments (live 2026-11-20): it still accepts a connection, reads the request,
    then drops it with no answer (a reset). Stands in for the base port between the process being killed and the port closing."""
    def __init__(self, port):
        self.s = socket.socket(); self.s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.s.bind(("127.0.0.1", port)); self.s.listen(16)
        self.n, self.run = 0, True
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while self.run:
            try: c, _ = self.s.accept()
            except OSError: return
            self.n += 1
            try: c.recv(65536)
            except OSError: pass
            try:
                c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                c.close()
            except OSError: pass

    def stop(self):
        self.run = False
        # On Linux close() alone does not wake a thread blocked in accept(), and the listening socket (so the port) stays
        # open until it returns: shutdown() first (the accept then fails and the loop ends).
        try: self.s.shutdown(socket.SHUT_RDWR)
        except OSError: pass
        try: self.s.close()
        except OSError: pass


def case_chaos_relay():
    """Issue #6 (chaos test of the hand-over, live 2026-11-20), BUG-1: a call in flight when the coordinator dies is not
    "game_not_running": the target game lives and the call may have run (relay_lost, maybe_executed). instances_launch polls
    the client before it reports a map failure (a map_load whose answer was lost, the map loaded)."""
    print("== CHAOS_RELAY: a call lost in flight during a hand-over", flush=True)
    env0 = isolated_config(with_token=True)
    env0["GMOD_MCP_HANDOVER_WAIT_S"] = "4"
    env0["GMOD_MCP_FP7137_WORKAROUND"] = "0"
    me = os.getpid()
    # 1. Another game lives (seen in instances_list): the connection breaks mid-call (the answer never comes).
    port = free_port()
    srv = FakeServer(port, version=bridge_version()); srv.instances_answer = live_cluster(me)
    b = Bridge(port, env0)
    b.req("tools/call", {"name": "instances_list", "arguments": {}})
    srv.map_load_hook = lambda a: time.sleep(1.0)
    t0 = time.time()
    r = b.req("tools/call", {"name": "map_load", "arguments": {"instance": "client-2", "map": "gm_construct"}}, 30)
    res = (r or {}).get("result", {}); sc = res.get("structuredContent", {}); e = sc.get("error", {}); d = e.get("details", {})
    check("CHAOS_RELAY a call lost in flight while another game lives: relay_lost, isError, not game_not_running",
          res.get("isError") and e.get("code") == "relay_lost", r)
    check("CHAOS_RELAY ... retry_after_s and maybe_executed: true in details, and the message says the call may have run",
          d.get("maybe_executed") is True and d.get("retry_after_s", 0) > 0 and "may have" in e.get("message", "") and "Start the game" not in e.get("message", ""), e)
    check("CHAOS_RELAY ... answered at once (no wait for a hand-over: it would repeat a call that may have run)", time.time() - t0 < 3.5, time.time() - t0)
    check("CHAOS_RELAY ... the text twin is the same JSON", json_equal(res["content"][0]["text"], sc), res)
    srv.stop(); b.close()
    # 2. No other game known to live: the same cut is a closed game (unchanged).
    port = free_port()
    srv = FakeServer(port, version=bridge_version())
    b = Bridge(port, env0)
    srv.map_load_hook = lambda a: time.sleep(1.0)
    r = b.req("tools/call", {"name": "map_load", "arguments": {"map": "gm_construct"}}, 30)
    sc = (r or {}).get("result", {}).get("structuredContent", {})
    check("CHAOS_RELAY nothing else known to live: a connection cut mid-call is still game_not_running", sc.get("error", {}).get("code") == "game_not_running", r)
    srv.stop(); b.close()
    # 5. Issue #6 (BUG-2): a FRESH call while the dying listener still accepts: the connection is made, then reset before any answer.
    # Nothing ran: it is the same as a refused connection, ridden out until the next game takes the base port (here after 1.6 s).
    port = free_port()
    srv = FakeServer(port, version=bridge_version()); srv.instances_answer = live_cluster(me)
    b = Bridge(port, env0)
    b.req("tools/call", {"name": "instances_list", "arguments": {}})
    srv.stop()
    dying = DyingListener(port)
    new = {}
    def takeover():
        time.sleep(1.6); dying.stop(); time.sleep(0.2)
        new["srv"] = FakeServer(port, version=bridge_version())
    threading.Thread(target=takeover, daemon=True).start()
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-2"}}, 25)
    res = (r or {}).get("result", {})
    check("CHAOS_RELAY BUG-2: a fresh call reset by the dying listener is ridden out and answered by the next coordinator",
          dying.n >= 1 and not res.get("isError") and res.get("structuredContent", {}).get("args", {}).get("instance") == "client-2" and 1.4 < time.time() - t0 < 5,
          {"hits": dying.n, "took": time.time() - t0, "r": r})
    b.close()
    if "srv" in new: new["srv"].stop()
    # ... but a call that was already running for a while (not fresh) when the connection broke is relay_lost, not retried (case 1).
    # 6. No other game known to live: a reset on a fresh call is a closed game, said at once (unchanged).
    port = free_port()
    dying = DyingListener(port)
    b = Bridge(port, env0)
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {}}, 25)
    check("CHAOS_RELAY BUG-2: a fresh call reset with no other game known: game_not_running at once", "game_not_running" in json.dumps(r) and time.time() - t0 < 2.5, (time.time() - t0, r))
    b.close(); dying.stop()
    # 7. Issue #6 (BUG-3): the last other games are gone (the member's process died with the coordinator): nobody can take the role
    # over. The bridge knew two games a moment ago, but no process of them lives: game_not_running at once, not 30 s of coordinator_changing.
    member = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"])
    port = free_port()
    srv = FakeServer(port, version=bridge_version()); srv.instances_answer = live_cluster(member.pid)
    b = Bridge(port, env0)
    b.req("tools/call", {"name": "instances_list", "arguments": {}})
    srv.stop(); member.kill(); member.wait()
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-2"}}, 25)
    check("CHAOS_RELAY BUG-3: the other games' processes are all gone: game_not_running at once (no coordinator_changing)",
          "game_not_running" in json.dumps(r) and "coordinator_changing" not in json.dumps(r) and time.time() - t0 < 2.5, (time.time() - t0, r))
    b.close()
    # 8. A list that shows one instance only (the others closed) forgets the hand-over memory, even when a process of the earlier list lives.
    port = free_port()
    srv = FakeServer(port, version=bridge_version()); srv.instances_answer = live_cluster(me)
    b = Bridge(port, env0)
    b.req("tools/call", {"name": "instances_list", "arguments": {}})
    srv.instances_answer = lambda: {"instances": [{"id": "client-1", "pid": me, "port": 27081, "mode": "client", "state": "running", "role": "coordinator", "self": True}], "coordinator_id": "client-1"}
    b.req("tools/call", {"name": "instances_list", "arguments": {}})
    srv.stop()
    t0 = time.time()
    r = b.req("tools/call", {"name": "echo", "arguments": {"instance": "client-2"}}, 25)
    check("CHAOS_RELAY BUG-3: a list showing one instance resets the hand-over memory: game_not_running at once", "game_not_running" in json.dumps(r) and time.time() - t0 < 2.5, (time.time() - t0, r))
    b.close()
    if os.name != "nt":
        print("   (the launch scenarios are Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("CHAOS_RELAY stand-in game built next to the bridge", False)
        return
    # 3. instances_launch {map}: the client's map_load answer is lost, the map loaded (status says it, after a loading phase).
    S = chaos_session()
    S["srv"].map_load_hook = lambda a: time.sleep(1.0)
    polls = {"n": 0}
    def status(a):
        polls["n"] += 1
        return {"map": "gm_construct" if polls["n"] >= 3 else "", "loading": polls["n"] < 3}
    S["srv"].status_answer = status
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "d1", "timeout_s": 60, "game_dir": S["game"], "map": "gm_construct"})
    inst = (sc.get("instances") or [{}])[0]
    check("CHAOS_RELAY instances_launch: a map_load answer lost while the client loaded the map: reported as loaded (status polled until loading ended)",
          err is not True and inst.get("map") == "gm_construct" and "map_error" not in inst and polls["n"] >= 3, {"polls": polls["n"], "sc": sc})
    S["close"]()
    # 4. The client did not load it (not loading, another map): the failure is reported, as relay_lost.
    S = chaos_session()
    S["srv"].map_load_hook = lambda a: time.sleep(1.0)
    S["srv"].status_answer = lambda a: {"map": "gm_other", "loading": False}
    sc, err = S["call"]("instances_launch", {"count": 1, "owner": "d1", "timeout_s": 60, "game_dir": S["game"], "map": "gm_construct"})
    inst = (sc.get("instances") or [{}])[0]
    me_err = inst.get("map_error", {})
    check("CHAOS_RELAY instances_launch: the client reports another map and is not loading: map_error relay_lost (maybe_executed), map null",
          err is True and inst.get("map") is None and me_err.get("code") == "relay_lost" and me_err.get("details", {}).get("maybe_executed") is True, sc)
    S["close"]()


def case_chaos_maps():
    """Issue #7 follow-up (live chaos test 2026-11-20): "at most 2 maps at a time" was per call. Two launches of 2 clients each, plus a
    map_load, had 5 games loading at once. The cap is now global: every map load of every bridge (instances_launch {map} and map_load)
    registers in the shared FP7137 state and waits while 2 others are registered (fake game server counting concurrent loads,
    stand-in games, Windows)."""
    print("== CHAOS_MAPS: at most 2 maps load at a time across every bridge", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("CHAOS_MAPS stand-in game built next to the bridge", False)
        return
    import shutil
    game = tempfile.mkdtemp(prefix="gmcp-fake-game-")
    shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
    launch_args = lambda **kw: dict({"count": 2, "owner": "maps", "timeout_s": 120, "game_dir": game, "map": "gm_x"}, **kw)
    for off in (False, True):
        port, env, srv = fp_setup(settle_ms=1500, workaround="0" if off else None, hold={"*": 1.5})
        env.update(GMOD_MCP_FAKE_FREE_COMMIT_MB="100000", GMOD_MCP_FAKE_FREE_RAM_MB="100000")
        a, b, c = Bridge(port, env), Bridge(port, env), Bridge(port, env)
        rid_a = fp_call(a, "instances_launch", launch_args(), 120)
        rid_b = fp_call(b, "instances_launch", launch_args(), 120)
        end = time.time() + 60
        while not srv.map_log and time.time() < end: time.sleep(0.05)
        rid_c = fp_call(c, "map_load", {"map": "gm_y", "timeout_s": 120}, 120)
        res_a, sc_a = fp_result(a, rid_a, 120)
        res_b, sc_b = fp_result(b, rid_b, 120)
        res_c, sc_c = fp_result(c, rid_c, 60)
        tag = "CHAOS_MAPS kill switch off: " if off else "CHAOS_MAPS "
        check(tag + "every call succeeded (2 + 2 + 1 loads)", not res_a.get("isError") and not res_b.get("isError") and not res_c.get("isError") and len(srv.map_log) == 5,
              {"a": sc_a.get("error"), "b": sc_b.get("error"), "c": sc_c.get("error"), "loads": len(srv.map_log)})
        if off:
            check(tag + "the loads overlap beyond 2 (no cap)", srv.map_max >= 3, srv.map_max)
        else:
            check(tag + "never more than 2 maps loading at the same time (two launches and a map_load, three bridges)", srv.map_max == 2, srv.map_max)
        for x in (a, b):
            x.req("tools/call", {"name": "instances_close", "arguments": {"all": True}}, 30)
        for x in (a, b, c): x.close()
        srv.stop()
    shutil.rmtree(game, ignore_errors=True)


def case_chaos_job():
    """Issue #8 (live chaos test): a bridge killed with taskkill /F (or TerminateProcess) used to leave its keep:false clients running
    forever (nothing runs in a killed process). The launched keep:false clients now live in a job object that closes with the bridge
    (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE): the game and the helper processes it started (the real game has about 2) end with it. A
    keep:true client is NOT in the job and survives (stand-in game that starts children, Windows)."""
    print("== CHAOS_JOB: keep:false clients end with a bridge that was killed, keep:true ones do not", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("CHAOS_JOB stand-in game built next to the bridge", False)
        return
    import shutil
    def run(keep):
        cdir = tempfile.mkdtemp(prefix="gmcp-chaos-kids-")
        S = chaos_session(extra_env={"GMCP_FAKE_CHILDREN": "2", "GMCP_FAKE_CHILD_PID_DIR": cdir})
        sc, err = S["call"]("instances_launch", {"count": 1, "owner": "job", "timeout_s": 30, "game_dir": S["game"], "keep": keep})
        game_pids = S["started"]()
        end = time.time() + 10
        while len(os.listdir(cdir)) < 2 and time.time() < end: time.sleep(0.1)
        kids = [int(open(os.path.join(cdir, f)).read() or 0) for f in os.listdir(cdir)]
        everyone = game_pids + kids
        out = {"ok": not err and len(game_pids) == 1 and len(kids) == 2 and all(alive(p) for p in everyone), "sc": sc, "pids": everyone}
        S["b"].p.kill()  # TerminateProcess: no clean exit, no chance to close anything
        S["b"].p.wait(10)
        time.sleep(2.0)
        out["alive"] = [alive(p) for p in everyone]
        for p in everyone:
            if alive(p): subprocess.run(["taskkill", "/F", "/PID", str(p)], capture_output=True)
        S["srv"].stop()
        shutil.rmtree(S["game"], ignore_errors=True); shutil.rmtree(S["work"], ignore_errors=True); shutil.rmtree(cdir, ignore_errors=True)
        return out
    o = run(False)
    check("CHAOS_JOB a keep:false client and its 2 helper processes ran before the bridge was killed", o["ok"], o)
    check("CHAOS_JOB the bridge was killed (TerminateProcess): the client and its helper processes ended with it", o["ok"] and not any(o["alive"]), o)
    o = run(True)
    check("CHAOS_JOB a keep:true client and its 2 helper processes ran before the bridge was killed", o["ok"], o)
    check("CHAOS_JOB ... and they are still running after it (not in the job object)", o["ok"] and all(o["alive"]), o)


def case_chaos_close():
    """Issue #8 (live chaos test): instances_close {owner} listed a pid that had already quit as `closed`. A client that is gone
    before the call is `already_gone` (nothing was closed), for this session's clients and for another session's keep:true test client
    (stand-in games, fake game server, Windows)."""
    print("== CHAOS_CLOSE: instances_close reports what was already gone", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    if not os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")):
        check("CHAOS_CLOSE stand-in game built next to the bridge", False)
        return
    work = tempfile.mkdtemp(prefix="gmcp-chaos-close-")
    trigger = os.path.join(work, "go")
    dead = fp_dead_pid()
    # A client of this session quit by itself (clean exit) before instances_close; another one still runs; a foreign test client's
    # process (another session, keep: true) is gone too, and a third one lives.
    live_foreign = subprocess.Popen([os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        S = chaos_session(extra_env={"GMCP_FAKE_TRIGGER": trigger, "GMCP_FAKE_EXIT": "0", "GMCP_FAKE_DUMP": "0"},
                          extra_instances=[{"id": "gone-9", "pid": dead, "port": 1, "mode": "client", "state": "running", "owner": "other", "test_client": True},
                                           {"id": "live-9", "pid": live_foreign.pid, "port": 1, "mode": "client", "state": "running", "owner": "other", "test_client": True}])
        sc, err = S["call"]("instances_launch", {"count": 1, "owner": "mine", "timeout_s": 30, "game_dir": S["game"]})
        mine = S["started"]()[0]
        open(trigger, "w").close()
        end = time.time() + 10
        while alive(mine) and time.time() < end: time.sleep(0.1)
        check("CHAOS_CLOSE the client quit by itself before the close", not alive(mine), mine)
        sc, err = S["call"]("instances_close", {"owner": "mine"}, 30)
        ag = sc.get("already_gone", [])
        check("CHAOS_CLOSE this session's client that had already quit: already_gone {pid, instance, owner}, not closed, no error",
              sc.get("closed") == [] and [(x.get("pid"), x.get("owner")) for x in ag] == [(mine, "mine")] and ag[0].get("instance") == "fake-%d" % mine and err is not True, sc)
        sc, err = S["call"]("instances_close", {"owner": "other"}, 30)
        closed, ag = sc.get("closed", []), sc.get("already_gone", [])
        time.sleep(0.5)
        check("CHAOS_CLOSE another session's test client whose process is gone: already_gone (launched_by_other_session), the live one is closed",
              [x.get("pid") for x in closed] == [live_foreign.pid] and [x.get("pid") for x in ag] == [dead] and ag[0].get("instance") == "gone-9"
              and ag[0].get("launched_by_other_session") is True and not alive(live_foreign.pid), sc)
        S["close"]()
    finally:
        try: live_foreign.kill()
        except OSError: pass
        import shutil; shutil.rmtree(work, ignore_errors=True)


def case_srcds_launch():
    """Issue #47: instances_launch {kind: "srcds"} starts dedicated servers (srcds_win64.exe) instead of clients. The stand-in game plays
    the server: it records its command line and its priority class; the fake game server lists it as a `srcds` instance. Checks: the
    command line of a test server (loopback, LAN mode, own game ports, cheats, bench, bots left to the module), refusals before anything
    starts, the search for an installed server (srcds_not_found), the FP7137 lock not applying to servers (and still applying to
    clients), the module version check, and closing by owner / pid."""
    print("== SRCDS_LAUNCH: instances_launch {kind: srcds} starts dedicated servers, outside the FP7137 lock (Issue #47)", flush=True)
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return
    fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
    if not os.path.exists(fake):
        check("SRCDS_LAUNCH stand-in game built next to the bridge", False, fake)
        return
    import shutil
    work = tempfile.mkdtemp(prefix="gmcp-srcds-")
    srvdir = os.path.join(work, "server")           # a dedicated server install: srcds_win64.exe next to garrysmod/
    os.makedirs(os.path.join(srvdir, "garrysmod"))
    shutil.copy(fake, os.path.join(srvdir, "srcds_win64.exe"))
    pid_dir, argv_file, prio_file = os.path.join(work, "pids"), os.path.join(work, "argv.txt"), os.path.join(work, "prio.txt")
    os.makedirs(pid_dir)
    shipped = os.path.join(work, "shipped")
    dll = "gmsv_mcpagent_win64.dll"
    fake_module(os.path.join(shipped, "garrysmod", "lua", "bin", dll), "0.9.0")
    nowhere = os.path.join(work, "empty-library")   # the places the search looks in when the test sets GMOD_MCP_SRCDS_SEARCH
    os.makedirs(nowhere)
    port, env = free_port(), isolated_config(with_token=True)
    game0 = os.path.join(work, "game0")  # the game the bridge compares the servers with: the same version as the servers below
    os.makedirs(os.path.join(game0, "garrysmod")); shutil.copy(fake, os.path.join(game0, "gmod_win64.exe"))
    open(os.path.join(game0, "garrysmod", "steam.inf"), "w").write("PatchVersion=2026.04.29\n")
    open(os.path.join(srvdir, "garrysmod", "steam.inf"), "w").write("PatchVersion=2026.04.29\n")
    os.makedirs(os.path.join(env["_TEST_CONFIG_DIR"], "gmod-mcp"), exist_ok=True)
    with open(os.path.join(env["_TEST_CONFIG_DIR"], "gmod-mcp", "bridge-cache.json"), "w") as f: json.dump({"game_root": game0}, f)
    env.update(GMCP_FAKE_PID_DIR=pid_dir, GMCP_FAKE_ARGV=argv_file, GMCP_FAKE_PRIORITY=prio_file, GMOD_MCP_MODULE_DIR=shipped,
               GMOD_MCP_SRCDS_SEARCH=nowhere, GMOD_MCP_FP7137_SETTLE_MS="60000")
    srv = FakeServer(port, version=bridge_version())
    srv.pid_dir = pid_dir
    def listing():
        pids = []
        for f in os.listdir(pid_dir):
            try: pids.append(int(open(os.path.join(pid_dir, f)).read().strip()))
            except (OSError, ValueError): pass
        return {"coordinator_id": "client-1", "instances": [{"id": "srcds-%d" % p, "pid": p, "port": 1, "mode": "srcds", "map": srv.srv_map, "state": "running",
                                                             "loading": False} for p in pids] + [dict(e) for e in srv.extra_instances]}
    srv.srv_map = "gm_construct"
    srv.instances_answer = listing
    b = Bridge(port, env)
    pids_all = []

    def call(tool, args, timeout=60):
        r = b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), res.get("isError"), res

    def launch(extra=None, **kw):
        for f in (argv_file, prio_file):
            if os.path.exists(f): os.remove(f)
        args = {"kind": "srcds", "server_dir": srvdir, "owner": "srv", "timeout_s": 30}
        args.update(extra or {}); args.update(kw)
        sc, err, res = call("instances_launch", args)
        lines = open(argv_file, encoding="utf-8", errors="replace").read().splitlines() if os.path.exists(argv_file) else []
        for i in sc.get("instances", []): pids_all.append(i.get("pid"))
        return sc, err, lines

    def close_owner():
        call("instances_close", {"owner": "srv"}, 30)
        time.sleep(0.5)

    def ports_of(lines):
        out = []
        for l in lines:
            w = l.split()
            out.append(int(w[w.index("-port") + 1]) if "-port" in w else None)
        return out

    try:
        # 1. defaults: one server, the command line of a test server.
        sc, err, lines = launch()
        inst = (sc.get("instances") or [{}])[0]
        line = lines[0] if lines else ""
        check("SRCDS_LAUNCH one server starts: instance srcds-<pid>, pid alive, map gm_construct, no error", not err and len(sc.get("instances", [])) == 1 and inst.get("instance") == "srcds-%d" % inst.get("pid", 0) and alive(inst.get("pid", 0)) and inst.get("map") == "gm_construct" and inst.get("owner") == "srv", sc)
        check("SRCDS_LAUNCH the answer says it is a server and where it was started from", sc.get("kind") == "srcds" and sc.get("server_dir", "").replace("\\", "/").lower() == srvdir.replace("\\", "/").lower() and "duration_s" in sc and "load_s" in sc, sc)
        exe_ok = line.lower().replace("/", "\\").lstrip().startswith('"' + os.path.join(srvdir, "srcds_win64.exe").lower().replace("/", "\\") + '"')
        check("SRCDS_LAUNCH the started file is srcds_win64.exe of the server folder", exe_ok, line)
        for tok in ("-mcp ", "-mcp_test_client", "-ip 127.0.0.1", "+sv_lan 1", "+sv_cheats 1", "+sv_hibernate_think 1", "-nocrashdialog", "+maxplayers 2", "-mcp_owner srv"):
            check("SRCDS_LAUNCH command line has %s" % tok.strip(), tok in line + " ", line)
        check("SRCDS_LAUNCH ... and ends with +map gm_construct, a game port chosen", line.endswith(" +map gm_construct") and ports_of(lines)[0] and ports_of(lines)[0] >= 27015, line)
        check("SRCDS_LAUNCH ... none of the client options (-multirun, -dxlevel, -windowed, fps caps, -condebug), no bench, this bridge's -mcpport passed on",
              not any(t in line for t in ("-multirun", "-dxlevel", "-windowed", "fps_max", "-condebug", "-mcp_bench")) and "-mcpport %d" % port in line, line)
        check("SRCDS_LAUNCH ... -console is passed (without it srcds_win64 waits on its own dialog)", " -console -mcp " in line, line)
        prio = open(prio_file).read().strip() if os.path.exists(prio_file) else ""
        check("SRCDS_LAUNCH the server runs below normal priority (class 0x4000)", prio == "16384", prio)
        sc2, err2, res2 = call("instances_list", {})
        mine = [i for i in sc2.get("instances", []) if i.get("pid") == inst.get("pid")]
        check("SRCDS_LAUNCH instances_list shows it with mode srcds", len(mine) == 1 and mine[0].get("mode") == "srcds", sc2)
        sc, err, res = call("instances_close", {"owner": "srv"}, 30)
        time.sleep(0.5)
        check("SRCDS_LAUNCH instances_close {owner} closes the server (process gone)", [c.get("pid") for c in sc.get("closed", [])] == [inst.get("pid")] and not alive(inst.get("pid", 0)), sc)

        # 1b. The launch adds no waits of its own (docs/BOOT_TIME.md): a server that is ready is seen at once, and asking a port nobody
        # listens on (no game runs: the usual case) does not cost a second. The best of three, so a busy machine does not fail it.
        def quick_launch(bridge):
            r = bridge.req("tools/call", {"name": "instances_launch", "arguments": {"kind": "srcds", "server_dir": srvdir, "owner": "srv", "timeout_s": 30}}, 60)
            sc = (r or {}).get("result", {}).get("structuredContent", {})
            for i in sc.get("instances", []): pids_all.append(i.get("pid"))
            bridge.req("tools/call", {"name": "instances_close", "arguments": {"owner": "srv"}}, 30)
            return sc
        times = [quick_launch(b).get("load_s", 99) for _ in range(3)]
        check("SRCDS_LAUNCH a server that is ready at once is reported at once (load_s under 0.7 s)", min(times) < 0.7, times)
        times = []
        for _ in range(3):
            port2, late = free_port(), []
            before = set(os.listdir(pid_dir))
            def game_appears():  # nobody listens until the server process runs, like the real one
                for _ in range(600):
                    if set(os.listdir(pid_dir)) - before: break
                    time.sleep(0.01)
                f = FakeServer(port2, version=bridge_version()); f.instances_answer = listing; late.append(f)
            b2 = Bridge(port2, env)
            th = threading.Thread(target=game_appears, daemon=True); th.start()
            times.append(quick_launch(b2).get("duration_s", 99))
            th.join(10); b2.close()
            for f in late: f.stop()
        check("SRCDS_LAUNCH ... also when nothing listened before (duration_s under 1.2 s)", min(times) < 1.2, times)

        # 1c. A server that crashed is called a server.
        sc, err, lines = launch()
        dead = (sc.get("instances") or [{}])[0]
        import ctypes
        k = ctypes.windll.kernel32
        k.OpenProcess.restype = ctypes.c_void_p
        h = ctypes.c_void_p(k.OpenProcess(1, False, dead.get("pid", 0)))
        k.TerminateProcess(h, ctypes.c_uint(0xC0000005)); k.CloseHandle(h)
        time.sleep(0.5)
        sc, err, res = call("lua_jobs_wait", {"jobs": [{"instance": dead.get("instance", "?"), "id": "server-g1-1"}], "wait_s": 1})
        e = ((sc.get("finished") or [{}])[0]).get("error", {})
        check("SRCDS_LAUNCH a crashed server answers server_crashed, not client_crashed", e.get("code") == "server_crashed" and "client" not in e.get("message", "").lower(), sc)
        close_owner()

        # 2. several servers, their own game ports, options.
        srv.srv_map = "gm_flatgrass"
        sc, err, lines = launch(count=3, map="gm_flatgrass", maxplayers=8, bots=4, cheats=False, bench=True, launch_args=["+sv_gravity", "400"])
        ports = ports_of(lines)
        check("SRCDS_LAUNCH three servers start, each with its own game port", not err and len(sc.get("instances", [])) == 3 and len(lines) == 3 and len(set(ports)) == 3 and all(p for p in ports), (sc, ports))
        check("SRCDS_LAUNCH ... the ports are reported", sorted(i.get("game_port") for i in sc.get("instances", [])) == sorted(ports), sc)
        l0 = lines[0] if lines else ""
        check("SRCDS_LAUNCH cheats: false drops +sv_cheats; bench: true adds -mcp_bench; maxplayers 8; the extra argument comes before +map",
              "sv_cheats" not in l0 and "-mcp_bench" in l0 and "+maxplayers 8" in l0 and "+sv_gravity 400" in l0 and l0.index("+sv_gravity") < l0.index("+map gm_flatgrass"), l0)
        check("SRCDS_LAUNCH bots: 4 are added on each server through its own bots_add, reported per instance",
              sorted(c.get("instance") for c in srv.bots_calls) == sorted(i.get("instance") for i in sc.get("instances", [])) and all(c.get("n") == 4 for c in srv.bots_calls)
              and all(i.get("bots") == 4 for i in sc.get("instances", [])), (sc, srv.bots_calls))
        close_owner()
        srv.srv_map = "gm_construct"

        # 3. refusals before anything starts.
        bad = [({"maxplayers": 2, "bots": 5}, "do not fit"), ({"launch_args": ["+maxplayers", "9"]}, "maxplayers option"), ({"launch_args": ["-ip", "0.0.0.0"]}, "loopback"),
               ({"launch_args": ["-port", "27015"]}, "game ports"), ({"launch_args": ["-mcp_bench"]}, "-mcp_bench"), ({"fps_max": 60}, "fps_max"),
               ({"preset": "normal"}, "preset"), ({"early_lua": "print(1)"}, "early_lua"), ({"commands": ["echo hi"]}, "commands"),
               ({"allow_shadow": True}, "allow_shadow"), ({"lua_mount": os.path.join(work, "gone")}, "lua_mount"),
               ({"lua_mount": os.path.join(srvdir, "garrysmod")}, "lua_mount")]
        for extra, word in bad:
            sc, err, lines = launch(extra)
            check("SRCDS_LAUNCH refused before anything starts: %s" % json.dumps(extra)[:60], err and word in json.dumps(sc) and not lines, sc)
        # 3b. lua_mount on a server (Issue #47): mounted, the map loaded again, the engine's answer checked.
        addon = os.path.join(work, "addon"); os.makedirs(os.path.join(addon, "lua"))
        mounted = {}
        def mount_answer(a):
            if "path" in a: mounted["p"] = a["path"]
            return {"lua_mount": mounted.get("p"), "base_lua_mounted": True, "engine_serves_folder": True}
        srv.lua_mount_answer = mount_answer
        srv.order.clear(); srv.lua_mount_calls.clear(); srv.map_hold = {"*": 0.2}  # records the map_load calls
        sc, err, lines = launch(lua_mount=addon)
        inst = (sc.get("instances") or [{}])[0]
        lm = inst.get("lua_mount", {})
        check("SRCDS_LAUNCH lua_mount: the server got the folder, then the map again, and the answer says active", not err and lm.get("active") is True and lm.get("map_reloaded") is True
              and any("path" in c and c.get("instance") == inst.get("instance") for c in srv.lua_mount_calls) and ("map_load", "gm_construct") in srv.order and "-mcp_lua_mount" not in (lines[0] if lines else ""), (sc, srv.lua_mount_calls, srv.order))
        check("SRCDS_LAUNCH ... the result repeats the folder", sc.get("lua_mount", "").replace("\\", "/").lower() == addon.replace("\\", "/").lower(), sc)
        mounted["p"] = None
        srv.lua_mount_answer = lambda a: {"lua_mount": None, "base_lua_mounted": True}  # the engine does not keep it
        sc, err, lines = launch(lua_mount=addon)
        check("SRCDS_LAUNCH lua_mount not active in the engine: launch_incomplete naming the server, servers kept running", err and sc.get("error", {}).get("code") == "launch_incomplete" and "lua_mount" in json.dumps(sc.get("error")) and sc.get("instances"), sc)
        srv.lua_mount_answer = None; srv.map_hold = None
        close_owner()
        sc, err, lines = launch(kind="client", bench=True)
        check("SRCDS_LAUNCH a server option on a client launch is refused too (bench, server_dir, bots, cheats)", err and "srcds" in json.dumps(sc) and not lines, sc)

        # 4. no installed server, the search, and what the bridge remembers (bridge-cache.json: srcds_root, steamcmd).
        def cache_of(e):
            try: return json.load(open(os.path.join(e["_TEST_CONFIG_DIR"], "gmod-mcp", "bridge-cache.json")))
            except (OSError, ValueError): return {}
        check("SRCDS_LAUNCH a successful launch with server_dir remembers the folder (cache srcds_root)", os.path.normcase(os.path.normpath(cache_of(env).get("srcds_root", ""))) == os.path.normcase(os.path.normpath(srvdir)), cache_of(env))
        sc, err, lines = launch(server_dir=os.path.join(work, "nope"))
        e = sc.get("error", {})
        check("SRCDS_LAUNCH a server_dir without srcds_win64.exe: srcds_not_found naming the folder", err and e.get("code") == "srcds_not_found" and "nope" in e.get("message", "") and not lines, sc)
        check("SRCDS_LAUNCH ... and a wrong server_dir is not remembered", "nope" not in json.dumps(cache_of(env)), cache_of(env))
        def fresh(search, cache=None):  # a bridge with its own config folder (nothing remembered unless `cache` says so)
            cfg = isolated_config(with_token=True)
            e2 = dict(env, APPDATA=cfg["APPDATA"], XDG_CONFIG_HOME=cfg["XDG_CONFIG_HOME"], _TEST_CONFIG_DIR=cfg["_TEST_CONFIG_DIR"])
            if cache is not None: json.dump(cache, open(os.path.join(e2["_TEST_CONFIG_DIR"], "gmod-mcp", "bridge-cache.json"), "w"))
            e2["GMOD_MCP_SRCDS_SEARCH"] = search
            return e2, Bridge(port, e2)
        def launch_on(bx, **kw):
            args = {"kind": "srcds", "owner": "srv", "timeout_s": 30, "verbose": True}; args.update(kw)  # Issue #58: found_by, versions
            r = bx.req("tools/call", {"name": "instances_launch", "arguments": args}, 60)
            res = (r or {}).get("result", {}); scx = res.get("structuredContent", {})
            for i in scx.get("instances", []): pids_all.append(i.get("pid"))
            return scx, res.get("isError")
        e4, b4 = fresh(nowhere)
        if os.path.exists(argv_file): os.remove(argv_file)
        sc, err = launch_on(b4)
        e = sc.get("error", {})
        check("SRCDS_LAUNCH nothing installed anywhere searched: srcds_not_found, nothing started", err and e.get("code") == "srcds_not_found" and not os.path.exists(argv_file), sc)
        check("SRCDS_LAUNCH ... the message lists the places searched, tells to load the gmod-mcp skill (Dedicated server section) to install one with SteamCMD, and names server_dir",
              nowhere.replace("\\", "/").lower() in e.get("message", "").replace("\\", "/").lower() and "skill" in e.get("message", "").lower() and "steamcmd" in e.get("message", "").lower() and "server_dir" in e.get("message", "")
              and isinstance(e.get("details", {}).get("searched"), list) and len(e["details"]["searched"]) >= 1, sc)
        b4.close()
        # remembered from a former session: the first place looked at, before the search places.
        e5, b5 = fresh(nowhere, cache={"srcds_root": srvdir})
        sc, err = launch_on(b5)
        check("SRCDS_LAUNCH the remembered srcds_root is used when server_dir is absent, and the answer says so", not err and len(sc.get("instances", [])) == 1 and "remembered" in sc.get("found_by", "").lower(), sc)
        b5.req("tools/call", {"name": "instances_close", "arguments": {"owner": "srv"}}, 30); b5.close(); time.sleep(0.5)
        # a remembered folder that is gone does not stop the search (the next places are tried).
        steamcmd = os.path.join(work, "steamcmd-like")
        os.makedirs(os.path.join(steamcmd, "steamapps", "common", "GarrysModDS", "garrysmod"))
        shutil.copy(fake, os.path.join(steamcmd, "steamapps", "common", "GarrysModDS", "srcds_win64.exe"))
        open(os.path.join(steamcmd, "steamcmd.exe"), "wb").write(b"MZ")
        e6, b6 = fresh(nowhere + os.pathsep + steamcmd, cache={"srcds_root": os.path.join(work, "deleted-server")})
        sc, err = launch_on(b6)
        check("SRCDS_LAUNCH a remembered folder that is gone is skipped; the search finds the Steam app 4020 folder (steamapps/common/GarrysModDS) and says how",
              not err and len(sc.get("instances", [])) == 1 and sc.get("server_dir", "").replace("\\", "/").endswith("steamapps/common/GarrysModDS") and "4020" in sc.get("found_by", ""), sc)
        c6 = cache_of(e6)
        check("SRCDS_LAUNCH ... it remembers the server folder and the steamcmd.exe next to it (cache srcds_root, steamcmd)",
              os.path.normcase(os.path.normpath(c6.get("srcds_root", ""))).endswith(os.path.normcase(os.path.join("steamapps", "common", "GarrysModDS")))
              and os.path.normcase(os.path.normpath(c6.get("steamcmd", ""))) == os.path.normcase(os.path.normpath(os.path.join(steamcmd, "steamcmd.exe"))), c6)
        b6.req("tools/call", {"name": "instances_close", "arguments": {"owner": "srv"}}, 30); b6.close(); time.sleep(0.5)
        # a status answered by a server records its folder (an instance the user started by hand is found next time too).
        e7, b7 = fresh(nowhere)
        srv.status_answer = lambda a: {"mode": "srcds", "game_dir": os.path.join(srvdir, "garrysmod"), "map": "gm_construct"}
        r = b7.req("tools/call", {"name": "status", "arguments": {"instance": "srcds-1"}}, 20)
        time.sleep(0.5)
        check("SRCDS_LAUNCH a status answered by a srcds instance remembers its folder (srcds_root = the folder above garrysmod), not game_root",
              os.path.normcase(os.path.normpath(cache_of(e7).get("srcds_root", ""))) == os.path.normcase(os.path.normpath(srvdir)) and "game_root" not in cache_of(e7), cache_of(e7))
        srv.status_answer = lambda a: {"mode": "client", "game_dir": os.path.join(work, "gameX", "garrysmod")}
        r = b7.req("tools/call", {"name": "status", "arguments": {}}, 20)
        time.sleep(0.5)
        check("SRCDS_LAUNCH a status of a client still records game_root only", "game_root" in cache_of(e7) and os.path.normcase(os.path.normpath(cache_of(e7).get("srcds_root", ""))) == os.path.normcase(os.path.normpath(srvdir)), cache_of(e7))
        srv.status_answer = None
        b7.close()
        time.sleep(0.5)

        # 5. the module in the server folder: older than the bridge's, refused; same, started.
        mod = os.path.join(srvdir, "garrysmod", "lua", "bin", dll)
        fake_module(mod, "0.3.2")
        sc, err, lines = launch()
        e = sc.get("error", {})
        check("SRCDS_LAUNCH an older module in the server folder: module_outdated, nothing started, the message gives the update steps and asks for a backup",
              err and e.get("code") == "module_outdated" and not lines and "--module-dir" in e.get("message", "") and "backup" in e.get("message", "").lower() and "0.3.2" in e.get("message", ""), sc)
        sc, err, lines = launch(ignore_outdated_module=True)
        check("SRCDS_LAUNCH ignore_outdated_module starts it and still warns", not err and len(lines) == 1 and sc.get("module", {}).get("state") == "outdated" and "outdated" in sc.get("warning", ""), sc)
        close_owner()
        fake_module(mod, "0.9.0")
        sc, err, lines = launch()
        check("SRCDS_LAUNCH the current module starts without a warning (and without a module block, Issue #58)", not err and len(lines) == 1 and "module" not in sc and "warning" not in sc, sc)
        close_owner()
        os.remove(mod)

        # 5b. versions: a server installed with SteamCMD does not update itself, the game does: warn (never refuse) when the server is older.
        gamev = os.path.join(work, "gamev"); os.makedirs(os.path.join(gamev, "garrysmod")); shutil.copy(fake, os.path.join(gamev, "gmod_win64.exe"))
        def put_inf(folder, text):
            with open(os.path.join(folder, "garrysmod", "steam.inf"), "w") as f: f.write(text)
        put_inf(srvdir, "PatchVersion=2026.04.29\nProductName=garrysmod\nappID=4000\n")
        os.makedirs(os.path.join(srvdir, "steamapps"), exist_ok=True)
        with open(os.path.join(srvdir, "steamapps", "appmanifest_4020.acf"), "w") as f: f.write('"AppState"\n{\n\t"buildid"\t\t"25375525"\n\t"TargetBuildID"\t\t"25375526"\n}\n')
        fake_cmd = os.path.join(work, "tools", "steamcmd.exe"); os.makedirs(os.path.dirname(fake_cmd)); open(fake_cmd, "wb").write(b"MZ")
        def versions_of(game_text, steamcmd=None):
            if game_text is not None: put_inf(gamev, game_text)
            elif os.path.exists(os.path.join(gamev, "garrysmod", "steam.inf")): os.remove(os.path.join(gamev, "garrysmod", "steam.inf"))
            cache = {"srcds_root": srvdir, "game_root": gamev}
            if steamcmd: cache["steamcmd"] = steamcmd
            ex, bx = fresh(nowhere, cache=cache)
            scx, errx = launch_on(bx)
            bx.req("tools/call", {"name": "instances_close", "arguments": {"owner": "srv"}}, 30); bx.close(); time.sleep(0.5)
            return scx, errx
        sc, err = versions_of("PatchVersion=2026.10.02\n", steamcmd=fake_cmd)
        v = sc.get("versions", {})
        cmd = '"%s" +force_install_dir "%s" +login anonymous +app_update 4020 -beta x86-64 validate +quit' % (fake_cmd, srvdir)
        norm = lambda t: t.replace("\\", "/").lower()
        check("SRCDS_LAUNCH a server older than the game: the launch still happens (not refused) with server_outdated true", not err and len(sc.get("instances", [])) == 1 and sc.get("server_outdated") is True, sc)
        check("SRCDS_LAUNCH ... both versions and the server's buildid are in the result",
              v.get("server", {}).get("patch") == "2026.04.29" and v.get("game", {}).get("patch") == "2026.10.02" and v.get("server", {}).get("buildid") == "25375525" and v.get("verdict") == "server_older", sc)
        check("SRCDS_LAUNCH ... the warning gives the exact SteamCMD update command (steamcmd path from the cache) and says the user must be asked (a download)",
              norm(cmd) in norm(sc.get("warning", "")) and "ask" in sc.get("warning", "").lower() and norm(cmd) in norm(sc.get("update_command", "")), sc.get("warning"))
        sc, err = versions_of("PatchVersion=2026.04.29\n")
        check("SRCDS_LAUNCH same version: server_outdated false, no update warning", not err and sc.get("server_outdated") is False and "update" not in sc.get("warning", "").lower() and sc.get("versions", {}).get("verdict") == "same", sc)
        sc, err = versions_of("PatchVersion=2026.01.01\n")
        check("SRCDS_LAUNCH a server newer than the game: not outdated (the game is the one behind), said in the verdict", not err and sc.get("server_outdated") is False and sc.get("versions", {}).get("verdict") == "server_newer", sc)
        sc, err = versions_of(None)
        check("SRCDS_LAUNCH the game's version unknown: server_outdated null, versions.game null, and the result says so (no claim either way)",
              not err and sc.get("server_outdated") is None and "server_outdated" in sc and sc.get("versions", {}).get("game") is None and "steam.inf" in json.dumps(sc.get("versions", {}).get("note", "")) and sc.get("versions", {}).get("verdict") == "unknown", sc)
        # srcds_not_found carries the game's version, the install command and the steamcmd path when known, for the skill.
        put_inf(gamev, "PatchVersion=2026.10.02\n")
        en, bn = fresh(nowhere, cache={"game_root": gamev, "steamcmd": fake_cmd})
        scn, errn = launch_on(bn)
        d = scn.get("error", {}).get("details", {})
        check("SRCDS_LAUNCH srcds_not_found details: the game's PatchVersion, the places searched, steamcmd (cached) and the install command",
              errn and scn.get("error", {}).get("code") == "srcds_not_found" and d.get("game_version") == "2026.10.02" and d.get("steamcmd") == fake_cmd and "app_update 4020 -beta x86-64" in d.get("install_command", "") and isinstance(d.get("searched"), list), scn)
        bn.close()
        os.remove(os.path.join(srvdir, "garrysmod", "steam.inf")); shutil.rmtree(os.path.join(srvdir, "steamapps"), ignore_errors=True)

        # 6. FP7137: a map load registered (a client loading) does not make a server start wait, and the state file is not written for it.
        live = subprocess.Popen([fake], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=dict(os.environ))
        try:
            fp_seed(env, [("M", live.pid, 60, "map:gm_construct")], last_start=int(time.time() * 1000))
            before = open(fp_state_file(env)).read()
            t0 = time.time()
            sc, err, lines = launch()
            took = time.time() - t0
            check("SRCDS_LAUNCH FP7137: a client's map load and a recent start do not delay a server launch (waited_s 0, no settle wait)", not err and len(lines) == 1 and nowait(sc) and took < 20, (took, sc))
            after = open(fp_state_file(env)).read()
            check("SRCDS_LAUNCH FP7137: the server launch leaves the shared lock state untouched (it registers nothing, last start unchanged)", after == before, (before, after))
            srv_id = (sc.get("instances") or [{}])[0].get("instance", "srcds-0")
            # map_load sent to the server: not held by a launch in progress nor by the 2-loads limit; sent to a client: still held.
            fp_seed(env, [("L", live.pid, 60, "launch"), ("M", live.pid, 60, "map:a"), ("M", live.pid, 60, "map:b")], last_start=int(time.time() * 1000))
            srv.order.clear(); srv.map_hold = {"*": 0.2}
            t0 = time.time()
            r = b.req("tools/call", {"name": "map_load", "arguments": {"map": "gm_flatgrass", "instance": srv_id, "timeout_s": 20}}, 30)
            sc = (r or {}).get("result", {}).get("structuredContent", {})
            check("SRCDS_LAUNCH FP7137: map_load to a server goes at once (not held by a launch in progress, the settle delay or 2 loads), waited_s 0",
                  r is not None and not (r or {}).get("result", {}).get("isError") and nowait(sc) and time.time() - t0 < 8 and ("map_load", "gm_flatgrass") in srv.order, (sc, srv.order))
            t0 = time.time()
            r = b.req("tools/call", {"name": "map_load", "arguments": {"map": "gm_flatgrass", "instance": "client-77", "timeout_s": 12}}, 30)
            sc = (r or {}).get("result", {}).get("structuredContent", {})
            check("SRCDS_LAUNCH FP7137: map_load to a CLIENT is still held by the lock (a launch is in progress: it fails after its budget)",
                  (r or {}).get("result", {}).get("isError") and sc.get("error", {}).get("code") in ("launch_in_progress", "map_load_in_progress") and time.time() - t0 >= 11, sc)
            # the other way round: a server loading a map does not make a client launch wait.
            fp_seed(env, [])
            srv.extra_instances = [{"id": "srcds-4242", "pid": 4242, "port": 1, "mode": "srcds", "state": "running", "loading": True}]
            game = os.path.join(work, "game"); os.makedirs(os.path.join(game, "garrysmod")); shutil.copy(fake, os.path.join(game, "gmod_win64.exe"))
            env3 = dict(env, GMOD_MCP_FAKE_FREE_COMMIT_MB="100000", GMOD_MCP_FAKE_FREE_RAM_MB="100000")
            b3 = Bridge(port, env3)
            t0 = time.time()
            r = b3.req("tools/call", {"name": "instances_launch", "arguments": {"count": 1, "owner": "srvc", "timeout_s": 25, "game_dir": game}}, 60)
            sc = (r or {}).get("result", {}).get("structuredContent", {})
            for i in sc.get("silent_pids", []): pids_all.append(i)
            check("SRCDS_LAUNCH FP7137: a server loading its map does not make a CLIENT launch wait (no map_load_outside_bridge)", "map_load_outside_bridge" not in json.dumps(sc) and nowait(sc) and sc.get("error", {}).get("code") != "map_load_in_progress", sc)
            b3.req("tools/call", {"name": "instances_close", "arguments": {"owner": "srvc"}}, 30)
            b3.close()
            srv.extra_instances = []
        finally:
            live.kill()
        close_owner()

        # 7. instances_close {pids} also closes a server.
        sc, err, lines = launch()
        pid = (sc.get("instances") or [{}])[0].get("pid", 0)
        sc, err, res = call("instances_close", {"pids": [pid]}, 30)
        time.sleep(0.5)
        check("SRCDS_LAUNCH instances_close {pids} closes the server", [c.get("pid") for c in sc.get("closed", [])] == [pid] and not alive(pid), sc)

        # 8. the tool description is short and the schema offers the server options.
        r = b.req("tools/list", {})
        tool = next((t for t in (r or {}).get("result", {}).get("tools", []) if t["name"] == "instances_launch"), {})
        props = tool.get("inputSchema", {}).get("properties", {})
        check("SRCDS_LAUNCH the schema offers kind, server_dir, bots, cheats, bench", all(k in props for k in ("kind", "server_dir", "bots", "cheats", "bench")) and props.get("kind", {}).get("enum") == ["client", "srcds"], list(props))
        check("SRCDS_LAUNCH the description names the srcds kind", "srcds" in tool.get("description", ""), tool.get("description", "")[-300:])
    finally:
        b.close(); srv.stop()
        for p in pids_all:
            try:
                if p and alive(p): subprocess.run(["taskkill", "/F", "/PID", str(p)], capture_output=True)
            except Exception: pass
        shutil.rmtree(work, ignore_errors=True)


# --- 0.3.11: a rig with a stand-in dedicated server, shared by the cases below -------------------------------------------------------
class SrcdsRig:
    """A fake dedicated server install (srcds_win64.exe is the stand-in game), a fake game server that lists every stand-in process
    as a registered srcds instance, and a bridge. `hide(pid, index)` says which processes never register (index: order of first
    sighting), `loading(pid)` which ones answer but still load."""

    def __init__(self, extra_env=None, module="0.9.0", server_inf="2026.04.29", shipped="0.9.0", game_inf="2026.04.29"):
        fake = os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe")
        self.work = tempfile.mkdtemp(prefix="gmcp-rig-")
        self.srvdir = os.path.join(self.work, "server")
        os.makedirs(os.path.join(self.srvdir, "garrysmod"))
        shutil.copy(fake, os.path.join(self.srvdir, "srcds_win64.exe"))
        self.pid_dir, self.argv_file = os.path.join(self.work, "pids"), os.path.join(self.work, "argv.txt")
        os.makedirs(self.pid_dir)
        ship = os.path.join(self.work, "shipped")
        dll = "gmsv_mcpagent_win64.dll"
        if shipped: fake_module(os.path.join(ship, "garrysmod", "lua", "bin", dll), shipped)
        if module: fake_module(os.path.join(self.srvdir, "garrysmod", "lua", "bin", dll), module)
        nowhere = os.path.join(self.work, "empty-library")
        os.makedirs(nowhere)
        self.port, env = free_port(), isolated_config(with_token=True)
        game0 = os.path.join(self.work, "game0")
        os.makedirs(os.path.join(game0, "garrysmod")); shutil.copy(fake, os.path.join(game0, "gmod_win64.exe"))
        if game_inf: open(os.path.join(game0, "garrysmod", "steam.inf"), "w").write("PatchVersion=%s\n" % game_inf)
        if server_inf: open(os.path.join(self.srvdir, "garrysmod", "steam.inf"), "w").write("PatchVersion=%s\n" % server_inf)
        with open(os.path.join(env["_TEST_CONFIG_DIR"], "gmod-mcp", "bridge-cache.json"), "w") as f: json.dump({"game_root": game0}, f)
        env.update(GMCP_FAKE_PID_DIR=self.pid_dir, GMCP_FAKE_ARGV=self.argv_file, GMOD_MCP_MODULE_DIR=ship, GMOD_MCP_SRCDS_SEARCH=nowhere)
        env.update(extra_env or {})
        self.env = env
        self.srv = FakeServer(self.port, version=bridge_version())
        self.srv.pid_dir = self.pid_dir
        self.order, self.hide, self.loading, self.map = [], lambda pid, i: False, lambda pid: False, "gm_construct"
        self.broken_list = False
        self.srv.instances_answer = self.listing
        self.b = Bridge(self.port, env)

    def pids(self):
        for f in sorted(os.listdir(self.pid_dir)):
            try: pid = int(open(os.path.join(self.pid_dir, f)).read().strip())
            except (OSError, ValueError): continue
            if pid not in self.order: self.order.append(pid)
        return list(self.order)

    def listing(self):
        if self.broken_list: return {"error": {"code": "coordinator_changing", "message": "moving"}}
        out = []
        for i, p in enumerate(self.pids()):
            if not alive(p) or self.hide(p, i): continue
            out.append({"id": "srcds-%d" % p, "pid": p, "port": 1, "mode": "srcds", "map": self.map, "state": "running", "loading": bool(self.loading(p))})
        return {"coordinator_id": "client-1", "instances": out + [dict(e) for e in self.srv.extra_instances]}

    def call(self, tool, args, timeout=60):
        r = self.b.req("tools/call", {"name": tool, "arguments": args}, timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), res.get("isError"), res

    def lines(self):
        return open(self.argv_file, encoding="utf-8", errors="replace").read().splitlines() if os.path.exists(self.argv_file) else []

    def launch(self, **kw):
        if os.path.exists(self.argv_file): os.remove(self.argv_file)
        for f in os.listdir(self.pid_dir): os.remove(os.path.join(self.pid_dir, f))
        self.order = []
        args = {"kind": "srcds", "server_dir": self.srvdir, "owner": "rig", "timeout_s": 30}
        args.update(kw)
        sc, err, res = self.call("instances_launch", args, 90)
        return sc, err, self.lines()

    def close_all(self):
        self.call("instances_close", {"all": True}, 30)
        time.sleep(0.3)

    def done(self):
        self.close_all(); self.b.close(); self.srv.stop()


def port_of(line):
    w = line.split()
    return int(w[w.index("-port") + 1]) if "-port" in w else None


def have_fakegame():
    if os.name != "nt":
        print("   (Windows only: instances_launch is Windows only)", flush=True)
        return False
    ok = os.path.exists(os.path.join(os.path.dirname(BRIDGE), "gmod-mcp-fakegame.exe"))
    if not ok: check("stand-in game built next to the bridge", False)
    return ok


def case_srcds_silent():
    """Issue #55: a dedicated server that never registers is terminated and started again once inside the same call."""
    print("== SRCDS_SILENT: a server that never answers is replaced once (Issue #55)", flush=True)
    if not have_fakegame(): return
    rig = SrcdsRig(extra_env={"GMOD_MCP_SRCDS_SILENT_S": "3"})
    try:
        # One of three never registers; its replacement does.
        rig.hide = lambda pid, i: i == 0
        t0 = time.time()
        sc, err, lines = rig.launch(count=3)
        took = time.time() - t0
        rep = sc.get("replaced") or []
        check("SRCDS_SILENT 1 of 3 silent: the call succeeds with 3 servers, well before its timeout", not err and len(sc.get("instances", [])) == 3 and took < 20, (took, sc))
        check("SRCDS_SILENT the answer says which pid was replaced by which", len(rep) == 1 and rep[0].get("pid") == rig.order[0] and rep[0].get("by_pid") == rig.order[3] and rep[0].get("after_s", 0) >= 3, (rep, rig.order))
        old, new = (rep[0].get("pid"), rep[0].get("by_pid")) if rep else (0, 0)
        check("SRCDS_SILENT the silent process was terminated, the new one runs and is listed", old and not alive(old) and alive(new) and new in [i.get("pid") for i in sc.get("instances", [])] and old not in [i.get("pid") for i in sc.get("instances", [])], (sc, rig.order))
        check("SRCDS_SILENT four processes were started in all, the replacement on the same game port with the same owner",
              len(lines) == 4 and port_of(lines[3]) in [port_of(l) for l in lines[:3]] and "-mcp_owner rig" in lines[3], lines)
        mine = [i for i in sc.get("instances", []) if i.get("pid") == new]
        check("SRCDS_SILENT the game_port reported for the replacement is the one it was started with", len(mine) == 1 and lines[3:] and mine[0].get("game_port") == port_of(lines[3]) and mine[0].get("owner") == "rig", mine)
        cl, cerr, _ = rig.call("instances_close", {"owner": "rig"}, 30)
        time.sleep(0.5)
        check("SRCDS_SILENT instances_close {owner} closes the three (the replacement included), none left, nothing refused",
              sorted(c.get("pid") for c in cl.get("closed", [])) == sorted(i.get("pid") for i in sc.get("instances", [])) and not cl.get("refused") and not any(alive(p) for p in rig.order), (cl, rig.order))

        # The replacement is silent too: never a second one, the timeout error keeps the others usable and names everything.
        rig.hide = lambda pid, i: i == 0 or i >= 3
        sc, err, lines = rig.launch(count=3, timeout_s=12, bots=2)
        e, rep = sc.get("error", {}), sc.get("replaced") or []
        check("SRCDS_SILENT replacement silent too: timeout, only one replacement", err and e.get("code") == "timeout" and len(lines) == 4 and len(rep) == 1, (sc, lines))
        check("SRCDS_SILENT ... silent_pids is the replacement only, answered lists the 2 ready", sc.get("silent_pids") == [rep[0].get("by_pid")] if rep else False, sc)
        ready = sc.get("instances") or []
        check("SRCDS_SILENT ... the 2 ready servers are listed in instances (instance, pid, game_port), alive, and named in the message",
              len(ready) == 2 and len(sc.get("answered", [])) == 2 and all(i.get("instance") and alive(i.get("pid", 0)) and i.get("game_port") and i["instance"] in e.get("message", "") for i in ready), sc)
        check("SRCDS_SILENT ... and they got the bots that were asked for (usable)", all(i.get("bots") == 2 for i in ready) and len(ready) == 2, ready)
        rig.close_all()
        check("SRCDS_SILENT ... instances_close {all} ends them all, the silent replacement included", not any(alive(p) for p in rig.order), rig.order)

        # One server alone, silent: replaced too.
        rig.hide = lambda pid, i: i == 0
        sc, err, lines = rig.launch(count=1)
        check("SRCDS_SILENT a single silent server (no sibling) is replaced and the call succeeds", not err and len(lines) == 2 and len(sc.get("replaced") or []) == 1 and len(sc.get("instances", [])) == 1, sc)
        rig.close_all()

        # Everyone silent (heavy map, broken install): nobody is replaced.
        rig.hide = lambda pid, i: True
        sc, err, lines = rig.launch(count=2, timeout_s=10)
        check("SRCDS_SILENT all silent: nobody is replaced (2 processes), timeout names both", err and sc.get("error", {}).get("code") == "timeout" and len(lines) == 2 and len(sc.get("silent_pids", [])) == 2 and not sc.get("replaced"), (sc, lines))
        rig.close_all()

        # Registered but still loading its map: never replaced.
        rig.hide = lambda pid, i: False
        rig.loading = lambda pid: rig.order and pid == rig.order[0]
        sc, err, lines = rig.launch(count=2, timeout_s=10)
        check("SRCDS_SILENT a server that answered but still loads is never replaced", err and len(lines) == 2 and not sc.get("replaced") and len(sc.get("loading", [])) == 1 and len(sc.get("instances", [])) == 1, (sc, lines))
        rig.close_all()
        rig.loading = lambda pid: False

        # The directory cannot be read: silence proves nothing.
        rig.broken_list = True
        sc, err, lines = rig.launch(count=2, timeout_s=10)
        check("SRCDS_SILENT an unreadable instances_list never gets a server replaced", err and len(lines) == 2 and not sc.get("replaced"), (sc, lines))
        rig.close_all()
        rig.broken_list = False

        # The silent server is closed by another call before the limit: it is not started again.
        rig.hide = lambda pid, i: i == 0
        if os.path.exists(rig.argv_file): os.remove(rig.argv_file)
        for f in os.listdir(rig.pid_dir): os.remove(os.path.join(rig.pid_dir, f))
        rig.order = []
        rid = rig.b.start("tools/call", {"name": "instances_launch", "arguments": {"kind": "srcds", "server_dir": rig.srvdir, "owner": "rig", "timeout_s": 10, "count": 2}})
        end = time.time() + 8
        while len(rig.pids()) < 2 and time.time() < end: time.sleep(0.05)
        cl, _, _ = rig.call("instances_close", {"pids": rig.order[:1]}, 30)
        r = rig.b.wait(rid, 60)
        sc = ((r or {}).get("result") or {}).get("structuredContent", {})
        check("SRCDS_SILENT a server closed by instances_close during the launch is not resurrected", r is not None and len(rig.lines()) == 2 and not sc.get("replaced"), (cl, sc, rig.lines()))
    finally:
        rig.done()


def case_bridge_aliases():
    """Issue #57: obvious aliases of the bridge tools' arguments; an alias never widens what gets closed."""
    print("== BRIDGE_ALIASES: argument aliases of the bridge tools (Issue #57)", flush=True)
    if not have_fakegame(): return
    rig = SrcdsRig()
    try:
        # A script runtime checks arguments against the schema before sending them: the alias must be declared.
        r = rig.b.req("tools/list", {}, 20)
        tool = next((t for t in (r or {}).get("result", {}).get("tools", []) if t["name"] == "instances_close"), {})
        prop = tool.get("inputSchema", {}).get("properties", {}).get("instance", {})
        check("BRIDGE_ALIASES instances_close declares `instance` (a string) in its input schema", prop.get("type") == "string" and "instances" in prop.get("description", ""), tool.get("inputSchema"))
        sc, err, lines = rig.launch(n=2)
        check("BRIDGE_ALIASES instances_launch {n: 2} starts 2 and says `n` was read as `count`", not err and len(lines) == 2 and "`n` was read as `count`" in json.dumps(sc), sc)
        a, b = [i["instance"] for i in sc.get("instances", [{}, {}])[:2]] if len(sc.get("instances", [])) == 2 else ("?", "?")
        apid, bpid = [i.get("pid") for i in sc.get("instances", [{}, {}])[:2]] if len(sc.get("instances", [])) == 2 else (0, 0)
        # Nothing that could widen.
        for args, why in (({"instance": a, "all": True}, "instance+all"), ({"instance": a, "owner": "rig"}, "instance+owner"),
                          ({"instance": a, "instances": [b]}, "instance+instances"), ({"instance": a, "ids": [b]}, "two aliases"),
                          ({"pid": apid, "all": True}, "pid+all"), ({"instanse": a}, "typo"), ({"instance": 5}, "a number")):
            sc, err, _ = rig.call("instances_close", args)
            check("BRIDGE_ALIASES instances_close %s is refused, nothing closed" % why, err and sc.get("error", {}).get("code") == "invalid_params" and alive(apid) and alive(bpid), sc)
        sc, err, _ = rig.call("instances_close", {"instanse": a})
        check("BRIDGE_ALIASES a typo gets a `did you mean`", "did you mean \"instance\"" in sc.get("error", {}).get("message", ""), sc)
        sc, err, _ = rig.call("instances_close", {"allz": True})
        check("BRIDGE_ALIASES `allz` suggests `all` and closes nothing", err and "did you mean \"all\"" in sc.get("error", {}).get("message", "") and alive(apid) and alive(bpid), sc)
        sc, err, _ = rig.call("instances_close", {"instance": ""})
        check("BRIDGE_ALIASES instance: \"\" closes nothing", err and alive(apid) and alive(bpid), sc)
        sc, err, _ = rig.call("instances_close", {"instance": a}, 30)
        time.sleep(0.3)
        check("BRIDGE_ALIASES instances_close {instance: x} closes exactly x", not err and [c.get("instance") for c in sc.get("closed", [])] == [a] and not alive(apid) and alive(bpid) and "`instance` was read as `instances`" in json.dumps(sc), sc)
        sc, err, _ = rig.call("instances_close", {"id": b}, 30)
        time.sleep(0.3)
        check("BRIDGE_ALIASES instances_close {id: x} closes exactly x", not err and [c.get("instance") for c in sc.get("closed", [])] == [b] and not alive(bpid), sc)
        sc, err, lines = rig.launch(count=2)
        pids = [i.get("pid") for i in sc.get("instances", [])]
        sc, err, _ = rig.call("instances_close", {"pid": pids[0] if pids else 0}, 30)
        time.sleep(0.3)
        check("BRIDGE_ALIASES instances_close {pid: n} closes exactly that process", not err and len(pids) == 2 and not alive(pids[0]) and alive(pids[1]), (sc, pids))
        rig.close_all()
        sc, err, lines = rig.launch(n=2, count=1)
        check("BRIDGE_ALIASES instances_launch {n, count} is refused, nothing started", err and sc.get("error", {}).get("code") == "invalid_params" and not lines, sc)
        sc, err, lines = rig.launch(n=99)
        check("BRIDGE_ALIASES instances_launch {n: 99} keeps count's limit, nothing started", err and not lines, sc)
        rig.srv.extra_instances = [{"id": "client-1", "state": "running"}]
        sc, err, _ = rig.call("instance_select", {"id": "client-1"})
        check("BRIDGE_ALIASES instance_select {id} selects it", not err and sc.get("default_instance") == "client-1", sc)
        sc, err, _ = rig.call("instance_select", {"instances": ["client-1", "client-2"]})
        check("BRIDGE_ALIASES instance_select with two instances is refused", err and sc.get("error", {}).get("code") == "invalid_params", sc)
    finally:
        rig.done()


def case_compact():
    """Issue #58 (bridge part): short instances_launch answers; verbose: true gives everything."""
    print("== COMPACT: instances_launch says module / versions only when something is wrong (Issue #58)", flush=True)
    if not have_fakegame(): return
    rig = SrcdsRig()
    try:
        sc, err, _ = rig.launch(count=2)
        heavy = [k for k in ("module", "versions", "note", "next", "address", "found_by") if k in sc]
        check("COMPACT all is well: no module, versions, note, next, address, found_by", not err and not heavy, (heavy, sc))
        check("COMPACT ... it keeps what is news: kind, instances (instance, pid, game_port), server_dir, duration_s, load_s, server_outdated false",
              sc.get("kind") == "srcds" and len(sc.get("instances", [])) == 2 and all(i.get("game_port") and i.get("pid") for i in sc["instances"]) and sc.get("server_dir") and "duration_s" in sc and "load_s" in sc and sc.get("server_outdated") is False, sc)
        short = len(json.dumps(sc, separators=(",", ":")))
        rig.close_all()
        sc, err, _ = rig.launch(count=2, verbose=True)
        check("COMPACT verbose: true gives module, versions, note, next, address, found_by", not err and all(k in sc for k in ("module", "versions", "note", "next", "address", "found_by")) and sc.get("module", {}).get("state") == "current" and sc.get("versions", {}).get("verdict") == "same", sc)
        check("COMPACT the short answer is under half the verbose one", short * 2 < len(json.dumps(sc, separators=(",", ":"))), (short, len(json.dumps(sc))))
        rig.close_all()
        sc, err, _ = rig.launch(keep=False, cheats=False, bench=True, maxplayers=8)
        check("COMPACT options that are not the default stay (cheats false, bench true, maxplayers 8)", sc.get("cheats") is False and sc.get("bench") is True and sc.get("maxplayers") == 8, sc)
    finally:
        rig.done()
    for kw, what, key in ((dict(module="0.3.2"), "outdated module", "module"), (dict(module=None), "missing module", "module"),
                          (dict(shipped=None), "unknown module (nothing shipped)", "module"), (dict(server_inf="2025.01.01"), "older server", "versions"),
                          (dict(server_inf="2027.01.01"), "newer server", "versions"), (dict(game_inf=None), "unknown game version", "versions")):
        rig = SrcdsRig(**kw)
        try:
            sc, err, _ = rig.launch(ignore_outdated_module=True) if what == "outdated module" else rig.launch()
            check("COMPACT %s: `%s` is in the short answer" % (what, key), key in sc and ("versions" in sc) == (key == "versions") and ("module" in sc) == (key == "module"), sc)
        finally:
            rig.done()
    # A client launch: the long notes are gone, verbose brings them back.
    rig = SrcdsRig()
    try:
        game = os.path.join(rig.work, "game0")
        fake_module(os.path.join(game, "garrysmod", "lua", "bin", "gmsv_mcpagent_win64.dll"), "0.9.0")
        rig.srv.instances_answer = lambda: {"instances": [{"id": "client-%d" % p, "pid": p, "port": 1, "mode": "client"} for p in rig.pids() if alive(p)]}
        sc, err, _ = rig.call("instances_launch", {"game_dir": game, "timeout_s": 30, "fps_max": 60}, 90)
        heavy = [k for k in ("module", "fps_note", "desktop_note", "next", "found_by") if k in sc]
        check("COMPACT client launch: no module / fps_note / desktop_note / next / found_by when all is well", not err and not heavy and len(sc.get("instances", [])) == 1 and sc.get("fps_max") == 60 and sc.get("desktop") == "private" and sc.get("sound") is False, (heavy, sc))
        rig.close_all()
        sc, err, _ = rig.call("instances_launch", {"game_dir": game, "timeout_s": 30, "verbose": True}, 90)
        check("COMPACT client launch verbose: true: all of them", not err and all(k in sc for k in ("module", "fps_note", "desktop_note", "next", "found_by")), sc)
        rig.close_all()
        # The notes instances_list gets from the bridge stay short (they are in every answer).
        rig.srv.instances_answer = lambda: {"instances": [{"id": "client-%d" % p, "pid": p, "port": 1, "mode": "client", "role": "coordinator"} for p in rig.pids()[:1]] + [{"id": "client-9", "pid": 9, "state": "running"}]}
        for f in os.listdir(rig.pid_dir): os.remove(os.path.join(rig.pid_dir, f))
        rig.order = []
        rig.call("instances_launch", {"game_dir": game, "timeout_s": 10, "count": 2}, 90)
        sc, err, _ = rig.call("instances_list", {})
        silent = sc.get("launched_not_answering") or [{}]
        check("COMPACT instances_list: no coordinator_warning unless verbose", sc.get("instances") and "coordinator_warning" not in sc, sc)
        check("COMPACT instances_list: the note of a silent client is short and still says how to close it", silent[0].get("note") and len(silent[0]["note"]) <= 140 and "instances_close {pids}" in silent[0]["note"], silent)
    finally:
        rig.done()


class JobWorld:
    """What the games say to lua_job_status: per instance a set of jobs that end after a delay. Delivery happens once, like the module."""

    def __init__(self, srv):
        self.lock = threading.Lock()
        self.jobs, self.dead, self.reset, self.delivered, self.calls, self.list_error = {}, set(), set(), [], [], {}
        self.slow_collect = 0
        srv.job_hook = self.answer

    def add(self, inst, jid, after=0.0, state="done", values=None):
        self.jobs.setdefault(inst, {})[jid] = {"end": time.time() + after, "state": state, "values": values if values is not None else [inst + "/" + jid]}

    def answer(self, a):
        inst, jid = a.get("instance", "srcds-1"), a.get("id")
        with self.lock: self.calls.append((time.time(), inst, jid))
        err = lambda code, msg: ({"error": {"code": code, "message": msg}, "answered_by": inst}, True)
        if inst in self.dead: return err("unknown_instance", "no instance " + inst)
        if jid is None:
            if self.list_error.get(inst, 0) > 0:
                self.list_error[inst] -= 1
                return err("timeout", "the game is busy")
            now = time.time()
            return ({"jobs": [{"id": k, "realm": "server", "state": j["state"] if now >= j["end"] else "running", "elapsed_s": 1.5,
                               "progress": {"done": 1, "total": 4}} for k, j in self.jobs.get(inst, {}).items()], "answered_by": inst}, False)
        if (inst, jid) in self.reset: return err("realm_reset", "the server realm was re-created (map change) since this job started: the job is gone")
        j = self.jobs.get(inst, {}).get(jid)
        if j is None:
            if any(d == (inst, jid) for d in self.delivered): return err("not_found", "job %s: its result was already delivered" % jid)
            return err("not_found", "unknown job " + jid)
        if time.time() < j["end"]: return ({"job_id": jid, "state": "running", "answered_by": inst}, False)
        with self.lock:
            if self.jobs[inst].pop(jid, None) is None: return err("not_found", "job %s: its result was already delivered" % jid)
            self.delivered.append((inst, jid))
        time.sleep(self.slow_collect)
        if j["state"] == "failed": return err("lua_error", "boom in " + jid)
        if j["state"] == "cancelled": return err("cancelled", "lua_job cancelled")
        return ({"job_id": jid, "values": j["values"], "n": len(j["values"]), "answered_by": inst}, False)


def case_jobs_wait():
    """Issue #50 comment 2 item 1: one call that waits for several jobs on several instances (lua_jobs_wait)."""
    print("== JOBS_WAIT: lua_jobs_wait waits for jobs on several instances (Issue #50)", flush=True)
    port, env = free_port(), isolated_config(with_token=True)
    srv = FakeServer(port, version=bridge_version())
    w = JobWorld(srv)
    b = Bridge(port, env)

    def call(args, timeout=60, **extra):
        r = b.req("tools/call", dict({"name": "lua_jobs_wait", "arguments": args}, **extra), timeout)
        res = (r or {}).get("result", {})
        return res.get("structuredContent", {}), res.get("isError"), res

    def job(inst, jid): return {"instance": inst, "id": jid}
    def ids(entries): return sorted((e.get("instance"), e.get("id")) for e in entries or [])
    def fresh():
        w.jobs, w.dead, w.reset, w.delivered, w.calls, w.list_error, w.slow_collect = {}, set(), set(), [], [], {}, 0

    try:
        r = b.req("tools/list")
        tool = next((t for t in (r or {}).get("result", {}).get("tools", []) if t["name"] == "lua_jobs_wait"), None)
        check("JOBS_WAIT the tool is listed, with jobs, mode any|all and wait_s", tool and set(("jobs", "mode", "wait_s")) <= set(tool["inputSchema"]["properties"]) and sorted(tool["inputSchema"]["properties"]["mode"]["enum"]) == ["all", "any"], tool)

        fresh(); w.add("s1", "server-g1-1", 0.3); w.add("s1", "server-g1-2", 1.0); w.add("s2", "server-g1-1", 1.5)
        t0 = time.time()
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1"), job("s1", "server-g1-2"), job("s2", "server-g1-1")], "wait_s": 20})
        took = time.time() - t0
        fin = sc.get("finished", [])
        check("JOBS_WAIT all: returns once the last one ended, all three done with their values", not err and 1.4 <= took < 6 and len(fin) == 3 and all(e.get("state") == "done" for e in fin) and {e["result"]["values"][0] for e in fin} == {"s1/server-g1-1", "s1/server-g1-2", "s2/server-g1-1"} and not sc.get("running") and sc.get("stopped") == "all", (took, sc))
        check("JOBS_WAIT ... each result was collected once, and no running job was ever polled by id", len(w.delivered) == 3 and len([c for c in w.calls if c[2] is not None]) == 3, (w.delivered, w.calls))

        fresh(); w.add("s1", "server-g1-1", 30); w.add("s2", "server-g1-1", 0.5); w.add("s3", "server-g1-1", 30)
        t0 = time.time()
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1"), job("s2", "server-g1-1"), job("s3", "server-g1-1")], "mode": "any", "wait_s": 20})
        check("JOBS_WAIT any: returns at the first end, the others listed as running with their progress", not err and time.time() - t0 < 5 and ids(sc.get("finished")) == [("s2", "server-g1-1")] and ids(sc.get("running")) == [("s1", "server-g1-1"), ("s3", "server-g1-1")] and all(e.get("progress") for e in sc.get("running", [])) and sc.get("stopped") == "any" and w.delivered == [("s2", "server-g1-1")], sc)

        fresh(); w.add("s1", "server-g1-1", 30); w.add("s1", "server-g1-2", 0)
        t0 = time.time()
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1"), job("s1", "server-g1-2")], "wait_s": 0})
        check("JOBS_WAIT wait_s 0: one look, what ended is returned, the rest is running", not err and time.time() - t0 < 3 and ids(sc.get("finished")) == [("s1", "server-g1-2")] and ids(sc.get("running")) == [("s1", "server-g1-1")] and sc.get("stopped") == "wait_elapsed", sc)
        t0 = time.time()
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1")], "wait_s": 2})
        check("JOBS_WAIT wait_s elapsed: nothing collected, still running, waited_s about 2", not err and 1.8 <= time.time() - t0 < 5 and not sc.get("finished") and ids(sc.get("running")) == [("s1", "server-g1-1")] and sc.get("waited_s", 0) >= 1.8, sc)

        fresh(); w.add("s1", "server-g1-1", 1.0)
        sc, err, _ = call({"jobs": [job("s1", "server-g1-99"), job("s1", "server-g1-1")], "wait_s": 20})
        by = {e.get("id"): e for e in sc.get("finished", [])}
        check("JOBS_WAIT an unknown id gets its error, the other job goes on", not err and by.get("server-g1-99", {}).get("error", {}).get("code") == "not_found" and by.get("server-g1-99", {}).get("state") == "error" and by.get("server-g1-1", {}).get("state") == "done", sc)

        fresh(); w.add("s1", "server-g1-1", 0.3)
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1"), job("s1", "server-g1-1")], "wait_s": 10})
        check("JOBS_WAIT the same job twice: collected once, one entry", not err and ids(sc.get("finished")) == [("s1", "server-g1-1")] and sc.get("finished")[0].get("state") == "done" and len(w.delivered) == 1, sc)

        fresh(); w.add("s1", "server-g1-1", 30); w.add("s2", "server-g1-1", 1.5); w.add("s3", "server-g1-1", 30)
        threading.Timer(0.5, lambda: w.dead.add("s1")).start()
        threading.Timer(0.5, lambda: (w.jobs["s3"].clear(), w.reset.add(("s3", "server-g1-1")))).start()
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1"), job("s2", "server-g1-1"), job("s3", "server-g1-1")], "wait_s": 20})
        by = {e.get("instance"): e for e in sc.get("finished", [])}
        check("JOBS_WAIT an instance that dies and one that changes map: their jobs get the error, the third ends normally", not err and by.get("s1", {}).get("error", {}).get("code") == "unknown_instance" and by.get("s3", {}).get("error", {}).get("code") == "realm_reset" and by.get("s2", {}).get("state") == "done" and sc.get("stopped") == "all", sc)

        fresh(); w.add("s1", "server-g1-1", 1.2); w.list_error["s1"] = 2
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1")], "wait_s": 20})
        check("JOBS_WAIT a busy game (timeout on the list) is not the job's end: waited out", not err and [e.get("state") for e in sc.get("finished", [])] == ["done"], sc)
        fresh(); w.add("s1", "server-g1-1", 30); w.list_error["s1"] = 999
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1")], "wait_s": 2})
        check("JOBS_WAIT a game busy for the whole wait: still running, with last_error", not err and ids(sc.get("running")) == [("s1", "server-g1-1")] and sc["running"][0].get("last_error", {}).get("code") == "timeout", sc)

        fresh(); w.add("s1", "server-g1-1", 0.2, "failed"); w.add("s1", "server-g1-2", 0.2, "cancelled")
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1"), job("s1", "server-g1-2")], "wait_s": 10})
        by = {e.get("id"): e for e in sc.get("finished", [])}
        check("JOBS_WAIT failed and cancelled jobs are ends with their state and error; the call itself is not an error", not err and by.get("server-g1-1", {}).get("state") == "failed" and by["server-g1-1"].get("error", {}).get("code") == "lua_error" and by.get("server-g1-2", {}).get("state") == "cancelled", sc)

        # A cancelled call: nothing consumed and lost.
        fresh(); w.add("s1", "server-g1-1", 0.2); w.add("s1", "server-g1-2", 2.0)
        rid = b.start("tools/call", {"name": "lua_jobs_wait", "arguments": {"jobs": [job("s1", "server-g1-1"), job("s1", "server-g1-2")], "wait_s": 30}})
        time.sleep(1.0)
        b.send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": rid}})
        time.sleep(2.0)
        check("JOBS_WAIT cancelled while waiting: no answer, no result collected (even the one that had ended), polling stopped", b.wait(rid, 0.5) is None and not w.delivered, (w.delivered, b.by_id.get(json.dumps(rid))))
        n = len(w.calls); time.sleep(2.0)
        check("JOBS_WAIT ... and the game is not polled any more", len(w.calls) == n, (n, len(w.calls)))
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1"), job("s1", "server-g1-2")], "wait_s": 10})
        check("JOBS_WAIT the next call gets both", not err and [e.get("state") for e in sc.get("finished", [])] == ["done", "done"], sc)
        # Cancelled while collecting: what was collected is kept by the bridge for the next call.
        fresh(); w.add("s1", "server-g1-1", 0.0); w.slow_collect = 1.5
        rid = b.start("tools/call", {"name": "lua_jobs_wait", "arguments": {"jobs": [job("s1", "server-g1-1")], "wait_s": 30}})
        end = time.time() + 5
        while not w.delivered and time.time() < end: time.sleep(0.02)
        b.send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": rid}})
        time.sleep(2.0)
        w.slow_collect = 0
        check("JOBS_WAIT cancelled during the collection: no answer", b.wait(rid, 0.5) is None and len(w.delivered) == 1, w.delivered)
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1")], "wait_s": 5})
        check("JOBS_WAIT ... the result is not lost: the next call returns it", not err and [e.get("state") for e in sc.get("finished", [])] == ["done"] and sc["finished"][0]["result"]["values"] == ["s1/server-g1-1"] and len(w.delivered) == 1, sc)
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1")], "wait_s": 5})
        check("JOBS_WAIT ... once: a third call says it was already delivered", [e.get("error", {}).get("code") for e in sc.get("finished", [])] == ["not_found"], sc)

        # Two callers on one job.
        fresh(); w.add("s1", "server-g1-1", 1.0)
        rids = [b.start("tools/call", {"name": "lua_jobs_wait", "arguments": {"jobs": [job("s1", "server-g1-1")], "wait_s": 15}}) for _ in range(2)]
        got = [((b.wait(x, 30) or {}).get("result", {}).get("structuredContent", {}).get("finished") or [{}])[0] for x in rids]
        check("JOBS_WAIT two calls on one job: one gets the result, the other says already delivered, both return", sorted(g.get("state", "?") for g in got) == ["done", "error"] and len(w.delivered) == 1, got)

        # 12 servers x 10 jobs: bounded polling.
        fresh()
        jobs = []
        for s in range(12):
            for k in range(10):
                w.add("s%d" % s, "server-g1-%d" % k, 3.0 if k else 0.5)
                jobs.append(job("s%d" % s, "server-g1-%d" % k))
        t0 = time.time()
        sc, err, _ = call({"jobs": jobs, "wait_s": 30})
        took = time.time() - t0
        lists = [c for c in w.calls if c[2] is None]
        check("JOBS_WAIT 120 jobs on 12 servers: all returned", not err and len(sc.get("finished", [])) == 120 and len(w.delivered) == 120 and took < 20, (took, len(sc.get("finished", [])), sc.get("running")))
        check("JOBS_WAIT ... with bounded polling: one list per server per round, at most ~3 rounds per second", len(lists) <= 12 * (int(took * 3) + 3) and len(w.calls) == len(lists) + 120, (len(lists), len(w.calls), took))
        fresh(); w.add("s1", "server-g1-1", 8)
        sc, err, _ = call({"jobs": [job("s1", "server-g1-1")], "wait_s": 30})
        check("JOBS_WAIT the interval grows: an 8 s job costs under 12 polls", len(w.calls) <= 12, len(w.calls))

        # Huge results: a bounded answer.
        fresh(); w.add("s1", "server-g1-1", 0, values=["x" * (8 << 20)])
        r = b.req("tools/call", {"name": "lua_jobs_wait", "arguments": {"jobs": [job("s1", "server-g1-1")], "wait_s": 5}}, 60)
        res = (r or {}).get("result", {})
        sc = res.get("structuredContent", {})
        e = (sc.get("finished") or [{}])[0]
        check("JOBS_WAIT an 8 MB result: the answer stays under 2 MB and says it was cut, with its size and the start of it", not res.get("isError") and len(json.dumps(r)) < (2 << 20) and e.get("state") == "done" and e.get("truncated_bytes", 0) > (8 << 20) and "xxxx" in e.get("preview", ""), (len(json.dumps(r)), str(sc)[:300]))
        fresh()
        for k in range(8): w.add("s1", "server-g1-%d" % k, 0, values=["y" * 600000])
        seen, sizes, rounds = [], [], 0
        pending = [job("s1", "server-g1-%d" % k) for k in range(8)]
        while pending and rounds < 8:
            rounds += 1
            r = b.req("tools/call", {"name": "lua_jobs_wait", "arguments": {"jobs": pending, "wait_s": 5}}, 60)
            sc = (r or {}).get("result", {}).get("structuredContent", {})
            sizes.append(len(json.dumps(r)))
            seen += ids(sc.get("finished"))
            left = sc.get("ready", [])
            if rounds == 1: first_ready, first_done = len(left), len(sc.get("finished", []))
            pending = [job(x["instance"], x["id"]) for x in left] + [job(x["instance"], x["id"]) for x in sc.get("running", [])]
        check("JOBS_WAIT 8 results of 600 KB: the first answer holds some, the rest is `ready` and left in the game", first_done >= 1 and first_done + first_ready == 8 and first_ready >= 1, (first_done, first_ready))
        check("JOBS_WAIT ... every result arrives, once, each answer under 4 MB", sorted(seen) == [("s1", "server-g1-%d" % k) for k in range(8)] and max(sizes) < (4 << 20), (seen, sizes))

        # Arguments.
        fresh()
        for args, why, needle in (({}, "no jobs", "jobs"), ({"jobs": []}, "empty jobs", "jobs"), ({"jobs": [{}]}, "a job without id", "id"),
                                  ({"jobs": [{"id": ""}]}, "an empty id", "id"), ({"jobs": [{"id": 5}]}, "a numeric id", "id"), ({"jobs": ["x", 5]}, "a number", "jobs"),
                                  ({"jobs": [{"id": "a", "instanse": "s1"}]}, "an unknown item key", "did you mean \"instance\""),
                                  ({"jobs": [{"id": "a"}], "mode": "some"}, "a bad mode", "mode"), ({"jobs": [{"id": "a"}], "wait_s": -1}, "wait_s -1", "wait_s"),
                                  ({"jobs": [{"id": "a"}], "wait_s": 100000}, "a huge wait_s", "wait_s"), ({"jobs": [{"id": "a"}], "wait": 1, "wait_s": 1}, "wait and wait_s", "wait"),
                                  ({"jobs": [{"id": "s"}] * 500}, "500 jobs", "jobs"), ({"job": [{"id": "a"}]}, "a typo", "did you mean \"jobs\"")):
            sc, err, _ = call(args, 15)
            check("JOBS_WAIT %s: invalid_params, nothing asked to the game" % why, err and sc.get("error", {}).get("code") == "invalid_params" and needle in sc["error"].get("message", "") and not w.calls, sc)
        fresh(); w.add("s1", "server-g1-1", 0); w.add("s1", "server-g1-2", 0)
        sc, err, _ = call({"jobs": [{"job_id": "server-g1-1", "inst": "s1"}, {"job": "server-g1-2", "instance_id": "s1"}], "timeout": 5})
        check("JOBS_WAIT aliases: job_id / job / inst in the items, timeout for wait_s", not err and [e.get("state") for e in sc.get("finished", [])] == ["done", "done"], sc)

        # The session's default instance.
        fresh(); w.add("s7", "server-g1-1", 0)
        srv.instances_answer = lambda: {"instances": [{"id": "s7"}]}
        b.req("tools/call", {"name": "instance_select", "arguments": {"instance": "s7"}})
        sc, err, _ = call({"jobs": [{"id": "server-g1-1"}], "wait_s": 5})
        check("JOBS_WAIT a job without instance goes to the selected one", not err and [e.get("instance") for e in sc.get("finished", [])] == ["s7"] and sc["finished"][0].get("state") == "done", sc)
        b.req("tools/call", {"name": "instance_select", "arguments": {"instance": None}})

        fresh(); w.add("s1", "server-g1-1", 1.5); w.add("s1", "server-g1-2", 0.2)
        rid = b.start("tools/call", {"name": "lua_jobs_wait", "arguments": {"jobs": [job("s1", "server-g1-1"), job("s1", "server-g1-2")], "wait_s": 10}, "_meta": dict(modern_meta(), progressToken="jw")})
        r = b.wait(rid, 30)
        res = (r or {}).get("result", {})
        notes = [n["params"] for n in b.notes if n.get("method") == "notifications/progress" and n.get("params", {}).get("progressToken") == "jw"]
        check("JOBS_WAIT 2026-07-28: resultType complete, progress says how many of how many ended", res.get("resultType") == "complete" and any(n.get("total") == 2 and n.get("progress") == 1 for n in notes), (res.get("resultType"), notes))
    finally:
        b.close(); srv.stop()


def case_update_modules():
    """`gmod-mcp-bridge --update-modules`: the release's module copied into every place it is installed (the game, the dedicated
    servers), from the command line only. GMOD_MCP_GAME_SEARCH="" keeps the bridge off this machine's real game."""
    print("== UPDATE_MODULES: one command updates the module in every place (--update-modules)", flush=True)
    if not have_fakegame(): return
    work = tempfile.mkdtemp(prefix="gmcp-upd-")
    plugin = os.path.join(work, "plugin", "module", "win64")
    loader = "garrysmod/lua/autorun/server/mcpagent_boot.lua"
    def dll(root): return os.path.join(root, "garrysmod", "lua", "bin", "gmsv_mcpagent_win64.dll")
    def put(path, data):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f: f.write(data)
    def get(path):
        return open(path, "rb").read() if os.path.exists(path) else None
    fake_module(dll(plugin), "0.9.0")
    put(os.path.join(plugin, loader), b"-- loader 0.9.0")
    def place(name, program):
        root = os.path.join(work, name)
        put(os.path.join(root, program), b"x")
        os.makedirs(os.path.join(root, "garrysmod"), exist_ok=True)
        fake_module(dll(root), "0.1.0")
        put(os.path.join(root, loader), b"-- loader 0.1.0")
        return root
    game = place("game", "bin/win64/gmod.exe")
    server = place("server", "srcds_win64.exe")
    other = place("serveur d'\u00e9t\u00e9", "srcds_win64.exe")
    def shipped(root):
        return get(dll(root)) == get(dll(plugin)) and get(os.path.join(root, loader)) == get(os.path.join(plugin, loader))
    env = isolated_config(with_token=True)
    env.update(GMOD_MCP_MODULE_DIR=plugin, GMOD_MCP_GAME_SEARCH="")
    cache = os.path.join(env["_TEST_CONFIG_DIR"], "gmod-mcp", "bridge-cache.json")
    with open(cache, "w") as f: json.dump({"game_root": game, "srcds_root": server}, f)
    def run(*a, extra=None):
        p = subprocess.run([BRIDGE, "--update-modules"] + list(a), capture_output=True, timeout=120, env=dict(env, **(extra or {})), stdin=subprocess.DEVNULL)
        try: rep = json.loads(p.stdout.decode("utf-8"))
        except ValueError: rep = {"unparsed": p.stdout[:500], "stderr": p.stderr[:500]}
        return p.returncode, rep
    norm = lambda x: os.path.normcase(os.path.normpath(x))
    def entry(rep, root):
        return next((e for e in rep.get("places", []) if norm(e.get("path", "")) == norm(root)), {})

    before = get(cache)
    code, rep = run("--dry-run", "--place", other)
    check("UPDATE_MODULES --dry-run: exit 1 (something to do), three places would_update, nothing written",
          code == 1 and [entry(rep, r).get("action") for r in (game, server, other)] == ["would_update"] * 3 and get(cache) == before
          and not os.path.exists(os.path.join(game, "garrysmod", "data")) and rep.get("dry_run") is True, (code, rep))
    check("UPDATE_MODULES a non-ASCII --place path is read and reported as given", entry(rep, other).get("kind") == "server", rep)
    code, rep = run("--place", other)
    check("UPDATE_MODULES updates the game and both servers (exit 0), each read back",
          code == 0 and rep.get("left_to_do") is False and shipped(game) and shipped(server) and shipped(other), (code, rep))
    code, rep = run()
    check("UPDATE_MODULES the --place folder is remembered: a later run without it still sees it, all current, exit 0",
          code == 0 and [entry(rep, r).get("state") for r in (game, server, other)] == ["current"] * 3, (code, rep))
    for bad in (["--frobnicate"], ["--place"], ["--place", other, "extra"], ["--place", "--dry-run"]):
        code, rep = run(*bad)
        check("UPDATE_MODULES %s: exit 2 with a JSON error, nothing done" % " ".join(x if x != other else "<folder>" for x in bad), code == 2 and "error" in rep, (code, rep))
    gone = os.path.join(work, "not there")
    code, rep = run("--place", gone)
    check("UPDATE_MODULES a folder that is not there: unreachable, the others still handled, exit 1, not remembered",
          code == 1 and entry(rep, gone).get("state") == "unreachable" and entry(rep, game).get("state") == "current" and b"not there" not in get(cache), (code, rep))
    code, rep = run(extra={"GMOD_MCP_MODULE_DIR": os.path.join(work, "no plugin")})
    check("UPDATE_MODULES the release's module cannot be read: exit 2, nothing touched", code == 2 and shipped(game), (code, rep))
    empty = isolated_config(with_token=True)
    code, rep = run(extra={"APPDATA": empty["APPDATA"], "XDG_CONFIG_HOME": empty["XDG_CONFIG_HOME"]})
    check("UPDATE_MODULES no place known: empty list, exit 0, a note says how to name one", code == 0 and rep.get("places") == [] and "--place" in rep.get("note", ""), (code, rep))
    # A launch that works remembers the server it used.
    rig = SrcdsRig()
    try:
        sc, err, _ = rig.launch()
        saved = json.load(open(os.path.join(rig.env["_TEST_CONFIG_DIR"], "gmod-mcp", "bridge-cache.json"), encoding="utf-8"))
        check("UPDATE_MODULES a successful srcds launch remembers the server folder as a place",
              not err and norm(rig.srvdir) in [norm(x) for x in saved.get("module_places", [])], (sc, saved.get("module_places")))
    finally:
        rig.done()
    shutil.rmtree(work, ignore_errors=True)


CASES = {"a": case_a, "f": case_f, "m": case_m, "multi": case_multi, "session": case_session, "launch": case_launch, "orphans": case_orphans, "lua_mount": case_lua_mount, "win64_layout": case_win64_layout, "lua_mount_verify": case_lua_mount_verify, "launch_options": case_launch_options, "crash": case_crash, "lowmem": case_lowmem, "fp7137": case_fp7137, "orphan": case_orphan, "fuzz": case_fuzz, "fslow": lambda: case_f(slow=True), "b": case_b, "c": case_c, "retex": case_retex, "lua_mount_live": case_lua_mount_live, "edge_live": case_edge_live, "lua_mount_ecosystem": case_lua_mount_ecosystem, "edge": case_edge, "version": case_version, "errwarn": case_errwarn, "version_live": case_version_live, "observe": case_observe, "feedback": case_feedback, "codemode_tasks": case_codemode_tasks, "convar_crash": case_convar_crash, "fixes_live": case_fixes_live, "portconflict": case_portconflict, "unseen": case_unseen_loads, "handover": case_handover, "task_handover": case_task_handover, "tasks_coordinator_live": case_tasks_coordinator_live, "launch_mount_first": case_launch_mount_first, "close_coordinator": case_close_coordinator, "chaos_health": case_chaos_health, "chaos_launch": case_chaos_launch, "chaos_owner": case_chaos_owner, "chaos_final": case_chaos_final, "chaos_nogame": case_chaos_nogame, "return_focus": case_return_focus, "private_desktop": case_private_desktop, "module_check": case_module_check, "chaos_memory": case_chaos_memory, "chaos_relay": case_chaos_relay, "chaos_maps": case_chaos_maps, "chaos_job": case_chaos_job, "chaos_close": case_chaos_close, "early_lua": case_early_lua, "srcds_launch": case_srcds_launch, "srcds_silent": case_srcds_silent, "bridge_aliases": case_bridge_aliases, "compact": case_compact, "jobs_wait": case_jobs_wait, "update_modules": case_update_modules}
DEFAULT = ["a", "f", "m", "multi", "session", "orphans", "lua_mount", "win64_layout", "lua_mount_verify", "launch_options", "crash", "lowmem", "fp7137", "orphan", "edge", "version", "errwarn", "feedback", "codemode_tasks", "portconflict", "unseen", "handover", "task_handover", "launch_mount_first", "close_coordinator", "chaos_health", "chaos_launch", "chaos_owner", "chaos_final", "chaos_nogame", "return_focus", "private_desktop", "module_check", "chaos_memory", "chaos_relay", "chaos_maps", "chaos_job", "chaos_close", "early_lua", "srcds_launch", "srcds_silent", "bridge_aliases", "compact", "jobs_wait", "update_modules", "fuzz"]
args = sys.argv[2:]
if args[:1] == ["--serial"] or len(args) == 1:
    # One case at a time in this process (also what each parallel worker runs).
    for c in [a for a in args if a != "--serial"] or DEFAULT:
        t_case = time.time()
        CASES[c]()
        if ERROR_AUDIT["seen"]:
            check("CODEMODE (issue 3) [%s] every isError result (%d seen: %s) is exactly one JSON object {error:{code,message}} (e.detail works)" %
                  (c, ERROR_AUDIT["seen"], ", ".join(sorted(ERROR_AUDIT["codes"]))), not ERROR_AUDIT["bad"], ERROR_AUDIT["bad"][:3])
        cleanup_made()
        print("   [%s: %.1f s]" % (c, time.time() - t_case), flush=True)
else:
    # Several cases: each in its own process (they use their own ports, configs and stand-in games), at most JOBS at once.
    # All 39 at once on a 4-core CI runner made the cases that wait for a process to end within a few seconds fail at
    # random on Windows (a different one each run: orphan, private_desktop, chaos_job, portconflict...). The slowest cases
    # start first, so the suite still takes little more than its slowest case. Output is printed per case, in order.
    # BRIDGE_JOBS overrides the bound (default: twice the processor count, at least 4).
    t0 = time.time()
    names = args or DEFAULT
    jobs = int(os.environ.get("BRIDGE_JOBS") or 0) or max(4, 2 * (os.cpu_count() or 2))
    SLOW_FIRST = ["fp7137", "crash", "lowmem", "lua_mount", "launch_mount_first", "unseen", "win64_layout", "lua_mount_verify",
                  "chaos_maps", "orphans"]
    order = [c for c in SLOW_FIRST if c in names] + [c for c in names if c not in SLOW_FIRST]
    outs = {}

    def run_case(c):
        pr = subprocess.Popen([sys.executable, "-u", __file__, BRIDGE, "--serial", c], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, env=dict(os.environ, PYTHONIOENCODING="utf-8"))
        outs[c] = (pr.communicate()[0].decode("utf-8", "replace"), pr.returncode)

    import concurrent.futures
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        list(pool.map(run_case, order))
    for c in names:
        out, rc = outs[c]
        for line in out.splitlines():
            if line.startswith("TOTAL "):
                continue
            print(line, flush=True)
            if line.startswith("PASS "): results.append((line[5:], True))
            elif line.startswith("FAIL "): results.append((line[5:], False))
        if rc != 0 and not any(l.startswith(("PASS ", "FAIL ")) for l in out.splitlines()):
            results.append(("case %s crashed (exit %d)" % (c, rc), False))
    print("   [all %d cases, %d at a time: %.1f s]" % (len(names), jobs, time.time() - t0), flush=True)
passed = sum(1 for _, ok in results if ok)
print("TOTAL %d/%d" % (passed, len(results)))
sys.exit(0 if passed == len(results) else 1)
