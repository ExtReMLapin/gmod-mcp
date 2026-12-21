// Issue #47: instances_launch {kind: "srcds"} starts Garry's Mod dedicated servers. The pure parts, unit-tested without a game or a disk:
// finding an installed server (Steam app 4020), the command line of a test server, the game ports, the options the launcher owns.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace srcds {

constexpr const char *kExe = "srcds_win64.exe";  // the 64-bit server: the module is 64-bit, srcds.exe is 32-bit
constexpr int kFirstGamePort = 27015;             // the engine's own default
constexpr int kDefaultMaxPlayers = 2;
constexpr int kMaxServers = 8;                     // as for clients: the module's HTTP ports are base..base+15 for every instance

// The file system as the search sees it (the bridge gives the real one, a test gives a table).
struct Fs {
    std::function<bool(const std::string &)> is_file;
    std::function<bool(const std::string &)> is_dir;
    std::function<bool(const std::string &, std::string &)> read;  // whole file, false when unreadable
};

// The "path" entries of Steam's libraryfolders.vdf (backslashes un-doubled).
std::vector<std::string> vdf_library_paths(const std::string &vdf);

// "installdir" of steamapps/appmanifest_4020.acf ("" when absent): Steam names the folder GarrysModDS.
std::string manifest_installdir(const std::string &acf);

// A server folder: srcds_win64.exe next to a garrysmod folder.
bool is_server_dir(const std::string &dir, const Fs &fs);

struct Found {
    std::string dir;       // a folder holding srcds_win64.exe and garrysmod/ ("" when none)
    std::string how;       // where it was found (for the answer)
    std::string only_32;   // a server folder that has srcds.exe but no srcds_win64.exe (the 32-bit branch): named in the error
};
// Looks in each root, in order: the root itself, <root>/server, <root>/GarrysModDS, and <root>/steamapps/common/<installdir> (a Steam
// library or a SteamCMD folder; installdir from its appmanifest_4020.acf, else GarrysModDS). `roots` is: the folders the caller
// gave, then Steam's libraries, then the usual SteamCMD places.
Found find_server(const std::vector<std::string> &roots, const Fs &fs);

// Where to look, in order. `given` (the server_dir argument) is the only place when present. Otherwise: the folder remembered from a
// former launch or status (the bridge's cache: srcds_root), the folder of the remembered steamcmd.exe (a SteamCMD folder holds
// steamapps/common/GarrysModDS), then Steam's libraries, then the usual SteamCMD places. Empty entries and repeats are dropped.
std::vector<std::string> search_roots(const std::string &given, const std::string &cached_root, const std::string &cached_steamcmd,
                                      const std::vector<std::string> &steam_libraries, const std::vector<std::string> &common_places);

// The first steamcmd.exe among <dir>/steamcmd.exe and <dir>/steamcmd/steamcmd.exe for each dir ("" when none).
std::string find_steamcmd(const std::vector<std::string> &dirs, const Fs &fs);

// A dedicated server installed with SteamCMD does not update itself (the game client does, through Steam): a test server must run the same
// game version as the client. garrysmod/steam.inf (read only): PatchVersion=2026.04.29, ClientVersion=, ServerVersion=.
struct SteamInf {
    std::string patch, client, server;  // "" when absent
    bool known() const { return !patch.empty(); }
};
SteamInf parse_steam_inf(const std::string &text);
// "buildid" of steamapps/appmanifest_4020.acf ("" when absent); not "TargetBuildID".
std::string manifest_buildid(const std::string &acf);
enum class Freshness {
    Unknown,      // a version is missing: nothing can be said
    Same,
    ServerOlder,  // the server needs an update
    ServerNewer,  // the game is the one that is behind (not the server's problem)
};
// Dotted numbers compared field by field ("2026.04.29" < "2026.10.02"), PatchVersion first; when equal, ClientVersion then ServerVersion if both sides have one.
Freshness compare_inf(const SteamInf &server, const SteamInf &game);
const char *freshness_name(Freshness f);  // "unknown", "same", "server_older", "server_newer"
// The exact command that brings the server up to date (the agent asks the user: it is a download). `steamcmd`: the path of steamcmd.exe when known.
std::string update_command(const std::string &server_dir, const std::string &steamcmd);

// The ports of `count` servers: the first free one from `first`, then the next free ones, never twice. is_free tells whether a
// port can be used (the bridge tries to bind it). Empty when there are not enough below 65000.
std::vector<int> pick_ports(int count, int first, const std::function<bool(int)> &is_free);

// max players of the servers: the argument when given, else what the bots need (at least kDefaultMaxPlayers). "" when it is
// valid, else the invalid_params text (bots do not fit in the slots).
std::string check_slots(bool maxplayers_given, int maxplayers, int bots, int &effective);

// Tokens of launch_args the launcher owns (-ip, -port, +maxplayers, +map, +sv_lan, +sv_cheats...): "" if all accepted, else a message
// naming the first refused one. Call after launchopts::check_launch_args (which refuses -mcp*, -game, quotes...).
std::string check_extra_args(const std::vector<std::string> &tokens);

struct Options {
    int game_port = kFirstGamePort;
    int mcp_base_port = 27080;      // -mcpport is written only when it is not the default
    std::string map = "gm_construct";
    int maxplayers = kDefaultMaxPlayers;
    bool cheats = true;
    bool bench = false;              // -mcp_bench (the module's benchmark mode, issue #46)
    std::string owner_token;         // launchopts::encode_owner(owner), "" = none
    std::vector<std::string> extra;  // validated launch_args, last so that a +convar of theirs wins
};
// Everything after the executable. Loopback only (-ip 127.0.0.1), LAN mode (+sv_lan 1), the module on (-mcp), marked as a test server
// (-mcp_test_client: the module gives the archived convars back, the owner label travels in the heartbeat), no crash dialog, the
// server thinks while nobody is connected. Never a token that writes the user's configuration.
std::string command_line(const Options &o);

// Issue #55: a server that never registers (gmod-mcp did not load in it) is replaced once inside the launch, instead of holding the call
// until its timeout. The pure decision; the launch loop does the killing and the starting.
enum class Boot {
    Silent,   // started, never registered with the coordinator
    Loading,  // registered, still loading its map
    Ready,
};
struct SilentRules {
    double floor_s = 45;           // never judged stuck before this (the usual start is under 15 s)
    double factor = 3;             // ... nor before factor x the slowest ready sibling's start
    double alone_s = 120;          // a call with one server has no sibling to compare with: a heavy map must not be killed early
    double alone_share = 2.0 / 3;  // ... nor before this share of the timeout
    double min_left_s = 15;        // the replacement needs at least this long before the timeout
    double left_factor = 1.5;      // ... and left_factor x the slowest ready sibling's start
    double alone_left_s = 30;
};
struct Waiting {
    double elapsed_s = 0;               // since this process was started
    double left_s = 0;                  // until the call's timeout
    Boot boot = Boot::Silent;
    bool replaced = false;              // it is already a replacement (or was replaced once)
    int count = 1;                      // servers of the call
    std::vector<double> sibling_ready_s;  // start-to-ready times of the other servers of the call that are ready
};
// True when this process is to be terminated and started again now.
bool replace_silent(const Waiting &w, const SilentRules &r = SilentRules());

}  // namespace srcds
