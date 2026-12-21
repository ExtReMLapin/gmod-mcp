// Tool: lua_job (long Lua work spread over frames, with progress, intermediate reports and cancellation).
#include <algorithm>
#include <chrono>
#include <cmath>

#include "agent.h"
#include "mcp.h"
#include "platform/platform.h"
#include "realms.h"
#include "reqctx.h"
#include "tools.h"

namespace tools {

using Clock = std::chrono::steady_clock;

static const char *kJobProtocol =
    "Runs a Lua script as a coroutine resumed once per frame, for long work (scans, batches of traces, multi-second "
    "tests): never loop inside lua_exec. The script must cooperate through the `job` object (a global): job:step() "
    "in loops, job:progress(done, total, msg), job:yield() / job:frames(n) / job:sleep(s) / job:wait(fn), "
    "job:report(value), job:elapsed(), job:dt() (real seconds since the last resume: not FrameTime()), "
    "job:call(realm, code) (runs code in ANOTHER realm right now and returns its values), job.args; `return value` "
    "ends it. job:sleep/elapsed/wait/dt count REAL seconds: when the server may run faster than real time, wait in game time "
    "(job:sleep_game(s), job:game_elapsed(), job:ticks(n)) or pass clock:\"game\". Realm server by default; `code` or `path`. timeout_s (default 300) cancels a job still running. "
    "Errors: lua_syntax_error, lua_error, realm_reset (map change), cancelled, timeout. With timeout_s >= 15 it runs "
    "as a background task. async: true returns {job_id, state} at once: follow with lua_job_status (wait_s >= 15 "
    "comes back by itself), stop with lua_job_cancel. From a script keep each wait under 120 s (async, then loop): a "
    "longer call moves to the background. A finished result can be read again with lua_job_status for 10 min (then "
    "not_found with details.delivered_at). include() only resolves paths under lua/ (use lua_exec_file for other "
    "files).\nDetails: guide, Tool details, lua_job.";

const char *job_protocol() { return kJobProtocol; }

// Issue #43 (option D): a wait under 15 s is answered in the same turn even when the job is still running, so the agent polls and
// pays a turn per answer; 15 s or more runs as a background task that comes back by itself.
std::string job_wait_hint(const std::string &id) {
    return "lua_job_status {id: \"" + id + "\", wait_s: 15 or more} waits in the background and comes back by itself: no polling.";
}

// Issue #39: what lua_job_status's incremental poll says about the reports it returned (absent for lua_job's own poll).
static void add_report_window(json &out, const json &s, bool final_result) {
    if (!s.contains("reports_from")) return;
    out["reports_from"] = s["reports_from"];
    out["reports_total"] = s.value("reports_total", 0);
    int64_t before = s.value("reports_already_delivered", (int64_t)0);
    if (before > 0) {
        out["reports_already_delivered"] = before;
        if (final_result) out["reports_note"] = "reports before reports_from were returned by earlier lua_job_status calls (or skipped with since)";
    }
}

// Issue #46: the game clock and the engine ticks since the job started, next to elapsed_s (absent in the menu realm): their ratio
// to elapsed_s is the speed of the server.
static void add_game_timing(json &out, const json &s) {
    if (s.contains("game_elapsed_s")) out["game_elapsed_s"] = s["game_elapsed_s"];
    if (s.contains("ticks")) out["ticks"] = s["ticks"];
}

// Issue #51: a result read again (kept for 10 min) says so: {at, ago_s, by}, the first delivery. It is not a new run.
static void add_delivered_mark(json &out, const json &s) {
    if (s.contains("already_delivered")) out["already_delivered"] = s["already_delivered"];
}

// Final result of a finished job (from job_poll), shared by lua_job and lua_job_status.
json job_final_answer(const json &s, const json &args) {
    std::string state = s.value("state", "running");
    std::string id = s.value("id", "");
    if (state == "done") {
        json out{{"job_id", id}, {"values", s.value("values", json::array())}, {"n", s.value("n", 0)},
                 {"reports", s.value("reports", json::array())}, {"output", s.value("output", "")},
                 {"frames", s["frames"]}, {"resumes", s["resumes"]}, {"cpu_ms", s["cpu_ms"]}, {"elapsed_s", s["elapsed_s"]},
                 {"generation", s.value("generation", json())}};
        add_game_timing(out, s);
        add_delivered_mark(out, s);
        if (s.contains("blocked_console_commands")) {  // issue #11: RunConsoleCommand of a command the engine blocks from Lua
            out["blocked_console_commands"] = s["blocked_console_commands"];
            out["warning"] = s.value("warning", "");
        }
        if (s.contains("include_failed")) {  // issue #19: include() of a file that loaded nothing
            out["include_failed"] = s["include_failed"];
            out["warning"] = s.value("warning", "");
        }
        add_report_window(out, s, true);
        if (s.value("reports_dropped", 0) > 0) out["reports_dropped"] = s["reports_dropped"];
        if (s.value("reports_truncated", 0) > 0) out["reports_truncated"] = s["reports_truncated"];
        if (s.contains("truncated")) {
            out["truncated"] = s["truncated"];
            out["truncated_note"] = s.value("truncated_note", "");
        }
        return project_values(ok(out), args);
    }
    if (state == "failed") {
        json e = s.value("error", json::object());
        json details{{"job_id", id}, {"traceback", s.value("traceback", "")}, {"reports", s.value("reports", json::array())},
                     {"output", s.value("output", "")}, {"frames", s["frames"]}, {"elapsed_s", s["elapsed_s"]}};
        add_game_timing(details, s);
        add_report_window(details, s, true);
        add_delivered_mark(details, s);
        return agent::err(e.value("code", "lua_error"), e.value("message", "job failed"), details);
    }
    json details{{"job_id", id}};
    add_delivered_mark(details, s);
    return agent::err("cancelled", "lua_job cancelled", details);
}

// "server-g3-12" -> server realm, generation 3 (the old "server-12" form has no generation).
JobId parse_job_id(const std::string &id) {
    JobId out;
    size_t dash = id.find('-');
    if (dash == std::string::npos) return out;
    int realm = realms::parse(id.substr(0, dash));
    if (realm < 0) return out;
    out.realm = realm;
    // "g<digits>-<n>"
    size_t p = dash + 1;
    if (p < id.size() && id[p] == 'g') {
        size_t q = p + 1, end = q;
        while (end < id.size() && id[end] >= '0' && id[end] <= '9') ++end;
        if (end > q && end < id.size() && id[end] == '-') {
            if (end - q > 18) return JobId{};  // not a number a Lua state could have produced
            out.has_generation = true;
            out.generation = std::stoull(id.substr(q, end - q));
        }
    }
    return out;
}

std::string job_reset_message(const JobId &id, uint64_t current_generation) {
    if (id.realm < 0 || !id.has_generation || id.generation == current_generation) return "";
    return std::string("the ") + realms::name(id.realm) + " realm was re-created (map change) since this job started: the job is gone";
}

// An id from an earlier Lua state: realm_reset, without touching the new state's jobs (whose ids restart at 1).
static json job_reset_error(const std::string &id, const JobId &jid) {
    std::string why = job_reset_message(jid, agent::generation(jid.realm));
    if (why.empty()) return json();
    return agent::err("realm_reset", why, json{{"job_id", id}});
}

static json lua_job_tool(const json &args) {
    int realm = realm_of(args, "realm", realms::SERVER);
    if (realm < 0) return agent::err("invalid_params", "unknown realm");
    std::string code, chunk;
    if (args.contains("path")) {
        std::string abs, e;
        if (!resolve_lua_file(args["path"], abs, chunk, e)) return agent::err("not_found", e);
        if (!plat::read_file(abs, code)) return agent::err("io_error", "cannot read: " + abs);
    } else if (args.contains("code")) {
        code = args["code"];
        chunk = "=mcpagent:job:" + std::string(realms::name(realm));
    } else {
        return agent::err("invalid_params", "pass `code` or `path`");
    }
    bool async = args.value("async", false);
    json p{{"code", code}, {"chunkname", args.value("chunkname", chunk)}, {"args", args.value("args", json::object())},
           {"slice_ms", args.value("slice_ms", 8.0)}, {"fresh_env", args.value("fresh_env", false)}, {"async", async}};
    for (const char *k : {"resume_limit_s", "jit", "depth", "limit", "max_string", "hook_guard", "clock"})
        if (args.contains(k)) p[k] = args[k];
    json start = agent::rt(realm, "job_start", p);
    if (!start.value("ok", false)) return start;
    std::string id = start["result"]["id"];
    json concurrent = start["result"].value("other_jobs", json());
    uint64_t gen = agent::generation(realm);
    agent::jobs_wake(realm);
    if (async) return job_started_answer(id, realms::name(realm), start["result"], args);
    double timeout = args.value("timeout_s", 300.0);
    auto t0 = Clock::now();
    int64_t last_seq = 0;
    json last_progress;
    reqctx::progress(0, 0, "job " + id + " started");
    for (;;) {
        plat::sleep_ms(100);
        if (reqctx::cancelled()) {
            agent::rt(realm, "job_cancel", json{{"id", id}}, 5.0);
            return agent::err("cancelled", "lua_job cancelled", json{{"job_id", id}, {"progress", last_progress}});
        }
        if (agent::generation(realm) != gen || !agent::realm_present(realm))
            return agent::err("realm_reset", std::string("the ") + realms::name(realm) + " realm was destroyed while the job was running (map change?)",
                              json{{"job_id", id}, {"progress", last_progress}});
        json st = agent::rt(realm, "job_poll", json{{"id", id}, {"by", "lua_job"}});  // `by`: see lua_job_status (Issue #35)
        if (!st.value("ok", false)) return st;
        json s = st["result"];
        if (s.contains("progress") && s["progress"].is_object()) {
            const json &pr = s["progress"];
            int64_t seq = pr.value("seq", (int64_t)0);
            if (seq != last_seq) {
                last_seq = seq;
                last_progress = pr;
                double done = pr.contains("done") && pr["done"].is_number() ? pr["done"].get<double>() : (double)seq;
                double total = pr.contains("total") && pr["total"].is_number() ? pr["total"].get<double>() : 0.0;
                reqctx::progress(done, total, pr.value("message", ""));
            }
        }
        std::string state = s.value("state", "running");
        if (state != "running") {
            json r = job_final_answer(s, args);
            if (!concurrent.is_null() && r.value("ok", false)) r["result"]["concurrent_jobs"] = concurrent;
            return r;
        }
        if (std::chrono::duration<double>(Clock::now() - t0).count() > timeout) {
            agent::rt(realm, "job_cancel", json{{"id", id}}, 5.0);
            return agent::err("timeout", "lua_job still running after " + std::to_string((int)timeout) + " s: cancelled",
                              json{{"job_id", id}, {"progress", last_progress}, {"reports_count", s.value("reports_count", 0)}});
        }
    }
}

static bool verbose(const json &args) { return args.contains("verbose") && args["verbose"].is_boolean() && args["verbose"].get<bool>(); }

// Issue #52: the short answers. These are read once per start and once per poll, so they hold only what differs from one call to
// the next; what never changes is in the tool descriptions, and verbose: true gives every field.
json job_started_answer(const std::string &id, const std::string &realm, const json &start, const json &args) {
    json out{{"job_id", id}, {"state", "running"}};
    if (verbose(args)) {
        out["realm"] = realm;
        out["generation"] = start.value("generation", json());
        out["next"] = job_wait_hint(id) + " lua_job_cancel stops it. An uncollected result is dropped after 1 h; the job dies with its "
                                          "realm (map change).";
    }
    // News either way: another job runs in this realm, their timings and state mix.
    json concurrent = start.value("other_jobs", json());
    if (!concurrent.is_null()) out["concurrent_jobs"] = concurrent;
    return ok(out);
}

json job_running_answer(const json &f, const json &args, double w, double wait_s) {
    std::string id = f.value("id", "");
    bool has_reports = f.contains("reports") && f["reports"].is_array() && !f["reports"].empty();
    if (!verbose(args)) {
        // A wait that ends with the job running ran its whole course (a cut one is the error `cancelled`): nothing to add.
        json out{{"job_id", id}, {"state", "running"}, {"elapsed_s", f["elapsed_s"]}};
        if (f.contains("progress") && !f["progress"].is_null()) out["progress"] = f["progress"];
        // Game time only when it is not the real time (a fast server, a paused game); tick jitter at normal speed is not news.
        if (f.contains("game_elapsed_s") && f["game_elapsed_s"].is_number() && f["elapsed_s"].is_number()) {
            double real = f["elapsed_s"].get<double>(), game = f["game_elapsed_s"].get<double>();
            if (std::fabs(game - real) > std::max(0.5, 0.05 * real)) out["game_elapsed_s"] = f["game_elapsed_s"];
        }
        if (has_reports) {
            out["reports"] = f["reports"];
            if (f.contains("reports_from")) out["reports_from"] = f["reports_from"];
        }
        return ok(out);
    }
    json out{{"job_id", id}, {"state", "running"}, {"frames", f["frames"]}, {"elapsed_s", f["elapsed_s"]},
             {"cpu_ms", f.value("cpu_ms", json())}, {"progress", f.value("progress", json())}, {"chunkname", f.value("chunkname", json())}};
    add_game_timing(out, f);
    add_report_window(out, f, false);
    if (has_reports) out["reports"] = f["reports"];
    // elapsed_s is the job's own age, not the time this call waited.
    if (wait_s > 0) {
        out["waited_s"] = w;
        out["wait_s"] = wait_s;
        out["stopped"] = "wait_elapsed";
        if (wait_s < 15) out["next"] = job_wait_hint(id);
    }
    return ok(out);
}

void job_list_merge(json &answer, const json &listing, const std::string &realm) {
    if (!answer.contains("jobs")) answer["jobs"] = json::array();
    // `delivered` (Issue #51: results still readable) only when there are some.
    for (const char *key : {"jobs", "delivered"})
        if (listing.contains(key) && listing[key].is_array())
            for (auto j : listing[key]) {
                j["realm"] = realm;
                answer[key].push_back(j);
            }
}

// Issue #57: lua_job answers `job_id`, so the tools that take it accept that name too. Declared in their schemas, not only an
// alias of argcheck: a client that refuses undeclared names never sends them. "" when neither is given.
static std::string job_id_arg(const json &args, json &error) {
    std::string id = args.value("id", ""), job_id = args.value("job_id", "");
    if (!id.empty() && !job_id.empty() && id != job_id)
        error = agent::err("invalid_params", "id and job_id are the same argument and disagree: pass one");
    return !id.empty() ? id : job_id;
}

// lua_job_status: one job's state (its result once finished; readable again for 10 min), or every job of the realms.
static json lua_job_status_tool(const json &args) {
    json bad;
    std::string id = job_id_arg(args, bad);
    if (!bad.is_null()) return bad;
    if (!args.contains("id") && !args.contains("job_id")) {
        json all{{"jobs", json::array()}};
        for (int r : {realms::MENU, realms::CLIENT, realms::SERVER}) {
            if (!agent::realm_present(r)) continue;
            json l = agent::rt(r, "job_list", json::object(), 5.0);
            if (!l.value("ok", false)) continue;
            job_list_merge(all, l["result"], realms::name(r));
        }
        return ok(all);
    }
    JobId jid = parse_job_id(id);
    int realm = jid.realm;
    if (realm < 0) return agent::err("invalid_params", "id: expected a job id like 'server-g3-1'");
    double wait_s = args.value("wait_s", 0.0);
    // Issue #39: the answer carries only the reports added since the previous lua_job_status call of this job (`since`: from an index).
    json poll_new{{"id", id}, {"by", "lua_job_status"}, {"incremental", true}};
    if (args.contains("since") && args["since"].is_number()) poll_new["since"] = args["since"];
    auto t0 = Clock::now();
    auto waited = [&] { return std::chrono::duration<double>(Clock::now() - t0).count(); };
    int64_t last_seq = 0;
    for (;;) {
        json reset = job_reset_error(id, jid);
        if (!reset.is_null()) return reset;
        json st = agent::rt(realm, "job_poll", json{{"id", id}, {"peek", true}});
        if (!st.value("ok", false)) return st;
        const json &s = st["result"];
        if (s.value("state", "running") != "running") {
            // `by`: the runtime remembers who got the result, to answer "already delivered" to a later call (Issue #35).
            json fin = agent::rt(realm, "job_poll", poll_new);
            if (!fin.value("ok", false)) return fin;
            return job_final_answer(fin["result"], args);
        }
        if (s.contains("progress") && s["progress"].is_object()) {  // the status of the task this call may run as
            const json &pr = s["progress"];
            int64_t seq = pr.value("seq", (int64_t)0);
            if (seq != last_seq) {
                last_seq = seq;
                double done = pr.contains("done") && pr["done"].is_number() ? pr["done"].get<double>() : (double)seq;
                double total = pr.contains("total") && pr["total"].is_number() ? pr["total"].get<double>() : 0.0;
                reqctx::progress(done, total, pr.value("message", ""));
            }
        }
        double w = waited();
        bool cancelled = reqctx::cancelled();
        // Issue #35: a wait that is cut short is never an unexplained "running". A cancelled request is an error (its answer
        // normally goes nowhere; when it does arrive, the caller must see that the wait did not run its course).
        if (cancelled && w < wait_s)
            return agent::err("cancelled",
                              "lua_job_status was cancelled after " + std::to_string((int)w) + " s of its " + std::to_string((int)wait_s) +
                                  " s wait: this says nothing about the job, which is still running. Call lua_job_status again with the same id.",
                              json{{"job_id", id}, {"state", "running"}, {"waited_s", w}, {"wait_s", wait_s}, {"stopped", "cancelled"},
                                   {"elapsed_s", s["elapsed_s"]}, {"progress", s.value("progress", json())}});
        if (w >= wait_s || cancelled) {
            // Take the new reports now (this moves the job's cursor); the job may have ended since the peek: then it is its result.
            json now = agent::rt(realm, "job_poll", poll_new);
            if (!now.value("ok", false)) return now;
            const json &f = now["result"];
            if (f.value("state", "running") != "running") return job_final_answer(f, args);
            return job_running_answer(f, args, w, wait_s);
        }
        plat::sleep_ms(100);
    }
}

const char *job_cancel_note(bool cancelled) {
    return cancelled ? "the job stops at its next frame; its final state stays readable with lua_job_status"
                     : "nothing to cancel: no running job has this id (the result of a finished one stays readable with lua_job_status)";
}

static json lua_job_cancel_tool(const json &args) {
    json bad;
    std::string id = job_id_arg(args, bad);
    if (!bad.is_null()) return bad;
    if (id.empty()) return agent::err("invalid_params", "id: pass the job id lua_job answered (job_id is accepted too)");
    JobId jid = parse_job_id(id);
    int realm = jid.realm;
    if (realm < 0) return agent::err("invalid_params", "id: expected a job id like 'server-g3-1'");
    json reset = job_reset_error(id, jid);
    if (!reset.is_null()) return reset;
    json r = agent::rt(realm, "job_cancel", json{{"id", id}}, 5.0);
    if (!r.value("ok", false)) return r;
    return ok(json{{"job_id", id}, {"cancelled", r["result"].value("cancelled", false)},
                   {"note", job_cancel_note(r["result"].value("cancelled", false))}});
}

void register_jobs() {
    mcp::register_tool(
        {"lua_job", "Run a long Lua job", kJobProtocol,
         json{{"properties",
               {{"realm", realm_prop("Realm (default server).")},
                {"code", {{"type", "string"}, {"description", "Lua source using the `job` object."}}},
                {"path", {{"type", "string"},
                          {"description", "Instead of code: a file, absolute or relative (like lua_exec_file's path)."}}},
                {"fields", {{"type", "array"}, {"items", {{"type", "string"}}}, {"maxItems", 50},
                            {"description", "Keep only these keys of each returned table."}}},
                {"verbose", {{"type", "boolean"}, {"description", "async: also realm, generation, next."}}},
                {"args", {{"type", "object"}, {"description", "Arbitrary data exposed to the script as job.args."}}},
                {"timeout_s", {{"type", "number"}, {"minimum", 1}, {"maximum", 3600},
                               {"description", "Cancel the job after N seconds (default 300); >= 15 runs as an MCP "
                                               "task."}}},
                {"slice_ms", {{"type", "number"}, {"minimum", 0.5}, {"maximum", 100}, {"description", "Time per frame before job:step() yields (default 8)."}}},
                {"resume_limit_s", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 600},
                                    {"description", "Abort a resume running this long without yielding (best effort; "
                                                    "the script is then interpreted)."}}},
                {"clock", {{"type", "string"}, {"enum", json::array({"real", "game"})},
                           {"description", "\"game\": job:sleep, job:elapsed, job:wait's timeout and job:dt count game seconds (CurTime), "
                                           "valid at any server speed (default \"real\"; not in the menu realm)."}}},
                {"async", {{"type", "boolean"},
                           {"description", "true: return the job id at once (poll with lua_job_status)."}}},
                {"fresh_env", {{"type", "boolean"},
                               {"description", "Keep the script's globals in their own table instead of _G."}}},
                {"chunkname", {{"type", "string"}, {"maxLength", 260},
                               {"description", "Chunk name for debug.getinfo and tracebacks."}}},
                {"depth", {{"type", "integer"}, {"minimum", 0}, {"maximum", 200}, {"description", "Cut tables deeper than this (default: no cut)."}}},
                {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10000000}, {"description", "Cut tables longer than this (default: no cut)."}}},
                {"max_string", {{"type", "integer"}, {"minimum", 16}, {"maximum", 1073741824},
                                {"description", "Cut strings longer than this (default: no cut)."}}},
                {"hook_guard", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000},
                                {"description", "A hook the script adds (hook.Add) is removed after this many "
                                                "identical errors in a row (default 300; 0 = never); its function is "
                                                "then a wrapper: mcpagent.unwrap(fn)."}}}}},
              {"oneOf", json::array({json{{"required", {"code"}}}, json{{"required", {"path"}}}})}},
         json{{"destructiveHint", true}}, lua_job_tool});
    mcp::set_task_support("lua_job", "optional");
    mcp::register_tool(
        {"lua_job_status", "State of a Lua job",
         "State of a job started by lua_job. Running: job_id, state, progress, elapsed_s, game_elapsed_s (when it "
         "differs) and only the reports added since your previous call (reports, reports_from: index of the first; "
         "`since: N` asks from index N, 0 = all). verbose: true adds frames, cpu_ms, reports_total, "
         "reports_already_delivered, waited_s, stopped \"wait_elapsed\"... Finished: its result like lua_job's. "
         "wait_s waits up to that long for the end; wait_s >= 15 runs in the background (when the client supports "
         "tasks) and comes back by itself: do not poll. A finished result can be read again for 10 min (marked "
         "already_delivered), then the id answers not_found with details.delivered_at; an id of an old Lua state "
         "answers realm_reset. Without id: every job running or not yet collected, plus `delivered` (still "
         "readable).\nDetails: guide, Tool details, lua_job_status.",
         json{{"properties",
               {{"id", {{"type", "string"}, {"description", "Job id returned by lua_job (e.g. 'server-g3-1')."}}},
                {"job_id", {{"type", "string"}, {"description", "Same as id."}}},
                {"wait_s", {{"type", "number"}, {"minimum", 0}, {"maximum", 3600},
                            {"description", "Wait up to this long for the end (default 0); >= 15 runs as an MCP task. From a "
                                            "script keep it under 120 s and loop (a longer call moves to the background)."}}},
                {"since", {{"type", "integer"}, {"minimum", 0},
                           {"description", "Return reports from this index (0 = all kept). Default: new ones."}}},
                {"verbose", {{"type", "boolean"}, {"description", "Running job: every field."}}},
                {"fields", {{"type", "array"}, {"items", {{"type", "string"}}}, {"maxItems", 50},
                            {"description", "Keep only these keys of each returned table."}}}}}},
         // Not read-only: a finished job's first read hands its result over (it then expires). Not destructive: that only drops
         // the module's own bookkeeping of a result the caller just received (the default would say destructive).
         json{{"readOnlyHint", false}, {"destructiveHint", false}, {"idempotentHint", false}}, lua_job_status_tool});
    mcp::set_task_support("lua_job_status", "optional");  // Issue #35: a long wait_s is a task like lua_job's timeout_s
    mcp::register_tool({"lua_job_cancel", "Cancel a Lua job",
                        "Asks a running job (lua_job, e.g. async: true) to stop at its next frame. Result: {job_id, "
                        "cancelled (false if the id is unknown), note}; its final state (cancelled) stays readable "
                        "with lua_job_status.",
                        json{{"properties", {{"id", {{"type", "string"}, {"description", "Job id (e.g. 'server-g3-1')."}}},
                                             {"job_id", {{"type", "string"}, {"description", "Same as id."}}}}}},
                        json{{"destructiveHint", true}}, lua_job_cancel_tool});
}

}  // namespace tools
