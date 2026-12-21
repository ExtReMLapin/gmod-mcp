#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

// Fewer turns: `map_load {then: {tool, args}}` runs ONE follow-up tool once the map is loaded, in the same call. The pure parts
// (what is allowed, the checks made before the load, the time left for the follow-up, the shape of `then` in the answer) live here
// so that a test needs no game; the call itself is in tools_session.cpp.
namespace map_then {

using json = nlohmann::json;

// The tools a follow-up may be, in the order the error message lists them.
const std::vector<std::string> &allowed();
// "tests_run, lua_job, lua_exec, lua_exec_file, lua_reload"
std::string allowed_list();

// Checks the `then` argument of map_load before anything is loaded. Null when it is fine, else the error result (invalid_params):
// a tool that is not allowed (the message names the list), an `instance` inside args (the follow-up always runs on the game that
// loaded the map), or args that the tool itself would refuse (the same text as a direct call).
json check(const json &then);

// The follow-up's arguments with its wait for the game cut to what is left of map_load's timeout_s: an explicit or default time
// longer than `left_s` becomes `left_s` (at least 1 s, the smallest value the tools accept).
json with_time_left(const std::string &tool, json args, double left_s);

// `then` as the map_load answer carries it, from the CallToolResult of the follow-up (content, structuredContent, isError):
// {tool, ok: true, result: {...}} or {tool, ok: false, error: {code, message, details?}}.
json from_call_result(const std::string &tool, const json &call_result);

// `then` for a follow-up that did not run (no time left, cancelled).
json not_run(const std::string &tool, const std::string &code, const std::string &message);


// Issue #54, map_load {bots: N}. Refuses before anything is loaded what cannot fit: maxplayers_arg is the call's (0: not given),
// current_maxplayers the running server's (0: unknown, then only the bots_add after the load can tell), humans its non-bot players
// (counted on srcds only: they stay through a changelevel). Null when it may work.
json bots_refusal(int bots, int maxplayers_arg, int current_maxplayers, int humans, bool dedicated);
// The answer's `bots` entry from the runtime's bots_add ({ok, result | error}): {count, ids} or, when not all came, also
// {requested, error}. True when all `requested` bots were added.
bool bots_entry(const json &added, int requested, json &out);

}  // namespace map_then
