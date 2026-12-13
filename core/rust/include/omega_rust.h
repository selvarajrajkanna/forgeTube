#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OmegaRustUrlView {
    bool tls;
    bool has_explicit_port;
    bool path_needs_leading_slash;
    size_t host_off;
    size_t host_len;
    size_t port_off;
    size_t port_len;
    size_t path_off;
    size_t path_len;
} OmegaRustUrlView;

bool omega_rust_http_header_has_token_ci(const char* value, size_t value_len,
                                         const char* token, size_t token_len);
bool omega_rust_http_parse_nonneg_i64(const char* s, size_t len, int64_t* out);
bool omega_rust_http_parse_chunk_size_line(const char* s, size_t len, int64_t* out);
bool omega_rust_http_parse_url(const char* url, size_t url_len, OmegaRustUrlView* out);

#ifdef __cplusplus
}
#endif
