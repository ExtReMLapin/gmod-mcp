// Tool: instances_list (multi-instance coordination).
#include "agent.h"
#include "coordinator.h"
#include "mcp.h"
#include "tools.h"

namespace tools {

void register_instances() {
    mcp::Tool t{"instances_list", "List instances",
                "Known gmod-mcp instances (this one and, on the coordinator, every registered member): id, mode "
                "(client/srcds), port, pid, map, state, fps, idle_s (since the last tool call or lua_job), lua_errors; realms, role, health only when not ordinary. Any tool "
                "accepts `instance` to be relayed to that instance. States: running; unresponsive (no heartbeat for "
                "10 s); hung (main thread blocked for 60 s, 180 s while a map loads: it will not recover: "
                "instances_close {pids} or game_terminate {instance}, then relaunch); crashed (listed for an hour, "
                "crash {dump, exit_code}: relaunch with instances_launch). A call to a game that dies answers "
                // FP7137 (issue #7, see docs/FP7137.md): the `loading` words of the next line
                "client_crashed / server_crashed at once, one to a frozen process instance_hung. `loading`: a map "
                "load is in progress, whatever started it; loading_stuck: true marks a loading screen with nothing "
                "behind it, and map_load clears it (`disconnect` does not). During a coordinator hand-over, calls "
                "with `instance` answer coordinator_changing (retry). Through the bridge entries also carry owner (a "
                "filter), test_client, desktop, launched_by_this_session; `include_crashed: false` hides crashed "
                "ones.\nDetails: guide, Tool details, instances_list.",
                json{{"properties", {{"owner", {{"type", "string"}, {"maxLength", 64},
                                                 {"description", "Only clients launched with this owner label "
                                                                 "(bridge only)."}}},
                                     {"verbose", {{"type", "boolean"}, {"description", "Every field of every instance (default: ordinary values left out)."}}},
                                     {"include_crashed", {{"type", "boolean"},
                                                          {"description", "false: leave out crashed games (kept an hour). "
                                                                          "Default true."}}}}}},
                json{{"readOnlyHint", true}},
                [](const json &a) {
                    // `coordinator`: this instance is the coordinator; `coordinator_id`: which instance is (the entry with role
                    // "coordinator" is the only one that holds the directory: closing it moves the role, issue #6).
                    json list = coordinator::instances();
                    // Issue #58: the health figures of an instance that has nothing wrong are left out unless asked for.
                    if (!a.value("verbose", false))
                        for (auto &e : list) e = coordinator::compact_entry(e, agent::config().version);
                    size_t hidden = 0;
                    if (!a.value("include_crashed", true)) {  // Issue #11: a crashed game stays listed for an hour; a quiet list on request
                        json kept = json::array();
                        for (const auto &e : list)
                            if (e.value("state", "") == "crashed") ++hidden;
                            else kept.push_back(e);
                        list = std::move(kept);
                    }
                    json r{{"instances", list}, {"coordinator", coordinator::is_coordinator()},
                           {"coordinator_id", coordinator::coordinator_id()}};
                    if (hidden) r["crashed_hidden"] = hidden;
                    json h = coordinator::handover_info();
                    if (!h.is_null()) {
                        r["coordinator_changing"] = true;
                        r["handover"] = h;
                    }
                    return ok(r);
                }};
    t.local_only = true;
    mcp::register_tool(t);
}

}  // namespace tools
