// Checks tool arguments against a tool's inputSchema (the subset gmod-mcp's schemas use). Pure; used by the bridge for
// its own tools (the module validates its tools with a full JSON Schema validator).
#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace argcheck {

// "" if `args` fits `schema` (an object schema: properties with type, enum, minimum, maximum, minLength, maxLength,
// pattern, items, maxItems, minItems; additionalProperties false; required), else a message naming the argument.
std::string check(const nlohmann::json &schema, const nlohmann::json &args);

// Fewer turns: names that agents write for an argument whose real name is not close in spelling (`command` for console_exec's
// `cmd`, `timeout` for `timeout_s`, `job` for lua_job_status's `id`...). One table in argcheck.cpp.
struct Renamed {
    std::string from, to;
};
// Renames in `args` each unknown argument that is a known alias of an argument of the tool (its `schema`), when the real one is
// absent and the alias leads to exactly ONE argument of this tool (`script` is `code` for lua_exec but ambiguous for lua_job,
// which has code and path). Returns what was renamed (empty: nothing changed). The caller keeps the change only when the renamed
// call is valid, and says so with alias_note.
std::vector<Renamed> apply_aliases(const nlohmann::json &schema, nlohmann::json &args);
// "`command` was read as `cmd`" (several: joined with "; ").
std::string alias_note(const std::vector<Renamed> &renamed);

}  // namespace argcheck
