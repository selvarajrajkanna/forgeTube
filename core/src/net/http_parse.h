#pragma once

#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace omega::net::detail {

inline bool iequals_ascii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

inline std::string_view trim_ows(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// Case-insensitive token check for comma-separated HTTP header lists (e.g. Transfer-Encoding: gzip, chunked).
inline bool header_has_token_ci(std::string_view value, std::string_view token) {
    size_t pos = 0;
    while (pos < value.size()) {
        size_t comma = value.find(',', pos);
        std::string_view part = (comma == std::string_view::npos) ? value.substr(pos) : value.substr(pos, comma - pos);
        if (iequals_ascii(trim_ows(part), token)) return true;
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return false;
}

// Strict RFC 9112 non-negative decimal integer parser (rejects signs, trailing garbage, and overflow).
inline bool parse_nonneg_i64(std::string_view s, int64_t& out) {
    s = trim_ows(s);
    if (s.empty() || s.front() == '+' || s.front() == '-') return false;
    int64_t val = 0;
    auto res = std::from_chars(s.data(), s.data() + s.size(), val, 10);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size() || val < 0) return false;
    out = val;
    return true;
}

// Strict RFC 9112 §7.1.1 chunk-size line parser: 1*HEXDIG [ chunk-ext ]
// Rejects leading whitespace/signs, non-hex trailing garbage (unless preceded by ';'), and > INT64_MAX.
inline bool parse_chunk_size_line(std::string_view line, int64_t& out) {
    if (line.empty()) return false;
    const unsigned char first = static_cast<unsigned char>(line.front());
    if (!std::isxdigit(first)) return false;
    uint64_t val = 0;
    auto res = std::from_chars(line.data(), line.data() + line.size(), val, 16);
    if (res.ec != std::errc{} || val > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
    std::string_view tail(res.ptr, static_cast<size_t>((line.data() + line.size()) - res.ptr));
    tail = trim_ows(tail);
    if (!tail.empty() && tail.front() != ';') return false;
    out = static_cast<int64_t>(val);
    return true;
}

}  // namespace omega::net::detail
