#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "omega_rust.h"

namespace omega::net::detail {

// Case-insensitive token check for comma-separated HTTP header lists (e.g. Transfer-Encoding: gzip, chunked).
inline bool header_has_token_ci(std::string_view value, std::string_view token) {
    return omega_rust_http_header_has_token_ci(value.data(), value.size(), token.data(), token.size());
}

// Strict RFC 9112 non-negative decimal integer parser (rejects signs, trailing garbage, and overflow).
inline bool parse_nonneg_i64(std::string_view s, int64_t& out) {
    return omega_rust_http_parse_nonneg_i64(s.data(), s.size(), &out);
}

// Strict RFC 9112 §7.1.1 chunk-size line parser: 1*HEXDIG [ chunk-ext ]
// Rejects leading whitespace/signs, non-hex trailing garbage (unless preceded by ';'), and > INT64_MAX.
inline bool parse_chunk_size_line(std::string_view line, int64_t& out) {
    return omega_rust_http_parse_chunk_size_line(line.data(), line.size(), &out);
}

}  // namespace omega::net::detail
