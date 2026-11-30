#include "util.h"

#include <cstdio>

#ifdef _WIN32
#include <winsock2.h>
#endif
#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <utility>

namespace util {

std::string base64_encode(const std::string &in) { return httplib::detail::base64_encode(in); }

std::string base64_decode(const std::string &in) {
    static int table[256];
    static bool init = false;
    if (!init) {
        for (int &v : table) v = -1;
        const char *a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) table[(unsigned char)a[i]] = i;
        init = true;
    }
    std::string out;
    out.reserve(in.size() * 3 / 4);
    int val = 0, bits = -8;
    for (unsigned char c : in) {
        if (table[c] < 0) continue;  // '=' and whitespace are skipped
        val = ((val << 6) | table[c]) & 0xFFFFFF;
        bits += 6;
        if (bits >= 0) {
            out.push_back(char((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

std::vector<std::string> split_args(const std::string &s) {
    std::vector<std::string> out;
    std::string cur;
    bool inq = false, any = false;
    for (char c : s) {
        if (c == '"') {
            inq = !inq;
            any = true;
        } else if (!inq && std::isspace((unsigned char)c)) {
            if (any || !cur.empty()) out.push_back(cur);
            cur.clear();
            any = false;
        } else {
            cur += c;
        }
    }
    if (any || !cur.empty()) out.push_back(cur);
    return out;
}

bool has_flag(const std::vector<std::string> &args, const std::string &flag) {
    for (const auto &a : args)
        if (to_lower(a) == flag) return true;
    return false;
}

std::string flag_value(const std::vector<std::string> &args, const std::string &flag, const std::string &def) {
    for (size_t i = 0; i + 1 < args.size(); ++i)
        if (to_lower(args[i]) == flag) return args[i + 1];
    return def;
}

bool constant_time_eq(const std::string &a, const std::string &b) {
    unsigned char d = a.size() == b.size() ? 0 : 1;
    size_t n = std::max(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        unsigned char x = i < a.size() ? (unsigned char)a[i] : 0;
        unsigned char y = i < b.size() ? (unsigned char)b[i] : 0;
        d |= x ^ y;
    }
    return d == 0;
}

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

std::vector<std::string> close_names(const std::string &typed, const std::vector<std::string> &names, size_t max) {
    std::string t = to_lower(typed);
    std::vector<std::pair<size_t, std::string>> scored;  // (rank, name): lower is closer
    if (t.empty()) return {};
    size_t tolerance = std::max<size_t>(2, t.size() / 4);
    for (const auto &n : names) {
        std::string l = to_lower(n);
        if (l.empty()) continue;
        size_t rank;
        if (l == t) rank = 0;                                                       // same name, other case
        else if (l.compare(0, t.size(), t) == 0 || t.compare(0, l.size(), l) == 0) rank = 1;  // one starts the other
        else if (t.size() >= 3 && l.find(t) != std::string::npos) rank = 2;        // contains what was typed
        else {
            // Edit distance (two rows), cheap enough for a few thousand names; skipped when the lengths alone rule it out.
            size_t dl = l.size() > t.size() ? l.size() - t.size() : t.size() - l.size();
            if (dl > tolerance) continue;
            std::vector<size_t> row(l.size() + 1);
            for (size_t j = 0; j <= l.size(); ++j) row[j] = j;
            for (size_t i = 1; i <= t.size(); ++i) {
                size_t diag = row[0];
                row[0] = i;
                for (size_t j = 1; j <= l.size(); ++j) {
                    size_t up = row[j];
                    row[j] = std::min({row[j] + 1, row[j - 1] + 1, diag + (t[i - 1] == l[j - 1] ? 0 : 1)});
                    diag = up;
                }
            }
            if (row[l.size()] > tolerance) continue;
            rank = 2 + row[l.size()];
        }
        scored.emplace_back(rank, n);
    }
    std::sort(scored.begin(), scored.end());
    std::vector<std::string> out;
    for (const auto &s : scored) {
        if (out.size() >= max) break;
        if (std::find(out.begin(), out.end(), s.second) == out.end()) out.push_back(s.second);
    }
    return out;
}

std::string did_you_mean(const std::string &typed, const std::vector<std::string> &names, size_t max) {
    std::vector<std::string> c = close_names(typed, names, max);
    if (c.empty()) return "";
    std::string out = " Close names: ";
    for (size_t i = 0; i < c.size(); ++i) out += (i ? ", " : "") + c[i];
    return out + ".";
}

std::string hex(const unsigned char *p, size_t n) {
    static const char *h = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        out += h[p[i] >> 4];
        out += h[p[i] & 15];
    }
    return out;
}

std::string fmt_num(double v) {
    char buf[64];
    if (v == (double)(long long)v) std::snprintf(buf, sizeof buf, "%lld", (long long)v);
    else std::snprintf(buf, sizeof buf, "%.3g", v);
    return buf;
}

}  // namespace util
