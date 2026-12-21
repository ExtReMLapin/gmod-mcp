// Is anybody using this game (issue #49)? A tool call that runs here, or a lua_job, is activity; looking at the list of instances is
// not, and neither is a call this instance only relays to another one. `idle_s` in instances_list comes from here, and so does the
// rest of a dedicated server in benchmark mode: it burns a whole core even when nobody asks anything of it.
#pragma once

#include <string>

namespace activity {

// A tool call in progress, for the time of the object. Any thread.
class Call {
public:
    explicit Call(bool counts);
    ~Call();
    Call(const Call &) = delete;
    Call &operator=(const Call &) = delete;

private:
    bool counts_;
};

// Pure: does a call of this tool count? No for the ones that only look (instances_list, status...): a watcher that polls them would
// keep every server awake.
bool tool_counts(const std::string &tool, bool local_only);

void touch();                   // something happened now
bool in_call();                 // a call that counts is in progress
double idle_s();                // seconds since the last activity (0 while a call is in progress)
void set_idle_for_tests(double s);

// The rest of benchmark mode. Pure: what to do this frame.
constexpr double kDefaultRestS = 30.0;
enum class Rest { Keep, Sleep, Wake };
// on: benchmark mode is wanted; asleep: it is suspended; limit_s: rest after this long (0 or less, or not a number: never);
// quiet_s: seconds without activity; busy: a call or a job is in progress.
Rest decide_rest(bool on, bool asleep, double limit_s, double quiet_s, bool busy);
double floor_rest_s(double s);  // pure: 0 (or less) = never, else at least 1 s
// Pure: -mcp_bench_idle's value ("" = default; 0 = never; unreadable or negative = default).
double parse_rest_s(const std::string &v);

}  // namespace activity
