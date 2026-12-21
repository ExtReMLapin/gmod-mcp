#include "srcds.h"

#include <algorithm>
#include <cctype>
#include <regex>
#include <set>

namespace srcds {

namespace {
std::string join(const std::string &dir, const std::string &rel) {
    std::string d = dir;
    while (!d.empty() && (d.back() == '/' || d.back() == '\\')) d.pop_back();
    return d + "/" + rel;
}
std::string lower(std::string s) {
    for (auto &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
}  // namespace

std::vector<std::string> vdf_library_paths(const std::string &vdf) {
    std::vector<std::string> out;
    std::regex re("\"path\"\\s+\"([^\"]+)\"");
    for (std::sregex_iterator it(vdf.begin(), vdf.end(), re), end; it != end; ++it) {
        std::string p = (*it)[1], un;
        for (size_t i = 0; i < p.size(); ++i) {
            if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') ++i;
            un += p[i];
        }
        if (!un.empty()) out.push_back(un);
    }
    return out;
}

std::string manifest_installdir(const std::string &acf) {
    std::smatch m;
    std::regex re("\"installdir\"\\s+\"([^\"]+)\"");
    if (!std::regex_search(acf, m, re)) return "";
    std::string d = m[1];
    // A folder name, never a path: the manifest is data from disk, not something to follow out of the library.
    if (d.find_first_of("/\\:") != std::string::npos || d == "." || d == "..") return "";
    return d;
}

bool is_server_dir(const std::string &dir, const Fs &fs) { return fs.is_file(join(dir, kExe)) && fs.is_dir(join(dir, "garrysmod")); }

Found find_server(const std::vector<std::string> &roots, const Fs &fs) {
    Found f;
    std::set<std::string> seen;
    auto consider = [&](const std::string &dir, const std::string &how) {
        if (!f.dir.empty() || dir.empty() || !seen.insert(lower(dir)).second) return;
        if (is_server_dir(dir, fs)) {
            f.dir = dir;
            f.how = how;
        } else if (f.only_32.empty() && fs.is_file(join(dir, "srcds.exe")) && fs.is_dir(join(dir, "garrysmod"))) {
            f.only_32 = dir;
        }
    };
    for (const auto &r : roots) {
        if (r.empty()) continue;
        consider(r, "folder " + r);
        consider(join(r, "server"), "folder " + r + "/server");
        consider(join(r, "GarrysModDS"), "folder " + r + "/GarrysModDS");
        std::string acf, installdir;
        if (fs.read && fs.read(join(r, "steamapps/appmanifest_4020.acf"), acf)) installdir = manifest_installdir(acf);
        if (installdir.empty()) installdir = "GarrysModDS";
        consider(join(r, "steamapps/common/" + installdir), "Garry's Mod Dedicated Server (Steam app 4020) in " + r);
    }
    return f;
}

std::vector<std::string> search_roots(const std::string &given, const std::string &cached_root, const std::string &cached_steamcmd,
                                      const std::vector<std::string> &steam_libraries, const std::vector<std::string> &common_places) {
    if (!given.empty()) return {given};
    std::vector<std::string> out;
    std::set<std::string> seen;
    auto add = [&](const std::string &r) {
        if (!r.empty() && seen.insert(lower(r)).second) out.push_back(r);
    };
    add(cached_root);
    if (!cached_steamcmd.empty()) {
        size_t cut = cached_steamcmd.find_last_of("/\\");
        if (cut != std::string::npos) add(cached_steamcmd.substr(0, cut));
    }
    for (const auto &r : steam_libraries) add(r);
    for (const auto &r : common_places) add(r);
    return out;
}

std::string find_steamcmd(const std::vector<std::string> &dirs, const Fs &fs) {
    for (const auto &d : dirs) {
        if (d.empty()) continue;
        for (const char *rel : {"steamcmd.exe", "steamcmd/steamcmd.exe"})
            if (fs.is_file(join(d, rel))) return join(d, rel);
    }
    return "";
}

namespace {
std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) ++a;
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}
// -1, 0, 1: dotted numbers field by field; a missing field counts 0.
int cmp_dotted(const std::string &a, const std::string &b) {
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size()) {
        auto field = [](const std::string &s, size_t &at) {
            long long v = 0;
            while (at < s.size() && s[at] != '.') {
                if (std::isdigit((unsigned char)s[at]) && v < 100000000000LL) v = v * 10 + (s[at] - '0');
                ++at;
            }
            if (at < s.size()) ++at;  // the dot
            return v;
        };
        long long x = field(a, i), y = field(b, j);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}
}  // namespace

SteamInf parse_steam_inf(const std::string &text) {
    SteamInf r;
    size_t at = 0;
    while (at <= text.size()) {
        size_t e = text.find('\n', at);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(at, e - at);
        at = e + 1;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = lower(trim(line.substr(0, eq))), val = trim(line.substr(eq + 1));
        if (key == "patchversion") r.patch = val;
        else if (key == "clientversion") r.client = val;
        else if (key == "serverversion") r.server = val;
    }
    return r;
}

std::string manifest_buildid(const std::string &acf) {
    std::smatch m;
    std::regex re("\"buildid\"\\s+\"([0-9]+)\"");
    return std::regex_search(acf, m, re) ? m[1].str() : "";
}

Freshness compare_inf(const SteamInf &server, const SteamInf &game) {
    if (server.patch.empty() || game.patch.empty()) return Freshness::Unknown;
    int c = cmp_dotted(server.patch, game.patch);
    if (c == 0 && !server.client.empty() && !game.client.empty()) c = cmp_dotted(server.client, game.client);
    if (c == 0 && !server.server.empty() && !game.server.empty()) c = cmp_dotted(server.server, game.server);
    return c < 0 ? Freshness::ServerOlder : c > 0 ? Freshness::ServerNewer : Freshness::Same;
}

const char *freshness_name(Freshness f) {
    switch (f) {
        case Freshness::Same: return "same";
        case Freshness::ServerOlder: return "server_older";
        case Freshness::ServerNewer: return "server_newer";
        default: return "unknown";
    }
}

std::string update_command(const std::string &server_dir, const std::string &steamcmd) {
    return (steamcmd.empty() ? std::string("steamcmd") : "\"" + steamcmd + "\"") + " +force_install_dir \"" + server_dir +
           "\" +login anonymous +app_update 4020 -beta x86-64 validate +quit";
}

std::vector<int> pick_ports(int count, int first, const std::function<bool(int)> &is_free) {
    std::vector<int> out;
    for (int p = first; p < 65000 && (int)out.size() < count; ++p)
        if (is_free(p)) out.push_back(p);
    if ((int)out.size() < count) out.clear();
    return out;
}

std::string check_slots(bool maxplayers_given, int maxplayers, int bots, int &effective) {
    if (bots < 0) return "bots must be 0 or more";
    effective = maxplayers_given ? maxplayers : std::max(kDefaultMaxPlayers, bots);
    if (bots > effective)
        return "bots (" + std::to_string(bots) + ") do not fit in maxplayers (" + std::to_string(effective) + "): raise maxplayers or lower bots";
    return "";
}

std::string check_extra_args(const std::vector<std::string> &tokens) {
    for (const auto &t : tokens) {
        std::string name = lower(t);
        while (!name.empty() && (name[0] == '-' || name[0] == '+')) name.erase(0, 1);
        std::string use;
        if (name == "maxplayers") use = "use the maxplayers option";
        else if (name == "map") use = "use the map option";
        else if (name == "sv_cheats") use = "use the cheats option";
        else if (name == "ip" || name == "sv_lan") use = "test servers are always on loopback in LAN mode, never public";
        else if (name == "port" || name == "clientport" || name == "hostport") use = "the launcher picks free game ports itself";
        else if (name == "game" || name == "console") use = "the launcher sets it";
        if (!use.empty()) return "launch_args: " + t + " is refused: " + use;
    }
    return "";
}

std::string command_line(const Options &o) {
    // -console: without it srcds_win64 opens its "Start a dedicated server" dialog and waits for a click (seen live 2026-12-11).
    std::string c = "-console -mcp -mcp_test_client";
    if (o.mcp_base_port != 27080) c += " -mcpport " + std::to_string(o.mcp_base_port);
    if (!o.owner_token.empty()) c += " -mcp_owner " + o.owner_token;
    if (o.bench) c += " -mcp_bench";
    c += " -ip 127.0.0.1 -port " + std::to_string(o.game_port);
    c += " -nocrashdialog +sv_lan 1 +sv_hibernate_think 1";
    if (o.cheats) c += " +sv_cheats 1";
    c += " +maxplayers " + std::to_string(o.maxplayers);
    for (const auto &t : o.extra) c += " " + t;
    c += " +map " + o.map;  // last: the map starts the game with every convar above already set
    return c;
}

bool replace_silent(const Waiting &w, const SilentRules &r) {
    if (w.boot != Boot::Silent || w.replaced) return false;  // answered: a slow map is not a stuck server; and never twice
    double limit = 0, need = 0;
    if (!w.sibling_ready_s.empty()) {
        const double slowest = *std::max_element(w.sibling_ready_s.begin(), w.sibling_ready_s.end());
        limit = std::max(r.floor_s, r.factor * slowest);
        need = std::max(r.min_left_s, r.left_factor * slowest);
    } else {
        // Several servers and none ready: a heavy map (or a broken install), which a restart would only make worse.
        if (w.count > 1) return false;
        limit = std::max(r.alone_s, r.alone_share * (w.elapsed_s + w.left_s));
        need = r.alone_left_s;
    }
    return w.elapsed_s >= limit && w.left_s >= need;
}

}  // namespace srcds
