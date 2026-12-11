#include "cmdline.h"

#include "util.h"

namespace cmdline {

static std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t");
    return s.substr(a, b - a + 1);
}

std::vector<std::string> split_statements(const std::string &line) {
    std::vector<std::string> out;
    std::string cur;
    bool inq = false;
    auto flush = [&] {
        std::string t = trim(cur);
        if (!t.empty()) out.push_back(t);
        cur.clear();
    };
    for (char c : line) {
        if (c == '"') inq = !inq;
        if (!inq && (c == ';' || c == '\n' || c == '\r')) {
            flush();
            continue;
        }
        if (inq && (c == '\n' || c == '\r')) {  // the engine ends a quoted string at a line break too
            inq = false;
            flush();
            continue;
        }
        cur += c;
    }
    flush();
    return out;
}

std::string command_name(const std::string &statement) {
    auto parts = util::split_args(statement);
    return parts.empty() ? "" : util::to_lower(parts[0]);
}

bool connect_not_alone(const std::vector<std::string> &statements) {
    if (statements.size() < 2) return false;
    for (const auto &st : statements)
        if (command_name(st) == "connect") return true;
    return false;
}

bool leave_game_first(const std::string &statement) { return command_name(statement) == "killserver"; }

std::vector<std::string> unknown_commands(const std::vector<std::string> &lines) {
    // GMod prints `Unknown command: name` (seen in every realm); Source 2013 prints `Unknown command "name"`.
    static const std::string colon = "Unknown command: ", quoted = "Unknown command \"";
    std::vector<std::string> out;
    for (const auto &l : lines) {
        std::string name;
        if (l.compare(0, colon.size(), colon) == 0) {
            name = l.substr(colon.size());
            name = name.substr(0, name.find_first_of(" \t"));
        } else if (l.compare(0, quoted.size(), quoted) == 0) {
            size_t end = l.find('"', quoted.size());
            if (end != std::string::npos) name = l.substr(quoted.size(), end - quoted.size());
        }
        if (!name.empty()) out.push_back(util::to_lower(name));
    }
    return out;
}

bool console_refusal(const std::string &line, Refusal &out) {
    if (line.empty() || line.size() > 1024) return false;
    struct Pat {
        const char *prefix, *kind, *must_contain;
    };
    static const Pat pats[] = {
        {"Can't use cheat command ", "cheat_command", " in multiplayer"},
        {"Can't use cheat cvar ", "cheat_cvar", " in multiplayer"},
        {"Can't use command ", "command_refused", " in multiplayer"},
        {"Can't change replicated ConVar ", "replicated_cvar", " from console of client"},
        {"Convar ", "cheat_cvar", " is marked as cheat and cheats are off"},
        {"sv_cheats=0 prevented changing ", "cheat_range", " outside of the range"},
    };
    for (const Pat &p : pats) {
        size_t n = std::char_traits<char>::length(p.prefix);
        if (line.compare(0, n, p.prefix) != 0 || line.find(p.must_contain, n) == std::string::npos) continue;
        size_t end = line.find_first_of(" \t", n);
        std::string name = line.substr(n, end == std::string::npos ? std::string::npos : end - n);
        if (name.empty()) return false;
        out.kind = p.kind;
        out.name = util::to_lower(name);
        return true;
    }
    auto unk = unknown_commands({line});
    if (unk.size() == 1) {
        out.kind = "unknown_command";
        out.name = unk[0];
        return true;
    }
    return false;
}

bool own_log_line(const std::string &line) { return line.compare(0, 11, "[mcpagent] ") == 0; }

}  // namespace cmdline
