#include "taskroute.h"

#include "reqctx.h"

#include <cctype>
#include <mutex>
#include <utility>
#include <vector>

#include "agent.h"
#include "mcp_protocol.h"

namespace taskroute {

namespace err = mcpproto::err;

static std::mutex g_mu;
static Remote g_remote;

static Remote remote_fn() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_remote;
}

void set_remote(Remote fn) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_remote = std::move(fn);
}

static bool is_hex32(const std::string &s) {
    if (s.size() != 32) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

static bool safe_instance(const std::string &s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s)
        if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
    return true;
}

std::string compose(const std::string &instance, const std::string &raw) { return instance.empty() ? raw : instance + "." + raw; }

bool parse(const std::string &id, std::string &instance, std::string &raw) {
    size_t dot = id.rfind('.');
    if (dot == std::string::npos) return false;
    std::string head = id.substr(0, dot), tail = id.substr(dot + 1);
    if (!is_hex32(tail) || !safe_instance(head)) return false;
    instance = head;
    raw = tail;
    return true;
}

using Renamed = std::vector<std::pair<std::string, std::string>>;

static void walk(json &j, const std::string &owner, Renamed &renamed) {
    if (j.is_array()) {
        for (auto &e : j) walk(e, owner, renamed);
        return;
    }
    if (!j.is_object()) return;
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (it.key() == "result") continue;  // a tool's own answer: not ours to rewrite
        if (it.key() == "taskId" && it.value().is_string()) {
            std::string id = it.value().get<std::string>();
            std::string i, r;
            if (is_hex32(id) && !parse(id, i, r)) {
                std::string n = compose(owner, id);
                renamed.emplace_back(id, n);
                it.value() = n;
            }
        } else {
            walk(it.value(), owner, renamed);
        }
    }
}

void namespace_ids(json &j, const std::string &owner) {
    if (owner.empty()) return;
    Renamed renamed;
    walk(j, owner, renamed);
    if (renamed.empty() || !j.is_object() || !j.contains("_meta") || !j["_meta"].is_object()) return;
    const char *key = "io.modelcontextprotocol/model-immediate-response";
    json &m = j["_meta"];
    if (!m.contains(key) || !m[key].is_string()) return;
    std::string text = m[key].get<std::string>();
    for (const auto &p : renamed) {
        size_t at = text.find(p.first);
        if (at != std::string::npos) text.replace(at, p.first.size(), p.second);
    }
    m[key] = text;
}

static std::string str_of(const json &o, const char *k, const std::string &dflt) {
    return o.is_object() && o.contains(k) && o[k].is_string() ? o[k].get<std::string>() : dflt;
}

json rpc_error_from_call_result(const json &call_result, const std::string &task_id) {
    json e;
    if (call_result.is_object() && call_result.contains("structuredContent") && call_result["structuredContent"].is_object() &&
        call_result["structuredContent"].contains("error") && call_result["structuredContent"]["error"].is_object())
        e = call_result["structuredContent"]["error"];
    std::string code = str_of(e, "code", "relay_error");
    std::string msg = str_of(e, "message", "the game that owns this task did not answer");
    if (!e.is_object()) e = json{{"code", code}, {"message", msg}};
    json data{{"error", e}, {"task_id", task_id}};
    return json{{"__rpc_error", {{"code", err::kInternalError}, {"message", code + ": " + msg + " (task " + task_id + ")"}, {"data", data}}}};
}

// A result relayed from another game says so: the bridge learns from it that several games live (it then waits out a hand-over).
static void mark_relayed(json &r) {
    if (!r.is_object()) return;
    if (!r.contains("_meta") || !r["_meta"].is_object()) r["_meta"] = json::object();
    r["_meta"]["gmod-mcp/relayed_by"] = agent::config().instance_id;
}

static json bad_request(const std::string &what) { return json{{"__rpc_error", {{"code", err::kInvalidParams}, {"message", what}}}}; }

// The tasks store, bare ids.
static json run_op(const std::string &op, const json &params, tasks::Era era) {
    if (op == "get") return tasks::get(params, era);
    if (op == "result") return tasks::result(params);
    if (op == "list") return tasks::list(params);
    if (op == "cancel") return tasks::cancel(params, era);
    if (op == "update") return tasks::update(params);
    return bad_request("unknown task operation: " + op);
}

static const char *era_name(tasks::Era era) { return era == tasks::Era::Modern ? "modern" : "legacy"; }

json local(const json &req) {
    if (!req.is_object()) return bad_request("bad task request");
    std::string op = str_of(req, "op", "");
    tasks::Era era = str_of(req, "era", "") == "modern" ? tasks::Era::Modern : tasks::Era::Legacy;
    if (op == "create") {
        if (!req.contains("tool") || !req["tool"].is_string()) return bad_request("bad task request: no tool");
        json args = req.contains("args") && req["args"].is_object() ? req["args"] : json::object();
        json tp = req.contains("task") && req["task"].is_object() ? req["task"] : json::object();
        reqctx::Ctx caller;  // Issue #53: the coordinator says who asked
        caller.client = str_of(req, "client", "");
        reqctx::Scope scope(&caller);
        return tasks::create_tool_task(req["tool"].get<std::string>(), args, tp, era);
    }
    return run_op(op, req.contains("params") && req["params"].is_object() ? req["params"] : json::object(), era);
}

json create(const std::string &tool, const json &args, const json &task_params, tasks::Era era, const std::string &target) {
    const std::string self = agent::config().instance_id;
    Remote remote = remote_fn();
    if (!target.empty() && target != self && remote) {
        json a = args;
        a.erase("instance");
        json req{{"op", "create"}, {"era", era_name(era)}, {"tool", tool}, {"args", a}, {"task", task_params}};
        if (reqctx::current() && !reqctx::current()->client.empty()) req["client"] = reqctx::current()->client;  // Issue #53
        json r = remote(target, req);
        if (r.is_object() && !r.empty() && !r.contains("__unavailable") && !r.contains("__rpc_error")) {
            namespace_ids(r, target);
            mark_relayed(r);
            return r;
        }
        // The target could not make the task (gone, unreachable, an older module, too many tasks): run the call here as before,
        // its result will be the relay's own error or answer.
    }
    json r = tasks::create_tool_task(tool, args, task_params, era);
    if (!r.contains("__rpc_error")) namespace_ids(r, self);
    return r;
}

json call(const std::string &method, const json &params, tasks::Era era) {
    const std::string op = method.size() > 6 ? method.substr(6) : method;  // after "tasks/"
    const std::string self = agent::config().instance_id;
    Remote remote = remote_fn();
    if (op == "list") {
        json out = tasks::list(params);
        namespace_ids(out, self);
        if (remote && out.contains("tasks") && out["tasks"].is_array()) {
            json others = remote("*", json{{"op", "list"}, {"era", "legacy"}});
            if (others.is_object() && others.contains("lists") && others["lists"].is_array())
                for (auto &e : others["lists"]) {
                    if (!e.is_object() || !e.contains("result") || !e["result"].is_object() || !e["result"].contains("tasks")) continue;
                    json res = e["result"];
                    namespace_ids(res, str_of(e, "owner", ""));
                    if (res["tasks"].is_array())
                        for (auto &t : res["tasks"]) out["tasks"].push_back(t);
                }
        }
        return out;
    }
    std::string id = str_of(params, "taskId", "");
    std::string owner, raw;
    bool ns = parse(id, owner, raw);
    if (ns && owner != self && remote) {
        json p = params;
        p["taskId"] = raw;
        json r = remote(owner, json{{"op", op}, {"era", era_name(era)}, {"params", p}});
        if (r.is_object() && r.contains("__call_error")) return rpc_error_from_call_result(r["__call_error"], id);
        if (r.is_object() && !r.contains("__rpc_error")) {
            namespace_ids(r, owner);
            mark_relayed(r);
        }
        return r;
    }
    json p = params;
    if (ns && owner == self) p["taskId"] = raw;
    json r = run_op(op, p, era);
    if (ns && owner == self && !r.contains("__rpc_error")) namespace_ids(r, self);
    return r;
}

}  // namespace taskroute
