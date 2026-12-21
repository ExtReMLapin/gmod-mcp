// Issue #49: who counts as activity, and when a benchmark-mode server rests (src/activity.*).
#include <limits>
#include <thread>
#include <vector>

#include "activity.h"
#include "check.h"

using activity::Rest;

static void rest_decision() {
    auto d = activity::decide_rest;
    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    // AR-1: the limit itself, one side and the other.
    CHECK(d(true, false, 30, 29.99, false) == Rest::Keep);
    CHECK(d(true, false, 30, 30, false) == Rest::Sleep);
    CHECK(d(true, true, 30, 1e9, false) == Rest::Keep);   // already asleep: once
    CHECK(d(true, true, 30, 0, false) == Rest::Wake);
    // AR-2: a call or a job in progress keeps it awake and wakes it, however long ago the last activity was.
    CHECK(d(true, false, 30, 1e9, true) == Rest::Keep);
    CHECK(d(true, true, 30, 1e9, true) == Rest::Wake);
    // AR-3: benchmark mode not wanted: never touched.
    CHECK(d(false, false, 30, 1e9, false) == Rest::Keep);
    CHECK(d(false, true, 30, 0, true) == Rest::Keep);
    // AR-4: no limit: never sleeps, and a server asleep when the limit is removed wakes up.
    for (double never : {0.0, -1.0, nan, inf}) {
        CHECK(d(true, false, never, 1e9, false) == Rest::Keep);
        CHECK(d(true, true, never, 1e9, false) == Rest::Wake);
    }
    // AR-5: a clock that says nonsense is "just used".
    CHECK(d(true, false, 30, nan, false) == Rest::Keep);
    CHECK(d(true, false, 30, -5, false) == Rest::Keep);
}

static void rest_flag() {
    CHECK(activity::parse_rest_s("") == activity::kDefaultRestS);
    CHECK(activity::parse_rest_s("0") == 0);
    CHECK(activity::parse_rest_s("2.5") == 2.5);
    CHECK(activity::parse_rest_s("120") == 120);
    for (const char *bad : {"-3", "abc", "12abc", "nan", "inf", " "}) CHECK(activity::parse_rest_s(bad) == activity::kDefaultRestS);
}

static void who_counts() {
    CHECK(activity::tool_counts("lua_exec", false));
    CHECK(activity::tool_counts("lua_job_status", false));
    CHECK(activity::tool_counts("errors_since", false));
    CHECK(!activity::tool_counts("status", false));
    CHECK(!activity::tool_counts("instances_list", true));
    CHECK(!activity::tool_counts("anything", true));
}

static void calls() {
    activity::set_idle_for_tests(100);
    CHECK(activity::idle_s() >= 100 && activity::idle_s() < 101);
    CHECK(!activity::in_call());
    {
        activity::Call look(false);  // only looks: nothing changes
        CHECK(!activity::in_call() && activity::idle_s() >= 100);
    }
    CHECK(activity::idle_s() >= 100);
    {
        activity::Call a(true);
        CHECK(activity::in_call() && activity::idle_s() == 0);
        {
            activity::Call b(true);
        }
        CHECK(activity::in_call() && activity::idle_s() == 0);  // the other one is still running
        activity::set_idle_for_tests(100);                      // a call longer than the limit
        CHECK(activity::idle_s() == 0);
    }
    CHECK(!activity::in_call());
    CHECK(activity::idle_s() < 1);  // counted from the END of the call
    activity::set_idle_for_tests(50);
    activity::touch();
    CHECK(activity::idle_s() < 1);
    // Many threads at once: the count comes back to zero.
    std::vector<std::thread> th;
    for (int i = 0; i < 16; ++i)
        th.emplace_back([] {
            for (int k = 0; k < 500; ++k) activity::Call c(k % 2 == 0);
        });
    for (auto &t : th) t.join();
    CHECK(!activity::in_call());
}

// The shortest rest delay: under 1 s the server could rest while the speed check of benchmark mode still counts its 66 frames.
static void rest_floor() {
    CHECK(activity::floor_rest_s(0.05) == 1.0);
    CHECK(activity::floor_rest_s(1.0) == 1.0);
    CHECK(activity::floor_rest_s(30.0) == 30.0);
    CHECK(activity::floor_rest_s(0) == 0);  // never rests, still
    CHECK(activity::floor_rest_s(-1) == 0);
}

void test_activity() {
    rest_floor();
    rest_decision();
    rest_flag();
    who_counts();
    calls();
}
