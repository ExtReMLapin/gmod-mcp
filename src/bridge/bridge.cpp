// gmod-mcp-bridge: a stdio MCP server that relays every message to the gmod-mcp server running inside Garry's Mod
// (http://127.0.0.1:<port>/mcp). An MCP client starts the bridge itself, so it connects even while the game is closed:
// the bridge then answers from the last lists it saw (or a minimal one), tool calls say the game is not running, and as
// soon as the game answers again the bridge sends list_changed so the client fetches the live tools.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#else
#include <limits.h>
#include <fcntl.h>
#include <sys/file.h>
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>
#endif

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "argcheck.h"
#include "bridge_snapshot.h"
#include "call_shape.h"
#include "crashinfo.h"
#include "lowmem.h"
#include "modcheck.h"  // Issue #13
#include "module_sync.h"  // --update-modules
#include "gamedir.h"
#include "launch_opts.h"  // Issue #10
#include "early_lua.h"  // Issue #20
#include "fp7137.h"  // FP7137
#include "gmod_mcp_reply.h"
#include "mcp_protocol.h"
#include "next_call.h"
#include "platform/platform.h"
#include "lua_mount.h"
#include "srcds.h"  // Issue #47
#include "util.h"

using json = nlohmann::json;

namespace {

const char *kBridgeVersion = GMOD_MCP_VERSION;
const char *kModernVersion = mcpproto::kModern;
const char *kMetaVersion = mcpproto::kMetaProtocolVersion;
const char *kMetaCaps = mcpproto::kMetaClientCapabilities;
const char *kMetaServerInfo = mcpproto::kMetaServerInfo;
const char *kMetaSubscription = mcpproto::kMetaSubscriptionId;
const auto &kSupported = mcpproto::kLegacy;
namespace err = mcpproto::err;
const double kNoIdleLimit = 7 * 24 * 3600.0;

int g_port = 27080;
bool g_watch_parent = true;  // --no-parent-watch: for launchers that exit while the client keeps the pipes
std::string g_dir;  // <user config>/gmod-mcp

// --- Output: one JSON message per line on stdout ---
std::mutex g_out_mu;
// Issue #17: an MCP client drops the whole connection when one message passes 16 MB (the "wrote >16MB to stdout without a message
// boundary" guard), and the tools are gone for the rest of the session. No single message is written above this size: a tool result
// becomes a result_too_large error, any other answer a JSON-RPC error, a notification is dropped (and logged).
const size_t kMaxMessageBytes = 12u << 20;
void log(const std::string &s);
json too_big_replacement(const json &m, size_t size) {
    char mb[32];
    std::snprintf(mb, sizeof mb, "%.1f", (double)size / (1024.0 * 1024.0));  // one decimal: "12 MB over 12 MB" told nothing
    std::string why = std::string("the answer is ") + mb + " MB, over the " + std::to_string(kMaxMessageBytes >> 20) +
                      " MB one message may have (an MCP client drops the whole connection above 16 MB): ask for less, e.g. a smaller region, "
                      "fewer fields or a lower limit";
    if (!m.is_object() || !m.contains("id") || !(m.contains("result") || m.contains("error"))) return nullptr;
    const json &id = m["id"];
    if (m.contains("result") && m["result"].is_object() && m["result"].contains("content") && m["result"]["content"].is_array()) {
        json sc = {{"error", {{"code", "result_too_large"}, {"message", why}}}};
        json r = {{"content", json::array({json{{"type", "text"}, {"text", sc.dump()}}})}, {"structuredContent", sc}, {"isError", true}};
        if (m["result"].contains("resultType")) r["resultType"] = m["result"]["resultType"];
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", r}};
    }
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32603}, {"message", "result_too_large: " + why}}}};
}
void out(const json &m) {
    std::string s = m.dump(-1, ' ', false, json::error_handler_t::replace);
    if (s.size() > kMaxMessageBytes) {
        size_t big = s.size();
        json repl = too_big_replacement(m, big);
        if (repl.is_null()) {
            log("dropped a " + std::to_string(big >> 20) + " MB message (over " + std::to_string(kMaxMessageBytes >> 20) + " MB)");
            return;
        }
        log("replaced a " + std::to_string(big >> 20) + " MB answer by a result_too_large error");
        s = repl.dump(-1, ' ', false, json::error_handler_t::replace);
    }
    std::lock_guard<std::mutex> lk(g_out_mu);
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}
void log(const std::string &s) { std::fprintf(stderr, "gmod-mcp-bridge: %s\n", s.c_str()); }

json rpc_result(const json &id, json r) { return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(r)}}; }
json rpc_error(const json &id, int code, const std::string &msg) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", msg}}}};
}
json notification(const std::string &method) { return json{{"jsonrpc", "2.0"}, {"method", method}, {"params", json::object()}}; }

// --- Cache of the last answers from the game (instructions, lists), reused while it is closed ---
std::mutex g_cache_mu;
json g_cache = json::object();
std::string cache_path() { return g_dir + "/bridge-cache.json"; }
void cache_load() {
    std::string s;
    if (!plat::read_file(cache_path(), s)) return;
    try {
        json j = json::parse(s);
        if (j.is_object()) g_cache = j;
    } catch (...) {
    }
}
// Lock shared by every bridge of this user (one per client session) around the cache read-merge-write. The OS releases
// it when a bridge dies, so a crash never leaves a stale lock.
class CacheLock {
#ifdef _WIN32
    HANDLE h_ = INVALID_HANDLE_VALUE;

  public:
    CacheLock() {
        std::string p = g_dir + "/bridge-cache.lock";
        h_ = CreateFileA(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
        OVERLAPPED ov{};
        if (h_ != INVALID_HANDLE_VALUE && !LockFileEx(h_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &ov)) {
            CloseHandle(h_);
            h_ = INVALID_HANDLE_VALUE;
        }
    }
    ~CacheLock() {
        if (h_ == INVALID_HANDLE_VALUE) return;
        OVERLAPPED ov{};
        UnlockFileEx(h_, 0, 1, 0, &ov);
        CloseHandle(h_);
    }
#else
    int fd_ = -1;

  public:
    CacheLock() {
        fd_ = ::open((g_dir + "/bridge-cache.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ >= 0 && ::flock(fd_, LOCK_EX) != 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }
    ~CacheLock() {
        if (fd_ < 0) return;
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
    }
#endif
};

// Several bridges share the file: under the lock, each write merges into what is on disk and replaces the file in one
// rename, so a reader never sees a half-written file and no bridge loses another's entries.
void cache_put(const std::string &key, const json &v) {
    std::lock_guard<std::mutex> lk(g_cache_mu);
    if (g_cache.value(key, json()) == v) return;
    plat::make_dirs(g_dir);
    CacheLock file_lock;
    std::string s;
    if (plat::read_file(cache_path(), s)) {
        try {
            json disk = json::parse(s);
            if (disk.is_object()) g_cache = disk;
        } catch (...) {
        }
    }
    g_cache[key] = v;
    std::string tmp = cache_path() + "." + std::to_string(plat::process_id()) + ".tmp";
    if (!plat::write_file(tmp, g_cache.dump())) return;
    std::error_code ec;
    std::filesystem::rename(std::filesystem::u8path(tmp), std::filesystem::u8path(cache_path()), ec);
    if (ec) plat::remove_file(tmp);
}
json cache_get(const std::string &key) {
    std::lock_guard<std::mutex> lk(g_cache_mu);
    return g_cache.value(key, json());
}

// --update-modules: every folder a launch or --place showed to be a game or a server. A failed look never forgets one.
void remember_place(const std::string &root) {
    if (modsync::recognise(root).empty()) return;
    json list = cache_get("module_places");
    if (!list.is_array()) list = json::array();
    const std::string key = modsync::place_key(root);
    for (const auto &p : list)
        if (p.is_string() && modsync::place_key(p.get<std::string>()) == key) return;
    list.push_back(root);
    while (list.size() > 16) list.erase(list.begin());
    cache_put("module_places", list);
}

// --- Connection state ---
enum class Link { Unknown, Up, Down };
std::atomic<Link> g_link{Link::Unknown};
std::mutex g_why_mu;
std::string g_why;  // why the game is unreachable
std::atomic<bool> g_conflict{false};  // issue #5: the base port is held by a program that is not gmod-mcp (g_why says what answered)
std::atomic<int> g_found_port{0};     // issue #5: a gmod-mcp found on a later port while in conflict (0: none, or not looked for yet)
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_listed{false};      // the client has fetched at least one list
std::atomic<bool> g_served_offline{false};  // the bridge answered with an offline list or description
std::string g_legacy_version;           // version negotiated by initialize (legacy era)
std::mutex g_state_mu;

std::string why_down() {
    std::lock_guard<std::mutex> lk(g_why_mu);
    return g_why;
}

// The port_conflict error (issue #5): another program answers on the port, so the game is not "not running": it may be
// running fine, on another port.
std::string port_conflict_text() {
    std::string port = std::to_string(g_port);
    return "127.0.0.1:" + port + " is held by another program, not by gmod-mcp (" + why_down() + ")" +
           (g_found_port ? "; a gmod-mcp answers on 127.0.0.1:" + std::to_string(g_found_port) + ": set GMOD_MCP_PORT=" + std::to_string(g_found_port) : "") +
           ". Find it: Get-NetTCPConnection -LocalPort " + port + " (Windows PowerShell) or ss -ltnp 'sport = :" + port +
           "' (Linux). Free the port, or set the GMOD_MCP_PORT environment variable to the port the game took (its "
           "console line `[mcpagent] active: ... http://127.0.0.1:<port>/mcp` says which) and restart the MCP client. "
           "See the README section \"Configuration\" and the gmod-mcp skill section \"When it still does not answer\".";
}

// The code of the error answered when the game cannot be reached.
const char *unreachable_code() { return g_conflict ? "port_conflict" : "game_not_running"; }

// What the server instructions say first while the game cannot be reached.
std::string offline_prefix() {
    if (g_conflict) return "port_conflict: the game may be running, but this bridge cannot reach it. " + port_conflict_text() + "\n\n";
    return "The game is not running right now: start it with -mcp; the tools come back by themselves.\n\n";
}

std::string not_running_text() {
    if (g_conflict) return "port_conflict: " + port_conflict_text();
    return "Garry's Mod is not reachable on 127.0.0.1:" + std::to_string(g_port) + " (" + why_down() +
           "). Start the game with the -mcp launch option (the gmod-mcp skill knows how); the tools come back by "
           "themselves once it answers, no reconnection needed.";
}

// --- HTTP relay ---
// A request in flight: cancelling it closes its HTTP connection right away, even while the stream is silent.
struct Inflight {
    std::atomic<bool> cancelled{false};
    std::atomic<bool> process_ended{false};  // issue #8: the launched client this call waits on died: the connection was cut to answer at once
    bool legacy = true;  // a request of a pre-2026-07-28 era (cancellation is also forwarded as a notification)
    std::mutex mu;
    httplib::Client *cli = nullptr;
    void cancel() {
        cancelled = true;
        std::lock_guard<std::mutex> lk(mu);
        if (cli) cli->stop();
    }
    void abort_for_process_end() {
        process_ended = true;
        std::lock_guard<std::mutex> lk(mu);
        if (cli) cli->stop();
    }
};
std::mutex g_cancel_mu;
std::map<std::string, std::shared_ptr<Inflight>> g_cancel;

bool needs_encoding(const std::string &v) {
    for (unsigned char c : v)
        if (c < 0x20 || c > 0x7e) return true;
    // Leading/trailing spaces, and a plain value that looks like the sentinel itself, are encoded too (2026-07-28).
    return !v.empty() && (v.front() == ' ' || v.back() == ' ' || v.rfind("=?base64?", 0) == 0);
}
std::string header_value(const std::string &v) { return needs_encoding(v) ? "=?base64?" + util::base64_encode(v) + "?=" : v; }

// params as an object (absent or of another type: empty object).
json params_of(const json &msg) {
    auto it = msg.find("params");
    return it != msg.end() && it->is_object() ? *it : json::object();
}

bool is_modern(const json &msg) {
    const json &p = msg.value("params", json::object());
    return p.is_object() && p.contains("_meta") && p["_meta"].is_object() && p["_meta"].contains(kMetaVersion) &&
           p["_meta"][kMetaVersion].is_string();
}

const double kFreshLossS = 0.5;  // issue #6: a connection that breaks sooner than this, with no answer, is a dying listener

struct Relay {
    bool reached = false;  // false: game unreachable (why in g_why)
    bool refused = false;  // unreachable because the connection was never made (refused, or no answer to the connect): nothing was sent
    bool lost = false;     // issue #6: the connection was made, then broke before a complete answer: the game may have run the call
    bool lost_fresh = false;  // ... within kFreshLossS of the send and with nothing of an answer: the listener that accepted it was dying
    int status = 0;
    json response;         // final JSON-RPC response (null for notifications)
    bool aborted = false;  // issue #8: cut because the launched client the call waited on died (reached is true: the game itself is fine)
};

void set_down(const std::string &why) {
    {
        std::lock_guard<std::mutex> lk(g_why_mu);
        g_why = why;
    }
    g_conflict = false;
    g_found_port = 0;
    g_link = Link::Down;
}

// Issue #5: the port answers, but not as gmod-mcp. Looks at the next ports for a real gmod-mcp (the module takes the next
// free one when the base port is busy) so that the message can name it. Returns its port, or 0. Slow (a refused loopback
// connection can take 300 ms on Windows): runs on a background thread, see probe_next_ports.
int find_gmod_mcp_port(const std::string &token) {
    for (int p = g_port + 1; p <= g_port + 15 && p <= 65535; ++p) {
        httplib::Client c("127.0.0.1", p);
        c.set_connection_timeout(0, 300000);
        c.set_read_timeout(1, 0);
        c.set_write_timeout(1, 0);
        auto r = c.Post("/mcp", httplib::Headers{{"Authorization", "Bearer " + token}},
                        R"({"jsonrpc":"2.0","id":"gmod-mcp-bridge-port-probe","method":"ping"})", "application/json");
        if (r && gmcp::is_gmod_mcp_reply(r->has_header(gmcp::kSignatureHeader), r->body)) return p;
    }
    return 0;
}

// At most one probe at a time, at most every 10 s: the answer is read by the next error message.
void probe_next_ports(const std::string &token) {
    static std::atomic<bool> running{false};
    static std::atomic<long long> last_ms{-100000};
    long long now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - last_ms < 10000 || running.exchange(true)) return;
    last_ms = now;
    std::thread([token] {
        int p = find_gmod_mcp_port(token);
        if (g_conflict) g_found_port = p;
        running = false;
    }).detach();
}

void set_port_conflict(int status, const std::string &token) {
    int found = g_found_port;  // what the last probe found stays while the conflict lasts
    set_down("it answered HTTP " + std::to_string(status) + " without the gmod-mcp signature");
    g_found_port = found;
    g_conflict = true;
    probe_next_ports(token);
}

using NoteFn = std::function<void(const json &)>;

// Issue #35: names this bridge to the game (header X-Gmod-Mcp-Client). Several bridges (one per Claude session) talk to one
// game and JSON-RPC ids are only unique per client: the game keys the cancellation of a request by this tag and the id.
const std::string &client_tag() {
    static const std::string tag =
        "bridge-" + std::to_string(plat::process_id()) + "-" + std::to_string((long long)std::chrono::system_clock::now().time_since_epoch().count());
    return tag;
}

// Sends one message to the game. Notifications seen on an SSE response (progress...) go to on_note as they arrive;
// the final response is returned.
// How long this thread waits for a connection. Windows answers a refused loopback connection only after the whole timeout, so asking a
// port nobody listens on costs a second: a server launch, which does that before its first server runs, asks with QuickConnect.
thread_local int t_connect_ms = 1000;
struct QuickConnect {
    int saved = t_connect_ms;
    QuickConnect() { t_connect_ms = 150; }
    ~QuickConnect() { t_connect_ms = saved; }
};

Relay relay(const json &msg, double read_timeout_s, std::shared_ptr<Inflight> cancel = nullptr, NoteFn on_note = nullptr) {
    Relay r;
    std::string token;
    if (!plat::read_file(g_dir + "/token", token)) {
        set_down("no token yet: the game has never run with -mcp on this machine");
        return r;
    }
    while (!token.empty() && (token.back() == '\n' || token.back() == '\r' || token.back() == ' ')) token.pop_back();

    httplib::Headers h{{"Authorization", "Bearer " + token}, {"Accept", "application/json, text/event-stream"}, {"X-Gmod-Mcp-Client", client_tag()}};
    std::string method = msg.value("method", "");
    if (is_modern(msg)) {
        const json &p = msg["params"];
        h.emplace("MCP-Protocol-Version", p["_meta"][kMetaVersion].get<std::string>());
        if (!method.empty()) h.emplace("Mcp-Method", method);
        if (method == "tools/call" || method == "prompts/get") h.emplace("Mcp-Name", header_value(p.value("name", "")));
        if (method == "resources/read") h.emplace("Mcp-Name", header_value(p.value("uri", "")));
        if (method == "tools/call" && p.contains("arguments") && p["arguments"].is_object() && p["arguments"].contains("instance") &&
            p["arguments"]["instance"].is_string())
            h.emplace("Mcp-Param-Instance", header_value(p["arguments"]["instance"].get<std::string>()));
    } else {
        std::lock_guard<std::mutex> lk(g_state_mu);
        if (!g_legacy_version.empty() && method != "initialize") h.emplace("MCP-Protocol-Version", g_legacy_version);
    }

    httplib::Client cli("127.0.0.1", g_port);
    cli.set_connection_timeout(t_connect_ms / 1000, (t_connect_ms % 1000) * 1000);
    cli.set_read_timeout((time_t)read_timeout_s, 0);
    cli.set_write_timeout(10, 0);

    json id = msg.value("id", json());
    std::string body, pending;
    bool sse = false, decided = false;
    auto on_event = [&](const std::string &data) {
        json m;
        try {
            m = json::parse(data);
        } catch (...) {
            return;
        }
        if (!m.contains("method") && m.contains("id") && m["id"] == id) r.response = std::move(m);
        else if (on_note) on_note(m);
    };
    auto receiver = [&](const char *data, size_t n) {
        if (cancel && cancel->cancelled) return false;
        if (!decided) {
            size_t i = 0;
            while (i < n && std::isspace((unsigned char)data[i])) ++i;
            if (i == n) return true;
            sse = data[i] != '{';
            decided = true;
        }
        if (!sse) {
            body.append(data, n);
            return true;
        }
        pending.append(data, n);
        size_t pos;
        // SSE: events are separated by a blank line; only the data lines matter here.
        while ((pos = pending.find("\n\n")) != std::string::npos || (pos = pending.find("\r\n\r\n")) != std::string::npos) {
            bool crlf = pending.compare(pos, 4, "\r\n\r\n") == 0;
            std::string ev = pending.substr(0, pos);
            pending.erase(0, pos + (crlf ? 4 : 2));
            std::string data_lines;
            size_t start = 0;
            while (start <= ev.size()) {
                size_t end = ev.find('\n', start);
                if (end == std::string::npos) end = ev.size();
                std::string line = ev.substr(start, end - start);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("data:", 0) == 0) {
                    std::string d = line.substr(5);
                    if (!d.empty() && d[0] == ' ') d.erase(0, 1);
                    if (!data_lines.empty()) data_lines += '\n';
                    data_lines += d;
                }
                start = end + 1;
            }
            if (!data_lines.empty()) on_event(data_lines);
        }
        return true;
    };
    std::string payload = msg.dump(-1, ' ', false, json::error_handler_t::replace);
    const auto t_sent = std::chrono::steady_clock::now();
    if (cancel) {
        std::lock_guard<std::mutex> lk(cancel->mu);
        if (cancel->cancelled) {
            r.reached = true;
            return r;
        }
        if (cancel->process_ended) {
            r.reached = true;
            r.aborted = true;
            return r;
        }
        cancel->cli = &cli;
    }
    // A refused connection right after the game answered is retried briefly (a burst of calls, a busy accept queue);
    // a closed game still fails within half a second.
    bool was_up = g_link == Link::Up;
    auto res = cli.Post("/mcp", h, payload, "application/json", receiver);
    for (int delay_ms : {100, 300}) {
        if (res || !was_up || res.error() != httplib::Error::Connection || decided || (cancel && (cancel->cancelled || cancel->process_ended))) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        res = cli.Post("/mcp", h, payload, "application/json", receiver);
    }
    if (cancel) {
        std::lock_guard<std::mutex> lk(cancel->mu);
        cancel->cli = nullptr;
    }
    if (!res) {
        if (cancel && cancel->cancelled) {
            r.reached = true;  // we closed it ourselves
            return r;
        }
        if (cancel && cancel->process_ended) {  // issue #8: we cut it because the client it waited on died
            r.reached = true;
            r.aborted = true;
            return r;
        }
        auto e = res.error();
        r.refused = e == httplib::Error::Connection || e == httplib::Error::ConnectionTimeout;
        r.lost = e == httplib::Error::Read || e == httplib::Error::Write;  // issue #6
        // Issue #6 (BUG-2): a coordinator that was just killed still accepts a connection for a moment, then drops it. When that
        // happens at once and nothing came back, the call never ran: it counts as a refused connection (ridden out).
        r.lost_fresh = r.lost && !decided && std::chrono::duration<double>(std::chrono::steady_clock::now() - t_sent).count() < kFreshLossS;
        if (e == httplib::Error::Connection || e == httplib::Error::ConnectionTimeout)
            set_down("nothing listening: the game is closed or was started without -mcp");
        else
            set_down("connection error: " + httplib::to_string(e));
        return r;
    }
    r.reached = true;
    r.status = res->status;
    // Issue #5: who answered? gmod-mcp signs its answers (older modules: JSON body). Anything else is a foreign program.
    const bool ours = gmcp::is_gmod_mcp_reply(res->has_header(gmcp::kSignatureHeader), body);
    const bool stream = res->get_header_value("Content-Type").find("text/event-stream") != std::string::npos;
    if (!ours && !stream && (res->status >= 400 || !body.empty())) {
        r.reached = false;
        set_port_conflict(res->status, token);
        return r;
    }
    if (res->status == 401) {
        r.reached = false;
        set_down("the game rejected the token in " + g_dir + "/token");
        return r;
    }
    g_link = Link::Up;
    g_conflict = false;
    g_found_port = 0;
    if (!sse && !body.empty()) {
        try {
            json m = json::parse(body);
            if (m.is_object()) r.response = std::move(m);
        } catch (...) {
        }
    }
    return r;
}

// Folder of this executable.
std::string exe_dir() {
#ifdef _WIN32
    char buf[MAX_PATH * 4] = {};
    DWORD n = GetModuleFileNameA(nullptr, buf, (DWORD)sizeof buf);
    std::string p(buf, n);
    for (auto &c : p)
        if (c == '\\') c = '/';
#else
    char buf[PATH_MAX] = {};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    std::string p(buf, n > 0 ? (size_t)n : 0);
#endif
    size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? "." : p.substr(0, slash);
}

// The plugin ships the module next to the bridge: <plugin>/bin/gmod-mcp-bridge and <plugin>/module/<platform>/garrysmod/...
// GMOD_MCP_MODULE_DIR replaces it (the bridge tests; an unusual install layout).
std::string module_dir() {
    if (const char *e = std::getenv("GMOD_MCP_MODULE_DIR"))
        if (*e) return e;
    return exe_dir() + "/../module/" + plat::platform_tag();
}

// --- Answers built by the bridge ---
// The plugin option feedback_offers (Claude Code userConfig, given to the bridge as GMOD_MCP_FEEDBACK_OFFERS): on by
// default. On, the instructions' "Feedback:" paragraph (friction reports) gains how to turn it off; off, it is replaced.
bool feedback_offers_on() {
    const char *v = std::getenv("GMOD_MCP_FEEDBACK_OFFERS");
    if (!v) return true;
    std::string s = v;
    for (auto &c : s) c = (char)std::tolower((unsigned char)c);
    return !(s == "false" || s == "0" || s == "no" || s == "off");
}

// Issue #3 (Claude Code Code Mode): GMOD_MCP_TASKS=off (default "auto", any other value too). Claude Code declares the
// 2026-07-28 Tasks extension in the capabilities of every call, also for the calls a Code Mode script makes, and the game
// then answers map_load and long waits with a task: the script only gets a "moved to the background" stub. With "off" the
// bridge does not forward that extension, so the game never starts a task on its own.
bool server_tasks_off() {
    const char *v = std::getenv("GMOD_MCP_TASKS");
    if (!v) return false;
    std::string s = v;
    for (auto &c : s) c = (char)std::tolower((unsigned char)c);
    return s == "off";
}

// Removes the Tasks extension from the client capabilities of a 2026-07-28 request (the other capabilities and
// extensions stay).
void strip_tasks_extension(json &msg) {
    if (!server_tasks_off() || !msg.contains("params") || !msg["params"].is_object()) return;
    json &p = msg["params"];
    if (!p.contains("_meta") || !p["_meta"].is_object() || !p["_meta"].contains(kMetaCaps) || !p["_meta"][kMetaCaps].is_object()) return;
    json &caps = p["_meta"][kMetaCaps];
    if (caps.contains("extensions") && caps["extensions"].is_object()) caps["extensions"].erase("io.modelcontextprotocol/tasks");
}

std::string patch_feedback(std::string text) {
    static const std::string head = "Feedback: while you work";
    size_t a = text.find(head);
    if (a == std::string::npos) return text;
    size_t b = text.find('\n', a);
    if (b == std::string::npos) b = text.size();
    if (feedback_offers_on()) {
        text.insert(b, " The user can turn these offers off (plugin option feedback_offers: /plugin configure gmod-mcp@gmod-mcp, "
                       "then restart Claude Code): say so in your offer.");
    } else {
        text.replace(a, b - a, "Feedback: the user turned off friction-report offers (plugin option feedback_offers): do "
                               "not offer reports. They can turn them back on with /plugin configure gmod-mcp@gmod-mcp.");
    }
    return text;
}

json patch_capabilities(json result) {
    if (!result.is_object()) return result;
    if (result.contains("instructions") && result["instructions"].is_string())
        result["instructions"] = patch_feedback(result["instructions"].get<std::string>());
    json &caps = result["capabilities"];
    if (!caps.is_object()) caps = json::object();
    for (const char *k : {"tools", "prompts", "resources"}) {
        if (!caps.contains(k) || !caps[k].is_object()) caps[k] = json::object();
        caps[k]["listChanged"] = true;  // the bridge announces the live lists when the game comes back
    }
    return result;
}

std::string pick_version(const std::string &asked) {
    for (const char *v : kSupported)
        if (asked == v) return v;
    return kSupported[0];
}

json all_versions() { return json::array({kModernVersion, kSupported[0], kSupported[1], kSupported[2]}); }

// 2026-07-28 requests answered by the bridge itself (game closed, subscriptions): the checks the game would make.
// Returns an error response, or null when the request is acceptable.
json modern_error(const json &msg) {
    json id = msg.value("id", json());
    json meta = params_of(msg).value("_meta", json::object());
    if (!meta.is_object() || !meta.contains(kMetaVersion) || !meta[kMetaVersion].is_string())
        return rpc_error(id, err::kInvalidParams, std::string("missing _meta ") + kMetaVersion);
    std::string v = meta[kMetaVersion];
    bool known = v == kModernVersion;
    for (const char *s : kSupported) known = known || v == s;
    if (!known) {
        json e = rpc_error(id, err::kUnsupportedProtocolVersion, "Unsupported protocol version: " + v);
        e["error"]["data"] = json{{"supported", all_versions()}, {"requested", v}};
        return e;
    }
    if (v == kModernVersion && (!meta.contains(kMetaCaps) || !meta[kMetaCaps].is_object()))
        return rpc_error(id, err::kInvalidParams, std::string("missing _meta ") + kMetaCaps);
    return nullptr;
}

bool modern_2026(const json &msg) {
    return is_modern(msg) && params_of(msg)["_meta"][kMetaVersion].get<std::string>() == kModernVersion;
}

// A result built by the bridge: in the 2026-07-28 era it says it is complete and who answered.
// --- Version of the module in the game. The plugin (this bridge, the skill, a copy of the module) is updated by
// Claude Code; the module loaded by the game is not. When they differ, every tool result says so, whatever the order in
// which Claude Code and the game started.
std::mutex g_ver_mu;
std::string g_module_version;  // "" = unknown (game not reached yet)

std::string version_warning() {
    std::lock_guard<std::mutex> lk(g_ver_mu);
    if (g_module_version.empty() || g_module_version == kBridgeVersion) return "";
    return std::string("WARNING: version mismatch. The gmod-mcp module running in Garry's Mod is ") + g_module_version +
           ", this Claude Code plugin is " + kBridgeVersion + ". Tools may behave differently from their descriptions or "
           "miss features: the tool list shown while the game was closed is this plugin's, the live one is the game "
           "module's, so tools listed earlier can be missing now. Tell the user now. To fix it: quit every game that runs "
           "gmod-mcp, then ask the gmod-mcp skill to update the module (it installs the module shipped with this plugin "
           "into the game).";
}

// Adds the warning to a tools/call result as the field structuredContent.version_warning. The text block that is the
// JSON of structuredContent (what the module sends) is rewritten with the same field, put first so that it is read
// first. A result without structuredContent whose first text block is a JSON object (an error such as a cancelled
// task) gets the field inside that object. Issue #3 (Code Mode): Claude Code builds `e.detail` of a thrown error with
// JSON.parse only when the whole error text starts with `{`, so a JSON text is never given a prose block in front of it.
// Any other result keeps its text and gets the warning as a prose block before it.
void add_version_warning(json &result) {
    std::string w = version_warning();
    if (w.empty() || !result.is_object()) return;
    if (!result.contains("content") || !result["content"].is_array()) result["content"] = json::array();
    json &content = result["content"];
    bool rewritten = false;
    if (result.contains("structuredContent") && result["structuredContent"].is_object()) {
        json &sc = result["structuredContent"];
        for (json &c : content) {
            if (!c.is_object() || c.value("type", "") != "text" || !c.contains("text") || !c["text"].is_string()) continue;
            if (json::parse(c["text"].get<std::string>(), nullptr, false) == sc) {
                std::string body = sc.dump(-1, ' ', false, json::error_handler_t::replace);  // {...} without the warning
                c["text"] = "{\"version_warning\":" + json(w).dump(-1, ' ', false, json::error_handler_t::replace) +
                            (body.size() > 2 ? "," + body.substr(1) : "}");
                rewritten = true;
            }
            break;  // only the first text block can be the JSON
        }
        sc["version_warning"] = w;
    }
    if (!rewritten) {
        for (json &c : content) {
            if (!c.is_object() || c.value("type", "") != "text" || !c.contains("text") || !c["text"].is_string()) continue;
            json body = json::parse(c["text"].get<std::string>(), nullptr, false);
            if (body.is_object()) {  // only the first text block can be the JSON
                std::string text = body.dump(-1, ' ', false, json::error_handler_t::replace);
                c["text"] = "{\"version_warning\":" + json(w).dump(-1, ' ', false, json::error_handler_t::replace) +
                            (text.size() > 2 ? "," + text.substr(1) : "}");
                rewritten = true;
            }
            break;
        }
    }
    if (!rewritten) content.insert(content.begin(), json{{"type", "text"}, {"text", w}});
}

// --- Lua error warnings (issue #15) ---
// Every answer of the game carries `_meta["gmod-mcp/lua_errors"]` = {instance, cursor, recent} (cursor: how many errors the game has
// raised so far; recent: how many in the last 5 s). This bridge serves one caller, so it is the one place that knows what THIS caller
// has seen: it remembers the cursor of each game at the caller's last answer, and when the game raised a burst of errors since (20 or
// more in the last 5 s) it asks the game what they were and puts a `warnings` entry on the answer, so a hook that fails a hundred times
// a second does not go on unnoticed. Without a burst nothing is asked and the answer only loses the _meta key.
json game_call(const std::string &tool, json args, double timeout_s);  // defined below
constexpr uint64_t kErrorBurst = 20;
std::mutex g_errwarn_mu;
std::map<std::string, uint64_t> g_errors_seen;  // game id -> its error cursor at this caller's last answer

// Puts `key: value` first in structuredContent and in the JSON text block that mirrors it. Returns false when the result has no
// JSON object to carry it (then nothing is changed).
bool put_top_field(json &result, const std::string &key, const json &value) {
    if (!result.is_object() || !result.contains("content") || !result["content"].is_array()) return false;
    std::string v = value.dump(-1, ' ', false, json::error_handler_t::replace);
    if (result.contains("structuredContent") && result["structuredContent"].is_object()) {
        json &sc = result["structuredContent"];
        for (json &c : result["content"]) {
            if (!c.is_object() || c.value("type", "") != "text" || !c.contains("text") || !c["text"].is_string()) continue;
            if (json::parse(c["text"].get<std::string>(), nullptr, false) == sc) {
                json rest = sc;
                rest.erase(key);  // a key already there is replaced, not written twice
                std::string body = rest.dump(-1, ' ', false, json::error_handler_t::replace);
                c["text"] = "{" + json(key).dump() + ":" + v + (body.size() > 2 ? "," + body.substr(1) : "}");
            }
            break;  // only the first text block can be the JSON
        }
        sc[key] = value;
        return true;
    }
    for (json &c : result["content"]) {
        if (!c.is_object() || c.value("type", "") != "text" || !c.contains("text") || !c["text"].is_string()) continue;
        json body = json::parse(c["text"].get<std::string>(), nullptr, false);
        if (body.is_object()) {
            body.erase(key);
            std::string text = body.dump(-1, ' ', false, json::error_handler_t::replace);
            c["text"] = "{" + json(key).dump() + ":" + v + (text.size() > 2 ? "," + text.substr(1) : "}");
            return true;
        }
        break;
    }
    return false;
}

double round1(double x) { return std::round(x * 10.0) / 10.0; }

void add_lua_error_warnings(json &result, const std::string &tool) {
    static const char *kKey = "gmod-mcp/lua_errors";
    if (!result.is_object() || !result.contains("_meta") || !result["_meta"].is_object() || !result["_meta"].contains(kKey)) return;
    json m = result["_meta"][kKey];
    result["_meta"].erase(kKey);  // private to the bridge
    if (result["_meta"].empty()) result.erase("_meta");
    if (!m.is_object()) return;
    std::string inst = m.value("instance", "");
    uint64_t cursor = m.value("cursor", (uint64_t)0), recent = m.value("recent", (uint64_t)0);
    uint64_t last;
    {
        std::lock_guard<std::mutex> lk(g_errwarn_mu);
        auto it = g_errors_seen.find(inst);
        // A game this caller has not met: only what the burst itself holds counts, the history before is not "since your last call".
        last = it != g_errors_seen.end() ? it->second : (cursor > recent ? cursor - recent : 0);
        g_errors_seen[inst] = cursor;
    }
    // The caller reading the errors is hearing about them: no warning on errors_since / errors_clear themselves.
    if (tool == "errors_since" || tool == "errors_clear" || cursor <= last || recent < kErrorBurst) return;
    json args{{"cursor", last}, {"group_by", "message"}, {"limit", 3}};
    if (!inst.empty()) args["instance"] = inst;
    json sc = game_call("errors_since", args, 5.0);
    if (!sc.is_object() || !sc.contains("groups") || !sc["groups"].is_array() || sc["groups"].empty()) return;
    json warnings = json::array();
    double first = 1e300, lastt = 0;
    for (const auto &g : sc["groups"]) {
        first = std::min(first, g.value("first_time", 0.0));
        lastt = std::max(lastt, g.value("last_time", 0.0));
    }
    uint64_t total = cursor - last;
    double seconds = round1(std::max(0.0, lastt - first));
    for (const auto &g : sc["groups"]) {
        json w{{"code", "lua_error_spam"}, {"count", g.value("count", 0)}, {"errors_since_your_last_call", total}, {"seconds", seconds},
               {"message", g.value("message", "")}, {"instance", inst}};
        if (g.contains("source")) w["source"] = g["source"];
        if (g.contains("hook")) w["hook"] = g["hook"];
        std::string text = std::to_string(total) + " Lua errors in the last " + std::to_string((int)std::ceil(std::max(seconds, 1.0))) + " s on " +
                           (inst.empty() ? "the game" : inst) + " since your last call; this message came " + std::to_string(g.value("count", 0)) + " times";
        if (g.contains("source")) text += ", raised at " + g["source"].get<std::string>();
        if (g.contains("hook")) text += ", by the hook " + g["hook"].get<std::string>();
        text += ". GMod never removes a hook that errors: if it is a hook you added, remove it with hook.Remove now. "
                "errors_since {group_by: \"message\"} lists what repeats.";
        w["text"] = text;
        warnings.push_back(std::move(w));
    }
    // The tool's own warnings (instances_list, lua_exec...) stay: ours go after them.
    json earlier;
    if (result.contains("structuredContent") && result["structuredContent"].is_object()) {
        earlier = result["structuredContent"].value("warnings", json());
    } else if (result.contains("content") && result["content"].is_array()) {
        for (const json &c : result["content"]) {
            if (!c.is_object() || c.value("type", "") != "text" || !c.contains("text") || !c["text"].is_string()) continue;
            json body = json::parse(c["text"].get<std::string>(), nullptr, false);
            if (body.is_object()) earlier = body.value("warnings", json());
            break;
        }
    }
    if (earlier.is_array()) {
        for (auto &w : warnings) earlier.push_back(std::move(w));
        warnings = std::move(earlier);
    } else if (!earlier.is_null()) {
        warnings.insert(warnings.begin(), earlier);
    }
    put_top_field(result, "warnings", warnings);
}

json local_result(const json &msg, json r) {
    if (modern_2026(msg)) {
        r["resultType"] = "complete";
        if (!r.contains("_meta") || !r["_meta"].is_object()) r["_meta"] = json::object();
        r["_meta"][kMetaServerInfo] = json{{"name", "gmod-mcp"}, {"version", kBridgeVersion}};
    }
    return rpc_result(msg["id"], std::move(r));
}

// The module's offline description, embedded at build time (same release as this bridge): what is served while the
// game has never answered on this machine, so a fresh install or a registry's build sees every tool.
const json &snapshot() {
    static const json s = [] {
        try {
            return json::parse(reinterpret_cast<const char *>(bridge_snapshot), reinterpret_cast<const char *>(bridge_snapshot) + bridge_snapshot_size);
        } catch (...) {
            return json::object();
        }
    }();
    return s;
}

std::string offline_instructions() {
    return "gmod-mcp drives a local Garry's Mod instance. The game is not running right now: start it with the -mcp "
           "launch option (the gmod-mcp skill knows how). The tools and the full guide (resource mcpagent://guide) come "
           "back by themselves once it answers.";
}

json fallback_list(const std::string &method, bool modern) {
    const json &snap = snapshot();
    const char *key = method == "tools/list" ? (modern ? "tools_modern" : "tools_legacy")
                      : method == "prompts/list" ? "prompts"
                      : method == "resources/list" ? "resources"
                                                   : "resourceTemplates";
    const char *field = method == "tools/list" ? "tools"
                        : method == "prompts/list" ? "prompts"
                        : method == "resources/list" ? "resources"
                                                     : "resourceTemplates";
    if (snap.contains(key) && snap[key].is_array()) return json{{field, snap[key]}};
    json r;
    if (method == "tools/list") {
        json status{{"name", "status"},
                    {"title", "Instance status"},
                    {"description", "Status of the Garry's Mod instance. The game is not running: this tells how to start it."},
                    {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
                    {"annotations", {{"title", "Instance status"}, {"readOnlyHint", true}, {"openWorldHint", false}}}};
        r = json{{"tools", json::array({status})}};
    } else if (method == "prompts/list") {
        r = json{{"prompts", json::array()}};
    } else if (method == "resources/list") {
        r = json{{"resources", json::array()}};
    } else {
        r = json{{"resourceTemplates", json::array()}};
    }
    return r;
}

std::string list_key(const json &msg) { return msg.value("method", "") + (is_modern(msg) ? "|modern" : "|legacy"); }

// --- Subscriptions (2026-07-28): handled by the bridge, so list_changed reaches the client when the game comes back.
// Resource subscriptions are relayed to the game, and reopened when it restarts.
struct Sub {
    json id;
    json meta;  // _meta of the listen request, reused for the requests to the game
    bool tools = false, prompts = false, resources = false;
    json uris = json::array();  // resource subscriptions honored
    std::shared_ptr<Inflight> upstream = std::make_shared<Inflight>();
    std::atomic<bool> ended{false};
    std::mutex mu;
    std::condition_variable cv;
};
std::mutex g_subs_mu;
std::map<std::string, std::shared_ptr<Sub>> g_subs;
std::atomic<bool> g_client_legacy{false};  // the client used initialize: list_changed may be sent on their own

json sub_meta(const Sub &s) { return json{{kMetaSubscription, s.id}}; }

void sub_notify(const Sub &s, const std::string &method, json params = json::object()) {
    if (s.ended) return;
    params["_meta"] = sub_meta(s);
    out(json{{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}});
}

// Opens the subscription to the game for the honored resources, forwards its updates, and reopens it after the game
// restarts. Returns when the client cancels.
void sub_upstream_loop(std::shared_ptr<Sub> s) {
    while (!s->ended) {
        if (s->uris.empty()) break;
        json up{{"jsonrpc", "2.0"}, {"id", s->id}, {"method", "subscriptions/listen"},
                {"params", {{"_meta", s->meta}, {"notifications", {{"resourceSubscriptions", s->uris}}}}}};
        std::shared_ptr<Inflight> f;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (s->ended) break;
            s->upstream = f = std::make_shared<Inflight>();
        }
        relay(up, kNoIdleLimit, f, [s](const json &m) {
            if (m.value("method", "") == "notifications/resources/updated") {
                json p = m.value("params", json::object());
                p.erase("_meta");
                sub_notify(*s, "notifications/resources/updated", p);
            }
            // notifications/subscriptions/acknowledged: the client already has the bridge's.
        });
        if (s->ended) break;
        std::unique_lock<std::mutex> lk(s->mu);
        s->cv.wait_for(lk, std::chrono::seconds(2), [&] { return s->ended.load(); });
    }
}

void handle_listen(const json &msg) {
    json err = modern_error(msg);
    if (!err.is_null()) {
        out(err);
        return;
    }
    auto s = std::make_shared<Sub>();
    s->id = msg["id"];
    json p = params_of(msg);
    s->meta = p["_meta"];
    json f = p.value("notifications", json::object());
    if (!f.is_object()) f = json::object();
    json honored = json::object();
    auto flag = [&](const char *k, bool &dst) {
        if (f.value(k, false) == true) dst = true, honored[k] = true;
    };
    flag("toolsListChanged", s->tools);
    flag("promptsListChanged", s->prompts);
    flag("resourcesListChanged", s->resources);
    if (f.contains("resourceSubscriptions") && f["resourceSubscriptions"].is_array()) {
        // Ask the game which ones it honors; while it is closed, use what it said last time.
        json asked = json::array();
        for (const auto &u : f["resourceSubscriptions"])
            if (u.is_string()) asked.push_back(u);
        json known = cache_get("subscribable");
        if (!known.is_array()) known = snapshot().value("subscribable", json::array());
        for (const auto &u : asked)
            if (known.is_array() && std::find(known.begin(), known.end(), u) != known.end()) s->uris.push_back(u);
        if (g_link != Link::Down && !asked.empty()) {
            json probe{{"jsonrpc", "2.0"}, {"id", "gmod-mcp-bridge-listen-probe"}, {"method", "subscriptions/listen"},
                       {"params", {{"_meta", s->meta}, {"notifications", {{"resourceSubscriptions", asked}}}}}};
            auto inflight = std::make_shared<Inflight>();
            json ack;
            relay(probe, 5.0, inflight, [&](const json &m) {
                if (m.value("method", "") == "notifications/subscriptions/acknowledged") {
                    ack = m;
                    std::thread([inflight] { inflight->cancel(); }).detach();
                }
            });
            if (ack.is_object()) {
                json got = ack["params"].value("notifications", json::object()).value("resourceSubscriptions", json::array());
                // Remember every URI the game ever honored (it only grows: they are fixed by the module).
                json all = known.is_array() ? known : json::array();
                for (const auto &u : got)
                    if (std::find(all.begin(), all.end(), u) == all.end()) all.push_back(u);
                cache_put("subscribable", all);
                s->uris = got;
            }
        }
        honored["resourceSubscriptions"] = s->uris;
    }
    {
        std::lock_guard<std::mutex> lk(g_subs_mu);
        g_subs[s->id.dump()] = s;
    }
    sub_notify(*s, "notifications/subscriptions/acknowledged", json{{"notifications", honored}});
    sub_upstream_loop(s);  // returns at once without resource subscriptions
    // The subscription now lives until the client cancels it (no response is sent for a cancelled request).
}

void end_subscription(const std::string &key) {
    std::shared_ptr<Sub> s;
    {
        std::lock_guard<std::mutex> lk(g_subs_mu);
        auto it = g_subs.find(key);
        if (it == g_subs.end()) return;
        s = it->second;
        g_subs.erase(it);
    }
    s->ended = true;
    {
        std::lock_guard<std::mutex> lk(s->mu);
        s->upstream->cancel();
    }
    s->cv.notify_all();
}

void announce_lists_changed() {
    if (g_client_legacy) {
        for (const char *n : {"notifications/tools/list_changed", "notifications/prompts/list_changed", "notifications/resources/list_changed"})
            out(notification(n));
    }
    std::vector<std::shared_ptr<Sub>> subs;
    {
        std::lock_guard<std::mutex> lk(g_subs_mu);
        for (auto &kv : g_subs) subs.push_back(kv.second);
    }
    for (auto &s : subs) {
        if (s->tools) sub_notify(*s, "notifications/tools/list_changed");
        if (s->prompts) sub_notify(*s, "notifications/prompts/list_changed");
        if (s->resources) sub_notify(*s, "notifications/resources/list_changed");
    }
}

// --- The bridge's own tools: test clients it launches and closes, and the session's default instance. They live in
// the bridge because it runs before any game does (the module cannot start the first one) and holds one session.
struct EndSlot;
struct Launched {
    uint32_t pid = 0;
    std::string id;
    std::string owner;  // free label given at launch (a sub-agent's name): instances_close {owner} closes only those
    bool srcds = false;  // a dedicated server, not a client: its crash is a server_crashed
    bool keep = false;
    bool private_desktop = false;  // issue #14: started on the session's private desktop
    std::string root;  // game folder it was started from (where its crash dumps go)
    std::string early_dir;   // Issue #20, early_lua only: <temp>/gmod-mcp-early/<token>: the early_lua source and the early autorun file the module writes
    std::shared_ptr<EndSlot> slot;  // how it ended, worked out once (shared by the copies of this record)
#ifdef _WIN32
    HANDLE h = nullptr;
#endif
};
std::mutex g_launch_mu;
std::vector<Launched> g_launched;
std::mutex g_default_mu;
std::string g_default_instance;
std::mutex g_itools_mu;
std::set<std::string> g_instance_tools;  // game tools that take an `instance` argument

// --- Coordinator hand-over (issue #6) ---
// The game on the base port is the coordinator. When it ends while other games live, another takes the port over within a
// few seconds (module side); meanwhile nothing answers on the base port, then the new coordinator answers the retryable
// coordinator_changing for an instance that has not re-registered yet. The bridge rides both out for a few seconds, but
// only when other instances are known to live: with the only game closed a call must say game_not_running at once.
double g_handover_wait_s = 10.0;  // GMOD_MCP_HANDOVER_WAIT_S overrides it (tests)
std::atomic<int64_t> g_multi_seen_ms{0};

int64_t steady_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 1; }

std::mutex g_peers_mu;
bool g_peers_known = false;           // the last list that showed several games named their members
std::vector<uint32_t> g_peer_pids;    // their pids (0 = unknown): the running games other than the coordinator, who would take its role over

// instances_list answer: several live instances seen now means a coordinator change is worth waiting for; a list that shows one
// game (or none) means there is nothing to wait for (issue #6). A list of a coordinator that has just changed is incomplete: ignored.
void note_instances(const json &sc) {
    if (!sc.is_object() || !sc.contains("instances") || !sc["instances"].is_array() || sc.value("coordinator_changing", false)) return;
    int running = 0;
    std::string coord = sc.value("coordinator_id", "");
    std::vector<uint32_t> members;
    for (const auto &e : sc["instances"])
        if (e.is_object() && e.value("state", "running") == "running") {
            ++running;
            if (e.value("role", "") != "coordinator" && e.value("id", "") != coord) members.push_back(e.value("pid", 0u));
        }
    std::lock_guard<std::mutex> lk(g_peers_mu);
    if (running >= 2) {
        g_multi_seen_ms = steady_ms();
        g_peers_known = true;
        g_peer_pids = members;
    } else {
        g_multi_seen_ms = 0;
        g_peers_known = false;
        g_peer_pids.clear();
    }
}

// Issue #6 (BUG-3): does a game that could take the coordinator role over still run? Unknown (no list seen) counts as yes.
bool peers_may_live() {
    std::lock_guard<std::mutex> lk(g_peers_mu);
    if (!g_peers_known) return true;
    for (uint32_t pid : g_peer_pids)
        if (pid == 0 || plat::process_start_stamp(pid) != 0) return true;
    return false;
}

// A client this session launched, that answered once, still runs.
bool launched_client_alive() {
    std::lock_guard<std::mutex> lk(g_launch_mu);
    for (const auto &l : g_launched) {
        if (l.id.empty()) continue;
#ifdef _WIN32
        if (l.h && WaitForSingleObject(l.h, 0) == WAIT_TIMEOUT) return true;
#endif
    }
    return false;
}

bool handover_expected() {
    if (launched_client_alive()) return true;
    int64_t t = g_multi_seen_ms.load();
    if (t == 0 || steady_ms() - t >= 30000) return false;
    if (peers_may_live()) return true;
    g_multi_seen_ms = 0;  // issue #6 (BUG-3): the games that could take the role over are gone: nothing to wait for
    return false;
}

// The result of a tool call is the retryable coordinator_changing: *retry_after gets the advised delay.
bool coordinator_changing_result(const json &result, double *retry_after) {
    if (!result.is_object()) return false;
    const json &sc = result.contains("structuredContent") ? result["structuredContent"] : json();
    if (!sc.is_object() || !sc.contains("error") || !sc["error"].is_object() || sc["error"].value("code", "") != "coordinator_changing") return false;
    const json &d = sc["error"].contains("details") ? sc["error"]["details"] : json();
    if (retry_after) {
        *retry_after = d.is_object() && d.contains("retry_after_s") && d["retry_after_s"].is_number() ? d["retry_after_s"].get<double>() : 1.0;
    }
    return true;
}

// Issue #43: the same for a task request, which answers a JSON-RPC error (data.error is the relay's error).
bool coordinator_changing_rpc(const json &error, double *retry_after) {
    if (!error.is_object() || !error.contains("data") || !error["data"].is_object()) return false;
    const json &e = error["data"].contains("error") ? error["data"]["error"] : json();
    if (!e.is_object() || e.value("code", "") != "coordinator_changing") return false;
    const json &d = e.contains("details") ? e["details"] : json();
    if (retry_after) *retry_after = d.is_object() && d.contains("retry_after_s") && d["retry_after_s"].is_number() ? d["retry_after_s"].get<double>() : 1.0;
    return true;
}

void learn_instance_tools(const json &tools) {
    if (!tools.is_array()) return;
    std::lock_guard<std::mutex> lk(g_itools_mu);
    for (const auto &t : tools) {
        const json &props = t.value("inputSchema", json::object()).value("properties", json::object());
        if (props.is_object() && props.contains("instance")) g_instance_tools.insert(t.value("name", ""));
    }
}

bool takes_instance(const std::string &tool) {
    std::lock_guard<std::mutex> lk(g_itools_mu);
    return g_instance_tools.count(tool) > 0;
}

const char *kLaunchName = "instances_launch";
const char *kCloseName = "instances_close";
const char *kSelectName = "instance_select";
const char *kJobsWaitName = "lua_jobs_wait";  // Issue #50 (comment 2, item 1)

json bridge_tools() {
    json launch{
        {"name", kLaunchName},
        {"title", "Launch test clients"},
        {"description",
         "Starts 1 to 8 test clients of Garry's Mod (also when no game runs: the first becomes the main instance), "
         "each with -multirun, gmod-mcp on, a small window and a frame cap, on a private Windows desktop, then loads "
         "`map` through map_load. Returns instance ids and pids: pass an id as `instance` on every later call. "
         "Windows only. kind: \"srcds\" starts 1 to 8 dedicated servers instead (loopback, no FP7137 wait; srcds_not_found: "
         "the skill installs one).\nDefaults that change what your test sees: private desktop (no window, never takes the "
         "focus; close with instances_close); silent (-nosound: pass sound: true for sound tests); the clients share "
         "the user's real data/, cfg and cookies (switch an addon's writes off with early_lua, clean up after the "
         "test); preset light (default, 640x360, 20 fps: hides per-frame cost) or normal (30 fps: rendering checks, "
         "screenshots).\nClients end with this bridge session unless keep: true. Sub-agents share it: give each an "
         "`owner` label, close with instances_close {owner}, never {all: true}.\nOptions: fps_max, fps_max_nofocus, "
         "commands (console commands before `map`), launch_args (engine options: "
         "developer.valvesoftware.com/wiki/Command_line_options; commands and convars: concommand_list and "
         "api_search on a running client), early_lua (Lua before any addon file: `commands` run too late to switch "
         "an addon's data/ writes off), lua_mount (your worktree's Lua).\nErrors: low_memory (1.6 GB commit and 1.2 "
         "GB RAM per client: close clients, or ignore_low_memory), module_outdated, peer_unhealthy (a frozen client: "
         "instances_close {pids}), map_load_in_progress (launches and map loads are serialised, FP7137), "
         "port_conflict, client_crashed (relaunch), timeout (silent_pids: close them), launch_incomplete (isError "
         "with the whole result).\nLaunch every client in ONE call, then work; do not interleave launches with map "
         "loads. Other games can be unreachable for 15-18 s after a start: wait and retry.\nDetails: guide, Tool "
         "details, instances_launch."},
        {"inputSchema",
         {{"type", "object"},
          {"properties",
           {{"kind", {{"type", "string"}, {"enum", json::array({"client", "srcds"})}, {"description", "client (default) or srcds: a dedicated server (loopback, LAN mode), see server_dir."}}},  // Issue #47
            {"server_dir", {{"type", "string"}, {"description", "srcds: folder holding srcds_win64.exe. Default: the remembered one, Steam's, SteamCMD's (else srcds_not_found)."}}},
            {"bots", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}, {"description", "srcds: bots added on each server."}}},
            {"cheats", {{"type", "boolean"}, {"description", "srcds: sv_cheats 1 (default true: test servers are never public)."}}},
            {"bench", {{"type", "boolean"}, {"description", "srcds: benchmark mode (-mcp_bench; default false)."}}},
            {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 8}, {"description", "How many clients or servers (default 1)."}}},
            {"map", {{"type", "string"}, {"pattern", "^[A-Za-z0-9_.-]{1,64}$"}, {"description", "Map to load on each, e.g. gm_construct. "
                                                                                                "Default: the main menu."}}},
            {"maxplayers", {{"type", "integer"}, {"minimum", 1}, {"maximum", 128}, {"description", "For map_load (default 1: singleplayer). srcds: default 2."}}},
            {"preset", {{"type", "string"}, {"enum", json::array({"light", "normal"})}, {"description", "Default light."}}},
            {"sound", {{"type", "boolean"}, {"description", "Sound on (default false on the private desktop). True "
                                                            "for sound tests."}}},
            {"desktop", {{"type", "string"}, {"enum", json::array({"private", "shared"})}, {"description", "private (default): own Windows desktop, the "
                                                                                                           "user's game is not disturbed. shared: the "
                                                                                                           "user's desktop."}}},  // Issue #14
            {"ignore_outdated_module", {{"type", "boolean"}, {"description", "Start despite module_outdated. Default false."}}},  // Issue #13
            {"fps_max", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000},  // Issue #10
                         {"description", "Frame cap: 0 = none, or 10-1000. Default: the preset's (20 / 30)."}}},
            {"fps_max_nofocus", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000},  // Issue #10
                                 {"description", "Frame cap without focus: 0 or 10-1000. Default: fps_max."}}},
            {"commands", {{"type", "array"}, {"maxItems", 32}, {"items", {{"type", "string"}, {"maxLength", 256}}},  // Issue #10
                          {"description", "Console commands run before `map` loads, e.g. [\"fps_max 300\"]. quit, "
                                          "connect, map changes refused."}}},
            {"launch_args", {{"type", "array"}, {"maxItems", 32}, {"items", {{"type", "string"}, {"maxLength", 160}}},  // Issue #10
                             {"description", "Extra engine tokens, one per element, e.g. [\"-noborder\", "
                                             "\"+cl_showfps\", \"1\"]. gmod-mcp's own options, +connect, +map "
                                             "refused."}}},
            {"early_lua", {{"type", "string"}, {"maxLength", 16384},  // Issue #20
                           {"description", "Lua run in each client's client and server realms before any addon file. "
                                           "A Lua error is printed, not raised."}}},
            {"keep", {{"type", "boolean"}, {"description", "Keep them running after this session ends (default "
                                                           "false)."}}},
            {"ignore_unhealthy", {{"type", "boolean"}, {"description", "Start despite an unresponsive or hung client "
                                                                       "(peer_unhealthy)."}}},
            {"ignore_low_memory", {{"type", "boolean"}, {"description", "Start despite low_memory."}}},
            {"owner", {{"type", "string"}, {"maxLength", 64}, {"description", "Label for these clients (your sub-agent's "
                                                                              "name): instances_close {owner} closes only them."}}},
            {"lua_mount", {{"type", "string"}, {"maxLength", 1024},
                         {"description", "Absolute folder (addon root or its lua/) whose Lua loads first, from the "
                                         "first map load. See lua_mount."}}},
            {"allow_shadow", {{"type", "boolean"}, {"description", "With lua_mount: accept a folder that replaces "
                                                                   "base Lua files (else shadows_base_lua)."}}},
            {"game_dir", {{"type", "string"}, {"description", "Game folder (with gmod_win64.exe) if Steam does not "
                                                              "know it."}}},
            {"timeout_s", {{"type", "number"}, {"minimum", 10}, {"maximum", 900}, {"description", "Max wait for all of them, map included (default 180)."}}},
            {"verbose", {{"type", "boolean"}, {"description", "Also module, versions and notes (else only when wrong)."}}}}},
          {"additionalProperties", false}}},
        {"annotations", {{"title", "Launch test clients"}, {"readOnlyHint", false}, {"destructiveHint", false}, {"openWorldHint", false}}}};
    json close{
        {"name", kCloseName},
        {"title", "Close test clients"},
        {"description",
         "Closes test clients this session started with instances_launch, at once, without writing their config: by "
         "`instances` ids, `pids` (also a client that never answered) or `owner` label (also keep: true clients of "
         "an earlier session); the selectors add up. Other games (the user's own, another session's) are refused: "
         "game_terminate, only if the user asks. Sub-agents share the session: close yours with {owner}, never {all: "
         "true}. Result: {closed: [{pid, instance?, owner?}], already_gone?, refused?}; closing the coordinator "
         "moves its role (calls answer coordinator_changing for a few seconds).\nDetails: guide, Tool details, "
         "instances_close."},
        {"inputSchema",
         {{"type", "object"},
          {"properties",
           {{"instances", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Instance ids to close."}}},
            {"pids", {{"type", "array"}, {"items", {{"type", "integer"}}}, {"description", "Process ids to close."}}},
            // Issue #57: declared, or a script runtime that checks the schema refuses it before the bridge sees it.
            {"instance", {{"type", "string"}, {"description", "Same as instances, for one id."}}},
            {"owner", {{"type", "string"}, {"description", "Close every client launched with this owner label (keep: "
                                                           "true ones of an earlier session too)."}}},
            {"all", {{"type", "boolean"}, {"description", "Close every client this session started, other "
                                                          "sub-agents' included."}}}}},
          {"additionalProperties", false}}},
        {"annotations", {{"title", "Close test clients"}, {"readOnlyHint", false}, {"destructiveHint", true}, {"openWorldHint", false}}}};
    json select{
        {"name", kSelectName},
        {"title", "Set the default instance"},
        {"description",
         "Makes `instance` this session's default for calls without an `instance` argument (null clears it; lasts "
         "until the session ends). Not for sub-agents: they share the session, so pass `instance` on every call "
         "instead. Result: {default_instance, previous}; an id that instances_list does not show is refused "
         "(unknown_instance)."},
        {"inputSchema",
         {{"type", "object"},
          {"properties", {{"instance", {{"type", json::array({"string", "null"})}, {"description", "Instance id (see instances_list), or null."}}}}},
          {"required", json::array({"instance"})},
          {"additionalProperties", false}}},
        {"annotations", {{"title", "Set the default instance"}, {"readOnlyHint", false}, {"destructiveHint", false}, {"idempotentHint", true}, {"openWorldHint", false}}}};
    json jobs_wait{
        {"name", kJobsWaitName},
        {"title", "Wait for several Lua jobs"},
        {"description",
         "Waits for several lua_job jobs (started with async: true), on one or several instances, in ONE call instead of "
         "polling each with lua_job_status. Returns when all of them ended (mode all, default) or at the first end (any), "
         "or after wait_s. Result: {finished: [{instance, id, state, result | error}], running: [{instance, id, progress}], "
         "ready: ended but left uncollected because the answer was full (call again with them), stopped}. Running jobs "
         "are not touched."},
        {"inputSchema",
         {{"type", "object"},
          {"properties",
           {{"jobs", {{"type", "array"}, {"minItems", 1}, {"maxItems", 200}, {"items", {{"type", "object"}}},
                      {"description", "[{instance, id}]: job ids as lua_job answered them (instance optional)."}}},
            {"mode", {{"type", "string"}, {"enum", json::array({"all", "any"})}, {"description", "all (default) or any."}}},
            {"wait_s", {{"type", "number"}, {"minimum", 0}, {"maximum", 3600}, {"description", "Longest wait (default 60); 0 = look once."}}}}},
          {"required", json::array({"jobs"})},
          {"additionalProperties", false}}},
        {"annotations", {{"title", "Wait for several Lua jobs"}, {"readOnlyHint", false}, {"destructiveHint", false}, {"openWorldHint", false}}}};
    return json::array({launch, close, select, jobs_wait});
}

bool is_bridge_tool(const std::string &name) { return name == kLaunchName || name == kCloseName || name == kSelectName || name == kJobsWaitName; }

json tool_text(json structured, bool error);

// How a client this session launched ended: this bridge holds its process handle, so the exit code and end time are known
// exactly, whatever the coordinator saw. Worked out once (a dump is given to one process only).
struct EndSlot {
    std::mutex mu;
    bool done = false;
    crashinfo::Verdict verdict;
    uint32_t exit_code = 0;
    double ended_unix = 0;
};
std::mutex g_claimed_mu;
std::set<std::string> g_claimed_dumps;

// True when the launched client's process has exited (then `v`, `code` and `ended` are filled).
// `wait_ms`: how long to wait for a process that has not ended yet. A crash closes the game's sockets before the process object is
// signalled, so a call that just failed on a broken connection asks again after a moment (issue #8).
bool launched_end(const Launched &l, crashinfo::Verdict &v, uint32_t &code, double &ended, int wait_ms = 0) {
#ifdef _WIN32
    if (!l.slot) return false;
    std::lock_guard<std::mutex> lk(l.slot->mu);
    if (!l.slot->done) {
        plat::ProcInfo pi;
        if (!l.h || !plat::process_watch_query((void *)l.h, pi, wait_ms) || !pi.exited) return false;
        crashinfo::Facts f;
        f.exit_known = true;
        f.exit_code = pi.exit_code;
        f.exit_unix = pi.exit_unix;
        f.start_unix = pi.start_unix;
        f.last_seen_unix = pi.exit_unix;
        f.now_unix = pi.exit_unix;
        std::vector<crashinfo::Dump> dumps = crashinfo::list_dumps(crashinfo::dump_dirs(l.root + "/garrysmod"));
        std::lock_guard<std::mutex> ck(g_claimed_mu);
        l.slot->verdict = crashinfo::judge(f, dumps, g_claimed_dumps);
        crashinfo::read_dump_facts(crashinfo::dump_dirs(l.root + "/garrysmod"), l.slot->verdict);  // issue #8: the faulting module and the stack's callers
        if (!l.slot->verdict.dump.empty()) g_claimed_dumps.insert(l.slot->verdict.dump);
        l.slot->exit_code = pi.exit_code;
        l.slot->ended_unix = pi.exit_unix;
        l.slot->done = true;
    }
    v = l.slot->verdict;
    code = l.slot->exit_code;
    ended = l.slot->ended_unix;
    return true;
#else
    (void)l; (void)v; (void)code; (void)ended; (void)wait_ms;
    return false;
#endif
}

double unix_now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

// The error object for a launched client that crashed ({code, message, details}), or null when it still runs or ended normally.
json launched_crash_error(const Launched &l, int wait_ms = 0) {
    const std::string mode = l.srcds ? "srcds" : "client";
    crashinfo::Verdict v;
    uint32_t code = 0;
    double ended = 0;
    if (!launched_end(l, v, code, ended, wait_ms) || v.cause != crashinfo::Cause::Crashed) return json();
    double ago = std::max(0.0, unix_now() - ended);
    json details{{"instance", l.id.empty() ? json(nullptr) : json(l.id)}, {"pid", l.pid}, {"dump", v.dump.empty() ? json(nullptr) : json(v.dump)},
                 {"evidence", v.evidence}, {"exit_code", code}};
    crashinfo::add_fault_details(details, v);  // issue #8: fault, stack_candidates
    std::string message = crashinfo::crash_message(mode, l.id.empty() ? "started by this session" : l.id, l.pid, ago, v, true, code);
    lowmem::annotate_crash(lowmem::current(), details, message);  // issue #8: free memory now, and a hint when it is low
    return json{{"code", crashinfo::crash_code(mode)}, {"message", message}, {"details", details}};
}

// instances_list, completed by the bridge: the owner label of each client it launched, the clients it launched that
// never answered (gmod-mcp not loaded, still starting), and an optional owner filter. `sc` is the game's answer
// (or an empty list when no game answers).
json annotate_instances(json sc, const json &args, bool from_game = true) {
    std::string want = args.value("owner", "");
    std::set<uint32_t> listed;
    json kept = json::array();
    if (from_game) note_instances(sc);
    json coord_warning;  // issue #6: the coordinator is a client this session launched, and other instances depend on it
    {
        int running = 0;
        for (const auto &e : sc.value("instances", json::array()))
            if (e.is_object() && e.value("state", "running") == "running") ++running;
        std::lock_guard<std::mutex> lk(g_launch_mu);
        for (const auto &e : sc.value("instances", json::array())) {
            if (!e.is_object() || e.value("role", "") != "coordinator" || running < 2) continue;
            for (const auto &l : g_launched)
                if (l.pid == e.value("pid", 0u)) {
                    coord_warning = e.value("id", "?") + " is the coordinator (it holds the directory of instances and relays the calls to the others) and " +
                                    (l.owner.empty() ? "was launched by this session" : "was launched with owner \"" + l.owner + "\"") +
                                    ": closing it (instances_close, game_quit) moves the role to another instance, and calls with `instance` answer "
                                    "coordinator_changing for a few seconds. Close the other clients first, or expect the pause.";
                }
        }
    }
    std::lock_guard<std::mutex> lk(g_launch_mu);
    for (auto e : sc.value("instances", json::array())) {
        uint32_t pid = e.value("pid", 0u);
        listed.insert(pid);
        for (const auto &l : g_launched)
            if (l.pid == pid) {
                if (!l.owner.empty()) e["owner"] = l.owner;
                e["launched_by_this_session"] = true;
                e["desktop"] = l.private_desktop ? "private" : "shared";  // issue #14
            }
        if (!want.empty() && e.value("owner", "") != want) continue;
        kept.push_back(std::move(e));
    }
    sc["instances"] = kept;
    json silent = json::array();
    for (const auto &l : g_launched) {
        if (listed.count(l.pid)) continue;
        if (!want.empty() && l.owner != want) continue;
#ifdef _WIN32
        if (l.h && WaitForSingleObject(l.h, 0) == WAIT_OBJECT_0) {  // exited: shown when it crashed (a clean quit just goes)
            crashinfo::Verdict v;
            uint32_t code = 0;
            double ended = 0;
            if (launched_end(l, v, code, ended) && v.cause == crashinfo::Cause::Crashed) {
                json e = crashinfo::crashed_entry(l.id.empty() ? "pid-" + std::to_string(l.pid) : l.id, "client", l.pid,
                                                  std::max(0.0, unix_now() - ended), v, true, code);
                e["launched_by_this_session"] = true;
                if (!l.owner.empty()) e["owner"] = l.owner;
                json mem = lowmem::memory_json(lowmem::current());  // issue #8
                if (!mem.is_null()) e["crash"]["memory"] = mem;
                sc["instances"].push_back(e);
            }
            continue;
        }
#endif
        json x{{"pid", l.pid}, {"note", "not answering: starting, or gmod-mcp did not load (data/mcpagent/last_crash.txt); instances_close {pids} closes it"}};
        if (!l.owner.empty()) x["owner"] = l.owner;
        x["desktop"] = l.private_desktop ? "private" : "shared";  // issue #14
        silent.push_back(x);
    }
    if (!silent.empty()) sc["launched_not_answering"] = silent;
    if (!want.empty()) sc["owner_filter"] = want;
    // Issue #59: relaying is cheap and a lost coordinator costs no job, so this is only said when asked (instances_close says it anyway).
    if (coord_warning.is_string() && args.value("verbose", false)) sc["coordinator_warning"] = coord_warning;
    return sc;
}

json tool_text(json structured, bool error) {
    std::string t = structured.dump(-1, ' ', false, json::error_handler_t::replace);
    return json{{"content", json::array({json{{"type", "text"}, {"text", t}}})}, {"structuredContent", std::move(structured)}, {"isError", error}};
}
json tool_error(const std::string &code, const std::string &message) {
    return tool_text(json{{"error", {{"code", code}, {"message", message}}}}, true);
}
// A call refused because another launch or map load is in progress (FP7137): the same call a little later, with room to wait
// (the settle delay after a game starts is 15 s). `args` is the call's arguments, `fallback_timeout_s` its default timeout.
json retry_later(json refused, const std::string &tool, const json &args, double fallback_timeout_s) {
    json a = args.is_object() ? args : json::object();
    double old = a.contains("timeout_s") && a["timeout_s"].is_number() ? a["timeout_s"].get<double>() : fallback_timeout_s;
    a["timeout_s"] = std::min(900.0, std::max(60.0, 2 * old));
    next_call::attach(refused, next_call::make(tool, a, 15));
    return refused;
}

// The answer to a tool call while the game is unreachable: the module's error shape, as text and structuredContent.
json offline_module_info();  // issue #13, below

json not_running_error() {
    json details{{"host", "127.0.0.1"}, {"port", g_port}, {"reason", why_down()}};
    details.update(offline_module_info());  // issue #13: module_outdated / module_check, when the game folder is known
    return tool_text(json{{"error", {{"code", unreachable_code()}, {"message", not_running_text()}, {"details", details}}}}, true);
}

// Calls `again` while the coordinator role moves (see the hand-over notes above), for at most g_handover_wait_s: nothing
// listening on the base port while other instances live, or an answer that is coordinator_changing (nothing was
// executed in either case, so repeating the call is safe). If nothing came back by then, an unreachable game becomes the
// retryable coordinator_changing instead of game_not_running; an answer that is still coordinator_changing is returned as is.
// Issue #43: `idempotent` is for a task request (tasks/get, result, cancel, list, update): repeating it is always safe, so a
// connection that broke in flight is waited out too, and the retryable answer at the end is a JSON-RPC error, not a tool result.
Relay ride_out_handover(Relay r, const std::function<Relay()> &again, const std::atomic<bool> *cancelled, const json &id, bool idempotent = false) {
    auto t0 = std::chrono::steady_clock::now();
    auto waited = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    for (;;) {
        double retry = 1.0;
        bool wait = false;
        if (!idempotent && !r.reached && r.lost && !r.lost_fresh && !r.refused && handover_expected()) {
            // Issue #6: the call was in flight when the coordinator went away while other games live. The target game may well
            // have run it (a map load, a Lua job): repeating it here could run it twice, and game_not_running would be a lie.
            json e{{"error", {{"code", "relay_lost"},
                              {"message", "the connection to the coordinator (the game on port " + std::to_string(g_port) + ") broke while this call was in flight, "
                                          "and other games are running: the coordinator role is moving. The call MAY HAVE BEEN EXECUTED by its target game (a map "
                                          "load or a Lua job may have started or finished): check the game's state (status, instances_list, lua_job_status) before "
                                          "repeating a call that is not idempotent. The game itself is not closed; calls work again within a few seconds."},
                              {"details", {{"retry_after_s", 3.0}, {"maybe_executed", true}}}}}};
            r.reached = true;
            r.status = 200;
            r.response = rpc_result(id, tool_text(e, true));
            return r;
        }
        if (!r.reached) wait = (r.refused || r.lost_fresh || (idempotent && r.lost)) && handover_expected();
        else if (r.response.is_object() && r.response.contains("result")) wait = coordinator_changing_result(r.response["result"], &retry);
        else if (idempotent && r.response.is_object() && r.response.contains("error")) wait = coordinator_changing_rpc(r.response["error"], &retry);
        if (!wait) return r;
        if (waited() >= g_handover_wait_s || (cancelled && cancelled->load())) {
            if (!r.reached) {
                json e{{"error", {{"code", "coordinator_changing"},
                                  {"message", "the coordinator (the game on port " + std::to_string(g_port) + ") stopped answering while other instances "
                                              "live, and none has taken the role over yet (waited " + std::to_string((int)waited()) + " s). Retry in a few seconds; " +
                                              (r.lost_fresh ? "the call was cut at once, before any answer: it most likely did not run." : "nothing was sent to the game.")},
                                  {"details", {{"retry_after_s", 3.0}, {"waited_s", std::round(waited() * 10) / 10}}}}}};
                r.reached = true;
                r.status = 200;
                if (idempotent) {
                    json err = rpc_error(id, mcpproto::err::kInternalError, "coordinator_changing: " + e["error"].value("message", std::string()));
                    err["error"]["data"] = json{{"error", e["error"]}};
                    r.response = err;
                } else {
                    r.response = rpc_result(id, tool_text(e, true));
                }
            }
            return r;
        }
        double nap = std::min(std::max(retry, 0.3), 1.0);
        for (double t = 0; t < nap && !(cancelled && cancelled->load()); t += 0.05) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        r = again();
    }
}

// A tool of the game, called by the bridge itself (legacy era, no stream). Returns its structuredContent, or
// {"error": ...} when the game is unreachable or the call failed.
json game_call(const std::string &tool, json args, double timeout_s) {
    json m{{"jsonrpc", "2.0"}, {"id", "gmod-mcp-bridge-internal"}, {"method", "tools/call"},
           {"params", {{"name", tool}, {"arguments", std::move(args)}}}};
    Relay r = ride_out_handover(relay(m, timeout_s), [&] { return relay(m, timeout_s); }, nullptr, m["id"]);
    if (!r.reached) return json{{"error", {{"code", unreachable_code()}, {"message", g_conflict ? port_conflict_text() : why_down()}}}};
    if (!r.response.contains("result")) return json{{"error", {{"code", "rpc_error"}, {"message", r.response.value("error", json::object()).value("message", "no result")}}}};
    return r.response["result"].value("structuredContent", json::object());
}

std::string parent_of(std::string p) {
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.pop_back();
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(0, s);
}

// The game folder: the argument, then what the module reported (status: game_dir), then Steam's libraries.
[[maybe_unused]] std::string find_game_root(const std::string &arg, std::string &how) {
    auto ok = [](std::string d) {
        while (!d.empty() && (d.back() == '/' || d.back() == '\\')) d.pop_back();
        std::string low = d;
        for (auto &c : low) c = (char)std::tolower((unsigned char)c);
        if (low.size() >= 9 && low.compare(low.size() - 9, 9, "garrysmod") == 0 && gamedir::find_game_exe(d).empty()) d = parent_of(d);
        return gamedir::find_game_exe(d).empty() ? std::string() : d;
    };
    if (!arg.empty()) {
        how = "game_dir argument";
        return ok(arg);
    }
    json cached = cache_get("game_root");
    if (cached.is_string() && !ok(cached.get<std::string>()).empty()) {
        how = "reported by the game earlier";
        return ok(cached.get<std::string>());
    }
    if (std::getenv("GMOD_MCP_GAME_SEARCH")) {  // set (the tests): this machine's Steam is not searched
        how = "not found";
        return "";
    }
#ifdef _WIN32
    char buf[1024] = {};
    DWORD n = sizeof buf;
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, nullptr, buf, &n) == ERROR_SUCCESS) {
        std::string steam = buf;
        std::vector<std::string> libs{steam};
        std::string vdf;
        if (plat::read_file(steam + "/steamapps/libraryfolders.vdf", vdf)) {
            std::regex re("\"path\"\\s+\"([^\"]+)\"");
            for (std::sregex_iterator it(vdf.begin(), vdf.end(), re), end; it != end; ++it) {
                std::string p = (*it)[1];
                std::string un;
                for (size_t i = 0; i < p.size(); ++i) {
                    if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') ++i;
                    un += p[i];
                }
                libs.push_back(un);
            }
        }
        for (const auto &l : libs) {
            std::string d = ok(l + "/steamapps/common/GarrysMod");
            if (!d.empty()) {
                how = "Steam library " + l;
                return d;
            }
        }
    }
#endif
    how = "not found";
    return "";
}

// --- Issue #13: the module installed in the game against the one this bridge ships ---
const char *module_file_name() {
#ifdef _WIN32
    return "gmsv_mcpagent_win64.dll";
#else
    return "gmsv_mcpagent_linux64.dll";
#endif
}

struct ModuleCheck {
    modcheck::Verdict verdict;
    std::string shipped_file, installed_file;
};

// Reads the two module files (nothing is loaded or written). The shipped one is <module dir>/garrysmod/lua/bin/<name>; the installed one
// <game folder>/garrysmod/lua/bin/<name>.
ModuleCheck check_installed_module(const std::string &game_root) {
    ModuleCheck c;
    c.shipped_file = module_dir() + "/garrysmod/lua/bin/" + module_file_name();
    c.installed_file = game_root + "/garrysmod/lua/bin/" + module_file_name();
    // The paths are UTF-8 (the game folder may hold non-ASCII characters): plat::read_file opens through the ANSI code page, which would
    // make such a module look "missing" (and skip the check).
    auto read_u8 = [](const std::string &path, std::string &out) {
        std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
        if (!in) return false;
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    };
    std::string shipped, installed;
    bool sr = read_u8(c.shipped_file, shipped);
    bool ir = read_u8(c.installed_file, installed);
    c.verdict = modcheck::decide(sr, sr ? modcheck::find_version(shipped) : "", ir, ir ? modcheck::find_version(installed) : "");
    return c;
}

json module_json(const ModuleCheck &c) {
    json m{{"state", c.verdict.name()}};
    if (!c.verdict.shipped.empty()) m["shipped"] = c.verdict.shipped;
    if (!c.verdict.installed.empty()) m["installed"] = c.verdict.installed;
    m["shipped_file"] = c.shipped_file;
    m["installed_file"] = c.installed_file;
    return m;
}

// The steps that bring the installed module up to date (what the gmod-mcp skill does, section 3).
const char *kModuleUpdateCommand = "gmod-mcp-bridge --update-modules";
std::string module_update_steps(const ModuleCheck &c, const std::string &game_root) {
    std::string base = c.shipped_file.substr(0, c.shipped_file.size() - std::string("/lua/bin/").size() - std::string(module_file_name()).size());  // <module dir>/garrysmod
    return "Close the games and servers that run gmod-mcp, then run `" + std::string(kModuleUpdateCommand) +
           "` (in the plugin's bin folder): it updates every place where the module is installed (--dry-run shows what it would do, --place <folder> adds one). "
           "By hand: quit every game that runs gmod-mcp (a loaded module cannot be replaced), then copy " + c.shipped_file + " to " + c.installed_file +
           " and " + base + "/lua/autorun/server/mcpagent_boot.lua to " + game_root + "/garrysmod/lua/autorun/server/mcpagent_boot.lua (the gmod-mcp skill does it: "
           "`gmod-mcp-bridge --module-dir` prints the shipped folder), then call this again.";
}

// While no game runs: module_outdated (only when the versions could be compared) and module_check, for the game folder the bridge knows.
// An empty object when the folder is not known.
json offline_module_info() {
    // The files are a few MB each and every failed call asks: read them again at most every 3 s.
    static std::mutex mu;
    static std::chrono::steady_clock::time_point at;
    static json last;
    std::lock_guard<std::mutex> lk(mu);
    if (!last.is_null() && std::chrono::steady_clock::now() - at < std::chrono::seconds(3)) return last;
    std::string how, root = find_game_root("", how);
    json r = json::object();
    at = std::chrono::steady_clock::now();
    last = r;
    if (root.empty()) return r;
    ModuleCheck c = check_installed_module(root);
    using S = modcheck::State;
    if (c.verdict.state == S::Outdated) r["module_outdated"] = true, r["module_update_command"] = kModuleUpdateCommand;
    else if (c.verdict.state == S::Current || c.verdict.state == S::Newer) r["module_outdated"] = false;
    if (c.verdict.state != S::Unknown) r["module_check"] = module_json(c);
    last = r;
    return r;
}

// Issue #13 / #47: the refusal of a launch whose installed module is older than the one this bridge ships. `server`: a dedicated server
// (its module is replaced the same way, and the files are backed up first: nothing is ever overwritten without a copy).
json module_outdated_result(const ModuleCheck &module_chk, const std::string &root, bool server) {
    std::string had = module_chk.verdict.installed.empty() ? "an older release (it carries no version marker)" : module_chk.verdict.installed;
    std::string what = server ? "servers" : "clients";
    json err{{"code", "module_outdated"},
             {"message", "instances_launch refused: the gmod-mcp module installed in the " + std::string(server ? "server folder" : "game") + " (" + had + ", " + module_chk.installed_file +
                             ") is older than the one this plugin ships (" + module_chk.verdict.shipped + "). The " + what + " would start with the old module and report a "
                             "version mismatch only afterwards. Nothing was started. " + module_update_steps(module_chk, root) +
                             (server ? " Keep a backup of the two old files before copying (rename them aside; never overwrite without one)." : "") +
                             " Or pass ignore_outdated_module: true to start anyway."},
             {"details", {{"installed", module_chk.verdict.installed.empty() ? json(nullptr) : json(module_chk.verdict.installed)},
                          {"shipped", module_chk.verdict.shipped},
                          {"installed_file", module_chk.installed_file},
                          {"shipped_file", module_chk.shipped_file}}}};
    return tool_text(json{{"error", err}}, true);
}

thread_local double g_fp7137_progress_offset = 0;  // FP7137: progress already reported while waiting for the lock

[[maybe_unused]] void progress(const json &token, double done, double total, const std::string &message) {
    if (token.is_null()) return;
    json p{{"progressToken", token}, {"progress", done + g_fp7137_progress_offset}, {"message", message}};  // FP7137
    if (total > 0) p["total"] = total + g_fp7137_progress_offset;  // FP7137
    out(json{{"jsonrpc", "2.0"}, {"method", "notifications/progress"}, {"params", p}});
}

#ifdef _WIN32
// UTF-8 to UTF-16: paths and the command line arrive as UTF-8 (JSON); widening byte by byte corrupts every non-ASCII
// character.
std::wstring utf8_to_wide(const std::string &s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
#endif

// Pure: what one launched client's engine has for the requested Lua mount, from what the game's own `lua_mount` tool
// answered (its structuredContent, or {"error"} when the call failed). The mount counts as active only when the
// engine reports the requested folder; the answer's base_lua_mounted false means the client cannot run its base Lua.
[[maybe_unused]] json lua_mount_verdict(const std::string &requested, const json &answer) {
    auto same = [](const std::string &a, const std::string &b) { return lua_mount::same_path(a, b); };
    json v{{"requested", requested}, {"active", false}, {"base_lua_mounted", nullptr}};
    if (!answer.is_object() || answer.contains("error")) {
        json e = answer.is_object() && answer.contains("error") ? answer["error"] : json("no usable answer from the game");
        json m = e.is_object() && e.contains("message") ? e["message"] : e;
        v["error"] = m.is_string() ? m.get<std::string>() : m.dump();
        return v;
    }
    if (answer.contains("base_lua_mounted") && answer["base_lua_mounted"].is_boolean()) v["base_lua_mounted"] = answer["base_lua_mounted"];
    json engine = answer.value("lua_mount", json());
    if (engine.is_string() && same(engine.get<std::string>(), requested)) {
        v["active"] = true;
        if (answer.value("folder_missing", false)) {  // Issue #9: renamed or deleted since it was mounted
            v["active"] = false;
            v["error_code"] = "mount_folder_missing";
            v["error"] = "mount_folder_missing: the mounted folder (or its lua/) does not exist any more: the game serves nothing from it";
            return v;
        }
        // Issue #9: the engine lists the folder, but its file system may not be able to read it (UNC, junction, long path...):
        // the game then asks the module's own bookkeeping, not the file system, and runs the installed code.
        if (answer.contains("engine_serves_folder") && answer["engine_serves_folder"].is_boolean()) {
            v["engine_serves_folder"] = answer["engine_serves_folder"];
            if (answer["engine_serves_folder"] == json(false)) {
                v["active"] = false;
                v["error_code"] = "mount_not_effective";
                v["error"] = "mount_not_effective: the engine lists the folder but its file system serves none of the files it was asked "
                             "for (a path it cannot read: UNC, junction, over-long or non-ASCII), so the game runs the installed addon's code";
            }
        }
    } else {
        v["engine_lua_mount"] = engine.is_string() ? engine : json(nullptr);
        v["error"] = engine.is_string() ? "the engine has another folder mounted: " + engine.get<std::string>()
                                        : "the engine has no mounted folder: the module did not apply -mcp_lua_mount "
                                          "(see garrysmod/console.log); the tests would run the installed addon's code";
    }
    return v;
}

// FP7137 (issue #7): ids of the games that report a map load in progress (the `loading` flag each module sends with its
// heartbeat), whatever started the load: the console, Lua, a script talking to the game, a bridge. `except` is skipped.
std::vector<std::string> fp7137_loading_games(const std::string &except = "") {  // FP7137
    std::vector<std::string> ids;  // FP7137
    // Live verification of 0.3.7: with no game this was a second refused connection (about 1 s on Windows) before the call's own: map_load
    // answered game_not_running after 3 s, status after 1 s. The last call said nothing listens: there is nothing to ask (a game that started
    // since only goes unreported for this call: the link is refreshed by the call itself).
    if (g_link == Link::Down) return ids;
    json lst = game_call("instances_list", json::object(), 3);  // FP7137: an unreachable game is an error object: no ids
    return fp7137::loading_client_ids(lst, except);  // FP7137 (issue #47: a dedicated server's own map load never makes a client wait)
}  // FP7137

// Issue #8 (chaos test G1): the running instances whose main thread or whole process is stuck (state "unresponsive" or "hung").
// A frozen client keeps the engine from letting a new client register (FP7137 handshake): a launch then times out with
// "0 of 1 clients answered". [{instance, pid, state}]
json unhealthy_peers(const json &lst) {
    json out = json::array();
    if (!lst.is_object() || !lst.contains("instances") || !lst["instances"].is_array()) return out;
    for (const auto &e : lst["instances"]) {
        if (!e.is_object()) continue;
        std::string st = e.value("state", "");
        if (st != "unresponsive" && st != "hung") continue;
        out.push_back(json{{"instance", e.value("id", "?")}, {"pid", e.value("pid", 0u)}, {"state", st}});
    }
    return out;
}

std::string describe_unhealthy(const json &peers) {
    std::string t;
    for (const auto &u : peers) t += (t.empty() ? "" : ", ") + u.value("instance", std::string("?")) + " (pid " + std::to_string(u.value("pid", 0u)) + ") is " + u.value("state", std::string("?"));
    return t;
}

#ifdef _WIN32
// Issue #8 (chaos test G4): pids of the games running this game's executable (any session's client, registered with the
// directory or still starting). Matched by the full image path (case-insensitive), so another copy of the game is not counted.
// Each game also starts helper processes of the same executable (`--type=renderer`, `--type=utility`: about 4 on a live game, 2 on a
// light one), which are not games and each hold memory of their own to a small degree only: a process whose parent is itself a
// process of the game (created before it: the pid may have been reused) is left out. Seen live: 14 processes for 3 games.
std::set<uint32_t> game_process_pids(const std::string &exe) {
    std::set<uint32_t> out;
    std::map<uint32_t, uint32_t> parent;
    auto norm = [](std::wstring w) {
        for (auto &c : w) c = c == L'/' ? L'\\' : (wchar_t)towlower(c);
        return w;
    };
    auto created = [](uint32_t pid) -> uint64_t {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) return 0;
        FILETIME c{}, e{}, k{}, u{};
        uint64_t t = GetProcessTimes(h, &c, &e, &k, &u) ? (((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime) : 0;
        CloseHandle(h);
        return t;
    };
    std::wstring want = norm(utf8_to_wide(exe));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID);
        if (!h) continue;
        wchar_t buf[2048];
        DWORD n = 2048;
        if (QueryFullProcessImageNameW(h, 0, buf, &n) && norm(std::wstring(buf, n)) == want) {
            out.insert(e.th32ProcessID);
            parent[e.th32ProcessID] = e.th32ParentProcessID;
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    std::set<uint32_t> games;
    for (uint32_t pid : out) {
        auto pp = parent.find(pid);
        bool helper = false;
        if (pp != parent.end() && out.count(pp->second) && pp->second != pid) {
            uint64_t tp = created(pp->second), tc = created(pid);
            helper = tp != 0 && tc != 0 && tp <= tc;  // the parent is a game process that started first: this is its helper
        }
        if (!helper) games.insert(pid);
    }
    return games;
}
#endif

#ifdef _WIN32
// Issue #8 (live chaos test): the clients this session launches without keep live in a job object that dies with the bridge
// (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE), so a bridge killed by TerminateProcess / taskkill /F (which runs no exit code) no longer
// leaves them running for ever. The game starts helper processes of its own executable: they join the job (children inherit it; no
// breakaway flag is set, and the client is created suspended so that no child can start before it is in the job). Clients started
// with keep: true are not put in it. Null when the job could not be created (the clients are then started as before).
HANDLE client_job() {
    static HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        if (!j) return (HANDLE) nullptr;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(j, JobObjectExtendedLimitInformation, &info, sizeof info)) {
            CloseHandle(j);
            return (HANDLE) nullptr;
        }
        return j;
    }();
    return job;
}

// Issue #6: a map_load whose answer never came (the connection to the coordinator broke while the role moved): the client may have
// loaded the map anyway (seen live: maps loaded with the lua_mount active while instances_launch reported game_not_running).
// Polls its status until it is not loading any more. Returns {map} when it sits on `map`, null when it does not, or when it ended.
json recover_lost_map_load(const Launched &l, const std::string &map, double budget_s) {
    auto t0 = std::chrono::steady_clock::now();
    int idle = 0;  // consecutive readings that say "not loading, another map"
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < budget_s) {
        if (l.h && WaitForSingleObject(l.h, 0) == WAIT_OBJECT_0) return json();
        json st = game_call("status", json{{"instance", l.id}}, 10);
        if (!st.is_object() || st.contains("error")) {
            idle = 0;  // the answer itself may be lost again: look again
        } else if (st.value("loading", false)) {
            idle = 0;
        } else if (st.contains("map") && st["map"].is_string() && st["map"].get<std::string>() == map) {
            return json{{"map", map},
                        {"note", "the answer to map_load was lost (the coordinator role moved while it ran); the client reports the map loaded"}};
        } else if (++idle >= 2) {
            return json();
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    return json();
}

// --- Issue #14: the private desktop ---
// A starting game sends the engine's "another app is initializing" message (WM_COPYDATA) to every window of ITS OWN desktop that carries
// the game's marker child, and each receiver releases and restores its GPU resources: the user's own game freezes about 10 s. A client started
// on another desktop of the same window station never finds those windows. One desktop per bridge session, created at the first launch and kept
// while a client started on it still runs; closed (CloseDesktop: the desktop goes away with its last process) after instances_close and at
// the end of the session. Clients of the session still see each other (they share the desktop).
std::mutex g_desk_mu;
HDESK g_desk = nullptr;
std::string g_desk_name;               // "gmod-mcp-<bridge pid>"
std::string g_desk_station;            // the window station of this process ("WinSta0" for a normal session)
std::atomic<int> g_desk_launching{0};  // launches in progress: the desktop is never closed under them

// The desktop the clients start on, created if needed. False with `err` when the system refuses.
bool private_desktop(std::string &name, std::string &station, std::string &err) {
    std::lock_guard<std::mutex> lk(g_desk_mu);
    if (!g_desk) {
        char st[256] = {};
        DWORD need = 0;
        HWINSTA ws = GetProcessWindowStation();
        if (!ws || !GetUserObjectInformationA(ws, UOI_NAME, st, sizeof st, &need)) std::strcpy(st, "WinSta0");
        std::string n = "gmod-mcp-" + std::to_string(GetCurrentProcessId());
        std::wstring wn = utf8_to_wide(n);
        HDESK d = CreateDesktopW(wn.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!d) {
            err = "CreateDesktop failed (error " + std::to_string(GetLastError()) + ")";
            return false;
        }
        g_desk = d;
        g_desk_name = n;
        g_desk_station = st;
    }
    name = g_desk_name;
    station = g_desk_station;
    return true;
}

// Closes the desktop when no client started on it runs any more (and no launch is about to use it). The processes that still run on it
// would keep it alive anyway: closing the handle is harmless, the next launch makes a new one.
void release_private_desktop_if_unused() {
    if (g_desk_launching.load() > 0) return;
    {
        std::lock_guard<std::mutex> lk(g_launch_mu);
        for (const auto &l : g_launched)
            if (l.private_desktop && l.h && WaitForSingleObject(l.h, 0) == WAIT_TIMEOUT) return;
    }
    std::lock_guard<std::mutex> lk(g_desk_mu);
    if (g_desk && g_desk_launching.load() == 0) {
        CloseDesktop(g_desk);
        g_desk = nullptr;
    }
}

// Session end (the clients were just terminated): drop the handle whatever runs.
void close_private_desktop() {
    std::lock_guard<std::mutex> lk(g_desk_mu);
    if (g_desk) {
        CloseDesktop(g_desk);
        g_desk = nullptr;
    }
}
#else
inline void release_private_desktop_if_unused() {}
inline void close_private_desktop() {}
#endif

void early_cleanup(const Launched &l);  // defined below

// Issue #58: a launch answer is read by a model, often again and again: what never changes or says "all is well" is left out unless
// verbose: true. `module` stays when it is not the shipped version (or unknown), `versions` when the server differs from the game.
void compact_launch(json &res, bool verbose) {
    if (verbose) return;
    for (const char *k : {"note", "next", "address", "found_by", "fps_note", "desktop_note"}) res.erase(k);
    if (res.contains("module") && res["module"].value("state", "") == "current") res.erase("module");
    if (res.contains("versions") && res["versions"].value("verdict", "") == "same") res.erase("versions");
    if (res.value("keep", true) == false) res.erase("keep");
    if (res.contains("lua_mount") && res["lua_mount"].is_null()) res.erase("lua_mount");
    if (res.value("kind", "") != "srcds") return;
    if (res.value("cheats", false)) res.erase("cheats");
    if (res.value("bench", true) == false) res.erase("bench");
    if (res.value("maxplayers", 0) == srcds::kDefaultMaxPlayers) res.erase("maxplayers");
}

// --- Issue #47: dedicated servers (instances_launch {kind: "srcds"}) ---
// A test server is a srcds_win64.exe of an installed Garry's Mod Dedicated Server (Steam app 4020), on loopback, in LAN mode, started below
// normal priority without a window. It is registered by its own module like a client (instances_list: mode srcds). It has no GPU: the
// FP7137 lock (launch / map load) does not apply to it, and it never takes a slot of that lock (docs/FP7137.md).
#ifdef _WIN32
srcds::Fs real_fs() {
    srcds::Fs f;
    f.is_file = [](const std::string &p) {
        std::error_code ec;
        return std::filesystem::is_regular_file(std::filesystem::u8path(p), ec);
    };
    f.is_dir = [](const std::string &p) {
        std::error_code ec;
        return std::filesystem::is_directory(std::filesystem::u8path(p), ec);
    };
    f.read = [](const std::string &p, std::string &out) {
        std::ifstream in(std::filesystem::u8path(p), std::ios::binary);
        if (!in) return false;
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    };
    return f;
}

std::string env_u8(const char *name) {
    const char *v = std::getenv(name);
    return v ? v : "";
}

// Steam's library folders (the Steam path of the registry, then libraryfolders.vdf).
std::vector<std::string> steam_libraries() {
    std::vector<std::string> libs;
    char buf[1024] = {};
    DWORD n = sizeof buf;
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, nullptr, buf, &n) != ERROR_SUCCESS) return libs;
    std::string steam = buf, vdf;
    libs.push_back(steam);
    if (plat::read_file(steam + "/steamapps/libraryfolders.vdf", vdf))
        for (const auto &p : srcds::vdf_library_paths(vdf)) libs.push_back(p);
    return libs;
}

// The places a SteamCMD install usually is (no machine of anyone in particular: the user's folder is remembered after a first launch).
std::vector<std::string> common_steamcmd_places() {
    std::vector<std::string> out{"C:\\steamcmd", "C:\\SteamCMD", "D:\\steamcmd", "D:\\SteamCMD"};
    for (const char *v : {"USERPROFILE", "ProgramFiles", "ProgramFiles(x86)", "LOCALAPPDATA"}) {
        std::string d = env_u8(v);
        if (!d.empty()) out.push_back(d + "\\steamcmd");
    }
    return out;
}

// The places to look in for the server, in order. GMOD_MCP_SRCDS_SEARCH (';'-separated folders) replaces the Steam libraries and the usual
// SteamCMD places (tests, unusual layouts); the remembered folders still come first.
std::vector<std::string> srcds_search_roots(const std::string &given) {
    std::string cached = cache_get("srcds_root").is_string() ? cache_get("srcds_root").get<std::string>() : "";
    std::string cached_cmd = cache_get("steamcmd").is_string() ? cache_get("steamcmd").get<std::string>() : "";
    std::vector<std::string> libs, common;
    std::string only = env_u8("GMOD_MCP_SRCDS_SEARCH");
    if (std::getenv("GMOD_MCP_SRCDS_SEARCH")) {
        size_t at = 0;
        while (at <= only.size()) {
            size_t e = only.find(';', at);
            if (e == std::string::npos) e = only.size();
            if (e > at) libs.push_back(only.substr(at, e - at));
            at = e + 1;
        }
    } else {
        libs = steam_libraries();
        common = common_steamcmd_places();
    }
    return srcds::search_roots(given, cached, cached_cmd, libs, common);
}

// Can this game port be used on loopback (TCP and UDP)? Tried by binding it.
bool port_free(int port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = true;
    for (int type : {SOCK_DGRAM, SOCK_STREAM}) {
        SOCKET s = ::socket(AF_INET, type, 0);
        if (s == INVALID_SOCKET) return false;
        if (::bind(s, (sockaddr *)&a, sizeof a) != 0) ok = false;
        ::closesocket(s);
        if (!ok) break;
    }
    return ok;
}
#endif

json launch_srcds(const json &args, const json &token) {
#ifndef _WIN32
    (void)args;
    (void)token;
    return tool_error("unsupported", "instances_launch {kind: \"srcds\"} is Windows only for now: on Linux start ./srcds_run_x64 -mcp ... (the gmod-mcp skill, section Dedicated server)");
#else
    const auto t_call = std::chrono::steady_clock::now();
    // Options of clients only: refused rather than ignored (the caller would believe they apply).
    for (const char *k : {"preset", "sound", "desktop", "fps_max", "fps_max_nofocus", "commands", "early_lua", "game_dir", "ignore_unhealthy", "ignore_low_memory"})
        if (args.contains(k)) return tool_error("invalid_params", std::string(k) + ": applies to kind \"client\" only, a dedicated server has no window, sound, frame cap or early Lua here");
    if (args.contains("allow_shadow") && !args.contains("lua_mount"))
        return tool_error("invalid_params", "allow_shadow: only with lua_mount");
    std::string mount_root;  // Issue #47: the Lua mount on a server (checked below, once the server folder is known)
    if (args.contains("lua_mount") && args["lua_mount"].is_string() && !args["lua_mount"].get<std::string>().empty()) {
        std::string oerr;
        if (!lua_mount::normalize_root(args["lua_mount"].get<std::string>(), mount_root, oerr)) return tool_error("invalid_params", "lua_mount: " + oerr);
    }
    const int count = args.value("count", 1);
    const std::string map = args.value("map", "gm_construct"), owner = args.value("owner", "");
    const bool keep = args.value("keep", false);
    const double timeout = args.value("timeout_s", 180.0);
    const int bots = args.value("bots", 0);
    int maxplayers = 0;
    {
        std::string se = srcds::check_slots(args.contains("maxplayers"), args.value("maxplayers", 0), bots, maxplayers);
        if (!se.empty()) return tool_error("invalid_params", se);
    }
    std::vector<std::string> extra_args;
    if (args.contains("launch_args")) {
        std::string ae = launchopts::check_launch_args(args["launch_args"], extra_args);
        if (ae.empty()) ae = srcds::check_extra_args(extra_args);
        if (!ae.empty()) return tool_error("invalid_params", ae);
    }
    // The game's own version (read only: the game updates itself through Steam, a SteamCMD server does not) and the server's.
    const srcds::Fs fs = real_fs();
    auto read_text = [&](const std::string &path) {
        std::string t;
        if (!fs.read(path, t)) t.clear();
        return t;
    };
    std::string game_how, game_root_dir = find_game_root("", game_how);
    const srcds::SteamInf game_inf = game_root_dir.empty() ? srcds::SteamInf() : srcds::parse_steam_inf(read_text(game_root_dir + "/garrysmod/steam.inf"));
    auto cached_str = [](const char *key) { return cache_get(key).is_string() ? cache_get(key).get<std::string>() : std::string(); };
    // The server folder: the argument (the only place), else what was remembered, Steam's libraries and the usual SteamCMD places.
    const std::string given = args.value("server_dir", "");
    std::vector<std::string> roots = srcds_search_roots(given);
    srcds::Found found;
    std::string cached_root = cached_str("srcds_root");
    if (given.empty() && !cached_root.empty()) {
        found = srcds::find_server({cached_root}, fs);
        if (!found.dir.empty()) found.how = "remembered from an earlier launch or status (bridge-cache.json srcds_root): " + found.dir;
    }
    if (found.dir.empty()) {
        srcds::Found f2 = srcds::find_server(roots, fs);
        if (!f2.dir.empty() || found.only_32.empty()) found = f2;
    }
    if (found.dir.empty()) {
        std::string places;
        json searched = json::array();
        for (const auto &r : roots) {
            places += (places.empty() ? "" : "; ") + r;
            searched.push_back(r);
        }
        std::string msg = given.empty() ? "no Garry's Mod dedicated server found (looked in: " + (places.empty() ? std::string("nowhere: no Steam library, no SteamCMD place") : places) + "). "
                                        : "server_dir " + given + " is not a dedicated server folder (it needs " + srcds::kExe + " next to a garrysmod folder). ";
        if (!found.only_32.empty())
            msg += "A server was found in " + found.only_32 + " but it is the 32-bit branch (no " + srcds::kExe + "): the module is 64-bit, the server must be (re)installed with SteamCMD `+app_update 4020 -beta x86-64`. ";
        msg += "Install one: load the gmod-mcp plugin skill, section \"Dedicated server (srcds)\": it installs Steam app 4020 with SteamCMD after asking the user (several GB), "
               "then records the folder with instances_launch {kind: \"srcds\", server_dir}. If one exists already, pass server_dir (the folder holding " + std::string(srcds::kExe) + "). Nothing was started.";
        // For the skill: what to compare a fresh install with (the game's version), and how it is installed.
        json err{{"code", "srcds_not_found"}, {"message", msg},
                 {"details", {{"searched", searched},
                              {"game_version", game_inf.known() ? json(game_inf.patch) : json(nullptr)},
                              {"steamcmd", cached_str("steamcmd").empty() ? json(nullptr) : json(cached_str("steamcmd"))},
                              {"install_command", "steamcmd +force_install_dir \"<server folder>\" +login anonymous +app_update 4020 -beta x86-64 validate +quit"}}}};
        return tool_text(json{{"error", err}}, true);
    }
    std::string root = found.dir;
    for (auto &c : root)
        if (c == '/') c = '\\';
    std::string exe = root;
    while (!exe.empty() && exe.back() == '\\') exe.pop_back();
    exe += std::string("\\") + srcds::kExe;
    if (gamedir::pe_machine(exe) != gamedir::kMachineX64)
        return tool_error("srcds_not_found", exe + " is not a 64-bit program: the module is 64-bit. Reinstall the server with SteamCMD `+app_update 4020 -beta x86-64` (gmod-mcp skill, section Dedicated server).");
    ModuleCheck module_chk = check_installed_module(root);
    if (module_chk.verdict.outdated() && !args.value("ignore_outdated_module", false)) return module_outdated_result(module_chk, root, true);
    auto list_instances = [](double read_timeout_s) {
        QuickConnect quick;
        return game_call("instances_list", json::object(), read_timeout_s);
    };
    json peers_list = list_instances(3);
    if (g_conflict && peers_list.is_object() && peers_list.value("error", json::object()).value("code", "") == "port_conflict") {
        for (int i = 0; i < 25 && !g_found_port; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return tool_error("port_conflict", "instances_launch refused: " + port_conflict_text() + " Nothing was started: a server launched now would register with whatever answers on that port, "
                                                          "and this bridge could not see it.");
    }
    if (!mount_root.empty()) {
        std::string code, inside = lua_mount::refuse_mount(mount_root, root + "/garrysmod", args.value("allow_shadow", false), &code);
        if (!inside.empty()) return tool_error(code, "lua_mount: " + inside);
    }
    std::vector<int> ports = srcds::pick_ports(count, srcds::kFirstGamePort, port_free);
    if ((int)ports.size() != count) return tool_error("launch_failed", "no " + std::to_string(count) + " free game ports on 127.0.0.1 from " + std::to_string(srcds::kFirstGamePort) + ". Nothing was started.");
    srcds::Options so;
    so.map = map;
    so.maxplayers = maxplayers;
    so.cheats = args.value("cheats", true);
    so.bench = args.value("bench", false);
    so.mcp_base_port = g_port;
    so.owner_token = owner.empty() ? "" : launchopts::encode_owner(owner);
    so.extra = extra_args;
    std::vector<Launched> started;
    auto abort_started = [&] {
        for (auto &st : started) {
            TerminateProcess(st.h, 0);
            WaitForSingleObject(st.h, 1000);
            CloseHandle(st.h);
        }
        started.clear();
    };
    // One server on `game_port` (also the replacement of a silent one, Issue #55). "" or why it could not be started.
    auto spawn = [&](int game_port, Launched &l) -> std::string {
        so.game_port = game_port;
        std::wstring wcmd = utf8_to_wide("\"" + exe + "\" " + srcds::command_line(so)), wdir = utf8_to_wide(root);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;  // -console gives it a console: hidden, it needs no window on the user's desktop
        PROCESS_INFORMATION pi{};
        HANDLE job = keep ? nullptr : client_job();  // ends with the bridge unless keep: true
        // Below normal priority (the machine is shared).
        DWORD flags = BELOW_NORMAL_PRIORITY_CLASS | (job ? CREATE_SUSPENDED : 0);
        if (!CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, FALSE, flags, nullptr, wdir.c_str(), &si, &pi)) {
            DWORD cpe = GetLastError();
            return "CreateProcess failed (error " + std::to_string(cpe) + ") for " + exe;
        }
        if (job) {
            AssignProcessToJobObject(job, pi.hProcess);
            ResumeThread(pi.hThread);
        }
        CloseHandle(pi.hThread);
        l = Launched();
        l.srcds = true;
        l.pid = pi.dwProcessId;
        l.h = pi.hProcess;
        l.keep = keep;
        l.owner = owner;
        l.root = root;
        l.slot = std::make_shared<EndSlot>();
        return "";
    };
    const auto t_procs = std::chrono::steady_clock::now();
    auto since_procs = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t_procs).count(); };
    for (int i = 0; i < count; ++i) {
        Launched l;
        std::string se = spawn(ports[i], l);
        if (!se.empty()) {
            abort_started();
            return tool_error("launch_failed", se);
        }
        started.push_back(l);
    }
    {
        std::lock_guard<std::mutex> lk(g_launch_mu);
        for (auto &l : started) g_launched.push_back(l);
    }
    progress(token, 0, count, std::to_string(count) + " server(s) started, waiting for them to load " + map);
    // Ready = registered with the coordinator, on the map, not loading. No settle delay and no lock: nothing here can disturb a game's GPU.
    auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    std::map<uint32_t, json> seen, ready;
    std::map<uint32_t, double> ready_at;                  // from the start of the server's own process
    std::vector<double> born((size_t)count, 0.0);         // when each process was started, after t_procs (a replacement: later)
    std::vector<char> replaced_slot((size_t)count, 0);
    json replaced = json::array();                        // Issue #55: {pid, by_pid, after_s}
    // Issue #55: a server still silent long after its siblings is stuck (gmod-mcp did not load in it). The tests shorten the limits.
    srcds::SilentRules silent_rules;
    if (const char *e = std::getenv("GMOD_MCP_SRCDS_SILENT_S")) {
        silent_rules.floor_s = silent_rules.alone_s = std::max(0.5, std::atof(e));
        silent_rules.alone_share = 0;
        silent_rules.min_left_s = silent_rules.alone_left_s = 1;
    }
    const double kConflictGiveUpS = 10.0;
    double conflict_since = -1;
    while ((int)ready.size() < count && elapsed() < timeout && !(conflict_since >= 0 && elapsed() - conflict_since > kConflictGiveUpS)) {
        json lst = list_instances(5);
        if (g_conflict) {
            if (conflict_since < 0) conflict_since = elapsed();
        } else {
            conflict_since = -1;
        }
        note_instances(lst);
        for (const auto &in : lst.value("instances", json::array()))
            for (auto &l : started)
                if (in.value("pid", 0u) == l.pid && in.value("state", "") != "crashed") {
                    if (!seen.count(l.pid)) {
                        l.id = in.value("id", "");
                        progress(token, (double)ready.size(), count, l.id + " answers, loading");
                    }
                    seen[l.pid] = in;
                    if (!ready.count(l.pid) && in.value("map", "") == map && !in.value("loading", false)) {
                        ready[l.pid] = in;
                        ready_at[l.pid] = since_procs() - born[(size_t)(&l - started.data())];
                        progress(token, (double)ready.size(), count, l.id + " ready");
                    }
                }
        for (auto &l : started)
            if (WaitForSingleObject(l.h, 0) == WAIT_OBJECT_0 && !ready.count(l.pid)) {
                json alive_sibs = json::array();
                std::string sib_text;
                for (auto &o : started) {
                    if (&o == &l || WaitForSingleObject(o.h, 0) != WAIT_TIMEOUT) continue;
                    json x{{"pid", o.pid}, {"state", ready.count(o.pid) ? "ready" : "still starting"}};
                    if (seen.count(o.pid)) x["instance"] = seen[o.pid].value("id", "");
                    alive_sibs.push_back(x);
                    sib_text += (sib_text.empty() ? "" : ", ") + std::string("pid ") + std::to_string(o.pid);
                }
                json ce = launched_crash_error(l);
                if (ce.is_null()) ce = json{{"code", "launch_failed"}, {"message", "server pid " + std::to_string(l.pid) + " exited during startup (see " + root + "\\garrysmod\\console.log if it exists; a port, a missing map or a broken addon are the usual causes)"}};
                json res_err{{"error", ce}};
                if (!replaced.empty()) res_err["replaced"] = replaced;
                if (!alive_sibs.empty()) {
                    if (!ce.contains("details") || !ce["details"].is_object()) ce["details"] = json::object();
                    ce["details"]["still_running"] = alive_sibs;
                    res_err["error"] = ce;
                    res_err["warning"] = "the other server(s) of this call are NOT closed and keep running: " + sib_text + ". Close them with instances_close {pids: [...]}" +
                                         (owner.empty() ? "" : " or instances_close {owner: \"" + owner + "\"}") + ", or they leak.";
                }
                return tool_text(res_err, true);
            }
        // Issue #55: replace a silent server once. Only on a directory that was read: an unreachable one says nothing about silence.
        const bool listed = !g_conflict && lst.contains("instances") && lst["instances"].is_array() && !lst.contains("error");
        for (size_t i = 0; listed && i < started.size(); ++i) {
            Launched &l = started[i];
            if (ready.count(l.pid) || seen.count(l.pid) || WaitForSingleObject(l.h, 0) != WAIT_TIMEOUT) continue;
            srcds::Waiting w;
            w.elapsed_s = since_procs() - born[i];
            w.left_s = timeout - elapsed();
            w.replaced = replaced_slot[i] != 0;
            w.count = count;
            for (size_t k = 0; k < started.size(); ++k)
                if (k != i && ready_at.count(started[k].pid)) w.sibling_ready_s.push_back(ready_at[started[k].pid]);
            if (!srcds::replace_silent(w, silent_rules)) continue;
            const uint32_t old_pid = l.pid;
            {
                // Taken under the lock: a server instances_close removed meanwhile is gone on purpose, never started again.
                std::lock_guard<std::mutex> lk(g_launch_mu);
                auto it = std::find_if(g_launched.begin(), g_launched.end(), [&](const Launched &g) { return g.pid == old_pid; });
                if (it == g_launched.end()) continue;
                TerminateProcess(it->h, 0);
                WaitForSingleObject(it->h, 5000);
                CloseHandle(it->h);
                g_launched.erase(it);
            }
            replaced_slot[i] = 1;
            auto taken = [&](int p) {
                for (size_t k = 0; k < ports.size(); ++k)
                    if (k != i && ports[k] == p) return true;
                return false;
            };
            // The same game port when it is free again (a moment after the process ended), else the next free one.
            int port = ports[i];
            for (int t = 0; t < 20 && !port_free(port); ++t) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!port_free(port)) {
                std::vector<int> other = srcds::pick_ports(1, srcds::kFirstGamePort, [&](int p) { return !taken(p) && port_free(p); });
                if (!other.empty()) port = other[0];
            }
            Launched next;
            std::string se = spawn(port, next);
            if (!se.empty()) {
                json res_err{{"error", {{"code", "launch_failed"}, {"message", "server pid " + std::to_string(old_pid) + " never answered and was terminated, but its replacement did not start: " + se +
                                                                                   ". The other server(s) of this call keep running: instances_close {owner} or {pids}."}}},
                             {"replaced", replaced}};
                return tool_text(res_err, true);
            }
            ports[i] = port;
            born[i] = since_procs();
            l = next;
            {
                std::lock_guard<std::mutex> lk(g_launch_mu);
                g_launched.push_back(next);
            }
            replaced.push_back(json{{"pid", old_pid}, {"by_pid", next.pid}, {"after_s", std::round(w.elapsed_s * 10) / 10}});
            progress(token, (double)ready.size(), count, "server pid " + std::to_string(old_pid) + " never answered: replaced by pid " + std::to_string(next.pid));
        }
        if ((int)ready.size() < count) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const double ready_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_procs).count();
    {
        std::lock_guard<std::mutex> lk(g_launch_mu);
        for (auto &g : g_launched)
            for (auto &l : started)
                if (g.pid == l.pid) g.id = l.id;
    }
    // The servers of this call that are ready: all of them, or (on a timeout) the ones the caller can still use.
    std::vector<size_t> up;
    for (size_t i = 0; i < started.size(); ++i)
        if (ready.count(started[i].pid)) up.push_back(i);
    const bool timed_out = (int)up.size() < count;
    // Remember where the server is (and steamcmd.exe when it sits near it): the next launch needs no server_dir.
    if (!up.empty()) cache_put("srcds_root", root), remember_place(root);
    {
        // steamcmd.exe: the remembered one while it exists, else one near the server (steamapps/common/<server> sits in a SteamCMD folder: up to
        // three folders up) or in the usual places (not when the search is limited by GMOD_MCP_SRCDS_SEARCH).
        std::string cmd = cached_str("steamcmd");
        if (cmd.empty() || !fs.is_file(cmd)) {
            std::vector<std::string> near_dirs{root, parent_of(root), parent_of(parent_of(root)), parent_of(parent_of(parent_of(root)))};
            if (!std::getenv("GMOD_MCP_SRCDS_SEARCH"))
                for (const auto &c : common_steamcmd_places()) near_dirs.push_back(c);
            cmd = srcds::find_steamcmd(near_dirs, fs);
            if (!cmd.empty()) cache_put("steamcmd", cmd);
        }
    }
    // Lua mount (Issue #47): the module is loaded by the server's own autorun during the first map load, so the first map ran the installed Lua.
    // Mount the folder, load the map again (servers are outside the FP7137 lock), and check what the engine reports, like for a client.
    std::vector<json> mount_res(started.size());
    if (!mount_root.empty()) {
        progress(token, (double)up.size(), count, "mounting " + mount_root + " and reloading the map");
        std::vector<std::thread> th;
        for (size_t i : up)
            th.emplace_back([&, i] {
                json ap = game_call("lua_mount", json{{"instance", started[i].id}, {"path", mount_root}}, 30);
                json v = lua_mount_verdict(mount_root, ap);
                if (!ap.contains("error")) {
                    json ml = game_call("map_load", json{{"instance", started[i].id}, {"map", map}, {"timeout_s", 120}}, 150);
                    if (ml.contains("error")) {
                        v["map_reloaded"] = false;
                        v["map_reload_error"] = ml["error"];
                    } else {
                        v = lua_mount_verdict(mount_root, game_call("lua_mount", json{{"instance", started[i].id}}, 20));
                        v["map_reloaded"] = true;
                    }
                }
                mount_res[i] = v;
            });
        for (auto &t : th) t.join();
    }
    // Bots: the module's own bots_add on each server (a console `bot` before the map would do nothing).
    std::vector<json> bot_res(started.size());
    if (bots > 0 && !up.empty()) {
        progress(token, (double)up.size(), count, "adding " + std::to_string(bots) + " bot(s) on each server");
        std::vector<std::thread> th;
        for (size_t i : up)
            th.emplace_back([&, i] { bot_res[i] = game_call("bots_add", json{{"n", bots}, {"instance", started[i].id}}, 30); });
        for (auto &t : th) t.join();
    }
    json results = json::array();
    bool all_ok = true;
    for (size_t i : up) {
        const json &in = ready[started[i].pid];
        json e{{"instance", started[i].id}, {"pid", started[i].pid}, {"port", in.value("port", 0)}, {"game_port", ports[i]}, {"map", map}, {"load_s", std::round(ready_at[started[i].pid] * 10) / 10}};
        if (!owner.empty()) e["owner"] = owner;
        for (const auto &r : replaced)
            if (r.value("by_pid", 0u) == started[i].pid) e["replaced_pid"] = r["pid"];
        if (!mount_root.empty()) {
            e["lua_mount"] = mount_res[i];
            if (!mount_res[i].value("active", false) || mount_res[i].value("map_reloaded", false) == false) all_ok = false;
        }
        if (bots > 0) {
            bool ok = !bot_res[i].contains("error");
            all_ok = all_ok && ok;
            e["bots"] = ok ? json(bots) : json(0);
            if (!ok) e["bots_error"] = bot_res[i]["error"];
        }
        results.push_back(e);
    }
    if (timed_out) {
        json silent = json::array(), loading = json::array(), answered = json::array();
        for (auto &l : started) {
            if (ready.count(l.pid)) answered.push_back(json{{"instance", l.id}, {"pid", l.pid}});
            else if (seen.count(l.pid)) loading.push_back(json{{"instance", l.id}, {"pid", l.pid}});
            else silent.push_back(l.pid);
        }
        json terr{{"code", "timeout"},
                  {"message", std::to_string(ready.size()) + " of " + std::to_string(count) + " servers ready on " + map + " within " + std::to_string((int)std::min(timeout, elapsed() + 0.5)) +
                                  " s (still loading the map, or gmod-mcp did not load in them: see garrysmod/data/mcpagent/last_crash.txt (before module 0.3.11, a server killed while gmod-mcp was loading made the next one skip it once: relaunch), "
                                  "launch_args [\"-condebug\"] writes garrysmod/console.log (one file for every server of the folder), and check that garrysmod/lua/autorun/server/mcpagent_boot.lua and "
                                  "lua/bin/" + module_file_name() + " are installed). They keep running: close them with instances_close {pids}." +
                                  (g_conflict ? " port_conflict: " + port_conflict_text() : "")}};
        std::string note;
        for (const auto &e : results) note += (note.empty() ? "" : ", ") + e.value("instance", std::string("?")) + " (pid " + std::to_string(e.value("pid", 0u)) + ")";
        if (!note.empty()) terr["message"] = terr["message"].get<std::string>() + " Ready and usable now (see instances): " + note + ".";
        for (const auto &r : replaced)
            terr["message"] = terr["message"].get<std::string>() + " Server pid " + std::to_string(r.value("pid", 0u)) + " never answered and was replaced once by pid " + std::to_string(r.value("by_pid", 0u)) + ".";
        json res{{"error", terr}, {"instances", results}, {"silent_pids", silent}, {"loading", loading}, {"answered", answered}};
        if (!replaced.empty()) res["replaced"] = replaced;
        return tool_text(res, true);
    }
    json res{{"kind", "srcds"}, {"instances", results}, {"server_dir", root}, {"found_by", found.how}, {"keep", keep}, {"maxplayers", maxplayers},
             {"cheats", so.cheats}, {"bench", so.bench}, {"address", "127.0.0.1"},
             {"note", "dedicated test servers on loopback (-ip 127.0.0.1, +sv_lan 1): never public. Pass `instance` to target one; instances_close when done."},
             {"next", "Pass `instance` to target one, or instance_select to make one the default; instances_close when done."}};
    if (!extra_args.empty()) res["launch_args"] = extra_args;
    if (!mount_root.empty()) res["lua_mount"] = mount_root;
    if (!replaced.empty()) res["replaced"] = replaced;
    res["duration_s"] = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_call).count();
    res["load_s"] = ready_s;
    {
        res["module"] = module_json(module_chk);
        std::string w;
        if (module_chk.verdict.outdated())
            w = "the gmod-mcp module installed in the server folder (" + (module_chk.verdict.installed.empty() ? std::string("an older release") : module_chk.verdict.installed) +
                ") is outdated against the one this plugin ships (" + module_chk.verdict.shipped + "): started anyway (ignore_outdated_module). " + module_update_steps(module_chk, root);
        else if (module_chk.verdict.state == modcheck::State::Missing)
            w = "no module file in " + module_chk.installed_file + ": the servers only answered because an addon carries the module. The shipped one is " + module_chk.shipped_file + ".";
        if (!w.empty()) res["warning"] = w;
    }
    // The server against the game: warned about, never refused (the owner decides: the update is a download).
    {
        const srcds::SteamInf srv_inf = srcds::parse_steam_inf(read_text(root + "\\garrysmod\\steam.inf"));
        const std::string buildid = srcds::manifest_buildid(read_text(root + "\\steamapps\\appmanifest_4020.acf"));
        const srcds::Freshness fr = srcds::compare_inf(srv_inf, game_inf);
        auto inf_json = [](const srcds::SteamInf &i) {
            json j{{"patch", i.patch}};
            if (!i.client.empty()) j["client"] = i.client;
            if (!i.server.empty()) j["server"] = i.server;
            return j;
        };
        json vs{{"server", srv_inf.known() ? inf_json(srv_inf) : json::object()}, {"game", game_inf.known() ? inf_json(game_inf) : json(nullptr)}, {"verdict", srcds::freshness_name(fr)}};
        if (!buildid.empty()) vs["server"]["buildid"] = buildid;
        auto warn = [&](const std::string &w) { res["warning"] = res.contains("warning") ? json(res["warning"].get<std::string>() + " " + w) : json(w); };
        if (fr == srcds::Freshness::ServerOlder) {
            std::string cmd = srcds::update_command(root, cached_str("steamcmd"));
            res["server_outdated"] = true;
            res["update_command"] = cmd;
            warn("the dedicated server (" + srv_inf.patch + ") is older than the game (" + game_inf.patch + "): a SteamCMD server does not update itself, the game does through Steam, so tests may "
                 "behave differently from the client. Started anyway. To update it (a download of several GB: ask the user first, close the servers first; this bridge never runs SteamCMD): " + cmd);
        } else if (fr == srcds::Freshness::Unknown) {
            res["server_outdated"] = nullptr;
            std::string why = !game_inf.known() ? "the game's garrysmod/steam.inf could not be read (" + (game_root_dir.empty() ? std::string("game folder not found: ") + game_how : game_root_dir + "/garrysmod/steam.inf") + ")"
                                                : "the server's garrysmod/steam.inf has no PatchVersion (" + root + ")";
            vs["note"] = why + ": whether the server is up to date is unknown";
            warn("cannot tell whether the dedicated server is as recent as the game: " + why + ".");
        } else {
            res["server_outdated"] = false;
        }
        res["versions"] = vs;
    }
    if (!all_ok) {
        std::string why;
        for (const auto &e : results)
            if (e.contains("bots_error")) why += (why.empty() ? "" : "; ") + e.value("instance", std::string("a server")) + ": bots_add failed";
            else if (e.contains("lua_mount") && (!e["lua_mount"].value("active", false) || !e["lua_mount"].value("map_reloaded", false)))
                why += (why.empty() ? "" : "; ") + e.value("instance", std::string("a server")) + ": lua_mount not active (" + e["lua_mount"].value("error", std::string("the map was not reloaded")) + ")";
        res["error"] = json{{"code", "launch_incomplete"}, {"message", "the servers were started (see instances), but not everything you asked for worked: " + why}};
    }
    compact_launch(res, args.value("verbose", false));
    json out_res = tool_text(res, !all_ok);
    fp7137::annotate_result(out_res, 0, "", {}, false);  // issue #41: every launch answer says what it waited (nothing: servers are outside the FP7137 lock)
    return out_res;
#endif
}


json launch_tool(const json &args, const json &token) {
    if (args.value("kind", "client") == "srcds") return launch_srcds(args, token);  // Issue #47
    for (const char *k : {"server_dir", "bots", "cheats", "bench"})  // Issue #47: options of kind "srcds" only
        if (args.contains(k)) return tool_error("invalid_params", std::string(k) + ": applies to kind \"srcds\" (a dedicated server) only");
#ifndef _WIN32
    (void)args;
    (void)token;
    return tool_error("unsupported", "instances_launch is Windows only for now: on Linux start the client with steam -applaunch 4000 -mcp -multirun ...");
#else
    const auto t_call = std::chrono::steady_clock::now();  // issue #41: duration_s of the whole call
    int count = args.value("count", 1);
    std::string preset = args.value("preset", "light");
    // Issue #14: by default the clients run on a private desktop of this session; there nobody sees them, so they are silent unless asked.
    bool private_desk = args.value("desktop", "private") != "shared";
    bool sound = args.value("sound", !private_desk), keep = args.value("keep", false);
    double timeout = args.value("timeout_s", 180.0);
    std::string map = args.value("map", "");
    std::string owner = args.value("owner", "");
    // Issue #10: pass-through options, checked before anything starts (the schema already checked the types and bounds).
    int fps_cap = preset == "normal" ? 30 : 20, fps_cap_nofocus = fps_cap;
    bool fps_custom = args.contains("fps_max") || args.contains("fps_max_nofocus");
    for (const char *key : {"fps_max", "fps_max_nofocus"}) {
        if (!args.contains(key)) continue;
        std::string fe = launchopts::fps_error(args[key], key);
        if (!fe.empty()) return tool_error("invalid_params", fe);
    }
    if (args.contains("fps_max")) fps_cap = fps_cap_nofocus = (int)std::lround(args["fps_max"].get<double>());  // the unfocused cap follows...
    if (args.contains("fps_max_nofocus")) fps_cap_nofocus = (int)std::lround(args["fps_max_nofocus"].get<double>());  // ...unless given
    std::vector<std::string> startup_cmds, extra_args;
    if (args.contains("commands")) {
        std::string ce = launchopts::check_commands(args["commands"], startup_cmds);
        if (!ce.empty()) return tool_error("invalid_params", ce);
    }
    if (args.contains("launch_args")) {
        std::string ae = launchopts::check_launch_args(args["launch_args"], extra_args);
        if (!ae.empty()) return tool_error("invalid_params", ae);
    }
    // Issue #20: Lua that runs before the addons.
    std::string early_lua = args.value("early_lua", "");
    {
        std::string ee = earlylua::check_early_lua(early_lua);
        if (!ee.empty()) return tool_error("invalid_params", ee);
    }
    // Checked before anything starts: a bad folder must not leave clients behind.
    std::string mount_root;
    if (args.contains("lua_mount") && args["lua_mount"].is_string() && !args["lua_mount"].get<std::string>().empty()) {
        std::string oerr;
        if (!lua_mount::normalize_root(args["lua_mount"].get<std::string>(), mount_root, oerr)) return tool_error("invalid_params", "lua_mount: " + oerr);
    }
    std::string how, root = find_game_root(args.value("game_dir", ""), how);
    if (root.empty()) {
        // Issue #4: the 64-bit game is gmod_win64.exe at the root (older installs) or bin/win64/gmod.exe (current ones).
        std::string given = args.value("game_dir", "");
        return tool_error("game_not_found", "Garry's Mod not found (" + how + "): pass game_dir, the folder holding gmod_win64.exe or bin/win64/gmod.exe (the gmod-mcp skill explains how to find it)" +
                                                (given.empty() ? "" : "; " + gamedir::missing_exe_message(given)));
    }
    if (!mount_root.empty()) {
        std::string code, inside = lua_mount::refuse_mount(mount_root, root + "/garrysmod", args.value("allow_shadow", false), &code);
        if (!inside.empty()) return tool_error(code, "lua_mount: " + inside);
    }
    // Issue #13: the module installed in this game folder against the one this bridge ships, before anything starts (a client of an older module
    // starts, answers, and only then says "version mismatch": the launch, its settle delay and its map load are wasted).
    ModuleCheck module_chk = check_installed_module(root);
    if (module_chk.verdict.outdated() && !args.value("ignore_outdated_module", false)) return module_outdated_result(module_chk, root, false);
    json peers_list = game_call("instances_list", json::object(), 3);  // an unreachable game is an error object: no ids
    // Issue #5 (live verification of 0.3.7): a program that is not gmod-mcp holds the base port. The module takes the next free port, which
    // this bridge never looks at (every call goes through the base port): the clients would start, never be seen and the launch would fail
    // `timeout` after its whole budget. Refused up front, nothing started, with the way out.
    if (g_conflict && peers_list.is_object() && peers_list.value("error", json::object()).value("code", "") == "port_conflict") {
        for (int i = 0; i < 25 && !g_found_port; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the probe of the next ports runs in the background
        return tool_error("port_conflict", "instances_launch refused: " + port_conflict_text() + " Nothing was started: a client launched now would register with whatever answers on that port, "
                                                          "and this bridge could not see it.");
    }
    // Issue #8 (chaos test G1): a frozen client blocks a new one from registering: refuse up front, with the way out.
    if (!args.value("ignore_unhealthy", false)) {
        json bad = unhealthy_peers(peers_list);
        if (!bad.empty()) {
            std::string pids;
            for (const auto &u : bad) pids += (pids.empty() ? "" : ", ") + std::to_string(u.value("pid", 0u));
            return tool_text(json{{"error", {{"code", "peer_unhealthy"},
                                            {"message", "a running client is stuck: " + describe_unhealthy(bad) + ". A client frozen as a whole (or mid-load) keeps a new client from "
                                                        "registering (engine FP7137 handshake): the launch would time out with `0 of N clients answered`. Close it first "
                                                        "(instances_close {pids: [" + pids + "]} for a client this session started, or game_terminate {instance}), or pass "
                                                        "ignore_unhealthy: true to start anyway. Nothing was started."},
                                            {"details", {{"unhealthy", bad}}}}}},
                             true);
        }
    }
    // Issue #8: memory first. A machine out of commit crashes every game on it (11 clients, 1.8 GB free: all died, no dump).
    {
        lowmem::Memory mem = lowmem::current();
        if (mem.known && !args.value("ignore_low_memory", false)) {
            std::set<uint32_t> alive;
            for (const auto &e : peers_list.value("instances", json::array()))
                if (e.is_object() && e.value("state", "") != "crashed" && e.value("mode", "client") != "srcds") alive.insert(e.value("pid", 0u));
            {
                std::lock_guard<std::mutex> lk(g_launch_mu);
                for (const auto &l : g_launched)
                    if (l.h && WaitForSingleObject(l.h, 0) == WAIT_TIMEOUT) alive.insert(l.pid);
            }
            alive.erase(0u);
            // Issue #8 (chaos test G4): clients other sessions started that have not registered yet are not in the directory: count the
            // game's processes too (the union by pid, so a registered one is not counted twice), and report both numbers.
            int registered = (int)alive.size();
            std::string gexe = gamedir::find_game_exe(root);
            std::set<uint32_t> procs = gexe.empty() ? std::set<uint32_t>() : game_process_pids(gexe);
            alive.insert(procs.begin(), procs.end());
            lowmem::Verdict lv = lowmem::check_launch(mem, count, (int)alive.size(), false, registered, (int)procs.size());
            if (lv.refuse) return tool_text(json{{"error", {{"code", "low_memory"}, {"message", lv.message}, {"details", lv.details}}}}, true);
        }
    }
    // Issue #20: early_lua folders of clients that are gone (killed with their bridge) are removed; a live client's folder is kept.
    {
        std::vector<std::string> live;
        {
            std::lock_guard<std::mutex> lk(g_launch_mu);
            for (const auto &l : g_launched)
                if (!l.early_dir.empty()) live.push_back(std::filesystem::u8path(l.early_dir).filename().u8string());
        }
        std::error_code tec;
        auto tmp = std::filesystem::temp_directory_path(tec);
        if (!tec) earlylua::sweep_dir((tmp / "gmod-mcp-early").u8string(), earlylua::kSweepHours, live);
    }
    // Fixed option set (no free arguments). The light preset comes from measurements of what actually saves CPU and
    // memory per client.
    // -mcp_test_client marks the game as one of ours: the module gives the archived convars below back to the user's
    // values before a clean quit (they would otherwise be saved into the config.cfg the user's own game shares).
    std::string opts = "-multirun -mcp -mcp_test_client -windowed -novid +engine_no_focus_sleep 0 +snd_mute_losefocus 0";
    // A bridge on another base port (GMOD_MCP_PORT / --port) starts its clients on that port: without it they register on 27080,
    // where this bridge cannot see them, and join whatever cluster runs there. Among the fixed options, so the caller's
    // launch_args still come right after -dxlevel / -nosound.
    if (g_port != 27080) opts += " -mcpport " + std::to_string(g_port);
    // Issue #10: the preset's frame cap, or the one requested. Narrower than 640 crashes the client.
    opts += " -w 640 -h 360 +fps_max " + std::to_string(fps_cap) + " +fps_max_nofocus " + std::to_string(fps_cap_nofocus);
    // The engine writes the video mode (HKCU\Software\Valve\Source\garrysmod\Settings: ScreenWidth, ScreenHeight,
    // ScreenMSAA, ...) at startup and at exit, which would overwrite the user's own resolution with 640x360. Both
    // writes are skipped when -dxlevel is on the command line (engine.dll, read-only disassembly 2026-11-15), and with
    // it the stored settings are not read either. 95 is the level the engine itself keeps on current hardware
    // (DXLevel_V1 = 0x5f), so rendering is unchanged. No graphics option other than that one is added (mat_* convars
    // are archived into cfg/config.cfg, shared with the user's game, for little gain).
    opts += " -dxlevel 95";
    if (!sound) opts += " -nosound";
    // The folder was checked: no quote or line break can end the argument.
    if (!mount_root.empty()) opts += " -mcp_lua_mount \"" + mount_root + "\"" + (args.value("allow_shadow", false) ? " -mcp_lua_mount_allow_shadow" : "");
    // Issue #10: the extra tokens (validated: no space, quote or ';'), after ours so that a `+convar` of theirs wins; then the
    // names of the convars they and the commands may change, which the module gives back to the user's values before a
    // clean quit (an older module ignores this option).
    for (const auto &t : extra_args) opts += " " + t;
    // Issue #8 (chaos test G3): the owner label rides on the command line (encoded: no space, quote or ';') and in the module's
    // heartbeat, so instances_list names it and a later bridge session can close this client by owner even with keep: true.
    if (!owner.empty()) opts += " -mcp_owner " + launchopts::encode_owner(owner);
    std::vector<std::string> restore = launchopts::restore_names(startup_cmds, extra_args);
    if (!restore.empty()) opts += " -mcp_restore_convars " + launchopts::join_list(restore);
    SetEnvironmentVariableA("SteamAppId", "4000");
    SetEnvironmentVariableA("SteamGameId", "4000");
    std::string exe = gamedir::find_game_exe(root);  // Issue #4: gmod_win64.exe or bin/win64/gmod.exe
    for (auto &c : exe)
        if (c == '/') c = '\\';
    // FP7137: wait while a map loads in any game (shared lock), then hold the launch slot while the processes are created.
    fp7137::Gate fp_gate;  // FP7137
    fp_gate.enter(fp7137::Kind::Launch, "launch", timeout, 60, nullptr, [&](double w, const std::string &why) { progress(token, w, 0, why); }, [] { return fp7137_loading_games(); });  // FP7137 (issue #7: also waits for loads no bridge saw)
    if (!fp_gate.ok()) return retry_later(fp_gate.error_result(), "instances_launch", args, 180.0);  // FP7137
    if (fp_gate.waited_s() > 0) g_fp7137_progress_offset = fp_gate.waited_s() + 1;  // FP7137
    // Issue #41: every answer from here on says what the call waited (waited_s 0 / waited_reason null when nothing).
    auto with_wait = [&fp_gate](json r) {
        fp_gate.annotate(r);
        return r;
    };
    std::vector<Launched> started;
    // A launch that fails half way: the clients it already started are ended and their handles and early_lua folders released (they are
    // not in g_launched yet, so nothing else would ever close them).
    auto abort_started = [&] {
        for (auto &st : started) {
            TerminateProcess(st.h, 0);
            WaitForSingleObject(st.h, 1000);
            CloseHandle(st.h);
            early_cleanup(st);
        }
        started.clear();
    };
    unsigned long long return_target = 0;  // the foreground window before the first start: the clients give the foreground back to it
    // Issue #14: the private desktop (created now, kept while a client runs on it). The count keeps release_private_desktop_if_unused away
    // until these clients are in g_launched.
    std::string desk_name, desk_station;
    struct DeskGuard {
        std::atomic<int> &n;
        explicit DeskGuard(std::atomic<int> &c) : n(c) { ++n; }
        ~DeskGuard() { --n; }
    } desk_guard(g_desk_launching);
    if (private_desk) {
        std::string derr;
        if (!private_desktop(desk_name, desk_station, derr)) {
            fp_gate.release();
            return with_wait(tool_error("launch_failed", "could not create the private desktop for the clients: " + derr + ". Nothing was started. Pass desktop: \"shared\" to start them on the user's desktop."));
        }
    }
    std::wstring wdesk = utf8_to_wide(desk_station + "\\" + desk_name);
    // Issue #20: a launch that fails half way ends the clients it started: their early_lua folders go with them (best effort: the sweep
    // at the next launch removes what a dying process still holds).
    auto drop_early_dir = [](const std::string &dir) {
        if (dir.empty()) return;
        std::error_code rec;
        std::filesystem::remove_all(std::filesystem::u8path(dir), rec);
    };
    const auto t_procs = std::chrono::steady_clock::now();  // issue #41: load_s counts from the first process creation
    for (int i = 0; i < count; ++i) {
        // A test client takes the foreground window when it starts: tell it which window had it, so it hands it back once its own window is up.
        // The foreground window of a client this launch just started (it has not handed it back yet) is not a target: keep the earlier one.
        std::string client_opts = opts;
        if (!private_desk) {  // on the private desktop the client never takes the user's foreground: nothing to give back (issue #14)
            plat::Foreground fg;
            bool have = plat::foreground_window(fg);
            bool ours = false;
            for (const auto &l : started) ours = ours || (have && l.pid == fg.pid);
            return_target = launchopts::pick_return_target(have ? fg.hwnd : 0, ours, return_target);
            std::string t = launchopts::format_return_focus(return_target);
            if (!t.empty()) client_opts += " -mcp_return_focus " + t;
        }
        // Issue #20: this client's early Lua source and where the module writes its early autorun file.
        std::string early_dir;
        if (!early_lua.empty()) {
            std::error_code fec;
            std::filesystem::path d = std::filesystem::temp_directory_path(fec) / "gmod-mcp-early" / earlylua::new_token();
            std::string du8 = d.u8string();
            if (fec || du8.find_first_of("\";\r\n\t") != std::string::npos) {
                abort_started();
                return with_wait(tool_error("launch_failed", "the temporary folder path cannot be passed on a command line (it contains a quote, a ';' or a control character): " + du8));
            }
            std::filesystem::create_directories(d, fec);
            bool wrote = !fec;
            if (wrote) {
                std::ofstream o(d / "early.lua", std::ios::binary);
                o << early_lua;
                o.close();
                wrote = !o.fail();
            }
            if (!wrote) {  // without early.lua the client would start and silently run nothing
                drop_early_dir(du8);
                abort_started();
                return with_wait(tool_error("launch_failed", "could not write the early_lua file under " + du8 + ". Nothing was started."));
            }
            early_dir = du8;
            client_opts += " -mcp_early_dir \"" + early_dir + "\"";
        }
        std::string cmd = "\"" + exe + "\" " + client_opts;
        std::wstring wcmd = utf8_to_wide(cmd), wdir = utf8_to_wide(root);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESHOWWINDOW;  // the first ShowWindow of the client shows its window without activating it (it does not take the foreground)
        si.wShowWindow = SW_SHOWNOACTIVATE;
        if (private_desk) si.lpDesktop = wdesk.data();  // issue #14
        PROCESS_INFORMATION pi{};
        HANDLE job = keep ? nullptr : client_job();  // issue #8: ends with the bridge unless keep: true
        if (!CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, FALSE, job ? CREATE_SUSPENDED : 0, nullptr, wdir.c_str(), &si, &pi)) {
            DWORD cpe = GetLastError();
            abort_started();
            drop_early_dir(early_dir);
            fp_gate.release();
            return with_wait(tool_error("launch_failed", "CreateProcess failed (error " + std::to_string(cpe) + ") for " + exe +
                                                             (private_desk ? " on the private desktop " + desk_name + ": pass desktop: \"shared\" to start the clients on the user's desktop" : "")));
        }
        if (job) {
            AssignProcessToJobObject(job, pi.hProcess);  // a failure (a parent job that forbids nesting): the client just runs without the guard
            ResumeThread(pi.hThread);
        }
        CloseHandle(pi.hThread);
        fp_gate.note_started();  // FP7137
        Launched l;
        l.pid = pi.dwProcessId;
        l.h = pi.hProcess;
        l.keep = keep;
        l.private_desktop = private_desk;
        l.owner = owner;
        l.root = root;
        l.early_dir = early_dir;
        l.slot = std::make_shared<EndSlot>();
        started.push_back(l);
    }
    fp_gate.release();  // FP7137: the settle delay counts from the last start, the slot is no longer needed
    {
        std::lock_guard<std::mutex> lk(g_launch_mu);
        for (auto &l : started) g_launched.push_back(l);
    }
    progress(token, 0, count, std::to_string(count) + " client(s) started, waiting for them to answer");
    // Wait until each one has registered with the main instance (instances_list gives its id and port).
    auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    json found = json::object();
    std::map<std::string, json> seen_unhealthy;  // issue #8 (G1): peers that were stuck while this launch waited
    // Issue #5: the base port taken by a program that is not gmod-mcp while the clients start: they cannot be seen (the module took the next
    // port), so waiting the whole budget is pointless: gives up after kConflictGiveUpS of conflict and names it in the timeout error.
    const double kConflictGiveUpS = 10.0;
    double conflict_since = -1;
    while ((int)found.size() < count && elapsed() < timeout && !(conflict_since >= 0 && elapsed() - conflict_since > kConflictGiveUpS)) {
        json lst = game_call("instances_list", json::object(), 5);
        if (g_conflict) {
            if (conflict_since < 0) conflict_since = elapsed();
        } else {
            conflict_since = -1;
        }
        note_instances(lst);
        for (const auto &u : unhealthy_peers(lst)) seen_unhealthy[u.value("instance", std::string("?"))] = u;
        for (const auto &in : lst.value("instances", json::array()))
            for (auto &l : started)
                if (in.value("pid", 0u) == l.pid && in.value("state", "") != "crashed" && !found.contains(std::to_string(l.pid))) {
                    found[std::to_string(l.pid)] = in;
                    l.id = in.value("id", "");
                    progress(token, (double)found.size(), count, l.id + " answers");
                }
        for (auto &l : started)
            if (WaitForSingleObject(l.h, 0) == WAIT_OBJECT_0 && !found.contains(std::to_string(l.pid))) {
                // Issue #8 (chaos test G2): the siblings of this call that still run are not closed: name them, so the caller does not leak them.
                json alive_sibs = json::array();
                std::string sib_text;
                for (auto &o : started) {
                    if (&o == &l || WaitForSingleObject(o.h, 0) != WAIT_TIMEOUT) continue;
                    bool answered = found.contains(std::to_string(o.pid));
                    json x{{"pid", o.pid}, {"state", answered ? "answering" : "still starting"}};
                    std::string iid = answered ? found[std::to_string(o.pid)].value("id", "") : o.id;
                    if (!iid.empty()) x["instance"] = iid;
                    alive_sibs.push_back(x);
                    sib_text += (sib_text.empty() ? "" : ", ") + std::string("pid ") + std::to_string(o.pid) + (iid.empty() ? "" : " (" + iid + ")") + " " + x["state"].get<std::string>();
                }
                json ce = launched_crash_error(l);
                if (ce.is_null())
                    ce = json{{"code", "launch_failed"}, {"message", "client pid " + std::to_string(l.pid) + " exited during startup (Steam not running? see garrysmod/console.log)"}};
                json res_err{{"error", ce}};
                if (!alive_sibs.empty()) {
                    if (!ce.contains("details") || !ce["details"].is_object()) ce["details"] = json::object();
                    ce["details"]["still_running"] = alive_sibs;
                    res_err["error"] = ce;
                    res_err["warning"] = "the other client(s) of this call are NOT closed and keep running: " + sib_text +
                                         ". Close them with instances_close {pids: [...]}" + (owner.empty() ? "" : " or instances_close {owner: \"" + owner + "\"}") +
                                         " (or use them), or they leak.";
                }
                return with_wait(tool_text(res_err, true));
            }
        if ((int)found.size() < count) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    const double ready_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_procs).count();  // issue #41: process start to every client answering
    {
        std::lock_guard<std::mutex> lk(g_launch_mu);
        for (auto &g : g_launched)
            for (auto &l : started)
                if (g.pid == l.pid) g.id = l.id;
    }
    if ((int)found.size() < count) {
        json silent = json::array(), answered = json::array();
        for (auto &l : started)
            if (!found.contains(std::to_string(l.pid))) silent.push_back(l.pid);
            else answered.push_back(json{{"instance", l.id}, {"pid", l.pid}});
        json stuck = json::array();
        for (auto &kv : seen_unhealthy) stuck.push_back(kv.second);
        std::string stuck_note = stuck.empty() ? "" : " A running client was stuck meanwhile: " + describe_unhealthy(stuck) +
                                                          " (a frozen client keeps a new one from registering, engine FP7137 handshake): close it with instances_close {pids} or game_terminate {instance}.";
        json terr{{"code", "timeout"},
                  {"message", std::to_string(found.size()) + " of " + std::to_string(count) +
                                  " clients answered within " + std::to_string((int)std::min(timeout, elapsed() + 0.5)) +
                                  " s (still starting, or gmod-mcp did not load in them: see "
                                  "garrysmod/data/mcpagent/last_crash.txt and the console). Close "
                                  "the silent ones with instances_close {pids}." + stuck_note +
                                  (g_conflict ? " port_conflict: " + port_conflict_text() + " The silent clients may be running fine on another port; this bridge cannot see them until the port is sorted out." : "")}};
        if (!stuck.empty()) terr["details"] = json{{"unhealthy_peers", stuck}};
        return with_wait(tool_text(json{{"error", terr},
                              {"silent_pids", silent}, {"answered", answered},
                              {"lua_mount", mount_root.empty() ? json(nullptr) : json(mount_root)},
                              {"lua_mount_note", mount_root.empty() ? json(nullptr)
                                                                    : json("the clients that did not answer keep running with -mcp_lua_mount; none was checked or loaded a map. Once one answers "
                                                                           "(instances_list), check it with lua_mount {instance} before map_load, or close it (instances_close {pids})")}},
                         true));
    }
    // The requested mount is only a request: ask each engine what it really has (the module logs and ignores a folder it
    // cannot apply) BEFORE any map loads, and apply it again where it is missing. A client that still has none gets no map
    // (a test must never run on the installed addon's code without the agent knowing: issue #6).
    std::vector<json> mount_res(started.size());
    std::vector<char> mount_ok(started.size(), 1);
    json mount_problems = json::array();
    json mount_fix;  // next_call for the first client whose mount is wrong (issue #3)
    if (!mount_root.empty()) {
        progress(token, 0, count, "checking the Lua mount of each client before the map loads");
        std::vector<std::thread> th;
        for (size_t i = 0; i < started.size(); ++i)
            th.emplace_back([&, i] {
                const std::string iid = started[i].id;
                json v = lua_mount_verdict(mount_root, game_call("lua_mount", json{{"instance", iid}}, 20));
                if (!v.value("active", false)) {
                    json ap = game_call("lua_mount", json{{"instance", iid}, {"path", mount_root}}, 30);
                    json v2 = lua_mount_verdict(mount_root, ap);
                    if (v2.value("active", false)) v2["reapplied"] = true;
                    else if (v.contains("error")) v2["first_check_error"] = v["error"];
                    v = v2;
                }
                mount_res[i] = v;
            });
        for (auto &t : th) t.join();
        for (size_t i = 0; i < started.size(); ++i) {
            const json &v = mount_res[i];
            mount_ok[i] = v.value("active", false);
            if (!v.value("active", false)) mount_problems.push_back(started[i].id + ": " + v.value("error", std::string("not active")));
        }
    }
    // Issue #10: the startup commands, on every client, before any map loads. One thread per client, the commands of a
    // client in order; a failing command is reported and the next ones still run.
    std::vector<json> cmd_res(started.size(), json::array());
    bool commands_ok = true;
    if (!startup_cmds.empty()) {
        progress(token, count, count, "running " + std::to_string(startup_cmds.size()) + " startup command(s) on each client");
        std::vector<std::thread> th;
        for (size_t i = 0; i < started.size(); ++i)
            th.emplace_back([&, i] {
                for (const auto &c : startup_cmds) {
                    json r = game_call("console_exec", json{{"cmd", c}, {"instance", started[i].id}, {"wait_frames", 2}}, 30);
                    json e{{"cmd", c}, {"ok", !r.contains("error")}};
                    if (r.contains("error")) e["error"] = r["error"];
                    cmd_res[i].push_back(e);
                }
            });
        for (auto &t : th) t.join();
        for (const auto &arr : cmd_res)
            for (const auto &e : arr) commands_ok = commands_ok && e.value("ok", false);
    }
    // Maps: at most 2 at a time (per call here, and across every bridge through the gate), after the settle delay (FP7137: was all at once).
    json results = json::array();
    std::vector<json> map_res(started.size());
    std::vector<double> map_wait_s(started.size(), 0);  // issue #41: what each map load waited at the gate
    std::vector<std::string> map_wait_why(started.size());
    if (!map.empty()) {
        progress(token, 0, count, "loading " + map);
        fp7137::for_each_limited(started.size(), [&](size_t i) {  // FP7137: at most 2 at a time (was one thread per client, all at once)
                if (!mount_ok[i]) {
                    map_res[i] = json{{"error", {{"code", "lua_mount_not_active"},
                                                 {"message", "map " + map + " not loaded: the Lua mount " + mount_root + " is not active on this client (" +
                                                                 mount_res[i].value("error", std::string("unknown")) + "), the tests would run the installed addon's code"}}}};
                    return;
                }
                fp7137::Gate fp_map;  // FP7137: after the settle delay, never while another launch starts a game
                fp_map.enter(fp7137::Kind::MapLoad, "map:" + map, std::max(30.0, timeout - elapsed()), timeout + 10, nullptr, nullptr);  // FP7137
                map_wait_s[i] = fp_map.waited_s();
                map_wait_why[i] = fp_map.reason();
                if (!fp_map.ok()) {  // FP7137
                    map_res[i] = fp_map.error_result()["structuredContent"];  // FP7137
                    return;  // FP7137
                }
                json a{{"map", map}, {"instance", started[i].id}, {"timeout_s", std::max(30.0, timeout - elapsed())}};
                if (args.contains("maxplayers")) a["maxplayers"] = args["maxplayers"];
                map_res[i] = game_call("map_load", a, std::max(40.0, timeout - elapsed() + 10));
        });  // FP7137
        // A client that died during its load: say it crashed (the game's answer is only that nothing answers).
        // Issue #8: when the answer says nothing answers (the connection broke), the process object may be signalled a moment
        // later than the socket closes: wait for it before concluding the client lives.
        for (size_t i = 0; i < started.size(); ++i)
            if (map_res[i].contains("error") && mount_ok[i]) {
                std::string code = map_res[i]["error"].is_object() ? map_res[i]["error"].value("code", "") : "";
                bool broken = code == "game_not_running" || code == "port_conflict" || code == "instance_gone" || code == "instance_unreachable" ||
                              code == "coordinator_changing" || code == "relay_error" || code == "rpc_error" || code == "relay_lost";
                json ce = launched_crash_error(started[i], broken ? 2500 : 0);
                if (!ce.is_null()) {
                    map_res[i] = json{{"error", ce}};
                } else if (broken && !started[i].id.empty()) {
                    // Issue #6: the answer was lost (the coordinator moved while the load ran), the load may have gone through: ask the client.
                    json ok = recover_lost_map_load(started[i], map, std::max(10.0, timeout - elapsed()));
                    if (!ok.is_null()) map_res[i] = ok;
                }
            }
        // With the map loaded the engine's server Lua paths exist: look again, for the base Lua (a mounted folder that hides
        // the game's own lua/ makes a client unusable).
        std::vector<std::thread> th;
        for (size_t i = 0; i < started.size(); ++i)
            if (!mount_root.empty() && mount_ok[i] && !map_res[i].contains("error"))
                th.emplace_back([&, i] {
                    json v = lua_mount_verdict(mount_root, game_call("lua_mount", json{{"instance", started[i].id}}, 20));
                    if (mount_res[i].value("reapplied", false)) v["reapplied"] = true;
                    mount_res[i] = v;
                });
        for (auto &t : th) t.join();
    }
    if (!mount_root.empty())
        for (size_t i = 0; i < started.size(); ++i) {
            const json &v = mount_res[i];
            if (!v.value("active", false)) {
                if (mount_ok[i]) mount_problems.push_back(started[i].id + ": " + v.value("error", std::string("not active after the map load")));
                if (mount_fix.is_null()) mount_fix = next_call::make("lua_mount", json{{"path", mount_root}, {"instance", started[i].id}});
            } else if (v.value("base_lua_mounted", json()) == json(false)) {
                mount_problems.push_back(started[i].id + ": the game's own lua/ folder is missing from its server Lua paths (base Lua not mounted)");
                if (mount_fix.is_null()) mount_fix = next_call::make("lua_mount", json{{"path", nullptr}, {"instance", started[i].id}});  // remove it
            }
        }
    bool all_ok = mount_problems.empty() && commands_ok;
    for (size_t i = 0; i < started.size(); ++i) {
        const json &in = found[std::to_string(started[i].pid)];
        json e{{"instance", started[i].id}, {"pid", started[i].pid}, {"port", in.value("port", 0)}};
        if (!owner.empty()) e["owner"] = owner;
        if (!mount_root.empty()) e["lua_mount"] = mount_res[i];
        if (!startup_cmds.empty()) e["commands"] = cmd_res[i];  // Issue #10
        if (!early_lua.empty()) e["early_lua"] = true;  // Issue #20
        if (!map.empty()) {
            bool ok = !map_res[i].contains("error");
            all_ok = all_ok && ok;
            e["map"] = ok ? json(map) : json(nullptr);
            if (!ok) e["map_error"] = map_res[i]["error"];
            // Issue #41: this client's own queue wait and load time, always there with a map (0 / null when it did not wait).
            bool waited_here = map_wait_s[i] >= 0.05;
            e["waited_s"] = waited_here ? std::round(map_wait_s[i] * 10) / 10 : 0;
            e["waited_reason"] = waited_here && !map_wait_why[i].empty() ? json(map_wait_why[i]) : json(nullptr);
            if (ok) {
                const json &mr = map_res[i];
                if (mr.contains("load_s") && mr["load_s"].is_number()) e["load_s"] = mr["load_s"];
                else if (mr.contains("duration_s") && mr["duration_s"].is_number()) e["load_s"] = mr["duration_s"];
            }
            if (ok && map_res[i].contains("note")) e["map_note"] = map_res[i]["note"];  // issue #6: the answer was lost, the client has the map
        }
        results.push_back(e);
    }
    // Issue #10: what the clients really run at (the preset's, or the requested frame cap).
    auto cap_text = [](int v) { return v == 0 ? std::string("no cap") : std::to_string(v) + " fps"; };
    std::string fps_note =
        !fps_custom ? "these clients run at most " + std::to_string(fps_cap) + " fps (fps_max, also when unfocused): "
                      "per-frame costs and frame-to-frame behaviour differ from a normal game; pass fps_max to instances_launch "
                      "(or convar_set fps_max) for timing work"
                    : "frame cap set by the fps_max / fps_max_nofocus options: " + cap_text(fps_cap) + " (fps_max), " +
                      cap_text(fps_cap_nofocus) + " when unfocused (fps_max_nofocus); the preset's cap (light 20, normal 30) is "
                      "replaced. A command or launch_args can change it again";
    if (!results.empty()) remember_place(root);
    json res{{"instances", results}, {"game_dir", root}, {"found_by", how}, {"preset", preset}, {"keep", keep},
             {"fps_max", fps_cap}, {"fps_max_nofocus", fps_cap_nofocus},
             {"lua_mount", mount_root.empty() ? json(nullptr) : json(mount_root)},
             {"fps_note", fps_note},
             {"next", "Pass `instance` to target one, or instance_select to make one the default; instances_close when done."}};
    if (!extra_args.empty()) res["launch_args"] = extra_args;  // Issue #10
    // Issue #41: the whole call, and the part that was the games' own start (first process creation to every client answering;
    // the map loads are in instances[].load_s). waited_s / waited_reason (this call's wait before the first start) come from annotate.
    res["duration_s"] = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_call).count();
    res["load_s"] = ready_s;
    // Issue #14: where the clients run, and what that changes for the caller.
    res["desktop"] = private_desk ? "private" : "shared";
    res["sound"] = sound;
    if (private_desk) {
        res["desktop_name"] = desk_name;
        res["desktop_note"] =
            "the clients run on a private Windows desktop (" + desk_name + "): no window on the user's screen, no taskbar button, nothing to close by hand (instances_close), "
            "and they never take the user's focus (no -mcp_return_focus). The user's own game is not disturbed by their start (no GPU release/restore, no freeze). "
            "ui_click, ui_key and screenshot work as usual (posted window messages and the engine's own capture). " +
            std::string(sound ? "Sound is on (sound: true): the clients are audible although nobody sees them. " : "Sound is off by default there (-nosound): sound: true turns it on (SoundDuration of ADPCM WAV files differs without sound). ") +
            "The clients of this session share the desktop, so a client that starts still disturbs the others of the session: launch them in one call. desktop: \"shared\" starts them on the user's desktop.";
    }
    // Issue #13: what the module check found (an outdated module only gets here with ignore_outdated_module).
    {
        json m = module_json(module_chk);
        res["module"] = m;
        if (module_chk.verdict.outdated()) {
            std::string w = "the gmod-mcp module installed in the game (" + (module_chk.verdict.installed.empty() ? std::string("an older release") : module_chk.verdict.installed) +
                            ") is older than the one this plugin ships (" + module_chk.verdict.shipped + "): started anyway (ignore_outdated_module). " + module_update_steps(module_chk, root);
            res["warning"] = res.contains("warning") ? json(res["warning"].get<std::string>() + " " + w) : json(w);
        } else if (module_chk.verdict.state == modcheck::State::Missing) {
            std::string w = "no module file in " + module_chk.installed_file + ": the clients only answer when an addon carries the module. The shipped one is " + module_chk.shipped_file + ".";
            res["warning"] = res.contains("warning") ? json(res["warning"].get<std::string>() + " " + w) : json(w);
        }
    }
    if (!mount_problems.empty()) {
        std::string w = "lua_mount " + mount_root + " is NOT active on every client: ";
        for (size_t i = 0; i < mount_problems.size(); ++i) w += (i ? "; " : "") + mount_problems[i].get<std::string>();
        res["warning"] = w + ". Tests on these clients would run the installed addon's code (or no usable Lua): fix it with "
                             "lua_mount {path, instance} then map_load, or close them (instances_close).";
    }
    if (!commands_ok) {  // Issue #10
        std::string w = "a startup command failed on at least one client (see instances[].commands): the clients are not in the state `commands` asked for";
        res["warning"] = res.contains("warning") ? json(res["warning"].get<std::string>() + " " + w) : json(w);
    }
    if (!mount_fix.is_null()) res["next_call"] = mount_fix;
    if (!all_ok) {
        // Issue #3 (Code Mode): an isError result always carries {"error": {"code", "message"}} (Claude Code throws the text as
        // e.detail). Here the clients did start: the instances stay in the result, and the error says what did not work.
        std::string why;
        auto add = [&why](const std::string &t) { why += (why.empty() ? "" : "; ") + t; };
        for (const auto &mp : mount_problems) add(mp.get<std::string>());
        if (!commands_ok) add("a startup command failed (instances[].commands)");
        for (const auto &e : results)
            if (e.contains("map_error")) {
                const json &me = e["map_error"];
                add(e.value("instance", std::string("a client")) + ": map " + map + " not loaded" +
                    (me.is_object() && me.contains("code") ? ": " + me.value("code", std::string()) : ""));
            }
        res["error"] = json{{"code", "launch_incomplete"},
                            {"message", "the clients were started (see instances), but not everything you asked for worked: " + (why.empty() ? std::string("see instances[]") : why)}};
    }
    compact_launch(res, args.value("verbose", false));
    json fp_res = tool_text(res, !all_ok);  // FP7137
    fp_gate.annotate(fp_res);  // FP7137
    return fp_res;  // FP7137
#endif
}

// Issue #20: the client is gone: remove its early_lua folder (the user's code and the autorun file the module wrote).
void early_cleanup(const Launched &l) {
    if (l.early_dir.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::u8path(l.early_dir), ec);
}

json close_tool(const json &args) {
    bool all = args.value("all", false);
    json ids = args.value("instances", json::array());
    json pids = args.value("pids", json::array());
    std::string owner = args.value("owner", "");
    if (!all && ids.empty() && pids.empty() && owner.empty())
        return tool_error("invalid_params", "pass instances: [ids], pids: [pids], owner: \"label\" or all: true");
    std::vector<Launched> todo;
    json refused = json::array();
    bool owner_local_match = false;
    {
        std::lock_guard<std::mutex> lk(g_launch_mu);
        if (all) {
            todo = g_launched;
            g_launched.clear();
        } else {
            auto take = [&](auto pred) {
                auto it = std::find_if(g_launched.begin(), g_launched.end(), pred);
                if (it == g_launched.end()) return false;
                todo.push_back(*it);
                g_launched.erase(it);
                return true;
            };
            for (const auto &idj : ids) {
                std::string id = idj.is_string() ? idj.get<std::string>() : "";
                if (!take([&](const Launched &l) { return !id.empty() && l.id == id; })) refused.push_back(id);
            }
            for (const auto &pj : pids) {
                uint32_t pid = pj.is_number_unsigned() ? pj.get<uint32_t>() : 0;
                if (!take([&](const Launched &l) { return pid != 0 && l.pid == pid; })) refused.push_back(pj);
            }
            if (!owner.empty()) {
                bool any = false;
                while (take([&](const Launched &l) { return l.owner == owner; })) any = true;
                owner_local_match = any;
            }
        }
    }
    // Issue #8 (chaos test G3): keep:true test clients of an earlier bridge session carry the owner in their heartbeat (-mcp_owner):
    // those that are test clients (-mcp_test_client) and carry exactly this tag are closed too. Never a game that is not a test
    // client (the user's own), never one without the tag.
    std::vector<json> foreign;
    std::string not_test_clients;
    if (!owner.empty() && !all) {
        json lst = game_call("instances_list", json::object(), 5);
        std::set<uint32_t> mine;
        for (const auto &l : todo) mine.insert(l.pid);
        {
            std::lock_guard<std::mutex> lk(g_launch_mu);
            for (const auto &l : g_launched) mine.insert(l.pid);  // another owner's client of this session: not ours to take here
        }
        for (const auto &e : lst.value("instances", json::array())) {
            if (!e.is_object() || e.value("owner", "") != owner || mine.count(e.value("pid", 0u)) || e.value("pid", 0u) == 0) continue;
            std::string st = e.value("state", "running");
            if (st == "crashed") continue;  // issue #47: a test server (-mcp_test_client) is closed like a test client
            if (e.value("test_client", false) != true) {
                refused.push_back(e.value("id", "?"));
                not_test_clients += (not_test_clients.empty() ? "" : ", ") + e.value("id", std::string("?"));
                continue;
            }
            foreign.push_back(e);
        }
        if (!owner_local_match && foreign.empty() && not_test_clients.empty()) refused.push_back("owner:" + owner);
    } else if (!owner.empty() && !owner_local_match) {
        refused.push_back("owner:" + owner);
    }
    // Issue #6: which of them is the coordinator while other instances live? Its end moves the role: say so.
    std::string coordinator_before;
    int others_alive = 0;
    {
        bool any_id = false;
        for (auto &l : todo) any_id = any_id || !l.id.empty();
        if (any_id) {
            json lst = game_call("instances_list", json::object(), 5);
            coordinator_before = lst.value("coordinator_id", "");
            std::set<std::string> ending;
            for (auto &l : todo) ending.insert(l.id);
            for (const auto &e : lst.value("instances", json::array()))
                if (e.is_object() && e.value("state", "running") == "running" && !ending.count(e.value("id", ""))) ++others_alive;
        }
    }
    bool coordinator_ended = false;
    json closed = json::array();
    json already_gone = json::array();  // issue #8: processes that had ended before this call: nothing was closed
    for (auto &l : todo) {
        bool gone = false;
#ifdef _WIN32
        gone = l.h && WaitForSingleObject(l.h, 0) == WAIT_OBJECT_0;
#endif
        if (!gone && !l.id.empty()) game_call("game_terminate", json{{"instance", l.id}}, 5);
#ifdef _WIN32
        if (!gone && WaitForSingleObject(l.h, 3000) != WAIT_OBJECT_0) TerminateProcess(l.h, 0);
        CloseHandle(l.h);
#endif
        json c{{"pid", l.pid}};
        if (!l.id.empty()) c["instance"] = l.id;
        if (!l.owner.empty()) c["owner"] = l.owner;
        early_cleanup(l);  // Issue #20: the client is gone either way
        if (gone) {
            already_gone.push_back(c);
            std::lock_guard<std::mutex> lk(g_default_mu);
            if (g_default_instance == l.id) g_default_instance.clear();
            continue;
        }
        if (!l.id.empty() && l.id == coordinator_before && others_alive > 0) {
            c["was_coordinator"] = true;
            coordinator_ended = true;
        }
        closed.push_back(c);
        std::lock_guard<std::mutex> lk(g_default_mu);
        if (g_default_instance == l.id) g_default_instance.clear();
    }
    for (const auto &e : foreign) {
        std::string id = e.value("id", "");
        uint32_t pid = e.value("pid", 0u);
        bool gone = false;
#ifdef _WIN32
        HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
        gone = !h || WaitForSingleObject(h, 0) == WAIT_OBJECT_0;  // issue #8: the list still shows it (a game that just quit)
        if (gone) {
            if (h) CloseHandle(h);
            h = nullptr;
        }
#endif
        if (!gone) game_call("game_terminate", json{{"instance", id}}, 5);
#ifdef _WIN32
        if (h) {
            if (WaitForSingleObject(h, 3000) != WAIT_OBJECT_0) TerminateProcess(h, 0);
            CloseHandle(h);
        }
#endif
        (gone ? already_gone : closed).push_back(json{{"pid", pid}, {"instance", id}, {"owner", owner}, {"launched_by_other_session", true}});
        std::lock_guard<std::mutex> lk(g_default_mu);
        if (g_default_instance == id) g_default_instance.clear();
    }
    release_private_desktop_if_unused();  // issue #14: the last client of the session on the private desktop is gone
    json res{{"closed", closed}};
    if (!already_gone.empty()) {
        res["already_gone"] = already_gone;
        res["note"] = "already_gone: the process had ended before this call (it quit or crashed by itself): nothing was closed for it";
    }
    if (coordinator_ended) {
        // The others elect a new coordinator within about a second of the port being released: say who took the role.
        std::set<std::string> gone;
        for (const auto &c : closed) gone.insert(c.value("instance", ""));
        std::string moved_to;
        auto t0 = std::chrono::steady_clock::now();
        while (moved_to.empty() && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < g_handover_wait_s + 2) {
            json lst = game_call("instances_list", json::object(), 5);
            std::string id = lst.value("coordinator_id", "");
            if (!id.empty() && !gone.count(id)) moved_to = id;
            else std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        for (auto &c : res["closed"])
            if (c.value("was_coordinator", false)) c["coordinator_moved_to"] = moved_to.empty() ? json(nullptr) : json(moved_to);
        res["warning"] = "a closed client was the coordinator (the directory of instances): " +
                         (moved_to.empty() ? std::string("no other instance has taken the role over yet (calls answer coordinator_changing; retry in a few seconds)")
                                           : "the role moved to " + moved_to + " (it re-registers the others within seconds: calls with `instance` may answer coordinator_changing, retryable)") +
                         ". Other agents' calls were interrupted for that time.";
    }
    if (!refused.empty()) {
        res["refused"] = refused;
        res["why_refused"] = "not started by this session (or already closed): close a game this session did not start only if the user asks (game_terminate)";
        if (!not_test_clients.empty())
            res["why_refused"] = res["why_refused"].get<std::string>() + ". " + not_test_clients + (owner.empty() ? "" : " carries owner \"" + owner + "\"") +
                                 " but is not a test client (not started by instances_launch): never closed by owner";
    }
    bool nothing_closed = !refused.empty() && closed.empty();
    // Issue #3 (Code Mode): an error result always carries {"error": {"code", "message"}} (the text of an isError result is
    // thrown by Claude Code as e.detail); the other fields stay for the callers that read them.
    if (nothing_closed) res["error"] = json{{"code", "refused"}, {"message", res.value("why_refused", std::string("nothing was closed"))}};
    return tool_text(res, nothing_closed);
}

json select_tool(const json &args) {
    const json &v = args.contains("instance") ? args["instance"] : json();
    std::string want = v.is_string() ? v.get<std::string>() : "";
    std::string unchecked;  // why the id could not be checked
    if (!want.empty()) {
        // Issue #3: an id the directory does not list used to be accepted, and every later call then failed with
        // unknown_instance. Checked before taking the lock (game_call talks to the game). A game this session just
        // started may not have registered yet: its id is known from the launch.
        bool launched = false;
        {
            std::lock_guard<std::mutex> lk(g_launch_mu);
            for (const auto &l : g_launched) launched = launched || l.id == want;
        }
        json lst = launched ? json::object() : game_call("instances_list", json::object(), 3);
        if (!launched) {
            if (lst.is_object() && lst.contains("instances") && lst["instances"].is_array()) {
                json known = json::array();
                bool found = false;
                for (const auto &in : lst["instances"])
                    if (in.is_object() && in.contains("id") && in["id"].is_string()) {
                        known.push_back(in["id"]);
                        found = found || in["id"] == want;
                    }
                if (!found) {
                    json err = tool_error("unknown_instance", "no instance '" + want + "' (known: " + (known.empty() ? std::string("none") : known.dump()) +
                                                              "): the default was not changed. instances_list shows the ids.");
                    err["structuredContent"]["error"]["details"] = json{{"instance", want}, {"known", known}};
                    err["content"][0]["text"] = err["structuredContent"].dump();
                    return err;
                }
            } else {
                unchecked = "the id was not checked: the list of instances could not be read (the game may be unreachable); an unknown id makes later calls fail with unknown_instance";
            }
        }
    }
    std::lock_guard<std::mutex> lk(g_default_mu);
    std::string prev = g_default_instance;
    g_default_instance = want;
    json out{{"default_instance", g_default_instance.empty() ? json(nullptr) : json(g_default_instance)},
             {"previous", prev.empty() ? json(nullptr) : json(prev)}};
    if (!unchecked.empty()) out["warning"] = unchecked;
    return tool_text(out, false);
}

// Closes the clients this session launched (unless kept), when the session ends.
void close_launched_on_exit() {
    std::lock_guard<std::mutex> lk(g_launch_mu);
    for (auto &l : g_launched) {
        if (l.keep) continue;
#ifdef _WIN32
        TerminateProcess(l.h, 0);  // immediate: like game_terminate, nothing is written to the user's config
        WaitForSingleObject(l.h, 1000);
#endif
        early_cleanup(l);  // Issue #20: its early_lua folder goes with it
    }
    g_launched.clear();
    close_private_desktop();  // issue #14
}

void probe_module_version();

// FP7137: the wait before a map_load goes to the game (lock shared with launches), reported to the client as progress.
void fp7137_gate_map_load(fp7137::Gate &gate, const json &msg, const std::atomic<bool> &cancelled) {
    json a = params_of(msg).value("arguments", json::object());
    double t = a.is_object() && a.contains("timeout_s") && a["timeout_s"].is_number() ? a["timeout_s"].get<double>() : 180.0;
    std::string map = a.is_object() && a.contains("map") && a["map"].is_string() ? a["map"].get<std::string>().substr(0, 64) : "";
    json token = params_of(msg).value("_meta", json::object()).value("progressToken", json());
    std::string target = a.is_object() && a.contains("instance") && a["instance"].is_string() ? a["instance"].get<std::string>() : "";  // FP7137 (issue #7)
    // Issue #47: a dedicated server has no GPU: a map_load sent to it is not under the lock (nor counted in the 2 loads at a time).
    // The module names an instance <mode>-<pid>; without a target the call goes to the coordinator (instances_list says what it is).
    if (!target.empty() ? fp7137::targets_srcds(target, json::object()) : (g_link != Link::Down && fp7137::targets_srcds("", game_call("instances_list", json::object(), 3)))) return;
    gate.enter(fp7137::Kind::MapLoad, "map:" + map, t, t + 10, &cancelled, [&](double w, const std::string &why) { progress(token, w, 0, why); },
               [target] { return fp7137_loading_games(target); });  // FP7137 (issue #7): other games loading are reported, not waited for
}

// FP7137: after the game answered: say how long the call waited, and keep the slot until a background task ends.
// The slot is given back before the answer goes out, so a client that reads the answer never sees it still held.
// Issue #41: what each map_load task waited before its load started. The game builds the task's answers (tasks/get, tasks/result)
// and knows nothing of the wait: the bridge adds it to those answers. Bounded: the oldest entries go first.
struct TaskWait {
    double waited_s = 0;
    std::string reason;
    std::vector<std::string> other_loads;
};
std::mutex g_task_wait_mu;
std::map<std::string, TaskWait> g_task_waits;
std::deque<std::string> g_task_wait_order;

void fp7137_remember_task(const std::string &id, const fp7137::Gate &gate) {
    std::lock_guard<std::mutex> lk(g_task_wait_mu);
    if (!g_task_waits.count(id)) g_task_wait_order.push_back(id);
    g_task_waits[id] = TaskWait{gate.waited_s(), gate.reason(), gate.other_loads()};
    while (g_task_wait_order.size() > 256) {
        g_task_waits.erase(g_task_wait_order.front());
        g_task_wait_order.pop_front();
    }
}

// The answer to tasks/get (modern: the result is inside) or tasks/result (the result itself) of a map_load task this bridge started.
void fp7137_annotate_task_reply(const std::string &method, const json &params, json &response) {
    if ((method != "tasks/get" && method != "tasks/result") || !params.is_object() || !params.contains("taskId") || !params["taskId"].is_string() ||
        !response.is_object() || !response.contains("result") || !response["result"].is_object())
        return;
    TaskWait w;
    {
        std::lock_guard<std::mutex> lk(g_task_wait_mu);
        auto it = g_task_waits.find(params["taskId"].get<std::string>());
        if (it == g_task_waits.end()) return;
        w = it->second;
    }
    json &res = response["result"];
    if (method == "tasks/result") {
        fp7137::annotate_result(res, w.waited_s, w.reason, w.other_loads, true);
        return;
    }
    if (res.contains("result") && res["result"].is_object()) fp7137::annotate_result(res["result"], w.waited_s, w.reason, w.other_loads, true);
    if (w.waited_s >= 0.05 && res.contains("statusMessage") && res["statusMessage"].is_string())  // the game's own message replaced the one set at creation
        res["statusMessage"] = "waited " + std::to_string((int)w.waited_s) + " s before the load started: " + w.reason + "; " + res["statusMessage"].get<std::string>();
}

void fp7137_finish_map_load(fp7137::Gate &gate, Relay &r, const json &msg) {
    if (!r.reached || !r.response.is_object() || !r.response.contains("result") || !r.response["result"].is_object()) {
        gate.release();
        return;
    }
    json &res = r.response["result"];
    gate.annotate(res, true);
    json &task = res.contains("task") && res["task"].is_object() ? res["task"] : res;  // legacy: result.task, modern: the result
    if (!task.contains("taskId") || !task["taskId"].is_string()) {
        gate.release();
        return;
    }
    std::string id = task["taskId"].get<std::string>();
    fp7137_remember_task(id, gate);
    task["statusMessage"] = gate.waited_s() >= 0.05 ? "waited " + std::to_string((int)gate.waited_s()) + " s before the load started: " + gate.reason()
                                                     : std::string("waited 0 s before the load started");
    json meta = params_of(msg).value("_meta", json());
    gate.release_when_done([id, meta] {
        json p{{"taskId", id}};
        if (meta.is_object()) p["_meta"] = meta;
        json m{{"jsonrpc", "2.0"}, {"id", "gmod-mcp-bridge-fp7137"}, {"method", "tasks/get"}, {"params", p}};
        Relay t = ride_out_handover(relay(m, 20), [&] { return relay(m, 20); }, nullptr, m["id"], true);  // issue #43: the task lives in the loading game, the coordinator may change meanwhile
        double retry = 0;
        if (t.reached && t.response.contains("error") && coordinator_changing_rpc(t.response["error"], &retry)) return true;  // still moving: keep the slot, ask again
        return t.reached && t.response.contains("result") && t.response["result"].value("status", "") == "working";
    });
}

// --- Issue #57: aliases of the bridge tools' own arguments. argcheck::apply_aliases only renames; these also turn a single value
// into the list the tool wants. `instances_close {instance: "x"}` closes exactly x: an alias is never combined with all / owner.
struct BridgeAlias {
    const char *tool, *from, *to;
};
const BridgeAlias kBridgeAliases[] = {
    {"instances_close", "instance", "instances"}, {"instances_close", "inst", "instances"},  {"instances_close", "instance_id", "instances"},
    {"instances_close", "instance_ids", "instances"}, {"instances_close", "ids", "instances"}, {"instances_close", "id", "instances"},
    {"instances_close", "pid", "pids"},           {"instance_select", "id", "instance"},     {"instance_select", "instances", "instance"},
    {"instances_launch", "n", "count"},           {"instances_launch", "max_players", "maxplayers"},
    {"lua_jobs_wait", "timeout", "wait_s"},       {"lua_jobs_wait", "timeout_s", "wait_s"}};

std::vector<argcheck::Renamed> apply_bridge_aliases(const std::string &tool, json &args) {
    std::vector<argcheck::Renamed> done;
    for (const auto &a : kBridgeAliases) {
        if (tool != a.tool || !args.contains(a.from) || args.contains(a.to)) continue;
        json v = args[a.from];
        if (tool == kSelectName && v.is_array()) {
            if (v.size() != 1) continue;  // two instances cannot both be the default
            v = json(v[0]);
        }
        args.erase(a.from);
        args[a.to] = std::move(v);
        done.push_back({a.from, a.to});
    }
    if (tool == kCloseName)  // {instance: "x"}: one value where the list's alias was used (the list itself stays typed)
        for (const auto &r : done)
            if ((r.to == "instances" || r.to == "pids") && (args[r.to].is_string() || args[r.to].is_number_integer())) args[r.to] = json::array({json(args[r.to])});
    if (tool == kJobsWaitName && args.contains("jobs") && args["jobs"].is_array())
        for (auto &j : args["jobs"]) {
            if (j.is_string()) j = json{{"id", j}};
            if (!j.is_object()) continue;
            for (const auto &al : {std::pair<const char *, const char *>{"job_id", "id"}, {"job", "id"}, {"inst", "instance"}, {"instance_id", "instance"}})
                if (j.contains(al.first) && !j.contains(al.second)) {
                    j[al.second] = json(j[al.first]);
                    j.erase(al.first);
                }
        }
    return done;
}

size_t edit_distance(const std::string &a, const std::string &b) {
    std::vector<size_t> row(b.size() + 1);
    for (size_t j = 0; j <= b.size(); ++j) row[j] = j;
    for (size_t i = 1; i <= a.size(); ++i) {
        size_t diag = row[0];
        row[0] = i;
        for (size_t j = 1; j <= b.size(); ++j) {
            size_t up = row[j];
            row[j] = std::min({up + 1, row[j - 1] + 1, diag + (a[i - 1] == b[j - 1] ? 0 : 1)});
            diag = up;
        }
    }
    return row[b.size()];
}

// "" when every key of `args` is one of `props`, else the invalid_params text with the closest accepted name.
std::string unknown_argument(const std::string &tool, const json &props, const json &args, const std::string &where = "") {
    for (auto it = args.begin(); it != args.end(); ++it) {
        if (props.contains(it.key())) continue;
        std::string best, valid;
        for (const auto &a : kBridgeAliases)
            if (where.empty() && tool == a.tool && it.key() == a.from) best = a.to;
        const bool by_alias = !best.empty();
        size_t best_d = 3;  // two letters off at most
        for (auto p = props.begin(); p != props.end(); ++p) {
            valid += (valid.empty() ? "" : ", ") + p.key();
            size_t d = edit_distance(it.key(), p.key());
            if (!by_alias && d < best_d) best_d = d, best = p.key();
        }
        return where + it.key() + ": unknown argument" + (best.empty() ? "" : ", did you mean \"" + best + "\"?") + " (valid: " + valid + ")";
    }
    return "";
}

// --- Issue #50 (comment 2, item 1): lua_jobs_wait. It polls with the job LIST of each instance (lua_job_status without id), which
// consumes nothing, and collects a result (lua_job_status {id}, delivered once) only when it is about to answer. A 0.3.10 module
// has both forms.
std::mutex g_stash_mu;
std::deque<std::pair<std::string, json>> g_stash;  // "instance id" -> entry: collected by a call that was cancelled, for the next one

std::string stash_key(const std::string &instance, const std::string &id) { return instance + " " + id; }
void stash_put(const std::string &key, const json &entry) {
    std::lock_guard<std::mutex> lk(g_stash_mu);
    g_stash.emplace_back(key, entry);
    while (g_stash.size() > 64) g_stash.pop_front();
}
bool stash_take(const std::string &key, json &entry) {
    std::lock_guard<std::mutex> lk(g_stash_mu);
    for (auto it = g_stash.begin(); it != g_stash.end(); ++it)
        if (it->first == key) {
            entry = it->second;
            g_stash.erase(it);
            return true;
        }
    return false;
}

struct WaitJob {
    std::string instance, id;
    std::string listed;  // the state the list showed once it ended ("" while running)
    json entry;          // set once the job is over (its result or error)
    json running = json::object();  // what is known of it while it runs: elapsed_s, progress, last_error
    bool collected = false;         // entry holds what the game delivered: it must not be lost
};

// Errors that say nothing about the job: the game is busy or moving, ask again.
bool passing_error(const std::string &code) {
    for (const char *c : {"timeout", "main_thread_timeout", "instance_unreachable", "instance_hung", "coordinator_changing", "relay_lost", "relay_error",
                          "rpc_error", "realm_unavailable", "port_conflict", "budget_exceeded"})
        if (code == c) return true;
    return false;
}

const size_t kWaitEntryMax = 2u << 20;    // one result over this is cut (with its size and its start)
const size_t kWaitAnswerFull = 1u << 20;  // no further result is collected once the answer holds this much: it stays in the game

// The entry of a finished job, from what lua_job_status {id} answered.
json wait_entry(const WaitJob &j, json sc) {
    json e{{"id", j.id}};
    if (!j.instance.empty()) e["instance"] = j.instance;
    if (sc.is_object()) {
        sc.erase("answered_by");
        sc.erase("relayed_by");
    }
    if (sc.is_object() && sc.contains("error")) {
        const json &er = sc["error"];
        const std::string code = er.is_object() ? er.value("code", "") : "";
        const bool job_failed = er.is_object() && er.contains("details") && er["details"].is_object() && er["details"].contains("traceback");
        e["state"] = j.listed == "failed" || job_failed ? "failed" : (j.listed == "cancelled" || code == "cancelled") ? "cancelled" : "error";
        e["error"] = er;
    } else {
        e["state"] = "done";
        e["result"] = std::move(sc);
    }
    const std::string all = e.dump(-1, ' ', false, json::error_handler_t::replace);
    if (all.size() > kWaitEntryMax) {
        const char *field = e.contains("result") ? "result" : "error";
        e.erase(field);
        e["truncated_bytes"] = all.size();
        size_t cut = 2000;
        while (cut < all.size() && (static_cast<unsigned char>(all[cut]) & 0xC0) == 0x80) ++cut;  // not inside a UTF-8 character
        e["preview"] = all.substr(0, cut);
        e["note"] = "the result was over " + std::to_string(kWaitEntryMax >> 20) + " MB and was cut: have the job return less, or write it to a file";
    }
    return e;
}

// Asks for one job by id: collects it when it has ended (j.entry), else notes why it is still waited for.
void collect_job(WaitJob &j) {
    json a{{"id", j.id}};
    if (!j.instance.empty()) a["instance"] = j.instance;
    json sc = game_call("lua_job_status", a, 15);
    if (sc.is_object() && sc.value("state", "") == "running") {
        j.listed.clear();
        return;
    }
    if (sc.is_object() && sc.contains("error") && sc["error"].is_object()) {
        const json &er = sc["error"];
        const bool job_failed = er.contains("details") && er["details"].is_object() && er["details"].contains("traceback");
        if (!job_failed && passing_error(er.value("code", ""))) {
            j.running["last_error"] = er;
            return;
        }
        j.entry = wait_entry(j, sc);
        j.collected = j.entry.value("state", "") != "error";
        return;
    }
    j.entry = wait_entry(j, std::move(sc));
    j.collected = true;
}

// One look at the jobs of one instance (the others are polled by other threads).
void poll_instance(const std::string &instance, std::vector<WaitJob *> &jobs, const std::atomic<bool> &cancelled) {
    json crash;
    if (!instance.empty()) {
        std::lock_guard<std::mutex> lk(g_launch_mu);
        for (const auto &l : g_launched)
            if (l.id == instance) crash = launched_crash_error(l);
    }
    json lst = crash.is_null() ? game_call("lua_job_status", instance.empty() ? json::object() : json{{"instance", instance}}, 10) : json{{"error", crash}};
    const std::string answered = lst.is_object() ? lst.value("answered_by", "") : "";
    for (WaitJob *j : jobs) {
        if (lst.is_object() && lst.contains("error")) {
            if (passing_error(lst["error"].value("code", ""))) j->running["last_error"] = lst["error"];
            else j->entry = wait_entry(*j, lst);
            continue;
        }
        const json *found = nullptr;
        if (lst.is_object() && lst.contains("jobs") && lst["jobs"].is_array())
            for (const auto &x : lst["jobs"])
                if (x.is_object() && x.value("id", "") == j->id) found = &x;
        if (j->instance.empty()) j->instance = answered;
        if (found) {
            j->running = json::object();
            const std::string state = found->value("state", "running");
            if (state != "running") j->listed = state;
            for (const char *k : {"elapsed_s", "progress"})
                if (found->contains(k)) j->running[k] = (*found)[k];
            continue;
        }
        // Not in the list: unknown, already delivered, gone with its map, or collected earlier by a cancelled call of this tool.
        if (stash_take(stash_key(j->instance, j->id), j->entry)) j->collected = true;
        else if (!cancelled) collect_job(*j);
    }
}

// The answer of lua_jobs_wait, or null when the call was cancelled (what had been collected is kept for the next call).
json jobs_wait_tool(const json &args, const json &token, const std::atomic<bool> &cancelled) {
    const bool any = args.value("mode", "all") == "any";
    const double wait_s = args.value("wait_s", 60.0);
    std::string dflt;
    {
        std::lock_guard<std::mutex> lk(g_default_mu);
        dflt = g_default_instance;
    }
    std::vector<WaitJob> jobs;
    std::set<std::string> seen;
    const json item_keys{{"id", 0}, {"instance", 0}};
    for (size_t i = 0; i < args["jobs"].size(); ++i) {
        const json &it = args["jobs"][i];
        const std::string where = "jobs[" + std::to_string(i) + "].";
        std::string bad = unknown_argument(kJobsWaitName, item_keys, it, where);
        if (bad.empty() && (!it.contains("id") || !it["id"].is_string() || it["id"].get<std::string>().empty())) bad = where + "id: required (a job id string, as lua_job answered it)";
        if (bad.empty() && it.contains("instance") && !it["instance"].is_string()) bad = where + "instance: expected string";
        if (!bad.empty()) return tool_error("invalid_params", bad);
        WaitJob j;
        j.id = it["id"].get<std::string>();
        j.instance = it.value("instance", dflt);
        if (seen.insert(stash_key(j.instance, j.id)).second) jobs.push_back(std::move(j));
    }
    const auto t0 = std::chrono::steady_clock::now();
    auto waited = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    auto over = [](const WaitJob &j) { return !j.entry.is_null() || !j.listed.empty(); };
    auto satisfied = [&] {
        size_t n = 0;
        for (const auto &j : jobs) n += over(j) ? 1 : 0;
        return any ? n > 0 : n == jobs.size();
    };
    size_t reported = 0;
    for (double nap = 0.25; !cancelled; nap = std::min(2.0, nap * 1.5)) {
        std::map<std::string, std::vector<WaitJob *>> by_instance;
        for (auto &j : jobs)
            if (!over(j)) by_instance[j.instance].push_back(&j);
        std::vector<std::thread> th;
        for (auto &kv : by_instance) th.emplace_back([&kv, &cancelled] { poll_instance(kv.first, kv.second, cancelled); });
        for (auto &t : th) t.join();
        size_t n = 0;
        for (const auto &j : jobs) n += over(j) ? 1 : 0;
        if (n != reported) {
            reported = n;
            progress(token, (double)n, (double)jobs.size(), std::to_string(n) + " of " + std::to_string(jobs.size()) + " jobs ended");
        }
        if (satisfied() || waited() >= wait_s) break;
        const double until = std::min(wait_s, waited() + nap);
        while (waited() < until && !cancelled) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    // Collect what ended, in the order asked, while the answer has room.
    size_t size = 0;
    for (auto &j : jobs) {
        if (cancelled) break;
        if (j.entry.is_null()) {
            if (j.listed.empty() || size >= kWaitAnswerFull) continue;
            collect_job(j);
        }
        if (!j.entry.is_null()) size += j.entry.dump(-1, ' ', false, json::error_handler_t::replace).size();
    }
    if (cancelled) {  // no answer goes out: nothing delivered may be lost
        for (const auto &j : jobs)
            if (j.collected) stash_put(stash_key(j.instance, j.id), j.entry);
        return json();
    }
    json finished = json::array(), running = json::array(), ready = json::array();
    const bool done = satisfied();
    for (auto &j : jobs) {
        if (!j.entry.is_null()) {
            finished.push_back(std::move(j.entry));
            continue;
        }
        json r = j.running;
        r["id"] = j.id;
        if (!j.instance.empty()) r["instance"] = j.instance;
        if (j.listed.empty()) running.push_back(std::move(r));
        else ready.push_back(std::move(r));
    }
    json res{{"finished", std::move(finished)}, {"running", std::move(running)}, {"waited_s", std::round(waited() * 10) / 10},
             {"stopped", done ? (any ? "any" : "all") : "wait_elapsed"}};
    if (!ready.empty()) res["ready"] = std::move(ready);
    return tool_text(res, false);
}

void handle_bridge_tool(const json &msg) {
    json p = params_of(msg);
    std::string name = p.value("name", "");
    json args = p.value("arguments", json::object());
    if (!args.is_object()) args = json::object();
    json token = p.value("_meta", json::object()).value("progressToken", json());
    // Arguments are checked against the tool's own schema first: an unchecked count 0, lua_mount 5 or preset "turbo" used
    // to be ignored or defaulted, and a launch went ahead anyway.
    std::string alias_note;
    for (const auto &t : bridge_tools())
        if (t.value("name", "") == name) {
            json schema = t.value("inputSchema", json::object());
            json given = p.contains("arguments") ? p["arguments"] : json::object();
            // Fewer turns: a known alias of an argument (`inst` for `instance`, `n` for `count`...) is read as the real one when that
            // makes the call valid, and the answer says so.
            json aliased = given;
            std::vector<argcheck::Renamed> renamed;
            if (aliased.is_object()) {
                renamed = apply_bridge_aliases(name, aliased);
                for (auto &r : argcheck::apply_aliases(schema, aliased)) renamed.push_back(r);
            }
            std::string e;
            if (aliased != given && argcheck::check(schema, aliased).empty()) {
                // Issue #57: an alias names particular instances: never let it ride on a selector that closes more.
                if (name == kCloseName && (aliased.value("all", false) || !aliased.value("owner", "").empty()))
                    e = "`instance`-like aliases are not combined with all or owner (they would close more than the named ones): pass `instances` or `pids`";
                given = aliased;
                args = aliased;
                alias_note = argcheck::alias_note(renamed);
            }
            if (e.empty() && given.is_object()) e = unknown_argument(name, schema.value("properties", json::object()), given);
            // `instance` is declared (schema-checking runtimes): next to `instances` it would be silently ignored.
            if (e.empty() && name == kCloseName && given.is_object() && given.contains("instance") && given.contains("instances"))
                e = "give `instance` (one id) or `instances` (a list), not both";
            if (e.empty()) e = argcheck::check(schema, given);
            if (!e.empty()) {
                out(local_result(msg, tool_error("invalid_params", e)));
                return;
            }
        }
    json res;
    if (name == kLaunchName) {
        res = launch_tool(args, token);
        // The clients just started may run another module version than the one seen before (or none was seen yet):
        // ask now rather than at the next periodic check, so this very answer carries the warning.
        probe_module_version();
    } else if (name == kCloseName) {
        res = close_tool(args);
    } else if (name == kJobsWaitName) {
        // Cancellable: the client's notifications/cancelled stops the wait (nothing is forwarded to the game).
        const std::string key = msg["id"].dump();
        auto cancel = std::make_shared<Inflight>();
        cancel->legacy = false;
        {
            std::lock_guard<std::mutex> lk(g_cancel_mu);
            g_cancel[key] = cancel;
        }
        res = jobs_wait_tool(args, token, cancel->cancelled);
        {
            std::lock_guard<std::mutex> lk(g_cancel_mu);
            g_cancel.erase(key);
        }
        if (res.is_null() || cancel->cancelled) return;
    } else {
        res = select_tool(args);
    }
    next_call::add_note(res, alias_note);
    add_version_warning(res);
    out(local_result(msg, res));
}

// Tool lists the bridge serves: the game's, plus its own tools.
void add_bridge_tools(json &result) {
    if (!result.is_object() || !result.contains("tools") || !result["tools"].is_array()) return;
    for (auto t : bridge_tools()) {
        // Issue #18: the call shape leads the description, like the game's tools.
        t["description"] = call_shape::prefixed(t.value("name", ""), t.value("inputSchema", json::object()), t.value("description", ""));
        result["tools"].push_back(std::move(t));
    }
}

// A call for an instance this session launched, while nothing answers on the base port: if that client crashed, say so
// (the coordinator that would have told is the crashed game itself, or is gone).
json launched_answer(const json &fwd) {
    json args = params_of(fwd).value("arguments", json::object());
    if (!args.is_object() || !args.contains("instance") || !args["instance"].is_string()) return json();
    std::string id = args["instance"].get<std::string>();
    std::lock_guard<std::mutex> lk(g_launch_mu);
    for (const auto &l : g_launched) {
        if (l.id.empty() || l.id != id) continue;
        json ce = launched_crash_error(l, 2500);  // issue #8: the connection broke, the process object follows a moment later
        if (!ce.is_null()) return tool_text(json{{"error", ce}}, true);
        crashinfo::Verdict v;
        uint32_t code = 0;
        double ended = 0;
        if (launched_end(l, v, code, ended))
            return tool_text(json{{"error", {{"code", "instance_gone"},
                                             {"message", crashinfo::quit_message(l.id, l.pid, std::max(0.0, unix_now() - ended), v.evidence.empty() ? "clean exit" : v.evidence[0])}}}},
                             true);
    }
    return json();
}

#ifdef _WIN32
// Issue #8: while a call for a client this session launched is in flight, watches that client's process: when it ends the
// connection is cut (the coordinator that relays the call may be the dead game, or an older module that does not watch) and
// the caller gets the crash answer at once instead of waiting for the call's own timeout.
struct ProcessWatch {
    std::atomic<bool> stop{false};
    std::thread th;
    HANDLE dup = nullptr;
    ProcessWatch(const json &fwd, const std::shared_ptr<Inflight> &cancel) {
        json args = params_of(fwd).value("arguments", json::object());
        if (!args.is_object() || !args.contains("instance") || !args["instance"].is_string()) return;
        std::string id = args["instance"].get<std::string>();
        {
            std::lock_guard<std::mutex> lk(g_launch_mu);
            for (const auto &l : g_launched)
                if (!l.id.empty() && l.id == id && l.h) DuplicateHandle(GetCurrentProcess(), l.h, GetCurrentProcess(), &dup, SYNCHRONIZE, FALSE, 0);
        }
        if (!dup) return;
        th = std::thread([this, cancel] {
            while (!stop) {
                if (WaitForSingleObject(dup, 200) == WAIT_OBJECT_0) {
                    if (!stop) cancel->abort_for_process_end();
                    return;
                }
            }
        });
    }
    ~ProcessWatch() {
        stop = true;
        if (th.joinable()) th.join();
        if (dup) CloseHandle(dup);
    }
};
#endif

void handle_request(const json &msg) {
    json id = msg["id"];
    std::string method = msg.value("method", "");
    g_initialized = true;
    if (method == "initialize") g_client_legacy = true;
    if (method == "subscriptions/listen" && is_modern(msg)) {
        handle_listen(msg);
        return;
    }
    if (modern_2026(msg) && (method == "initialize" || method == "ping")) {  // removed in 2026-07-28
        out(rpc_error(id, err::kMethodNotFound, std::string("method not found in protocol version ") + kModernVersion + ": " + method));
        return;
    }
    std::string tool = method == "tools/call" ? params_of(msg).value("name", "") : "";
    if (is_bridge_tool(tool)) {
        if (is_modern(msg)) {
            json e = modern_error(msg);
            if (!e.is_null()) {
                out(e);
                return;
            }
        }
        handle_bridge_tool(msg);
        return;
    }
    json fwd = msg;
    if (method == "tools/call") strip_tasks_extension(fwd);  // Issue #3: GMOD_MCP_TASKS=off
    if (tool == "instances_list" && fwd["params"].contains("arguments") && fwd["params"]["arguments"].is_object())
        fwd["params"]["arguments"].erase("owner");
    if (!tool.empty() && takes_instance(tool)) {
        std::lock_guard<std::mutex> lk(g_default_mu);
        json &a = fwd["params"]["arguments"];
        if (!a.is_object()) a = json::object();
        if (!g_default_instance.empty() && !a.contains("instance")) a["instance"] = g_default_instance;
    }
    std::string key = id.dump();
    auto cancel = std::make_shared<Inflight>();
    cancel->legacy = !modern_2026(msg);
    {
        std::lock_guard<std::mutex> lk(g_cancel_mu);
        g_cancel[key] = cancel;
    }
    fp7137::Gate fp_gate;  // FP7137
    if (tool == "map_load") fp7137_gate_map_load(fp_gate, fwd, cancel->cancelled);  // FP7137
    if (!fp_gate.ok()) {  // FP7137: cancelled while waiting, or the wait would outlast the call's timeout
        { std::lock_guard<std::mutex> lk(g_cancel_mu); g_cancel.erase(key); }  // FP7137
        if (!fp_gate.aborted()) out(local_result(msg, retry_later(fp_gate.error_result(), tool, params_of(fwd).value("arguments", json::object()), 180.0)));  // FP7137
        return;  // FP7137
    }
    bool is_list = method == "tools/list" || method == "prompts/list" || method == "resources/list" || method == "resources/templates/list";
    // No idle limit on client requests: a tool call or tasks/result may stay silent for a long time. The client ends
    // them by cancelling (the bridge then closes the HTTP request).
    const double fp_shift = fp_gate.waited_s() > 0 ? fp_gate.waited_s() + 1 : 0;  // FP7137: keep progress increasing
    auto do_relay = [&] {
        return relay(fwd, kNoIdleLimit, cancel, [fp_shift](const json &m) {  // FP7137 (capture)
            json n = m;  // FP7137
            if (fp_shift > 0 && n.value("method", "") == "notifications/progress" && n.contains("params") && n["params"].is_object() && n["params"].contains("progress") && n["params"]["progress"].is_number()) n["params"]["progress"] = n["params"]["progress"].get<double>() + fp_shift;  // FP7137
            out(n);
        });
    };
#ifdef _WIN32
    std::unique_ptr<ProcessWatch> watch;
    if (method == "tools/call" && tool != "game_quit" && tool != "game_terminate") watch = std::make_unique<ProcessWatch>(fwd, cancel);  // issue #8: those two end the process on purpose
#endif
    Relay r = do_relay();
    const bool task_request = method.rfind("tasks/", 0) == 0;  // issue #43: the coordinator relays these to the game that owns the task
    if ((method == "tools/call" || task_request) && !cancel->cancelled && !r.aborted)
        r = ride_out_handover(std::move(r), do_relay, &cancel->cancelled, id, task_request);  // issue #6
    // A 0.3.10 module does not know instances_list {verbose}: it is for the bridge's own additions too, so ask again without it.
    if (tool == "instances_list" && !cancel->cancelled && r.reached && r.response.is_object() && r.response.contains("result") &&
        r.response["result"].value("isError", false) && fwd["params"].contains("arguments") && fwd["params"]["arguments"].is_object() &&
        fwd["params"]["arguments"].contains("verbose") && r.response["result"].dump(-1, ' ', false, json::error_handler_t::replace).find("verbose") != std::string::npos) {
        fwd["params"]["arguments"].erase("verbose");
        r = do_relay();
    }
#ifdef _WIN32
    watch.reset();
#endif
    {
        std::lock_guard<std::mutex> lk(g_cancel_mu);
        g_cancel.erase(key);
    }
    // Issue #43: a task answer the coordinator relayed from another game says so (`gmod-mcp/relayed_by`): several games live.
    if ((task_request || method == "tools/call") && r.reached && r.response.is_object() && r.response.contains("result") && r.response["result"].is_object() &&
        r.response["result"].contains("_meta") && r.response["result"]["_meta"].is_object() && r.response["result"]["_meta"].contains("gmod-mcp/relayed_by"))
        g_multi_seen_ms = steady_ms();
    if (tool == "map_load") fp7137_finish_map_load(fp_gate, r, fwd);  // FP7137
    if (cancel->cancelled) return;  // cancelled by the client: no response (late answers are dropped too)
    if (r.aborted) {  // issue #8: the launched client this call waited on died
        json a = launched_answer(fwd);
        out(local_result(msg, a.is_null() ? tool_error("instance_gone", "the client this call was waiting for ended") : a));
        return;
    }

    if (method == "initialize" || method == "server/discover") {
        json res;
        if (r.reached && r.response.contains("result")) {
            res = r.response["result"];
            json stored = res;
            stored.erase("_meta");
            cache_put(method, stored);
            // The module in the game and this bridge come from the same release: say so when they do not.
            std::string mod = res.value("serverInfo", json::object()).value("version", "");
            if (mod.empty() && res.contains("_meta") && res["_meta"].is_object())
                mod = res["_meta"].value(kMetaServerInfo, json::object()).value("version", "");
            if (!mod.empty() && mod != kBridgeVersion && res.contains("instructions") && res["instructions"].is_string()) {
                res["instructions"] = "Version mismatch: the gmod-mcp module in the game is " + mod + ", this plugin ships " +
                                      kBridgeVersion + ". Tell the user, and offer to update the module with the gmod-mcp skill "
                                      "(the game must be quit first).\n\n" + res["instructions"].get<std::string>();
                log("module " + mod + " in the game, bridge " + kBridgeVersion);
            }
            if (method == "initialize") {
                std::lock_guard<std::mutex> lk(g_state_mu);
                if (res.contains("protocolVersion") && res["protocolVersion"].is_string()) g_legacy_version = res["protocolVersion"];
            }
            json full = r.response;
            full["result"] = patch_capabilities(res);
            out(full);
            return;
        }
        if (r.reached && !r.response.is_null()) {  // an error from the game (unsupported version...)
            out(r.response);
            return;
        }
        if (method == "server/discover") {
            json err = modern_error(msg);
            if (!err.is_null()) {
                out(err);
                return;
            }
        }
        // The embedded description first: the cached one names the last game's instance and paths, stale by now.
        const json &snap = snapshot();
        res = snap.contains("serverInfo") ? json() : cache_get(method);
        if (!res.is_object() && snap.contains("serverInfo")) {
            res = json{{"serverInfo", snap["serverInfo"]}, {"instructions", snap.value("instructions", offline_instructions())},
                       {"capabilities", snap.value(method == "initialize" ? "capabilities_legacy" : "capabilities_modern", json::object())}};
            if (method == "server/discover") res["supportedVersions"] = snap.value("supportedVersions", all_versions());
            res["instructions"] = offline_prefix() + res["instructions"].get<std::string>();
        } else if (!res.is_object()) {
            res = json{{"capabilities", json::object()},
                       {"serverInfo", {{"name", "gmod-mcp"}, {"version", kBridgeVersion}}},
                       {"instructions", offline_instructions()}};
            if (method == "server/discover") res["supportedVersions"] = all_versions();
        } else if (res.contains("instructions") && res["instructions"].is_string()) {
            res["instructions"] = offline_prefix() + res["instructions"].get<std::string>();
        }
        if (method == "server/discover") res["ttlMs"] = 0;  // do not keep this offline answer
        if (method == "initialize") {
            res["protocolVersion"] = pick_version(params_of(msg).value("protocolVersion", ""));
            std::lock_guard<std::mutex> lk(g_state_mu);
            g_legacy_version = res["protocolVersion"];
        }
        g_served_offline = true;
        out(local_result(msg, patch_capabilities(res)));
        return;
    }
    if (is_list) g_listed = true;
    if (r.reached && !r.response.is_null()) {
        if (is_list && r.response.contains("result")) {
            json stored = r.response["result"];
            stored.erase("_meta");
            stored.erase("resultType");
            cache_put(list_key(msg), stored);
            if (method == "tools/list") {
                learn_instance_tools(stored.value("tools", json::array()));
                add_bridge_tools(r.response["result"]);
            }
        }
        if (!tool.empty()) {  // issue #6: a call relayed to another instance was answered: several games live
            // Only a relayed answer counts (`relayed_by`, set by the coordinator when the target is another game). A call
            // that names the coordinator itself is not a sign of other games: counting it made every call wait 10 s for a
            // hand-over after the only game closed (agents always pass `instance`).
            const json &fa = params_of(fwd).value("arguments", json::object());
            const json &res = r.response.contains("result") ? r.response["result"] : json();
            const json &sc = res.is_object() && res.contains("structuredContent") ? res["structuredContent"] : json();
            if (fa.is_object() && fa.contains("instance") && fa["instance"].is_string() && res.is_object() &&
                !res.value("isError", false) && sc.is_object() && sc.contains("relayed_by"))
                g_multi_seen_ms = steady_ms();
        }
        if (tool == "instances_list" && r.response.contains("result") && !r.response["result"].value("isError", false)) {
            json &res = r.response["result"];
            res = tool_text(annotate_instances(res.value("structuredContent", json::object()), params_of(msg).value("arguments", json::object())), false);
        }
        fp7137_annotate_task_reply(method, params_of(fwd), r.response);  // issue #41: the wait of a map_load task, in its answers
        if (!tool.empty() && r.response.contains("result")) add_lua_error_warnings(r.response["result"], tool);  // issue #15
        if (!tool.empty() && r.response.contains("result")) add_version_warning(r.response["result"]);
        // Remember where the game is (instances_launch can then start more without asking).
        if (tool == "status" && r.response.contains("result")) {
            json sc = r.response["result"].value("structuredContent", json::object());
            if (sc.contains("game_dir") && sc["game_dir"].is_string()) {
                // Issue #47: a dedicated server's folder is not the game's: it is remembered as srcds_root (the next kind: "srcds" launch needs no server_dir).
                bool server = sc.value("mode", "") == "srcds";
                cache_put(server ? "srcds_root" : "game_root", parent_of(sc["game_dir"].get<std::string>()));
            }
        }
        out(r.response);
        return;
    }
    if (r.reached) {
        out(rpc_error(id, err::kInternalError, "the game answered HTTP " + std::to_string(r.status) + " without a JSON-RPC response"));
        return;
    }
    // Game unreachable: the bridge answers, with the checks the game would make.
    if (is_modern(msg)) {
        json err = modern_error(msg);
        if (!err.is_null()) {
            out(err);
            return;
        }
    }
    if (is_list) {
        json cached = cache_get(list_key(msg));
        json res = cached.is_object() ? cached : fallback_list(method, modern_2026(msg));
        res["ttlMs"] = 0;  // the live list replaces it as soon as the game answers
        res["cacheScope"] = "private";
        if (method == "tools/list") add_bridge_tools(res);
        g_served_offline = true;
        out(local_result(msg, res));
    } else if (method == "ping") {
        out(local_result(msg, json::object()));
    } else if (method == "tools/call" && tool == "instances_list") {
        json sc{{"instances", json::array()},
                {"note", g_conflict ? "no game instance reachable: port_conflict: " + port_conflict_text()
                                    : "no game instance is running: nothing answers on 127.0.0.1:" + std::to_string(g_port) + " (" + why_down() +
                                          "). instances_launch starts test clients; the user's game needs the -mcp launch option."}};
        sc.update(offline_module_info());  // issue #13: module_outdated / module_check
        out(local_result(msg, tool_text(annotate_instances(sc, params_of(msg).value("arguments", json::object()), false), false)));  // the bridge's own empty list: not a reading of the games
    } else if (method == "tools/call" && !launched_answer(fwd).is_null()) {
        out(local_result(msg, launched_answer(fwd)));
    } else if (method == "tools/call") {
        out(local_result(msg, not_running_error()));
    } else {
        out(rpc_error(id, err::kInternalError, not_running_text()));
    }
}

void handle_notification(const json &msg) {
    std::string method = msg.value("method", "");
    bool forward = true;
    if (method == "notifications/cancelled") {
        json p = params_of(msg);
        if (p.contains("requestId")) {
            std::string key = p["requestId"].dump();
            end_subscription(key);  // a subscription the bridge holds: nothing to forward
            std::shared_ptr<Inflight> f;
            {
                std::lock_guard<std::mutex> lk(g_cancel_mu);
                auto it = g_cancel.find(key);
                if (it != g_cancel.end()) f = it->second;
            }
            // Closing the HTTP stream is the cancellation for the game; a legacy-era request also gets the notification.
            forward = f && f->legacy;
            if (f) f->cancel();
        } else {
            forward = false;
        }
    }
    if (forward) relay(msg, 5.0);  // best effort (the game may be closed)
}

// Watches the game: when it comes back after being unreachable, the client is asked to fetch the lists again.
void probe_module_version() {
    json m{{"jsonrpc", "2.0"}, {"id", "gmod-mcp-bridge-version"}, {"method", "initialize"},
           {"params", {{"protocolVersion", "2025-06-18"}, {"capabilities", json::object()},
                       {"clientInfo", {{"name", "gmod-mcp-bridge"}, {"version", kBridgeVersion}}}}}};
    Relay r = relay(m, 5.0);
    if (!r.reached || !r.response.contains("result")) return;
    std::string v = r.response["result"].value("serverInfo", json::object()).value("version", "");
    if (v.empty()) return;
    std::lock_guard<std::mutex> lk(g_ver_mu);
    if (v != g_module_version) {
        g_module_version = v;
        if (v != kBridgeVersion) log("module " + v + " in the game, bridge " + kBridgeVersion + ": every tool result will say so");
    }
}

void watcher() {
    Link last = g_link.load();
    int ticks = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        if (!g_initialized) continue;
        Relay r;
        try {
            r = relay(json{{"jsonrpc", "2.0"}, {"id", "gmod-mcp-bridge-probe"}, {"method", "ping"}}, 3.0);
        } catch (const std::exception &e) {
            log(std::string("probe failed: ") + e.what());
            continue;
        }
        Link now = r.reached ? Link::Up : Link::Down;
        if (now == Link::Up && (now != last || ++ticks % 30 == 0)) probe_module_version();
        if (now != last) {
            log(now == Link::Up ? "the game answers" : "the game is unreachable: " + why_down());
            if (now == Link::Up && (last == Link::Down || g_served_offline.exchange(false))) announce_lists_changed();
            last = now;
        }
    }
}

// Orphan guard. Some clients leave their stdio servers running when the session ends, or the pipe breaks without an
// end-of-file: an orphaned bridge would keep probing the game forever. The bridge exits when the process that started
// it is gone.
#ifdef _WIN32
DWORD parent_pid() {
    DWORD me = GetCurrentProcessId(), parent = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 e{};
    e.dwSize = sizeof e;
    for (BOOL ok = Process32First(snap, &e); ok; ok = Process32Next(snap, &e))
        if (e.th32ProcessID == me) {
            parent = e.th32ParentProcessID;
            break;
        }
    CloseHandle(snap);
    return parent;
}
// Taken first thing in main, before the parent has a chance to exit.
HANDLE g_parent = nullptr;
void capture_parent() {
    DWORD pid = parent_pid();
    g_parent = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;  // null: already gone or no access (rely on EOF)
}
void watch_parent() {
    HANDLE h = g_parent;
    if (!h) return;
    std::thread([h] {
        WaitForSingleObject(h, INFINITE);
        log("the client process is gone: exiting");
        close_launched_on_exit();
        std::_Exit(0);
    }).detach();
}
#else
pid_t g_parent = 0;
void capture_parent() {
    g_parent = getppid();
    // The kernel signals the bridge when its parent dies (no race from here on); the poll below is a fallback.
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != g_parent) std::_Exit(0);  // the parent died between the two calls
}
void watch_parent() {
    pid_t parent = g_parent;
    std::thread([parent] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (getppid() != parent) {  // reparented: the client is gone
                log("the client process is gone: exiting");
                close_launched_on_exit();
                std::_Exit(0);
            }
        }
    }).detach();
}
#endif

// The command line as UTF-8 (argv is in the ANSI code page on Windows: a folder name would be mangled).
std::vector<std::string> utf8_args(int argc, char **argv) {
    std::vector<std::string> out;
#ifdef _WIN32
    int n = 0;
    if (LPWSTR *w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        for (int i = 1; i < n; ++i) out.push_back(std::filesystem::path(w[i]).u8string());
        LocalFree(w);
        return out;
    }
#endif
    for (int i = 1; i < argc; ++i) out.push_back(argv[i]);
    return out;
}

// `--update-modules`: the one place where the bridge writes into a game or server folder, and only because the user's command says so.
// JSON on stdout; exit code 0 = nothing left to do, 1 = something is (read the report), 2 = nothing could be tried.
int update_modules(const std::vector<std::string> &args) {
    modsync::Options o;
    std::vector<std::string> named;
    auto refuse = [](const std::string &why) {
        std::printf("%s\n", json{{"error", why + ". Usage: gmod-mcp-bridge --update-modules [--dry-run] [--install] [--allow-downgrade] [--place <folder>]..."}}.dump().c_str());
        return 2;
    };
#ifndef _WIN32
    return refuse("--update-modules covers the Windows game and the Windows dedicated server only");
#endif
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string &a = args[i];
        if (a == "--update-modules" || a == "--no-parent-watch") continue;
        if (a == "--dry-run") o.dry_run = true;
        else if (a == "--install") o.install = true;
        else if (a == "--allow-downgrade") o.allow_downgrade = true;
        else if (a == "--place" && i + 1 < args.size() && !args[i + 1].empty() && args[i + 1].rfind("--", 0) != 0) named.push_back(args[++i]);
        else if (a == "--port" && i + 1 < args.size()) ++i;
        else return refuse("unknown or incomplete argument " + a);
    }
    o.shipped = module_dir();

    std::vector<modsync::Place> places;
    for (const auto &n : named) {  // first: a place named twice keeps what --place says
        std::error_code ec;
        std::filesystem::path p = std::filesystem::u8path(n);
        std::string full = n;
        if (p.is_relative()) full = std::filesystem::absolute(p, ec).u8string();
        places.push_back({ec ? n : full, "--place", true});
    }
    auto add_cached = [&](const char *key, const char *why) {
        json v = cache_get(key);
        if (v.is_string() && !v.get<std::string>().empty()) places.push_back({v.get<std::string>(), why, false});
    };
    add_cached("game_root", "the game, as it reported itself");
    std::string how, game = find_game_root("", how);
    if (!game.empty()) places.push_back({game, "the game (" + how + ")", false});
    add_cached("srcds_root", "the dedicated server used last");
    const json remembered = cache_get("module_places");
    if (remembered.is_array())
        for (const auto &p : remembered)
            if (p.is_string()) places.push_back({p.get<std::string>(), "remembered", false});

    json rep = modsync::sync(places, o);
    if (!o.dry_run)
        for (const auto &e : rep["places"])
            if (e.value("found_by", "") == "--place") remember_place(e.value("path", ""));
    if (rep["places"].empty()) rep["note"] = "no game or server folder is known: name one with --place <folder holding garrysmod/>";
    const bool nothing_shipped = !plat::file_exists(o.shipped + "/garrysmod/lua/bin/gmsv_mcpagent_win64.dll") ||
                                 !plat::file_exists(o.shipped + "/garrysmod/lua/autorun/server/mcpagent_boot.lua");
    std::printf("%s\n", rep.dump(2, ' ', false, json::error_handler_t::replace).c_str());
    return nothing_shipped ? 2 : rep.value("left_to_do", false) ? 1 : 0;
}

}  // namespace

int main(int argc, char **argv) {
    bool watch = true;
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--no-parent-watch") watch = false;
    if (watch) capture_parent();
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (const char *p = std::getenv("GMOD_MCP_PORT")) g_port = std::atoi(p);
    if (const char *p = std::getenv("GMOD_MCP_HANDOVER_WAIT_S")) g_handover_wait_s = std::max(0.0, std::atof(p));
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) g_port = std::atoi(argv[++i]);
        else if (a == "--no-parent-watch") g_watch_parent = false;
        else if (a == "--version") {
            std::printf("gmod-mcp-bridge %s\n", kBridgeVersion);
            return 0;
        } else if (a == "--module-dir") {
            // Folder holding garrysmod/lua/bin/... of the module shipped with this bridge (copied into the game folder).
            std::printf("%s\n", module_dir().c_str());
            return 0;
        }
    }
    if (g_port <= 0 || g_port > 65535) g_port = 27080;
    g_dir = plat::user_config_dir() + "/gmod-mcp";
    fp7137::set_dir(g_dir);  // FP7137
    cache_load();
    if (const std::vector<std::string> args = utf8_args(argc, argv); std::find(args.begin(), args.end(), "--update-modules") != args.end()) {
        const int code = update_modules(args);
        std::fflush(stdout);
        std::_Exit(code);  // no watcher or relay thread was started: nothing to unwind
    }
    learn_instance_tools(snapshot().value("tools_legacy", json::array()));
    if (g_watch_parent) watch_parent();
    std::thread(watcher).detach();

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        json msg;
        try {
            msg = json::parse(line);
        } catch (...) {
            out(rpc_error(nullptr, err::kParseError, "invalid JSON"));
            continue;
        }
        if (!msg.is_object()) {
            out(rpc_error(nullptr, err::kInvalidRequest, "JSON-RPC batching is not supported"));
            continue;
        }
        if (!msg.contains("method")) continue;  // a response: this server never sends requests
        // An exception escaping a thread would end the whole bridge: each message fails on its own instead.
        std::thread([msg] {
            try {
                if (msg.contains("id")) handle_request(msg);
                else handle_notification(msg);
            } catch (const std::exception &e) {
                log(std::string("internal error: ") + e.what());
                if (msg.contains("id")) out(rpc_error(msg["id"], err::kInternalError, std::string("gmod-mcp-bridge internal error: ") + e.what()));
            }
        }).detach();
    }
    std::fflush(stdout);
    close_launched_on_exit();
    std::_Exit(0);  // detached threads may still be waiting on the game
}
