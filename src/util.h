#pragma once

#include <string>
#include <vector>

namespace util {

std::string base64_encode(const std::string &in);
std::string base64_decode(const std::string &in);
std::vector<std::string> split_args(const std::string &cmdline);  // splits while honoring double quotes
bool has_flag(const std::vector<std::string> &args, const std::string &flag);
std::string flag_value(const std::vector<std::string> &args, const std::string &flag, const std::string &def = "");
bool constant_time_eq(const std::string &a, const std::string &b);
std::string to_lower(std::string s);
// Up to `max` of `names` close to what was typed, closest first (same name in another case, then names that start with or
// contain it, then a small edit distance); empty when none is close. For not_found answers about a name the caller typed.
std::vector<std::string> close_names(const std::string &typed, const std::vector<std::string> &names, size_t max = 5);
// " Close names: a, b, c." for those names, or "" when none is close.
std::string did_you_mean(const std::string &typed, const std::vector<std::string> &names, size_t max = 5);
std::string hex(const unsigned char *p, size_t n);
// Compact number formatting: integers without decimals, otherwise up to 3 significant decimals.
std::string fmt_num(double v);

}  // namespace util
