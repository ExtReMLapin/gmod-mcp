// MCP layer: JSON-RPC (initialize, ping, tools/*, resources/*), tool registry, input validation.
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <memory>

#include <nlohmann/json-schema.hpp>
#include <nlohmann/json.hpp>

namespace mcp {

using json = nlohmann::json;

// A handler returns {"ok":true,"result":{...}} or {"ok":false,"error":{code,message,details?}}.
// It may add "image": {"data": base64, "mimeType": "..."} to return an MCP image.
using Handler = std::function<json(const json &args)>;

struct Tool {
    std::string name;
    std::string title;
    std::string description;
    json input_schema;  // {"type":"object","properties":...,"required":[...]} - additionalProperties forced to false
    json annotations;   // readOnlyHint, destructiveHint, idempotentHint, openWorldHint
    Handler handler;
    bool local_only = false;  // no multi-instance relay (e.g. instances_list)
    std::string task_support;  // "" (= forbidden), "optional" or "required" (MCP Tasks)
    std::shared_ptr<nlohmann::json_schema::json_validator> validator;  // compiled at registration
    json output_schema;  // structuredContent schema (a permissive default is set at registration)
    bool reports_new_errors = false;  // a success result carries `new_errors` when Lua errors were recorded during the call
};

void register_tool(Tool t);
// Declares a tool as runnable as an MCP task ("optional").
void set_task_support(const std::string &name, const std::string &mode);
// Declares a tool whose success result gets a `new_errors` summary (tools::new_errors_since) of the Lua errors that happened during the call.
void set_reports_new_errors(const std::string &name);
const std::vector<Tool> &tools();
// What the bridge serves while the game has never answered: server info, instructions, capabilities and versions,
// tool lists of both eras, prompts, resources, templates and the subscribable resources.
json offline_snapshot();
const Tool *find_tool(const std::string &name);

// Relevant HTTP headers (lowercase names).
using Headers = std::map<std::string, std::string>;
// Handles an HTTP body (one JSON-RPC message). Returns the response body, or "" for a notification (HTTP 202).
std::string handle(const std::string &body, const Headers &headers, int &http_status);

// Two-phase handling, used by the HTTP layer to answer on an SSE stream when useful:
// prepare() parses and validates the headers; it returns null when the answer is already known (`immediate`,
// possibly empty for a notification, with `http_status`).
struct Prepared;
std::shared_ptr<Prepared> prepare(const std::string &body, const Headers &headers, std::string &immediate, int &http_status);
// True if the request benefits from an SSE response (progress, cancellation by closing the stream, subscriptions).
bool wants_stream(const Prepared &p);
// Sends one JSON-RPC message (notification) on the response stream.
using Emit = std::function<void(const json &message)>;
// Executes the request. emit is null for a plain JSON response. `cancel` is set by the transport when the client
// goes away. Returns the final JSON-RPC response body ("" for a notification).
std::string execute(Prepared &p, int &http_status, const Emit &emit, std::shared_ptr<std::atomic<bool>> cancel);

// Seam for test hosts (the conformance host, tests/conformance/). Never set by the module: the hooks are empty there and
// the request handling is unchanged. It lets a host answer some requests itself and add entries to the lists, while the
// protocol layer (headers, _meta, eras, SSE, tasks, caching hints) stays the module's own.
struct RequestHooks {
    // Called for tools/call, prompts/get and resources/read once the request passed the protocol checks (inside the
    // request's reqctx scope). Return true to answer: `result` is then the JSON-RPC result, or `error` is set to
    // {"code","message","data"?,"httpStatus"?} to answer with a JSON-RPC error. `emit` is the SSE stream, or null.
    std::function<bool(const std::string &method, const json &params, const json &client_caps, bool modern, const Emit *emit,
                       json &result, json &error)>
        intercept;
    // Entries appended to the result of prompts/list ("prompts"), resources/list ("resources") and
    // resources/templates/list ("resourceTemplates"). Called with the method name; returns an array or null.
    std::function<json(const std::string &method)> list_extra;
};
void set_request_hooks(RequestHooks hooks);

// Direct tool call (used by the relay and internal tests); returns the MCP CallToolResult.
json call_tool(const std::string &name, const json &args);

// Fewer turns (map_load {then}): "" when `args` pass the input schema of tool `name` (what a direct call checks first), else the
// text a direct call answers with in invalid_params ("unknown tool: <name>" for a name that is not registered).
std::string check_args(const std::string &name, const json &args);

// Validates a value against a JSON schema (json-schema-validator). Returns "" if OK, otherwise the error message.
std::string validate(const json &schema, const json &value, const std::string &path = "");

// Multi-instance relay: if set, called when `instance` designates another instance.
using RelayFn = std::function<json(const std::string &instance, const std::string &tool, const json &args)>;
void set_relay(RelayFn fn);
// Other live instances registered with this coordinator (empty when alone or not coordinator).
using PeersFn = std::function<std::vector<std::string>()>;
void set_peers(PeersFn fn);
// Tools whose answer does not depend on the instance (same game folder, same build): callable without `instance`
// even when several instances share the endpoint.
bool instance_independent(const std::string &tool);

void set_instructions(std::string s);
extern const char *kProtocolVersion;

}  // namespace mcp
