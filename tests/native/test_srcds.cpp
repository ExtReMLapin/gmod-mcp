// Issue #47: instances_launch {kind: "srcds"}: finding an installed dedicated server, the command line of a test server, the game ports.
#include <map>
#include <set>
#include <string>
#include <vector>

#include "check.h"
#include "srcds.h"

using namespace srcds;

namespace {
// A table instead of a disk: path -> file text ("" for a folder).
struct Disk {
    std::map<std::string, std::string> files;
    std::set<std::string> dirs;
    Fs fs() const {
        Fs f;
        f.is_file = [this](const std::string &p) { return files.count(p) > 0; };
        f.is_dir = [this](const std::string &p) { return dirs.count(p) > 0; };
        f.read = [this](const std::string &p, std::string &out) {
            auto it = files.find(p);
            if (it == files.end()) return false;
            out = it->second;
            return true;
        };
        return f;
    }
    void server(const std::string &dir) {
        files[dir + "/srcds_win64.exe"] = "MZ";
        dirs.insert(dir + "/garrysmod");
    }
};
bool has(const std::string &hay, const std::string &needle) { return hay.find(needle) != std::string::npos; }
bool ends(const std::string &s, const std::string &tail) { return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0; }
}  // namespace

void test_srcds() {
    // Steam's library list: the "path" entries, with the doubled backslashes of the file un-doubled.
    std::string vdf = "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n\t\t\"label\"\t\t\"\"\n\t}\n"
                      "\t\"1\"\n\t{\n\t\t\"path\"\t\t\"D:\\\\SteamLibrary\"\n\t}\n}\n";
    std::vector<std::string> libs = vdf_library_paths(vdf);
    CHECK(libs.size() == 2 && libs[0] == "C:\\Program Files (x86)\\Steam" && libs[1] == "D:\\SteamLibrary");
    CHECK(vdf_library_paths("").empty());
    CHECK(vdf_library_paths("garbage \"path\"").empty());

    // The folder name of app 4020 in its manifest; a manifest cannot point out of the library.
    CHECK(manifest_installdir("\"AppState\"\n{\n\t\"appid\"\t\t\"4020\"\n\t\"installdir\"\t\t\"GarrysModDS\"\n}") == "GarrysModDS");
    CHECK(manifest_installdir("\"installdir\" \"..\\\\..\\\\Windows\"").empty());
    CHECK(manifest_installdir("\"installdir\" \"C:\\\\x\"").empty());
    CHECK(manifest_installdir("\"installdir\" \"..\"").empty());
    CHECK(manifest_installdir("nothing").empty());

    // A server folder holds srcds_win64.exe and garrysmod/.
    Disk d;
    d.server("D:/gmod-srcds/server");
    CHECK(is_server_dir("D:/gmod-srcds/server", d.fs()));
    CHECK(is_server_dir("D:/gmod-srcds/server/", d.fs()));  // a trailing slash is the same folder
    CHECK(!is_server_dir("D:/gmod-srcds", d.fs()));

    // find_server: the roots in order; a root that is itself a server, or a Steam library / SteamCMD folder.
    Found f = find_server({"D:/gmod-srcds/server"}, d.fs());
    CHECK(f.dir == "D:/gmod-srcds/server" && has(f.how, "D:/gmod-srcds/server"));
    d.server("D:/SteamLibrary/steamapps/common/GarrysModDS");
    f = find_server({"C:/nowhere", "D:/SteamLibrary"}, d.fs());
    CHECK(f.dir == "D:/SteamLibrary/steamapps/common/GarrysModDS" && has(f.how, "Steam app 4020"));
    f = find_server({"D:/SteamLibrary", "D:/gmod-srcds/server"}, d.fs());
    CHECK(f.dir == "D:/SteamLibrary/steamapps/common/GarrysModDS");  // the first root that has one wins
    // The manifest names another folder.
    Disk m;
    m.files["E:/lib/steamapps/appmanifest_4020.acf"] = "\"installdir\"\t\"DS Gmod\"";
    m.server("E:/lib/steamapps/common/DS Gmod");
    CHECK(find_server({"E:/lib"}, m.fs()).dir == "E:/lib/steamapps/common/DS Gmod");
    // A SteamCMD folder with the server in a subfolder.
    Disk c;
    c.server("C:/steamcmd/server");
    CHECK(find_server({"C:/steamcmd"}, c.fs()).dir == "C:/steamcmd/server");
    // The same folder given twice (a library listed twice) is looked at once, without trouble.
    CHECK(find_server({"D:/SteamLibrary", "D:/SteamLibrary"}, d.fs()).dir == "D:/SteamLibrary/steamapps/common/GarrysModDS");
    // Nothing: empty, and a 32-bit-only server is named so that the error can say what to do.
    Disk none;
    CHECK(find_server({"C:/x", ""}, none.fs()).dir.empty());
    CHECK(find_server({}, none.fs()).dir.empty());
    Disk w32;
    w32.files["C:/old/srcds.exe"] = "MZ";
    w32.dirs.insert("C:/old/garrysmod");
    f = find_server({"C:/old"}, w32.fs());
    CHECK(f.dir.empty() && f.only_32 == "C:/old");
    // A real server found later wins over a 32-bit one met first.
    w32.server("C:/new");
    f = find_server({"C:/old", "C:/new"}, w32.fs());
    CHECK(f.dir == "C:/new" && f.only_32 == "C:/old");

    // Where to look: the given folder alone, else what was remembered first, then Steam's libraries, then the usual places.
    CHECK(search_roots("E:/srv", "D:/old", "D:/steamcmd/steamcmd.exe", {"C:/lib"}, {"C:/steamcmd"}) == std::vector<std::string>{"E:/srv"});
    std::vector<std::string> order = search_roots("", "D:/gmod-srcds/server", "D:/steamcmd/steamcmd.exe", {"C:/lib", "D:/gmod-srcds/server"}, {"C:/steamcmd", "c:/LIB"});
    CHECK((order == std::vector<std::string>{"D:/gmod-srcds/server", "D:/steamcmd", "C:/lib", "C:/steamcmd"}));  // no repeat, case-insensitive
    CHECK((search_roots("", "", "", {"C:/lib"}, {}) == std::vector<std::string>{"C:/lib"}));
    CHECK(search_roots("", "", "", {}, {}).empty());
    CHECK((search_roots("", "", "steamcmd.exe", {}, {}).empty()));  // a bare name has no folder
    // steamcmd.exe: in the folder or in its steamcmd/ subfolder; the first folder that has one.
    Disk sc;
    sc.files["D:/steamcmd/steamcmd.exe"] = "MZ";
    sc.files["D:/tools/steamcmd/steamcmd.exe"] = "MZ";
    CHECK(find_steamcmd({"C:/none", "D:/steamcmd", "D:/tools"}, sc.fs()) == "D:/steamcmd/steamcmd.exe");
    CHECK(find_steamcmd({"D:/tools"}, sc.fs()) == "D:/tools/steamcmd/steamcmd.exe");
    CHECK(find_steamcmd({"C:/none", ""}, sc.fs()).empty());
    CHECK(find_steamcmd({}, sc.fs()).empty());

    // Versions: a SteamCMD server does not update itself, the game does: the server must not be older than the game.
    SteamInf a = parse_steam_inf("PatchVersion=2026.04.29\r\nProductName=garrysmod\r\nappID=4000\r\n");
    CHECK(a.patch == "2026.04.29" && a.client.empty() && a.server.empty() && a.known());
    SteamInf b = parse_steam_inf("ClientVersion=2025\nServerVersion=2026\n  PatchVersion = 2026.10.02 \n");
    CHECK(b.patch == "2026.10.02" && b.client == "2025" && b.server == "2026");
    CHECK(!parse_steam_inf("").known() && !parse_steam_inf("nothing here").known() && !parse_steam_inf("PatchVersion=\n").known());
    CHECK(manifest_buildid("\"AppState\"\n{\n\t\"buildid\"\t\t\"25375525\"\n\t\"TargetBuildID\"\t\t\"25375526\"\n}") == "25375525");
    CHECK(manifest_buildid("\"TargetBuildID\" \"1\"").empty() && manifest_buildid("").empty());
    SteamInf old_s = parse_steam_inf("PatchVersion=2026.04.29"), new_g = parse_steam_inf("PatchVersion=2026.10.02");
    CHECK(compare_inf(old_s, new_g) == Freshness::ServerOlder);
    CHECK(compare_inf(new_g, old_s) == Freshness::ServerNewer);
    CHECK(compare_inf(old_s, old_s) == Freshness::Same);
    CHECK(compare_inf(parse_steam_inf("PatchVersion=2026.4.9"), parse_steam_inf("PatchVersion=2026.04.10")) == Freshness::ServerOlder);  // numbers, not text
    CHECK(compare_inf(parse_steam_inf("PatchVersion=2026.04.29"), parse_steam_inf("PatchVersion=2026.04.29.0")) == Freshness::Same);
    CHECK(compare_inf(SteamInf(), new_g) == Freshness::Unknown && compare_inf(old_s, SteamInf()) == Freshness::Unknown);
    // Same patch, different client / server version: that one decides, only when both sides have it.
    SteamInf c1 = parse_steam_inf("PatchVersion=1\nClientVersion=5"), c2 = parse_steam_inf("PatchVersion=1\nClientVersion=6"), c3 = parse_steam_inf("PatchVersion=1");
    CHECK(compare_inf(c1, c2) == Freshness::ServerOlder && compare_inf(c2, c1) == Freshness::ServerNewer && compare_inf(c1, c3) == Freshness::Same);
    CHECK(std::string(freshness_name(Freshness::ServerOlder)) == "server_older" && std::string(freshness_name(Freshness::Unknown)) == "unknown");
    CHECK(update_command("D:/gmod-srcds/server", "D:/steamcmd/steamcmd.exe") ==
          "\"D:/steamcmd/steamcmd.exe\" +force_install_dir \"D:/gmod-srcds/server\" +login anonymous +app_update 4020 -beta x86-64 validate +quit");
    CHECK(update_command("C:/srv", "") == "steamcmd +force_install_dir \"C:/srv\" +login anonymous +app_update 4020 -beta x86-64 validate +quit");

    // Game ports: free ones, in order, never twice.
    std::set<int> busy = {27015, 27016, 27018};
    auto is_free = [&](int p) { return busy.count(p) == 0; };
    std::vector<int> ports = pick_ports(3, 27015, is_free);
    CHECK(ports.size() == 3 && ports[0] == 27017 && ports[1] == 27019 && ports[2] == 27020);
    CHECK(pick_ports(0, 27015, is_free).empty());
    CHECK(pick_ports(2, 64999, [](int) { return true; }).empty());  // not enough room below the limit: nothing, not a partial list
    CHECK(pick_ports(1, 27015, [](int) { return false; }).empty());

    // Slots: bots need slots; the default grows with the bots, never below 2.
    int eff = 0;
    CHECK(check_slots(false, 0, 0, eff).empty() && eff == 2);
    CHECK(check_slots(false, 0, 1, eff).empty() && eff == 2);
    CHECK(check_slots(false, 0, 6, eff).empty() && eff == 6);
    CHECK(check_slots(true, 8, 6, eff).empty() && eff == 8);
    CHECK(has(check_slots(true, 4, 5, eff), "do not fit"));
    CHECK(!check_slots(false, 0, -1, eff).empty());

    // The options the launcher owns are refused in launch_args; the others pass.
    CHECK(check_extra_args({"+sv_gravity", "400", "-tickrate", "66"}).empty());
    CHECK(has(check_extra_args({"+maxplayers", "9"}), "maxplayers option"));
    CHECK(has(check_extra_args({"+map", "gm_flatgrass"}), "map option"));
    CHECK(has(check_extra_args({"+sv_cheats", "0"}), "cheats option"));
    CHECK(has(check_extra_args({"-ip", "0.0.0.0"}), "loopback"));
    CHECK(has(check_extra_args({"+ip", "0.0.0.0"}), "loopback"));
    CHECK(has(check_extra_args({"+sv_lan", "0"}), "never public"));
    CHECK(has(check_extra_args({"-port", "27015"}), "game ports"));
    CHECK(has(check_extra_args({"-CLIENTPORT", "1"}), "game ports"));
    CHECK(!check_extra_args({"-game", "x"}).empty());

    // The command line of a test server.
    Options o;
    o.game_port = 27017;
    std::string line = command_line(o);
    CHECK(has(line, "-mcp ") && has(line, "-mcp_test_client"));
    CHECK(has(line, "-ip 127.0.0.1") && has(line, "-port 27017") && has(line, "+sv_lan 1"));  // loopback only, never public
    CHECK(has(line, "-nocrashdialog") && has(line, "+sv_hibernate_think 1") && has(line, "+sv_cheats 1"));
    CHECK(has(line, "+maxplayers 2") && ends(line, " +map gm_construct"));
    CHECK(!has(line, "-mcpport") && !has(line, "-mcp_owner") && !has(line, "-mcp_bench"));  // nothing unasked
    CHECK(!has(line, "-condebug") && !has(line, "host_writeconfig"));
    CHECK(line.rfind("-console -mcp ", 0) == 0);  // the dialog of srcds_win64 waits for a click without -console (seen live)
    o.cheats = false;
    o.bench = true;
    o.mcp_base_port = 27180;
    o.owner_token = "sub%20agent";
    o.maxplayers = 6;
    o.map = "gm_flatgrass";
    o.extra = {"+sv_gravity", "400"};
    line = command_line(o);
    CHECK(!has(line, "sv_cheats") && has(line, "-mcp_bench") && has(line, "-mcpport 27180") && has(line, "-mcp_owner sub%20agent"));
    CHECK(has(line, "+maxplayers 6") && has(line, "+sv_gravity 400") && line.find("+sv_gravity") < line.find("+map "));  // theirs before +map
    CHECK(ends(line, " +map gm_flatgrass"));
}
