// `gmod-mcp-bridge --update-modules` (src/bridge/module_sync.cpp): the module copied into every place it is installed, in
// temporary folders: a fake game and fake dedicated servers.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "bridge/module_sync.h"
#include "check.h"
#include "modcheck.h"
#ifdef _WIN32
#include <windows.h>
#endif

using namespace modsync;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path p8(const std::string &s) { return fs::u8path(s); }
void put(const std::string &path, const std::string &data) {
    fs::create_directories(p8(path).parent_path());
    std::ofstream(p8(path), std::ios::binary | std::ios::trunc) << data;
}
std::string get(const std::string &path) {
    std::ifstream in(p8(path), std::ios::binary);
    if (!in) return "<absent>";
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
std::string module_bytes(const std::string &version, const std::string &salt = "x") {
    std::string b = "MZ" + salt + std::string(1, '\0');
    if (!version.empty()) b += std::string(modcheck::kMarkerPrefix) + version + std::string(1, '\0');
    return b + std::string(70000, 'm');
}

const char *kLoader = "/garrysmod/lua/autorun/server/mcpagent_boot.lua";
std::string dll_of(const std::string &root) { return root + "/garrysmod/lua/bin/gmsv_mcpagent_win64.dll"; }

struct Rig {
    std::string base, shipped, game, server, spare;
    Rig() {
        static int n = 0;
        // A folder with a space and non-ASCII letters: every path goes through UTF-8.
        fs::path b = fs::temp_directory_path() / fs::u8path("gmcp modsync \xC3\xA9\xC3\xA8 " + std::to_string(++n) + "-" +
                                                           std::to_string((long long)std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(b);
        base = b.u8string();
        shipped = base + "/plugin/module/win64";
        put(dll_of(shipped), module_bytes("0.3.11", "new"));
        put(shipped + kLoader, "-- loader 0.3.11");
        game = base + "/Garry s Mod";
        put(game + "/bin/win64/gmod.exe", "not a real exe");
        fs::create_directories(p8(game + "/garrysmod"));
        server = base + "/server win";
        put(server + "/srcds_win64.exe", "x");
        fs::create_directories(p8(server + "/garrysmod"));
        spare = base + "/spare server";
        put(spare + "/srcds_win64.exe", "x");
        fs::create_directories(p8(spare + "/garrysmod"));
    }
    ~Rig() {
        std::error_code ec;
        fs::remove_all(p8(base), ec);
    }
    void install(const std::string &root, const std::string &version) {
        put(dll_of(root), module_bytes(version, "old"));
        put(root + kLoader, "-- loader " + version);
    }
    void install_all(const std::string &version) {
        install(game, version);
        install(server, version);
        install(spare, version);
    }
    bool is_shipped(const std::string &root) const {
        return get(dll_of(root)) == get(dll_of(shipped)) && get(root + kLoader) == get(shipped + kLoader);
    }
    Options options() const {
        Options o;
        o.shipped = shipped;
        o.stamp = "20261221-120000";
        return o;
    }
    std::vector<Place> places() const { return {{game, "game"}, {server, "srcds"}, {spare, "remembered"}}; }
};

json entry(const json &rep, const std::string &root) {
    for (const auto &e : rep.value("places", json::array()))
        if (place_key(e.value("path", "")) == place_key(root)) return e;
    return json::object();
}
std::string s(const json &e, const char *k) { return e.contains(k) && e[k].is_string() ? e[k].get<std::string>() : ""; }

size_t leftovers(const std::string &root) {
    size_t n = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(p8(root), ec), end; !ec && it != end; it.increment(ec))
        if (it->path().u8string().find("gmcp-new") != std::string::npos) ++n;
    return n;
}

void test_decide() {
    auto f = [](bool present, bool dll_same, bool loader_same, int cmp) { return Facts{present, dll_same, loader_same, cmp}; };
    Flags none, install{true, false, false}, down{false, true, false}, asked{false, false, true};
    Plan p = decide(f(true, true, true, 0), none);
    CHECK(p.state == State::Current && p.action == Action::None && !p.left_to_do);
    p = decide(f(true, false, false, -1), none);
    CHECK(p.state == State::Outdated && p.action == Action::Update);
    // The same version but another build, or only the loader differs: the pair is replaced.
    CHECK(decide(f(true, false, true, 0), none).action == Action::Update);
    CHECK(decide(f(true, true, false, 0), none).action == Action::Update);
    // Never downgraded without the flag; nothing left to do, it is not behind.
    p = decide(f(true, false, false, 1), none);
    CHECK(p.state == State::Newer && p.action == Action::None && !p.left_to_do);
    p = decide(f(true, false, false, 1), down);
    CHECK(p.state == State::Newer && p.action == Action::Update);
    // Missing: not added unless asked for; a place named with --place still has something left to do.
    p = decide(f(false, false, false, 0), none);
    CHECK(p.state == State::Missing && p.action == Action::None && !p.left_to_do);
    p = decide(f(false, false, false, 0), asked);
    CHECK(p.action == Action::None && p.left_to_do);
    p = decide(f(false, false, true, 0), install);
    CHECK(p.state == State::Missing && p.action == Action::Install);
    CHECK(std::string(state_name(State::Outdated)) == "outdated" && std::string(state_name(State::Newer)) == "newer");
}

void test_recognise(Rig &r) {
    CHECK(recognise(r.game) == "client");
    CHECK(recognise(r.server) == "server");
    CHECK(recognise(r.server + "\\") == "server");
    fs::create_directories(p8(r.base + "/empty/garrysmod"));
    CHECK(recognise(r.base + "/empty").empty());
    CHECK(recognise(r.base + "/nowhere").empty());
    CHECK(recognise("").empty());
    // The 32-bit server branch has no 64-bit program; a Linux server is not a place of this command.
    put(r.base + "/old/srcds.exe", "x");
    fs::create_directories(p8(r.base + "/old/garrysmod"));
    CHECK(recognise(r.base + "/old").empty());
    put(r.base + "/lx/srcds_run_x64", "x");
    fs::create_directories(p8(r.base + "/lx/garrysmod"));
    CHECK(recognise(r.base + "/lx").empty());
    // A program without a garrysmod folder next to it.
    put(r.base + "/bare/srcds_win64.exe", "x");
    CHECK(recognise(r.base + "/bare").empty());
    CHECK(place_key(r.game) == place_key(r.game + "/") && place_key(r.game) == place_key(r.game + "\\"));
#ifdef _WIN32
    CHECK(place_key("C:/Games/Server") == place_key("c:\\games\\server\\"));
#endif
    CHECK(place_key(r.game) != place_key(r.server));
}

void test_three_places() {
    Rig r;
    r.install_all("0.3.10");
    Options o = r.options();
    o.dry_run = true;
    json rep = sync(r.places(), o);
    CHECK(rep["places"].size() == 3 && rep.value("left_to_do", false));
    CHECK(s(entry(rep, r.game), "state") == "outdated" && s(entry(rep, r.game), "action") == "would_update");
    CHECK(s(entry(rep, r.game), "kind") == "client" && s(entry(rep, r.server), "installed") == "0.3.10");
    CHECK(s(rep, "shipped") == "0.3.11");
    CHECK(get(dll_of(r.game)) == module_bytes("0.3.10", "old") && !fs::exists(p8(r.game + "/garrysmod/data")));  // a dry run writes nothing

    o.dry_run = false;
    rep = sync(r.places(), o);
    CHECK(!rep.value("left_to_do", true));
    for (const std::string *root : {&r.game, &r.server, &r.spare}) {
        CHECK(s(entry(rep, *root), "action") == "updated");
        CHECK(r.is_shipped(*root));
        CHECK(leftovers(*root) == 0);
    }
    // The old pair is kept, versioned and dated, where the game never runs Lua from.
    std::string backup = r.game + "/garrysmod/data/mcpagent/module_backup/0.3.10-20261221-120000";
    CHECK(get(backup + "/gmsv_mcpagent_win64.dll") == module_bytes("0.3.10", "old"));
    CHECK(get(backup + "/mcpagent_boot.lua") == "-- loader 0.3.10");
    CHECK(s(entry(rep, r.game), "backup").find("module_backup") != std::string::npos);

    rep = sync(r.places(), o);  // a second run does nothing
    CHECK(!rep.value("left_to_do", true));
    for (const auto &e : rep["places"]) CHECK(s(e, "state") == "current" && s(e, "action") == "none" && !e.contains("backup"));
    size_t backups = 0;
    std::error_code ec;
    for (fs::directory_iterator it(p8(r.game + "/garrysmod/data/mcpagent/module_backup"), ec), end; !ec && it != end; it.increment(ec)) ++backups;
    CHECK(backups == 1);
    // The same second again after an old pair came back: the first backup is not overwritten.
    r.install(r.game, "0.3.10");
    rep = sync({{r.game, "game"}}, o);
    CHECK(s(entry(rep, r.game), "backup").find("0.3.10-20261221-120000-2") != std::string::npos);
}

void test_missing_newer_unmarked() {
    Rig r;
    r.install(r.game, "0.4.0");
    r.install(r.server, "");  // built before the version marker existed
    Options o = r.options();
    json rep = sync(r.places(), o);
    CHECK(s(entry(rep, r.game), "state") == "newer" && s(entry(rep, r.game), "action") == "none" && get(dll_of(r.game)) == module_bytes("0.4.0", "old"));
    CHECK(s(entry(rep, r.server), "state") == "outdated" && r.is_shipped(r.server));
    CHECK(fs::exists(p8(r.server + "/garrysmod/data/mcpagent/module_backup/unmarked-20261221-120000")));
    CHECK(s(entry(rep, r.spare), "state") == "missing" && s(entry(rep, r.spare), "action") == "none");
    CHECK(!rep.value("left_to_do", true));
    CHECK(get(dll_of(r.spare)) == "<absent>");

    rep = sync({{r.spare, "--place", true}}, o);
    CHECK(rep.value("left_to_do", false));
    o.install = true;
    o.allow_downgrade = true;
    rep = sync(r.places(), o);
    CHECK(s(entry(rep, r.spare), "action") == "installed" && r.is_shipped(r.spare) && !entry(rep, r.spare).contains("backup"));
    CHECK(s(entry(rep, r.game), "action") == "updated" && r.is_shipped(r.game));
    CHECK(!rep.value("left_to_do", true));
}

void test_places_that_fail() {
    Rig r;
    r.install_all("0.3.10");
    fs::create_directories(p8(r.base + "/not a game"));
    put(r.base + "/plain.txt", "x");
    std::vector<Place> places = {{r.base + "/gone", "remembered"}, {r.base + "/not a game", "--place", true}, {r.base + "/plain.txt", "--place", true},
                                 {r.server, "srcds"}, {r.server + "\\", "remembered"}};
    json rep = sync(places, r.options());
    CHECK(rep.value("places", json::array()).size() == 4);  // the server once
    CHECK(s(entry(rep, r.base + "/gone"), "state") == "unreachable");
    CHECK(s(entry(rep, r.base + "/not a game"), "state") == "unrecognised");
    CHECK(s(entry(rep, r.base + "/plain.txt"), "state") == "unrecognised");
    CHECK(s(entry(rep, r.server), "action") == "updated" && r.is_shipped(r.server));  // one failing never stops the others
    CHECK(rep.value("left_to_do", false));
    // A remembered folder that is something else now is not work to do.
    rep = sync({{r.base + "/not a game", "remembered"}}, r.options());
    CHECK(!rep.value("left_to_do", true));

    // The shipped module cannot be read: nothing is touched.
    Options o = r.options();
    o.shipped = r.base + "/no plugin";
    rep = sync(r.places(), o);
    CHECK(rep.value("left_to_do", false) && s(entry(rep, r.game), "state") == "error" && get(dll_of(r.game)) == module_bytes("0.3.10", "old"));
}

void test_interrupted_pair() {
    Rig r;
    r.install_all("0.3.10");
    // Killed between the two files: new module, old loader. The next run finishes the job.
    put(dll_of(r.game), get(dll_of(r.shipped)));
    json rep = sync({{r.game, "game"}}, r.options());
    CHECK(s(entry(rep, r.game), "state") == "outdated" && s(entry(rep, r.game), "action") == "updated" && r.is_shipped(r.game));

    // The loader cannot be replaced after the module was: the module is put back.
    Options o = r.options();
    std::string server = r.server;
    o.between_files = [server](const std::string &) {
        std::error_code ec;
        fs::remove(p8(server + kLoader), ec);
        fs::create_directories(p8(server + kLoader + "/in the way"), ec);
    };
    rep = sync({{r.server, "srcds"}}, o);
    CHECK(s(entry(rep, r.server), "action") == "failed" && rep.value("left_to_do", false));
    CHECK(get(dll_of(r.server)) == module_bytes("0.3.10", "old"));
    CHECK(leftovers(r.server) == 0);
    // The same on a first install: no half pair stays.
    std::error_code ec;
    fs::remove(p8(dll_of(r.spare)), ec);
    fs::remove(p8(r.spare + kLoader), ec);
    Options oi = r.options();
    oi.install = true;
    std::string spare = r.spare;
    oi.between_files = [spare](const std::string &) {
        std::error_code e2;
        fs::create_directories(p8(spare + kLoader + "/in the way"), e2);
    };
    rep = sync({{r.spare, "srcds"}}, oi);
    CHECK(s(entry(rep, r.spare), "action") == "failed" && get(dll_of(r.spare)) == "<absent>");
}

#ifdef _WIN32
void test_in_use() {
    Rig r;
    r.install_all("0.3.10");
    std::wstring w = fs::u8path(dll_of(r.game)).wstring();
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);  // opened without sharing
    CHECK(h != INVALID_HANDLE_VALUE);
    json rep = sync(r.places(), r.options());
    CloseHandle(h);
    json e = entry(rep, r.game);
    CHECK(s(e, "state") == "in_use" && s(e, "action") == "none" && rep.value("left_to_do", false));
    CHECK(get(dll_of(r.game)) == module_bytes("0.3.10", "old") && get(r.game + kLoader) == "-- loader 0.3.10");
    CHECK(r.is_shipped(r.server) && r.is_shipped(r.spare));

    // A module mapped as a program image (what a running game does): readable, not replaceable.
    Rig r2;
    r2.install(r2.game, "0.3.10");
    std::wstring target = fs::u8path(dll_of(r2.game)).wstring();
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    CHECK(CopyFileW((std::wstring(sys) + L"\\version.dll").c_str(), target.c_str(), FALSE));
    HMODULE m = LoadLibraryW(target.c_str());
    CHECK(m != nullptr);
    std::string before = get(dll_of(r2.game));
    rep = sync({{r2.game, "game"}}, r2.options());
    e = entry(rep, r2.game);
    CHECK(s(e, "state") == "in_use" && get(dll_of(r2.game)) == before && get(r2.game + kLoader) == "-- loader 0.3.10");
    CHECK(e.value("pid", 0u) == GetCurrentProcessId());
    if (m) FreeLibrary(m);
}
#endif

}  // namespace

void test_module_sync() {
    test_decide();
    {
        Rig r;
        test_recognise(r);
    }
    test_three_places();
    test_missing_newer_unmarked();
    test_places_that_fail();
    test_interrupted_pair();
#ifdef _WIN32
    test_in_use();
#endif
}
