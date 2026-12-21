#include "activity.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>

namespace activity {

static int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static std::atomic<int> g_calls{0};
static std::atomic<int64_t> g_last_ms{now_ms()};

Call::Call(bool counts) : counts_(counts) {
    if (!counts_) return;
    touch();
    ++g_calls;
}

Call::~Call() {
    if (!counts_) return;
    touch();  // before the count drops: a reader never sees "no call" with the time of the call's start
    --g_calls;
}

bool tool_counts(const std::string &tool, bool local_only) { return !local_only && tool != "status"; }

void touch() { g_last_ms = now_ms(); }
bool in_call() { return g_calls.load() > 0; }

double idle_s() {
    if (in_call()) return 0;
    int64_t d = now_ms() - g_last_ms.load();
    return d > 0 ? (double)d / 1000.0 : 0;
}

void set_idle_for_tests(double s) { g_last_ms = now_ms() - (int64_t)(s * 1000.0); }

Rest decide_rest(bool on, bool asleep, double limit_s, double quiet_s, bool busy) {
    if (!on) return Rest::Keep;
    bool rest = std::isfinite(limit_s) && limit_s > 0 && !busy && quiet_s >= limit_s;  // false for a quiet_s that is not a number
    if (rest == asleep) return Rest::Keep;
    return rest ? Rest::Sleep : Rest::Wake;
}

double floor_rest_s(double s) { return s > 0 ? (s < 1.0 ? 1.0 : s) : 0; }

double parse_rest_s(const std::string &v) {
    if (v.empty()) return kDefaultRestS;
    char *end = nullptr;
    double d = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || *end != '\0' || !std::isfinite(d) || d < 0) return kDefaultRestS;
    return d;
}

}  // namespace activity
