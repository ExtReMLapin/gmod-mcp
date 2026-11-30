// Where an MCP task lives (issue #43): a task belongs to the game that runs the call, and its id says which one, so that
// whichever game is the coordinator can find it again. A task-mode call aimed at another instance is created by that
// instance (the coordinator only relays), so it survives a change of coordinator as long as that instance lives.
//
// Task ids given to clients are "<instance id>.<32 hex digits>". A bare 32-hex id (an older client, a test) is still
// served by the game that receives it. The tasks store itself (tasks.h) only knows bare ids.
#pragma once

#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "tasks.h"

namespace taskroute {

using json = nlohmann::json;

// "<instance>.<raw>" (just `raw` when the instance id is empty).
std::string compose(const std::string &instance, const std::string &raw);
// Splits a namespaced id. False for a bare id, an empty or unsafe instance part (only letters, digits, '-' and '_'), or a
// part after the last '.' that is not 32 lowercase hex digits.
bool parse(const std::string &id, std::string &instance, std::string &raw);

// Rewrites, in a tasks result made by `owner`, every "taskId" (and the id quoted in the model-immediate-response text)
// from the bare id to the namespaced one. Ids already namespaced are left alone.
void namespace_ids(json &j, const std::string &owner);

// The JSON-RPC error (in the tasks layer's {"__rpc_error": {code, message, data}} form) for a task request whose owner could not
// be reached or has ended. `call_result` is the CallToolResult error of the coordinator's relay (instance_gone,
// client_crashed, instance_hung, coordinator_changing, unknown_instance...): its code stays in data.error.code and leads
// the message, so the caller never sees a bare "task not found" for a task whose game ended.
json rpc_error_from_call_result(const json &call_result, const std::string &task_id);

// The coordinator's way to reach another instance (set by coordinator.cpp). `req` = {op, era: "legacy"|"modern", ...}:
//  op "create": tool, args (without `instance`), task. Answer: the creation result (bare ids), or {"__unavailable": CallToolResult}.
//  op get | result | cancel | update: params (bare id). Answer: the result, {"__rpc_error": ...}, or {"__call_error": CallToolResult}.
//  op list with owner "*": every other instance's list. Answer: {"lists": [{"owner", "result"}]}.
using Remote = std::function<json(const std::string &owner, const json &req)>;
void set_remote(Remote fn);

// Creates the task of a tools/call. `target` is the instance the call is aimed at ("" or this instance: it runs here).
// The creation result carries namespaced ids. When the target cannot create the task (unreachable, gone, an older module),
// the call falls back to a task here whose result is the relay's error, as before.
json create(const std::string &tool, const json &args, const json &task_params, tasks::Era era, const std::string &target);

// tasks/get, tasks/result, tasks/list, tasks/cancel, tasks/update: served here or relayed to the owner named by the id.
// Returns the result or {"__rpc_error": ...}.
json call(const std::string &method, const json &params, tasks::Era era);

// The same operations on this game only, with bare ids: what the owner answers to the coordinator (the internal route).
json local(const json &req);

}  // namespace taskroute
