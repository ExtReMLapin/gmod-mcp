// `gmod-mcp-bridge --update-modules`: the module of this release, copied into every place where gmod-mcp is installed (the
// Windows game and dedicated servers). The pair module + loader is replaced together or not at all, with a backup, and read
// back. Nothing here runs without that explicit command.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace modsync {

// --- The decision (pure) ---------------------------------------------------------------------------------------------
enum class State { Current, Outdated, Newer, Missing };
enum class Action { None, Update, Install };
struct Facts {
    bool dll_present = false;
    bool dll_same = false;     // byte for byte the shipped module
    bool loader_same = false;  // byte for byte the shipped loader (false when absent)
    int version_cmp = 0;       // installed against shipped, by the version markers: < 0 older (or no marker), 0 same, > 0 newer
};
struct Flags {
    bool install = false;          // --install: add the module where it is missing
    bool allow_downgrade = false;  // --allow-downgrade: replace a newer module
    bool asked = false;            // the place was named with --place
};
struct Plan {
    State state = State::Current;
    Action action = Action::None;
    bool left_to_do = false;  // after this run something still has to be done there
    std::string reason;
};
Plan decide(const Facts &f, const Flags &flags);
const char *state_name(State s);

// --- The run ---------------------------------------------------------------------------------------------------------
struct Place {
    std::string root;      // UTF-8: the folder that holds garrysmod/
    std::string found_by;  // for the report
    bool asked = false;    // named with --place
};

struct Options {
    std::string shipped;  // UTF-8: the release folder holding garrysmod/ (<plugin>/module/win64)
    bool dry_run = false, install = false, allow_downgrade = false;
    std::string stamp;  // names the backup folder ("" = now)
    std::function<void(const std::string &root)> between_files;  // tests: after the module is replaced, before the loader is
};

// "client" or "server" from the files of the folder (never from its path), "" when it is neither a 64-bit Garry's Mod nor a
// 64-bit dedicated server.
std::string recognise(const std::string &root);

// The same folder written two ways (slashes, trailing slash, case on Windows) gives the same key. No file access.
std::string place_key(const std::string &root);

// {shipped, dry_run, places: [{path, found_by, kind, state, action, installed, pid, backup, note}], left_to_do}. A place
// named twice is handled once; one that fails never stops the others.
nlohmann::json sync(const std::vector<Place> &places, const Options &o);

}  // namespace modsync
