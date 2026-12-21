// FP7137 workaround (launch / map_load lock): pure decisions, expiry of stale entries, and the shared lock itself.
// Removed with the workaround, see docs/FP7137.md.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "bridge/fp7137.h"
#include "loadflag.h"
#include "platform/platform.h"

using namespace fp7137;
using json = nlohmann::json;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static void put_env(const char *k, const char *v) {
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1);
    else unsetenv(k);
#endif
}
static double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }
static void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
static int64_t wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

static Entry entry(char kind, uint32_t pid, int64_t until, const char *tag = "t") {
    Entry e;
    e.kind = kind;
    e.pid = pid;
    e.stamp = 0;
    e.until_ms = until;
    e.tag = tag;
    return e;
}
static std::string state_file(const std::string &dir) {
    std::string s;
    plat::read_file(dir + "/fp7137.state", s);
    return s;
}

static void test_pure() {
    // Round trip, and damaged lines are ignored.
    State s;
    s.last_start_ms = 1234;
    s.entries.push_back(entry('M', 42, 9999, "map:gm_construct"));
    s.entries.push_back(entry('L', 43, 8888, "launch"));
    State r = parse_state(serialize_state(s));
    CHECK(r.last_start_ms == 1234 && r.entries.size() == 2);
    CHECK(r.entries[0].kind == 'M' && r.entries[0].pid == 42 && r.entries[0].until_ms == 9999 && r.entries[0].tag == "map:gm_construct");
    State bad = parse_state("garbage\nE X 1 0 5 t\nE M 0 0 5 t\nE M 7 0 5\nS -4\nE M 9 0 77 ok\n\x01\x02\n");
    CHECK(bad.entries.size() == 1 && bad.entries[0].pid == 9 && bad.last_start_ms == 0);
    CHECK(parse_state("").entries.empty());
    Entry spaced = entry('M', 5, 10, "a b\tc");
    State sp;
    sp.entries.push_back(spaced);
    CHECK(parse_state(serialize_state(sp)).entries.size() == 1);  // a tag with spaces never breaks a line

    // Expiry: an entry past its deadline, or whose owner is gone, no longer counts; a live one stays.
    State p;
    p.entries = {entry('M', 1, 5000), entry('M', 2, 20000), entry('L', 3, 20000)};
    bool dropped = prune(p, 10000, [](const Entry &e) { return e.pid != 3; });
    CHECK(dropped && p.entries.size() == 1 && p.entries[0].pid == 2);
    CHECK(!prune(p, 10000, [](const Entry &) { return true; }));
    CHECK(p.entries.size() == 1);
    State edge;
    edge.entries = {entry('M', 1, 10000)};
    prune(edge, 10000, [](const Entry &) { return true; });
    CHECK(edge.entries.empty());  // until is exclusive: expired exactly at its deadline

    // launch waits while any map loads, never because of another launch or the settle delay.
    State none;
    CHECK(!launch_verdict(none, 1000).wait);
    State maps;
    maps.entries = {entry('M', 1, 99999, "map:a"), entry('M', 2, 99999, "map:b")};
    Verdict v = launch_verdict(maps, 1000);
    CHECK(v.wait && v.code == "map_load_in_progress" && v.reason.find("map:a") != std::string::npos && v.reason.find("map:b") != std::string::npos);
    State launches;
    launches.entries = {entry('L', 1, 99999)};
    launches.last_start_ms = 999;
    CHECK(!launch_verdict(launches, 1000).wait);

    // map_load waits while a launch runs and until settle after the last start; one other map load does not block it. Issue #7
    // follow-up: at most kMaxParallelMaps loads run at once across every bridge, so a third waits (the live M entries are counted).
    CHECK(!map_load_verdict(none, 1000, 15000).wait);
    State one_map;
    one_map.entries = {entry('M', 1, 99999, "map:a")};
    CHECK(!map_load_verdict(one_map, 1000, 15000).wait);
    Verdict full = map_load_verdict(maps, 1000, 15000);  // two maps loading: the cap
    CHECK(full.wait && full.code == "map_load_in_progress" && full.ready_at_ms == 0 && full.reason.find("map:a") != std::string::npos &&
          full.reason.find("map:b") != std::string::npos && full.reason.find("2") != std::string::npos);
    State three;
    three.entries = {entry('M', 1, 99999, "map:a"), entry('M', 2, 99999, "map:b"), entry('M', 3, 99999, "map:c")};
    CHECK(map_load_verdict(three, 1000, 15000).wait);
    CHECK(map_load_verdict(maps, 1000, 15000, 1).wait && !map_load_verdict(one_map, 1000, 15000, 2).wait);  // the limit is a parameter
    Verdict l = map_load_verdict(launches, 1000, 15000);
    CHECK(l.wait && l.code == "launch_in_progress" && l.ready_at_ms == 0);
    State started;
    started.last_start_ms = 100000;
    Verdict w = map_load_verdict(started, 100000 + 4000, 15000);
    CHECK(w.wait && w.code == "launch_in_progress" && w.ready_at_ms == 115000);
    CHECK(map_load_verdict(started, 114999, 15000).wait);
    CHECK(!map_load_verdict(started, 115000, 15000).wait);  // exactly settle ms after: free
    CHECK(!map_load_verdict(started, 500000, 15000).wait);
    CHECK(!map_load_verdict(started, 100000, 0).wait);      // a zero delay never waits

    // A wait whose known end lies beyond the deadline is refused at once; an unknown end is waited for.
    CHECK(exceeds_deadline(w, 110000));
    CHECK(!exceeds_deadline(w, 115000));
    CHECK(!exceeds_deadline(l, 1));  // end unknown
    CHECK(!exceeds_deadline(Verdict(), 0));
}

static std::vector<fs::path> g_dirs;
static std::string fresh_dir() {
    fs::path d = fs::temp_directory_path() / ("gmcp-fp7137-" + std::to_string(plat::process_id()) + "-" + std::to_string(wall_ms()));
    fs::create_directories(d);
    g_dirs.push_back(d);
    set_dir(d.generic_string());
    return d.generic_string();
}

static void test_gate() {
    put_env("GMOD_MCP_FP7137_WORKAROUND", nullptr);
    put_env("GMOD_MCP_FP7137_SETTLE_MS", "700");
    std::string dir = fresh_dir();
    std::atomic<bool> no{false};
    CHECK(enabled() && settle_ms() == 700);

    // Free: no wait, the slot is registered with the owner, and released on destruction.
    {
        Gate g;
        g.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr);
        CHECK(g.ok() && g.waited_s() == 0);
        State s = parse_state(state_file(dir));
        CHECK(s.entries.size() == 1 && s.entries[0].kind == 'M' && s.entries[0].pid == plat::process_id());
    }
    CHECK(parse_state(state_file(dir)).entries.empty());

    // Two map loads do not wait for each other; a third waits for one of them to end (the global cap, issue #7 follow-up), and says
    // so; once the budget runs out it fails with map_load_in_progress; the kill switch lifts the cap.
    {
        Gate a, b;
        a.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr);
        auto t0 = Clock::now();
        b.enter(Kind::MapLoad, "map:b", 5, 30, &no, nullptr);
        CHECK(b.ok() && since(t0) < 0.3 && b.waited_s() == 0);
        Gate c;
        c.enter(Kind::MapLoad, "map:c", 0.5, 30, &no, nullptr);
        CHECK(!c.ok() && c.code() == "map_load_in_progress" && c.reason().find("map:a") != std::string::npos);
        std::thread rel([&] { sleep_ms(400); a.release(); });
        Gate d;
        d.enter(Kind::MapLoad, "map:d", 5, 30, &no, nullptr);
        rel.join();
        CHECK(d.ok() && d.waited_s() >= 0.3 && d.waited_s() < 3);
        put_env("GMOD_MCP_FP7137_WORKAROUND", "0");
        Gate e1, e2, e3;
        e1.enter(Kind::MapLoad, "map:e1", 1, 30, &no, nullptr);
        e2.enter(Kind::MapLoad, "map:e2", 1, 30, &no, nullptr);
        e3.enter(Kind::MapLoad, "map:e3", 1, 30, &no, nullptr);
        CHECK(e3.ok() && e3.waited_s() == 0);  // workaround off: nothing is registered, nothing waits
        put_env("GMOD_MCP_FP7137_WORKAROUND", nullptr);
    }

    // A launch waits for a running map load (and says why, through the notify callback too).
    {
        Gate map;
        map.enter(Kind::MapLoad, "map:slow", 5, 30, &no, nullptr);
        std::thread rel([&] { sleep_ms(500); map.release(); });
        Gate l;
        int notes = 0;
        std::string last;
        l.enter(Kind::Launch, "launch", 5, 30, &no, [&](double, const std::string &r) { ++notes; last = r; });
        rel.join();
        CHECK(l.ok() && l.waited_s() >= 0.4 && l.waited_s() < 3 && notes >= 1 && last.find("map:slow") != std::string::npos);
        CHECK(l.reason().find("map:slow") != std::string::npos);
    }

    // A map load waits for a running launch.
    {
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        std::thread rel([&] { sleep_ms(400); l.release(); });
        Gate m;
        m.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr);
        rel.join();
        CHECK(m.ok() && m.waited_s() >= 0.3 && m.reason().find("launch") != std::string::npos);
    }

    // A wait that cannot end within the budget fails cleanly, nothing is registered.
    {
        Gate map;
        map.enter(Kind::MapLoad, "map:slow", 5, 30, &no, nullptr);
        Gate l;
        auto t0 = Clock::now();
        l.enter(Kind::Launch, "launch", 0.5, 30, &no, nullptr);
        double took = since(t0);
        CHECK(!l.ok() && !l.aborted() && l.code() == "map_load_in_progress" && took >= 0.4 && took < 2);
        json r = l.error_result();
        CHECK(r["isError"] == true && r["structuredContent"]["error"]["code"] == "map_load_in_progress" && r["structuredContent"]["waited_s"].get<double>() >= 0.4);
        CHECK(r["content"][0]["text"].get<std::string>().find("map_load_in_progress") != std::string::npos);
        CHECK(parse_state(state_file(dir)).entries.size() == 1);  // only the map load's own entry
    }

    // After a game start, a map load waits for the settle delay; when the delay exceeds the budget it fails at once.
    {
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        l.note_started();
        l.release();
        Gate quick;
        auto t0 = Clock::now();
        quick.enter(Kind::MapLoad, "map:a", 0.2, 30, &no, nullptr);
        CHECK(!quick.ok() && quick.code() == "launch_in_progress" && since(t0) < 0.15);  // known end beyond the budget: no polling
        Gate m;
        m.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr);
        CHECK(m.ok() && m.waited_s() >= 0.4 && m.waited_s() < 2);
        Gate after;
        auto t1 = Clock::now();
        after.enter(Kind::MapLoad, "map:b", 5, 30, &no, nullptr);
        CHECK(after.ok() && since(t1) < 0.3);  // the delay has elapsed
    }

    // Cancelled while waiting.
    {
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        std::atomic<bool> cancel{false};
        std::thread c([&] { sleep_ms(300); cancel = true; });
        Gate m;
        m.enter(Kind::MapLoad, "map:a", 5, 30, &cancel, nullptr);
        c.join();
        CHECK(!m.ok() && m.aborted() && m.waited_s() >= 0.25 && m.waited_s() < 2);
    }

    // The slot is released by a background poll when the task ends, and at its expiry at the latest.
    {
        std::atomic<bool> running{true};
        {
            Gate m;
            m.enter(Kind::MapLoad, "map:task", 5, 30, &no, nullptr);
            m.release_when_done([&] { return running.load(); });
        }  // the gate object is gone, the slot stays
        CHECK(parse_state(state_file(dir)).entries.size() == 1);
        Gate blocked;
        blocked.enter(Kind::Launch, "launch", 0.3, 30, &no, nullptr);
        CHECK(!blocked.ok());
        running = false;
        Gate freed;
        auto t0 = Clock::now();
        freed.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        CHECK(freed.ok() && since(t0) < 3);
    }
    {
        Gate m;
        auto t0 = Clock::now();  // the wait of the second gate is shorter than 0.4 s when this thread is held up between the two calls
        m.enter(Kind::MapLoad, "map:short", 5, 0.4, &no, nullptr);  // held 0.4 s if nobody releases it
        m.release_when_done([] { return true; });
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        CHECK(l.ok() && since(t0) >= 0.4 && l.waited_s() < 3);
    }
    sleep_ms(1500);  // let the detached pollers finish before the folder goes
}

static void test_stale_and_switch() {
    put_env("GMOD_MCP_FP7137_SETTLE_MS", "700");
    std::string dir = fresh_dir();
    std::atomic<bool> no{false};

    // A bridge that died while its map load ran: a pid that does not exist, a far-away expiry. No deadlock.
    State s;
    s.entries.push_back(entry('M', 0x7ffffff0u, wall_ms() + 3600 * 1000, "map:ghost"));
    s.entries.push_back(entry('L', 0x7fffffe0u, wall_ms() + 3600 * 1000, "launch"));
    plat::write_file(dir + "/fp7137.state", serialize_state(s));
    {
        Gate l;
        auto t0 = Clock::now();
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        CHECK(l.ok() && l.waited_s() == 0 && since(t0) < 0.5);
    }
    {
        Gate m;
        m.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr);
        CHECK(m.ok() && m.waited_s() == 0);
        CHECK(state_file(dir).find("ghost") == std::string::npos);  // the dead owner's entries were removed
    }

    // An entry of a live process (this one) that is past its expiry does not count either.
    State e;
    e.entries.push_back(entry('M', plat::process_id(), wall_ms() - 1000, "map:expired"));
    plat::write_file(dir + "/fp7137.state", serialize_state(e));
    {
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        CHECK(l.ok() && l.waited_s() == 0);
    }

    // A corrupt state file is an empty state.
    plat::write_file(dir + "/fp7137.state", "\x01\x02 not a state \xff\n");
    {
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        CHECK(l.ok());
    }

    // Kill switch: nothing waits, nothing is written, nothing is released.
    State busy;
    busy.entries.push_back(entry('M', plat::process_id(), wall_ms() + 60000, "map:busy"));
    busy.last_start_ms = wall_ms();
    plat::write_file(dir + "/fp7137.state", serialize_state(busy));
    put_env("GMOD_MCP_FP7137_WORKAROUND", "0");
    CHECK(!enabled());
    {
        Gate l, m;
        auto t0 = Clock::now();
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        m.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr);
        l.note_started();
        CHECK(l.ok() && m.ok() && l.waited_s() == 0 && m.waited_s() == 0 && since(t0) < 0.3);
    }
    CHECK(parse_state(state_file(dir)).entries.size() == 1);  // the busy entry is untouched
    put_env("GMOD_MCP_FP7137_WORKAROUND", "1");
    CHECK(enabled());
    put_env("GMOD_MCP_FP7137_WORKAROUND", nullptr);
    CHECK(enabled());

    // annotate: the wait is reported in the structured result and in its text twin; no wait, no noise.
    plat::write_file(dir + "/fp7137.state", serialize_state(State()));  // the "busy" map load above still counts toward the cap of 2
    put_env("GMOD_MCP_FP7137_SETTLE_MS", "400");
    {
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr);
        l.note_started();
        l.release();
        Gate m;
        m.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr);
        json res{{"content", json::array({json{{"type", "text"}, {"text", "{}"}}})}, {"structuredContent", {{"map", "a"}}}, {"isError", false}};
        m.annotate(res);
        CHECK(res["structuredContent"]["waited_s"].get<double>() > 0.2 && res["structuredContent"]["waited_reason"].is_string() && res["structuredContent"]["map"] == "a");
        CHECK(json::parse(res["content"][0]["text"].get<std::string>()) == res["structuredContent"]);
        Gate free;
        json plain{{"content", json::array({json{{"type", "text"}, {"text", "{}"}}})}, {"structuredContent", {{"map", "a"}}}, {"isError", false}};
        json copy = plain;
        free.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr);
        free.annotate(plain);
        // Issue #41: nothing waited: the fields are still there (0 and null), in the text twin too, and nothing else changed.
        CHECK(plain["structuredContent"]["waited_s"] == 0 && plain["structuredContent"]["waited_reason"].is_null());
        CHECK(json::parse(plain["content"][0]["text"].get<std::string>()) == plain["structuredContent"]);
        plain["structuredContent"].erase("waited_s");
        plain["structuredContent"].erase("waited_reason");
        CHECK(plain["structuredContent"] == copy["structuredContent"]);
    }
    // Issue #41: timing. duration_s of a map_load answered by the game is the game's own time: with the wait it becomes the whole
    // call, and load_s keeps the game's part (a load_s the game gave is kept).
    {
        json r{{"structuredContent", {{"map", "a"}, {"duration_s", 4.0}}}};
        annotate_result(r, 2.5, "a launch is in progress", {}, true);
        CHECK(r["structuredContent"]["waited_s"] == 2.5 && r["structuredContent"]["waited_reason"] == "a launch is in progress");
        CHECK(r["structuredContent"]["duration_s"] == 6.5 && r["structuredContent"]["load_s"] == 4.0);
        json g{{"structuredContent", {{"duration_s", 5.0}, {"load_s", 3.0}}}};
        annotate_result(g, 0, "", {}, true);
        CHECK(g["structuredContent"]["duration_s"] == 5.0 && g["structuredContent"]["load_s"] == 3.0 &&
              g["structuredContent"]["waited_s"] == 0 && g["structuredContent"]["waited_reason"].is_null());
        json e{{"structuredContent", {{"error", {{"code", "not_found"}}}}}};  // an error has no duration: none is invented
        annotate_result(e, 1.0, "x", {}, true);
        CHECK(!e["structuredContent"].contains("duration_s") && !e["structuredContent"].contains("load_s") && e["structuredContent"]["waited_s"] == 1.0);
        json notres{{"content", json::array()}};  // no structuredContent: left alone
        json before = notres;
        annotate_result(notres, 1.0, "x", {}, true);
        CHECK(notres == before);
    }
}

static void test_stagger() {
    CHECK(parallel_limit(0, true) == 0 && parallel_limit(1, true) == 1 && parallel_limit(2, true) == 2);
    CHECK(parallel_limit(3, true) == 2 && parallel_limit(8, true) == 2);  // at most 2 maps at a time
    CHECK(parallel_limit(8, false) == 8 && parallel_limit(0, false) == 0);  // workaround off: all at once

    auto run = [](size_t n, std::vector<int> &seen, int &peak) {
        std::atomic<int> now{0}, mx{0};
        std::mutex mu;
        for_each_limited(n, [&](size_t i) {
            int c = ++now;
            int m = mx.load();
            while (c > m && !mx.compare_exchange_weak(m, c)) {}
            sleep_ms(80);
            --now;
            std::lock_guard<std::mutex> lk(mu);
            seen.push_back((int)i);
        });
        peak = mx.load();
    };
    put_env("GMOD_MCP_FP7137_WORKAROUND", nullptr);
    std::vector<int> seen;
    int peak = 0;
    run(7, seen, peak);
    std::sort(seen.begin(), seen.end());
    CHECK(peak == 2 && seen == (std::vector<int>{0, 1, 2, 3, 4, 5, 6}));  // every item once, 2 at a time
    seen.clear();
    run(1, seen, peak);
    CHECK(peak == 1 && seen == (std::vector<int>{0}));
    seen.clear();
    run(0, seen, peak);
    CHECK(peak == 0 && seen.empty());
    put_env("GMOD_MCP_FP7137_WORKAROUND", "0");
    seen.clear();
    run(5, seen, peak);
    CHECK(peak == 5 && seen.size() == 5);  // kill switch: all at once, as before
    put_env("GMOD_MCP_FP7137_WORKAROUND", nullptr);
}

// Issue #7: a map load the bridge does not see (console `map`, Lua, a script talking HTTP to the game) is known from the
// games' heartbeat (`loading`). The launch gate waits for it; `map_load` reports it.
static void test_unseen_loads() {
    // Issue #7: the pure verdict. Loads of other games the bridge did not register make a launch wait, with their ids.
    State none, maps;
    maps.entries = {entry('M', 1, 99999, "map:a")};
    CHECK(!launch_verdict(none, 1000, {}).wait);
    Verdict v = launch_verdict(none, 1000, {"inst-a", "inst-b"});
    CHECK(v.wait && v.code == "map_load_in_progress" && v.reason.find("map_load_outside_bridge") != std::string::npos &&
          v.reason.find("inst-a") != std::string::npos && v.reason.find("inst-b") != std::string::npos && v.ready_at_ms == 0);
    // A load the bridge registered keeps its own reason (the game reports it too, that is the same load).
    Verdict both = launch_verdict(maps, 1000, {"inst-a"});
    CHECK(both.wait && both.reason.find("map:a") != std::string::npos && both.reason.find("map_load_outside_bridge") == std::string::npos);
    // A map load never waits for another game's load (only launches matter), registered or not.
    CHECK(!map_load_verdict(none, 1000, 15000).wait);

    put_env("GMOD_MCP_FP7137_WORKAROUND", nullptr);
    put_env("GMOD_MCP_FP7137_SETTLE_MS", "700");
    fresh_dir();
    std::atomic<bool> no{false};
    // Issue #7: a launch waits while a game loads outside the bridge, polls the probe at a modest rate, goes ahead
    // when it is over, and reports waited_s / waited_reason.
    {
        std::atomic<int> calls{0};
        auto t0 = Clock::now();
        Gate l;
        l.enter(Kind::Launch, "launch", 10, 30, &no, nullptr, [&]() -> std::vector<std::string> {
            ++calls;
            return since(t0) < 1.2 ? std::vector<std::string>{"inst-a"} : std::vector<std::string>{};
        });
        CHECK(l.ok() && l.waited_s() >= 1.1 && l.waited_s() < 4);
        CHECK(l.reason().find("map_load_outside_bridge") != std::string::npos);
        CHECK(calls >= 2 && calls <= 8);  // not once per 100 ms poll of the file
        json res{{"content", json::array({json{{"type", "text"}, {"text", "{}"}}})}, {"structuredContent", json::object()}};
        l.annotate(res);
        CHECK(res["structuredContent"]["waited_s"].get<double>() >= 1.1 &&
              res["structuredContent"]["waited_reason"].get<std::string>().find("map_load_outside_bridge") != std::string::npos);
    }
    // Issue #7: a load that outlasts the call's timeout fails cleanly with map_load_in_progress; nothing is registered.
    {
        Gate l;
        auto t0 = Clock::now();
        l.enter(Kind::Launch, "launch", 0.8, 30, &no, nullptr, []() -> std::vector<std::string> { return {"inst-a"}; });
        double took = since(t0);
        CHECK(!l.ok() && !l.aborted() && l.code() == "map_load_in_progress" && took >= 0.7 && took < 3);
        json r = l.error_result();
        CHECK(r["structuredContent"]["error"]["code"] == "map_load_in_progress" &&
              r["structuredContent"]["waited_reason"].get<std::string>().find("map_load_outside_bridge") != std::string::npos);
    }
    // Issue #7: cancelled while waiting for an unseen load.
    {
        std::atomic<bool> cancel{false};
        std::thread c([&] { sleep_ms(300); cancel = true; });
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &cancel, nullptr, []() -> std::vector<std::string> { return {"inst-a"}; });
        c.join();
        CHECK(!l.ok() && l.aborted());
    }
    // Issue #7: a map_load goes ahead at once, and lists the other games that were loading.
    {
        auto t0 = Clock::now();
        Gate m;
        m.enter(Kind::MapLoad, "map:a", 5, 30, &no, nullptr, []() -> std::vector<std::string> { return {"inst-a"}; });
        CHECK(m.ok() && since(t0) < 0.5 && m.waited_s() == 0 && m.other_loads().size() == 1 && m.other_loads()[0] == "inst-a");
        json res{{"content", json::array({json{{"type", "text"}, {"text", "{}"}}})}, {"structuredContent", json::object()}};
        m.annotate(res);
        CHECK(res["structuredContent"]["other_games_loading"].size() == 1 && res["structuredContent"]["other_games_loading"][0] == "inst-a");
        CHECK(json::parse(res["content"][0]["text"].get<std::string>()).contains("other_games_loading"));
        json clean{{"structuredContent", json::object()}};
        Gate m2;
        m2.enter(Kind::MapLoad, "map:b", 5, 30, &no, nullptr, []() -> std::vector<std::string> { return {}; });
        m2.annotate(clean);
        CHECK(!clean["structuredContent"].contains("other_games_loading"));
    }
    // Issue #7: kill switch: the probe is never called, no wait, nothing reported.
    {
        put_env("GMOD_MCP_FP7137_WORKAROUND", "0");
        std::atomic<int> calls{0};
        Gate l;
        l.enter(Kind::Launch, "launch", 5, 30, &no, nullptr, [&]() -> std::vector<std::string> { ++calls; return {"inst-a"}; });
        CHECK(l.ok() && l.waited_s() == 0 && calls == 0);
        put_env("GMOD_MCP_FP7137_WORKAROUND", nullptr);
    }
}

// Issue #7: the module's `loading` flag (sent with every heartbeat): on from the start of a load, whatever started it,
// until it ends; never stuck for ever.
static void test_loadflag() {
    using loadflag::Tracker;
    Tracker t;
    CHECK(!t.active(0) && t.since_s(0) == 0);
    CHECK(t.set(Tracker::Server, true, 10));           // the flag changed
    CHECK(t.active(11) && t.since_s(15) == 5);
    CHECK(!t.set(Tracker::Menu, true, 12));            // already on: no change
    CHECK(!t.set(Tracker::Server, false, 13));         // the menu still says loading
    CHECK(t.active(14));
    CHECK(t.set(Tracker::Menu, false, 15) && !t.active(15));
    // A new load starting while the flag is on restarts its clock; a plain poll does not.
    CHECK(t.set(Tracker::Server, true, 100));
    CHECK(!t.set(Tracker::Server, true, 200));         // a poll saying "still on" does not restart it
    CHECK(!t.active(100 + loadflag::kMaxLoadS + 1));   // ... so a stuck source expires
    CHECK(t.set(Tracker::Server, true, 500, true));
    CHECK(t.active(501));                              // restart (a new state opened) re-arms it
    CHECK(!t.active(500 + loadflag::kMaxLoadS + 1));
    // Expiry of one source does not hide another that is still fresh.
    Tracker u;
    u.set(Tracker::Server, true, 0);
    u.set(Tracker::Menu, true, 200);
    CHECK(u.active(350) && u.since_s(350) == 150 && !u.set(Tracker::Server, false, 350));
    CHECK(u.since_s(350) == 150);
    // Ending an expired source is not a change.
    Tracker w;
    w.set(Tracker::Menu, true, 0);
    CHECK(!w.active(1000) && !w.set(Tracker::Menu, false, 1000));

    // Issue #8 (chaos test B2): `map x` then `disconnect` 0.2 s later. The server state opened (source on) and closed within
    // two pump runs, so the pump never saw it present nor absent: nothing ever switched the source off, and instances_list said
    // `loading: true` for minutes (every launch then failed with map_load_in_progress) while status said false.
    // (a) A server state that is gone ends the load, after a short grace (a state seen absent for a frame is not a verdict).
    Tracker g;
    g.set(Tracker::Menu, false, 0);                    // the menu polls "not loading"
    CHECK(g.set(Tracker::Server, true, 10));
    CHECK(!g.note_server_state(true, 10.5) && g.active(10.6));   // the state exists: still loading
    CHECK(!g.note_server_state(false, 11.0));          // gone for the first time: within the grace
    CHECK(g.active(11.2));
    CHECK(g.note_server_state(false, 11.0 + loadflag::kStateGoneGraceS + 0.1) && !g.active(12.2));   // gone for good: the load is over
    // A state that comes back within the grace keeps the load.
    Tracker g2;
    g2.set(Tracker::Server, true, 10);
    g2.note_server_state(false, 11.0);
    g2.note_server_state(true, 11.5);
    CHECK(!g2.note_server_state(false, 12.0) && !g2.note_server_state(false, 12.9) && g2.active(12.9));  // the clock restarted at 12.0
    CHECK(g2.note_server_state(false, 12.0 + loadflag::kStateGoneGraceS + 0.1));
    // The menu loading screen still counts when no server state exists yet.
    Tracker g3;
    g3.set(Tracker::Menu, true, 0);
    g3.note_server_state(false, 1.0);
    g3.note_server_state(false, 5.0);
    CHECK(g3.active(5.0));
    // (b) The server source alone (the menu says "not loading": the loading screen is down) is bounded well under the 300 s cap.
    // The pump polls the menu every few frames: `poll` feeds those polls (a blocked main thread feeds none).
    auto poll = [](Tracker &t, double from, double to) {
        for (double x = from; x <= to; x += 0.5) t.set(Tracker::Menu, false, x);
    };
    Tracker b;
    b.set(Tracker::Menu, false, 0);
    CHECK(b.set(Tracker::Server, true, 100));
    poll(b, 100.5, 100 + loadflag::kServerOnlyMaxS - 1);
    CHECK(b.active(100 + loadflag::kServerOnlyMaxS - 1));
    poll(b, 100 + loadflag::kServerOnlyMaxS - 0.5, 100 + loadflag::kServerOnlyMaxS + 1);
    CHECK(!b.active(100 + loadflag::kServerOnlyMaxS + 1) && loadflag::kServerOnlyMaxS < loadflag::kMaxLoadS);
    // A blocked main thread (a big map loading for minutes) polls nothing: the load is not cut meanwhile.
    Tracker blocked;
    blocked.set(Tracker::Menu, false, 0);
    blocked.set(Tracker::Server, true, 100);
    blocked.set(Tracker::Menu, false, 100.5);
    CHECK(blocked.active(100 + 200));
    // The loading screen going down starts the clock: a long load (screen up for 120 s) is not cut, the 30 s run after it.
    Tracker b2;
    b2.set(Tracker::Server, true, 0);
    b2.set(Tracker::Menu, true, 1);
    CHECK(b2.active(121));
    poll(b2, 121, 121 + loadflag::kServerOnlyMaxS - 1);
    CHECK(b2.active(121 + loadflag::kServerOnlyMaxS - 1));
    poll(b2, 121 + loadflag::kServerOnlyMaxS - 0.5, 121 + loadflag::kServerOnlyMaxS + 1);
    CHECK(!b2.active(121 + loadflag::kServerOnlyMaxS + 1));
    // A new server state (restart) re-arms it, with the menu still polled "not loading" at that moment.
    b2.set(Tracker::Server, true, 500, true);
    CHECK(b2.active(501));
    poll(b2, 500.5, 500 + loadflag::kServerOnlyMaxS + 1);
    CHECK(!b2.active(500 + loadflag::kServerOnlyMaxS + 1));
    // srcds has no menu to poll: only the 300 s cap applies.
    Tracker d;
    d.set(Tracker::Server, true, 0);
    CHECK(d.active(250) && !d.active(loadflag::kMaxLoadS + 1));

    // Issue #8 (live check I-C1, still red after the server-source fix): `map gm_flatgrass` then `disconnect` 0.2-1 s later left the
    // engine's IsInLoading() true for ever with nothing behind it (no server or client realm, not in a game, no load progress): the
    // Menu source then held the flag for kMaxLoadS (300 s), instances_list/status said `loading` and instances_launch failed with
    // map_load_in_progress for minutes. A loading screen with nothing behind it for kMenuStuckS no longer counts; status says so.
    // `pump` plays the pump: every 0.25 s it polls the menu (loading, with `engaged` = a realm exists or the game is connected).
    auto pump = [](Tracker &t, double from, double to, bool loading, bool engaged) {
        for (double x = from; x <= to + 1e-9; x += 0.25) {
            t.set(Tracker::Menu, loading, x);
            t.note_menu_context(engaged, x);
        }
    };
    Tracker s;
    s.set(Tracker::Menu, false, 9.9);
    CHECK(s.set(Tracker::Server, true, 10, true));     // the server state opened (map)...
    pump(s, 10.0, 10.2, true, true);                   // ... the loading screen is up and a realm exists for a moment
    pump(s, 10.25, 10.5, true, false);                 // `disconnect`: the realm is gone, the engine keeps saying "loading"
    s.note_server_state(false, 10.5);
    s.note_server_state(false, 11.7);                  // the server source ends (issue #8, first part)
    pump(s, 10.75, 10 + loadflag::kMenuStuckS - 1, true, false);
    CHECK(s.active(10 + loadflag::kMenuStuckS - 1) && !s.menu_stuck(10 + loadflag::kMenuStuckS - 1));   // still within the bound
    pump(s, 10 + loadflag::kMenuStuckS - 0.75, 10 + loadflag::kMenuStuckS + 1, true, false);
    CHECK(!s.active(10 + loadflag::kMenuStuckS + 1));  // the stuck loading screen no longer counts (not kMaxLoadS later)
    CHECK(s.menu_stuck(10 + loadflag::kMenuStuckS + 1) && loadflag::kMenuStuckS < loadflag::kServerOnlyMaxS);
    pump(s, 10 + loadflag::kMenuStuckS + 1.25, 100, true, false);
    CHECK(!s.active(100) && s.menu_stuck(100));        // it stays that way while nothing happens
    // A real load clears it at once: a new server state (map_load) is engagement, the loading screen counts again, and it ends normally.
    CHECK(s.set(Tracker::Server, true, 101, true) && s.active(101) && !s.menu_stuck(101));
    pump(s, 101.0, 130, true, true);                   // 30 s of a long load with the realm there: counted
    CHECK(s.active(130) && !s.menu_stuck(130));
    pump(s, 130.25, 131, false, true);                 // the loading screen goes down
    CHECK(!s.menu_stuck(131));
    s.set(Tracker::Server, false, 131);
    CHECK(!s.active(131));
    // A big map: the loading screen up for 60 s with the server realm present all along is never cut (and never reported stuck).
    Tracker big;
    big.set(Tracker::Menu, false, 0);
    big.set(Tracker::Server, true, 0, true);
    pump(big, 0, 60, true, true);
    CHECK(big.active(60) && !big.menu_stuck(60));
    // Engagement later in the same load (the realm shows up after a long BSP read, the engine polled meanwhile) resets the bound.
    Tracker late;
    late.set(Tracker::Menu, false, 0);
    pump(late, 0, 10, true, false);                    // the loading screen is up, nothing behind it yet: within the bound
    CHECK(late.active(10) && !late.menu_stuck(10));
    pump(late, 10.25, 11, true, true);                 // the realm appears: engagement, the clock restarts
    pump(late, 11.25, 11 + loadflag::kMenuStuckS - 1, true, false);
    CHECK(late.active(11 + loadflag::kMenuStuckS - 1));
    // A blocked main thread (a big map reading its BSP for a minute) feeds no polls: that silence is not "nothing happening".
    Tracker blk;
    blk.set(Tracker::Menu, false, 0);
    pump(blk, 0, 5, true, false);
    pump(blk, 65, 70, true, false);                    // 60 s with no poll at all
    CHECK(blk.active(70) && !blk.menu_stuck(70));
    pump(blk, 70.25, 5 + 60 + loadflag::kMenuStuckS + 1, true, false);
    CHECK(!blk.active(65 + loadflag::kMenuStuckS + 1) && blk.menu_stuck(65 + loadflag::kMenuStuckS + 1));
    // The flag changing because of the bound is reported (the pump then wakes the coordinator).
    Tracker chg;
    chg.set(Tracker::Menu, false, 0);
    bool changed = false;
    for (double x = 0; x <= loadflag::kMenuStuckS + 2; x += 0.25) {
        chg.set(Tracker::Menu, true, x);
        changed = chg.note_menu_context(false, x) || changed;
    }
    CHECK(changed);
    // The engine's own "not loading" clears the stuck state too.
    chg.set(Tracker::Menu, false, 20);
    chg.note_menu_context(false, 20);
    CHECK(!chg.menu_stuck(20));
    // The loading screen coming up again after that (a new load) starts a new bound.
    pump(chg, 20.25, 21, true, false);
    CHECK(chg.active(21) && !chg.menu_stuck(21));
}

// Live verification of 0.3.7: while a map_load that this module executes is in flight on a client whose engine state is stuck, `loading`
// said false for about 18 s (map_load first waits for the menu to be idle, up to 15 s, then 30 frames; the engine has not started the
// load yet, so neither the server nor the menu source is on). The Call source is on from the start of the tool to its end.
static void test_loadflag_call() {
    using loadflag::Tracker;
    Tracker c;
    CHECK(c.set(Tracker::Call, true, 0) && c.active(0));   // the flag changes at once: no menu poll, no server state needed
    CHECK(c.active(15) && c.since_s(15) == 15);
    CHECK(!c.set(Tracker::Call, true, 16));                // a repeat does not restart it
    CHECK(c.set(Tracker::Call, false, 20) && !c.active(20));
    // The engine's stuck loading screen: not a load, but a map_load in flight is, and it is not reported stuck meanwhile.
    auto pump = [](Tracker &t, double from, double to) {
        for (double x = from; x <= to; x += 0.25) {
            t.set(Tracker::Menu, true, x);
            t.note_menu_context(false, x);
        }
    };
    Tracker s;
    s.set(Tracker::Menu, false, 0);
    pump(s, 0.5, 20);
    CHECK(!s.active(20) && s.menu_stuck(20));              // stuck: loading false, loading_stuck true
    CHECK(s.set(Tracker::Call, true, 20));                 // map_load starts waiting for the menu
    CHECK(s.active(21) && !s.menu_stuck(21));              // loading true, and not "stuck" at the same time
    pump(s, 20.25, 38);                                    // the 18 s of the live report
    CHECK(s.active(38) && !s.menu_stuck(38));
    CHECK(s.set(Tracker::Call, false, 38));
    CHECK(!s.active(38) && s.menu_stuck(38));              // the call ended (failed, say): back to "stuck, not a load"
    // The engine starts the load meanwhile: the server source takes over, and the call ending does not end the load.
    Tracker w;
    w.set(Tracker::Menu, false, 0);
    w.set(Tracker::Call, true, 1);
    CHECK(!w.set(Tracker::Server, true, 20, true) && w.active(20));
    CHECK(!w.set(Tracker::Call, false, 21) && w.active(21));        // the load goes on (server source)
    CHECK(w.set(Tracker::Server, false, 22) && !w.active(22));
    // And the other way round: the server source ends first, the call is still in flight.
    Tracker v;
    v.set(Tracker::Menu, false, 0);
    v.set(Tracker::Call, true, 1);
    v.set(Tracker::Server, true, 20, true);
    CHECK(!v.set(Tracker::Server, false, 21) && v.active(21));      // the call is in flight: it ends the flag, not the server source
    // A call that never ends (a frozen game) stops counting after kMaxLoadS like the other sources.
    Tracker f;
    f.set(Tracker::Call, true, 0);
    CHECK(f.active(loadflag::kMaxLoadS) && !f.active(loadflag::kMaxLoadS + 1));
}

// Issue #47: a dedicated server has no GPU: neither its launch nor its map loads are under the lock. Clients stay under it.
static void test_srcds_exempt() {
    // Which instance a call targets: the named one (its `mode`, else the id's prefix), or the coordinator when none is named.
    json lst = {{"coordinator_id", "client-10"},
                {"instances", json::array({json{{"id", "client-10"}, {"mode", "client"}, {"loading", true}},
                                           json{{"id", "srcds-20"}, {"mode", "srcds"}, {"loading", true}},
                                           json{{"id", "srcds-21"}, {"loading", false}},  // no mode field: the id says it
                                           json{{"id", "client-11"}, {"mode", "client"}, {"loading", false}}})}};
    CHECK(!targets_srcds("client-10", lst));
    CHECK(targets_srcds("srcds-20", lst));
    CHECK(targets_srcds("srcds-21", lst));
    CHECK(targets_srcds("srcds-99", lst));          // not listed (just started): the id's prefix decides
    CHECK(!targets_srcds("client-99", lst));
    CHECK(!targets_srcds("", lst));                 // the coordinator is a client
    json srv_coord = lst;
    srv_coord["coordinator_id"] = "srcds-20";
    CHECK(targets_srcds("", srv_coord));            // the call goes to the coordinator itself: here a server
    CHECK(!targets_srcds("", json::object()));      // nothing known: gated as before
    CHECK(!targets_srcds("", json()));
    CHECK(!targets_srcds("client-10", json("garbage")));
    CHECK(targets_srcds("srcds-5", json("garbage")));

    // A launch waits for the loads of CLIENTS only: a server loading its map does not make a client start wait.
    std::vector<std::string> ids = loading_client_ids(lst, "");
    CHECK(ids.size() == 1 && ids[0] == "client-10");
    CHECK(loading_client_ids(lst, "client-10").empty());   // `except`: the target of a map_load
    CHECK(loading_client_ids(json::object(), "").empty());
    CHECK(loading_client_ids(json{{"instances", json::array({json{{"id", "srcds-1"}, {"loading", true}}})}}, "").empty());
    CHECK(loading_client_ids(json{{"instances", json::array({json{{"id", "client-1"}, {"loading", true}, {"state", "crashed"}}})}}, "").empty());
}

void test_fp7137() {
    test_srcds_exempt();  // Issue #47
    test_loadflag_call();
    test_pure();
    test_gate();
    test_stale_and_switch();
    test_stagger();
    test_unseen_loads();
    test_loadflag();
    put_env("GMOD_MCP_FP7137_SETTLE_MS", nullptr);
    for (const auto &d : g_dirs) {
        std::error_code ec;
        fs::remove_all(d, ec);
    }
}
