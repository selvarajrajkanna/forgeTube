//! Strict RFC 9112 HTTP framing helpers and zero-allocation URL parser.

#[repr(C)]
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct UrlView {
    pub tls: bool,
    pub has_explicit_port: bool,
    pub path_needs_leading_slash: bool,
    pub host_off: usize,
    pub host_len: usize,
    pub port_off: usize,
    pub port_len: usize,
    pub path_off: usize,
    pub path_len: usize,
}

#[inline]
fn trim_ows(mut bytes: &[u8]) -> &[u8] {
    while let [b' ' | b'\t', rest @ ..] = bytes {
        bytes = rest;
    }
    while let [rest @ .., b' ' | b'\t'] = bytes {
        bytes = rest;
    }
    bytes
}

/// Case-insensitive token check for comma-separated HTTP header lists
/// (e.g. `Transfer-Encoding: gzip, chunked`).
pub fn header_has_token_ci(value: &[u8], token: &[u8]) -> bool {
    value
        .split(|&b| b == b',')
        .any(|part| trim_ows(part).eq_ignore_ascii_case(token))
}

/// Strict RFC 9112 non-negative decimal integer parser.
/// Rejects signs, non-digits, empty strings, and `i64` overflow.
pub fn parse_nonneg_i64(input: &[u8]) -> Option<i64> {
    let bytes = trim_ows(input);
    if bytes.is_empty() {
        return None;
    }
    let mut acc: i64 = 0;
    for &b in bytes {
        if !b.is_ascii_digit() {
            return None;
        }
        acc = acc.checked_mul(10)?.checked_add(i64::from(b - b'0'))?;
    }
    Some(acc)
}

/// Strict RFC 9112 §7.1.1 chunk-size line parser: `1*HEXDIG [ chunk-ext ]`.
/// Rejects leading whitespace/signs, trailing garbage without `;`, and values `> i64::MAX`.
pub fn parse_chunk_size_line(line: &[u8]) -> Option<i64> {
    let first = *line.first()?;
    if !first.is_ascii_hexdigit() {
        return None;
    }
    let mut acc: i64 = 0;
    let mut idx = 0;
    while idx < line.len() {
        let Some(digit) = hex_nibble(line[idx]) else {
            break;
        };
        acc = acc.checked_mul(16)?.checked_add(i64::from(digit))?;
        idx += 1;
    }
    let tail = trim_ows(&line[idx..]);
    if !tail.is_empty() && tail[0] != b';' {
        return None;
    }
    Some(acc)
}

#[inline]
const fn hex_nibble(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

/// Parses an `http://` or `https://` URL into zero-copy byte spans.
/// Supports IPv6 literals (`http://[::1]:8080/path`), bare `?query`, and default ports.
pub fn parse_url(url: &[u8]) -> Option<UrlView> {
    let (tls, at) = if url.starts_with(b"https://") {
        (true, 8)
    } else if url.starts_with(b"http://") {
        (false, 7)
    } else {
        return None;
    };

    let rest = &url[at..];
    let rel_delim = rest.iter().position(|&b| b == b'/' || b == b'?');
    let authority_end = rel_delim.map_or(url.len(), |pos| at + pos);
    let authority = &url[at..authority_end];
    if authority.is_empty() {
        return None;
    }

    let (host_off, host_len, has_explicit_port, port_off, port_len) =
        if let Some(after_open) = authority.strip_prefix(b"[") {
            let close = after_open.iter().position(|&b| b == b']')?;
            if close == 0 {
                return None;
            }
            let tail = &after_open[close + 1..];
            if tail.is_empty() {
                (at + 1, close, false, 0, 0)
            } else if let Some(port) = tail.strip_prefix(b":")
                && is_valid_port(port)
            {
                let p_off = at + 1 + close + 2;
                (at + 1, close, true, p_off, port.len())
            } else {
                return None;
            }
        } else if let Some(colon) = authority.iter().rposition(|&b| b == b':') {
            let port = &authority[colon + 1..];
            if colon == 0 || !is_valid_port(port) {
                return None;
            }
            (at, colon, true, at + colon + 1, port.len())
        } else {
            (at, authority.len(), false, 0, 0)
        };

    if host_len == 0 || url[host_off..host_off + host_len].contains(&b' ') {
        return None;
    }

    let (path_needs_leading_slash, path_off, path_len) = match rel_delim {
        None => (true, url.len(), 0),
        Some(pos) => {
            let abs = at + pos;
            (url[abs] == b'?', abs, url.len() - abs)
        }
    };

    Some(UrlView {
        tls,
        has_explicit_port,
        path_needs_leading_slash,
        host_off,
        host_len,
        port_off,
        port_len,
        path_off,
        path_len,
    })
}

#[inline]
fn is_valid_port(port: &[u8]) -> bool {
    if port.is_empty() || port.len() > 5 {
        return false;
    }
    let mut val = 0u32;
    for &b in port {
        if !b.is_ascii_digit() {
            return false;
        }
        val = val * 10 + u32::from(b - b'0');
    }
    (1..=65535).contains(&val)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn header_token_matches_case_insensitively() {
        assert!(header_has_token_ci(b"gzip, chunked", b"chunked"));
        assert!(header_has_token_ci(b"  GZIP , \tChUnKeD ", b"chunked"));
        assert!(!header_has_token_ci(b"gzip, x-chunked", b"chunked"));
        assert!(!header_has_token_ci(b"", b"chunked"));
    }

    #[test]
    fn nonneg_i64_accepts_valid_and_rejects_bad() {
        assert_eq!(parse_nonneg_i64(b"0"), Some(0));
        assert_eq!(parse_nonneg_i64(b"  1234567890 \t"), Some(1_234_567_890));
        assert_eq!(parse_nonneg_i64(b"9223372036854775807"), Some(i64::MAX));
        assert_eq!(parse_nonneg_i64(b"9223372036854775808"), None);
        assert_eq!(parse_nonneg_i64(b"-1"), None);
        assert_eq!(parse_nonneg_i64(b"+42"), None);
        assert_eq!(parse_nonneg_i64(b"12abc"), None);
        assert_eq!(parse_nonneg_i64(b""), None);
    }

    #[test]
    fn chunk_size_parses_hex_and_extensions() {
        assert_eq!(parse_chunk_size_line(b"0"), Some(0));
        assert_eq!(parse_chunk_size_line(b"1a2B"), Some(0x1a2b));
        assert_eq!(parse_chunk_size_line(b"ff;ext=1"), Some(255));
        assert_eq!(parse_chunk_size_line(b"ff \t ;ext=1"), Some(255));
        assert_eq!(parse_chunk_size_line(b"7fffffffffffffff"), Some(i64::MAX));
        assert_eq!(parse_chunk_size_line(b"8000000000000000"), None);
        assert_eq!(parse_chunk_size_line(b" ff"), None);
        assert_eq!(parse_chunk_size_line(b"ff garbage"), None);
        assert_eq!(parse_chunk_size_line(b""), None);
    }

    #[test]
    fn url_parse_handles_https_http_query_and_ipv6() {
        let u = b"https://rr1.googlevideo.com/videoplayback?id=1";
        let v = parse_url(u).unwrap();
        assert!(v.tls);
        assert!(!v.has_explicit_port);
        assert!(!v.path_needs_leading_slash);
        assert_eq!(
            &u[v.host_off..v.host_off + v.host_len],
            b"rr1.googlevideo.com"
        );
        assert_eq!(
            &u[v.path_off..v.path_off + v.path_len],
            b"/videoplayback?id=1"
        );

        let q = b"http://example.com:8080?foo=bar";
        let vq = parse_url(q).unwrap();
        assert!(!vq.tls);
        assert!(vq.has_explicit_port);
        assert!(vq.path_needs_leading_slash);
        assert_eq!(&q[vq.host_off..vq.host_off + vq.host_len], b"example.com");
        assert_eq!(&q[vq.port_off..vq.port_off + vq.port_len], b"8080");
        assert_eq!(&q[vq.path_off..vq.path_off + vq.path_len], b"?foo=bar");

        let bare = b"https://youtube.com";
        let vb = parse_url(bare).unwrap();
        assert!(vb.path_needs_leading_slash);
        assert_eq!(vb.path_len, 0);

        let v6 = b"http://[::1]:8443/live";
        let vv6 = parse_url(v6).unwrap();
        assert!(!vv6.tls);
        assert!(vv6.has_explicit_port);
        assert_eq!(&v6[vv6.host_off..vv6.host_off + vv6.host_len], b"::1");
        assert_eq!(&v6[vv6.port_off..vv6.port_off + vv6.port_len], b"8443");
        assert_eq!(&v6[vv6.path_off..vv6.path_off + vv6.path_len], b"/live");

        assert!(parse_url(b"ftp://example.com").is_none());
        assert!(parse_url(b"https:///nohost").is_none());
        assert!(parse_url(b"http://example.com:/badport").is_none());
        assert!(parse_url(b"http://example.com:0/badport").is_none());
        assert!(parse_url(b"http://example.com:65536/badport").is_none());
        assert!(parse_url(b"http://[]/empty").is_none());
    }
}
