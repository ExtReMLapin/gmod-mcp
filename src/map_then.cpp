#include "map_then.h"

#include <algorithm>

#include "agent.h"
#include "mcp.h"

namespace map_then {

const std::vector<std::string> &allowed() {
    static const std::vector<std::string> v = {"tests_run", "lua_job", "lua_exec", "lua_exec_file", "lua_reload"};
    return v;
}

std::string allowed_list() {
    std::string s;
    for (const auto &n : allowed()) s += (s.empty() ? "" : ", ") + n;
    return s;
}

json check(const json &then) {
    if (!then.is_object() || !then.contains("tool") || !then["tool"].is_string())
        return agent::err("invalid_params", "then: needs a `tool` (one of " + allowed_list() + ") and optional `args`");
    std::string tool = then["tool"].get<std::string>();
    const auto &ok_tools = allowed();
    if (std::find(ok_tools.begin(), ok_tools.end(), tool) == ok_tools.end())
        return agent::err("invalid_params", "then.tool '" + tool + "' is not allowed: use one of " + allowed_list(), json{{"allowed", ok_tools}});
    json args = then.contains("args") ? then["args"] : json::object();
    if (!args.is_object()) return agent::err("invalid_params", "then.args must be an object");
    if (args.contains("instance"))
        return agent::err("invalid_params", "then.args.instance is not allowed: the follow-up always runs on the instance that loaded the map");
    std::string bad = mcp::check_args(tool, args);
    if (!bad.empty()) return agent::err("invalid_params", bad, json{{"then_tool", tool}});
    return nullptr;
}

// What the tools wait for the game when timeout_s is not given (tools_core.cpp exec_timeout, tools_jobs.cpp, tools_lua.cpp).
static double default_wait_s(const std::string &tool, const json &args) {
    if (tool == "lua_job") return 300.0;
    if (tool == "tests_run") return 3600.0;  // derived from its budget and file count: always bounded by what is left
    bool off = args.contains("jit") && args["jit"].is_boolean() && args["jit"].get<bool>();
    if (args.contains("budget") && args["budget"].is_number() && !off) return args["budget"].get<double>() + 10.0;
    return 60.0;
}

json with_time_left(const std::string &tool, json args, double left_s) {
    if (!args.is_object()) args = json::object();
    double want = args.contains("timeout_s") && args["timeout_s"].is_number() ? args["timeout_s"].get<double>() : default_wait_s(tool, args);
    double cap = std::max(1.0, left_s);
    if (want > cap) args["timeout_s"] = cap;
    return args;
}

json not_run(const std::string &tool, const std::string &code, const std::string &message) {
    return json{{"tool", tool}, {"ok", false}, {"error", {{"code", code}, {"message", message}}}};
}

json from_call_result(const std::string &tool, const json &call_result) {
    const bool obj = call_result.is_object();
    json sc = obj && call_result.contains("structuredContent") && call_result["structuredContent"].is_object() ? call_result["structuredContent"]
                                                                                                                : json::object();
    if (!obj || call_result.value("isError", false)) {
        json e = sc.contains("error") && sc["error"].is_object() ? sc["error"] : json{{"code", "internal"}, {"message", "the follow-up failed without an error"}};
        return json{{"tool", tool}, {"ok", false}, {"error", e}};
    }
    sc.erase("answered_by");  // the map_load answer already names the game
    return json{{"tool", tool}, {"ok", true}, {"result", sc}};
}

}  // namespace map_then
