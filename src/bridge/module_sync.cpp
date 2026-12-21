#include "bridge/module_sync.h"

#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <tuple>

#include "modcheck.h"
#ifdef _WIN32
#include <windows.h>
#include <restartmanager.h>
#endif

namespace modsync {
namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

const char *const kModule = "/garrysmod/lua/bin/gmsv_mcpagent_win64.dll";
const char *const kLoader = "/garrysmod/lua/autorun/server/mcpagent_boot.lua";
const char *const kNewSuffix = ".gmcp-new";

fs::path u8(const std::string &s) { return fs::u8path(s); }
bool is_file(const std::string &p) {
    std::error_code ec;
    return fs::is_regular_file(u8(p), ec);
}
bool is_dir(const std::string &p) {
    std::error_code ec;
    return fs::is_directory(u8(p), ec);
}
bool there(const std::string &p) {
    std::error_code ec;
    return fs::exists(u8(p), ec);
}
bool read(const std::string &p, std::string &out) {
    std::ifstream in(u8(p), std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}
// Written and read back: a full disk or a dropped share must not pass for a copy.
bool write(const std::string &p, const std::string &data) {
    {
        std::ofstream o(u8(p), std::ios::binary | std::ios::trunc);
        if (!o) return false;
        o.write(data.data(), (std::streamsize)data.size());
        o.flush();
        if (!o) return false;
    }
    std::string back;
    return read(p, back) && back == data;
}
void drop(const std::string &p) {
    std::error_code ec;
    if (fs::is_regular_file(u8(p), ec)) fs::remove(u8(p), ec);
}
bool move_over(const std::string &from, const std::string &to) {
    std::error_code ec;
    fs::rename(u8(from), u8(to), ec);  // replaces the target
    return !ec;
}

#ifdef _WIN32
// Another process holds the file (a loaded module, or one opened without sharing): it cannot be replaced.
bool held(const std::string &p) {
    std::wstring w = u8(p).wstring();
    HANDLE h = CreateFileW(w.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return false;
    }
    DWORD e = GetLastError();
    if (e == ERROR_SHARING_VIOLATION || e == ERROR_USER_MAPPED_FILE || e == ERROR_LOCK_VIOLATION) return true;
    if (e != ERROR_ACCESS_DENIED) return false;
    DWORD a = GetFileAttributesW(w.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_READONLY);
}
// The process that holds it, as the Restart Manager knows it (0: unknown).
uint32_t holder(const std::string &p) {
    DWORD session = 0;
    WCHAR key[CCH_RM_SESSION_KEY + 1] = {};
    if (RmStartSession(&session, 0, key) != ERROR_SUCCESS) return 0;
    std::wstring w = u8(p).make_preferred().wstring();
    LPCWSTR files[] = {w.c_str()};
    uint32_t pid = 0;
    if (RmRegisterResources(session, 1, files, 0, nullptr, 0, nullptr) == ERROR_SUCCESS) {
        UINT needed = 0, n = 8;
        RM_PROCESS_INFO info[8];
        DWORD reasons = 0;
        DWORD r = RmGetList(session, &needed, &n, info, &reasons);
        if ((r == ERROR_SUCCESS || r == ERROR_MORE_DATA) && n > 0) pid = info[0].Process.dwProcessId;
    }
    RmEndSession(session);
    return pid;
}
#else
bool held(const std::string &) { return false; }  // the command is Windows only
uint32_t holder(const std::string &) { return 0; }
#endif

struct Shipped {
    std::string module, loader, version;
    bool ok() const { return !module.empty() && !loader.empty(); }
};
Shipped read_shipped(const std::string &dir) {
    Shipped s;
    if (dir.empty() || !read(dir + kModule, s.module) || !read(dir + kLoader, s.loader)) return Shipped();
    s.version = modcheck::find_version(s.module);
    return s;
}

struct Look {
    std::string state;  // "" when the facts hold; else unrecognised, unreachable, in_use, error
    std::string kind, installed, old_module, old_loader, note;
    bool had_module = false, had_loader = false;
    uint32_t pid = 0;
    Facts facts;
};

Look inspect(const std::string &root, const Shipped &s, const Flags &flags) {
    Look l;
    if (!is_dir(root)) {
        if (there(root)) l.state = "unrecognised", l.note = "not a folder";
        else l.state = "unreachable", l.note = "the folder cannot be reached (drive unplugged, folder moved or deleted)";
        return l;
    }
    l.kind = recognise(root);
    if (l.kind.empty()) {
        l.state = "unrecognised";
        l.note = "neither a 64-bit Garry's Mod nor a 64-bit dedicated server (no gmod / srcds program next to garrysmod/)";
        return l;
    }
    if (!s.ok()) {
        l.state = "error";
        l.note = "this release's module cannot be read: nothing was touched";
        return l;
    }
    const std::string module = root + kModule, loader = root + kLoader;
    auto cannot_read = [&](const std::string &p) {
        if (held(p)) l.state = "in_use", l.pid = holder(p), l.note = "another program holds " + p + ": close it and run this again";
        else l.state = "error", l.note = p + " cannot be read";
        return l;
    };
    l.had_module = there(module);
    if (l.had_module && !read(module, l.old_module)) return cannot_read(module);
    l.had_loader = there(loader);
    if (l.had_loader && !read(loader, l.old_loader)) return cannot_read(loader);
    l.installed = l.had_module ? modcheck::find_version(l.old_module) : "";
    l.facts.dll_present = l.had_module;
    l.facts.dll_same = l.had_module && l.old_module == s.module;
    l.facts.loader_same = l.had_loader && l.old_loader == s.loader;
    l.facts.version_cmp = l.installed.empty() ? -1 : modcheck::compare_versions(l.installed, s.version);
    if (decide(l.facts, flags).action != Action::None) {  // about to be written: can it be?
        for (const std::string *p : {&module, &loader})
            if (there(*p) && held(*p)) {
                l.state = "in_use";
                l.pid = holder(*p);
                l.note = "a running game or server has it loaded: close it and run this again";
                break;
            }
    }
    return l;
}

struct Applied {
    std::string action, note, backup;
};

Applied apply(const std::string &root, const Look &l, const Shipped &s, const Options &o) {
    const std::string module = root + kModule, loader = root + kLoader;
    const std::string new_module = module + kNewSuffix, new_loader = loader + kNewSuffix;
    Applied a;
    auto fail = [&](const std::string &note) {
        drop(new_module);
        drop(new_loader);
        a.action = "failed";
        a.note = note;
        return a;
    };
    std::error_code ec;
    if (l.had_module || l.had_loader) {  // the old pair, kept where the game never runs Lua from
        std::string stamp = o.stamp;
        if (stamp.empty()) {
            std::time_t t = std::time(nullptr);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            char buf[32];
            std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", &tm);
            stamp = buf;
        }
        std::string version;
        for (char c : l.installed) version += (isalnum((unsigned char)c) || c == '.' || c == '-') ? c : '_';
        const std::string base = root + "/garrysmod/data/mcpagent/module_backup/" + (version.empty() ? "unmarked" : version) + "-" + stamp;
        std::string dir = base;
        for (int n = 2; there(dir) && n < 100; ++n) dir = base + "-" + std::to_string(n);
        fs::create_directories(u8(dir), ec);
        if ((l.had_module && !write(dir + "/gmsv_mcpagent_win64.dll", l.old_module)) || (l.had_loader && !write(dir + "/mcpagent_boot.lua", l.old_loader)))
            return fail("no backup could be written in " + dir + ": nothing was changed");
        a.backup = dir;
    }
    for (const auto &[target, temp, data] : {std::tuple<const std::string &, const std::string &, const std::string &>{module, new_module, s.module},
                                             std::tuple<const std::string &, const std::string &, const std::string &>{loader, new_loader, s.loader}}) {
        fs::create_directories(u8(target).parent_path(), ec);
        drop(temp);
        if (!write(temp, data)) return fail("the new file could not be written next to " + target + ": nothing was changed");
    }
    if (!move_over(new_module, module)) return fail(held(module) ? "the module is in use: close the game or server and run this again" : module + " could not be replaced");
    if (o.between_files) o.between_files(root);
    if (!move_over(new_loader, loader)) {
        // Together or not at all: the old module back.
        bool back;
        if (l.had_module) back = write(new_module, l.old_module) && move_over(new_module, module);
        else {
            std::error_code re;
            fs::remove(u8(module), re);
            back = !re;
        }
        return fail(loader + " could not be replaced" + (back ? ": the module was put back as it was" : " and the module could not be put back: restore the pair from " + a.backup));
    }
    std::string m, b;
    if (!read(module, m) || m != s.module || !read(loader, b) || b != s.loader) return fail("the files read back differ from the release's: run this again (backup: " + a.backup + ")");
    a.action = l.had_module ? "updated" : "installed";
    return a;
}

}  // namespace

Plan decide(const Facts &f, const Flags &flags) {
    Plan p;
    if (!f.dll_present) {
        p.state = State::Missing;
        if (flags.install) p.action = Action::Install;
        else {
            p.left_to_do = flags.asked;
            p.reason = "gmod-mcp is not installed there: --install adds it";
        }
        return p;
    }
    if (f.dll_same && f.loader_same) return p;
    if (f.version_cmp > 0) {
        p.state = State::Newer;
        if (flags.allow_downgrade) p.action = Action::Update;
        else p.reason = "newer than this release's: kept (--allow-downgrade replaces it)";
        return p;
    }
    p.state = State::Outdated;
    p.action = Action::Update;
    if (f.version_cmp == 0) p.reason = f.dll_same ? "only the loader differs" : "same version, another build";
    return p;
}

const char *state_name(State s) {
    switch (s) {
        case State::Current: return "current";
        case State::Outdated: return "outdated";
        case State::Newer: return "newer";
        default: return "missing";
    }
}

std::string recognise(const std::string &root) {
    std::string r = root;
    while (r.size() > 1 && (r.back() == '/' || r.back() == '\\')) r.pop_back();
    if (r.empty() || !is_dir(r + "/garrysmod")) return "";
    if (is_file(r + "/srcds_win64.exe")) return "server";
    if (is_file(r + "/gmod_win64.exe") || is_file(r + "/bin/win64/gmod.exe")) return "client";
    return "";
}

std::string place_key(const std::string &root) {
    std::string k = root;
    for (char &c : k)
        if (c == '\\') c = '/';
#ifdef _WIN32
        else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
#endif
    while (k.size() > 1 && k.back() == '/') k.pop_back();
    return k;
}

json sync(const std::vector<Place> &places, const Options &o) {
    const Shipped shipped = read_shipped(o.shipped);
    json out{{"dry_run", o.dry_run}, {"shipped", shipped.version.empty() ? json() : json(shipped.version)}, {"places", json::array()}};
    bool left = false;
    std::set<std::string> seen;
    for (const auto &place : places) {
        if (!seen.insert(place_key(place.root)).second) continue;
        std::string root = place.root;
        while (root.size() > 1 && (root.back() == '/' || root.back() == '\\')) root.pop_back();
        const Flags flags{o.install, o.allow_downgrade, place.asked};
        json e{{"path", place.root}, {"found_by", place.found_by}};
        std::string action = "none", note;
        try {  // one place failing never stops the others
            const Look l = inspect(root, shipped, flags);
            if (!l.kind.empty()) e["kind"] = l.kind;
            if (!l.installed.empty()) e["installed"] = l.installed;
            if (l.pid) e["pid"] = l.pid;
            note = l.note;
            if (!l.state.empty()) {
                e["state"] = l.state;
                // A folder that was only remembered and is something else now is not work to do.
                left = left || l.state != "unrecognised" || place.asked;
            } else {
                const Plan p = decide(l.facts, flags);
                e["state"] = state_name(p.state);
                note = p.reason;
                left = left || p.left_to_do;
                if (p.action != Action::None && o.dry_run) {
                    action = p.action == Action::Install ? "would_install" : "would_update";
                    left = true;
                } else if (p.action != Action::None) {
                    const Applied a = apply(root, l, shipped, o);
                    action = a.action;
                    if (!a.note.empty()) note = a.note;
                    if (!a.backup.empty()) e["backup"] = a.backup;
                    left = left || (a.action != "updated" && a.action != "installed");
                }
            }
        } catch (const std::exception &ex) {
            e["state"] = "error";
            action = "failed";
            note = ex.what();
            left = true;
        }
        e["action"] = action;
        if (!note.empty()) e["note"] = note;
        out["places"].push_back(std::move(e));
    }
    out["left_to_do"] = left;
    return out;
}

}  // namespace modsync
