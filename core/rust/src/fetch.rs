//! One-shot HTTP/2 + HTTP/1.1 `fetch()` with redirect following, bounded gzip/deflate, and `warmup()`.

use std::io::Read;
use std::time::Instant;

use bytes::Bytes;
use flate2::read::{GzDecoder, ZlibDecoder};
use http::StatusCode;

use crate::net_core::{
    CancelHandle, ParsedUrl, elapsed_us, prof_us, resolve_cached, runtime, send_h1_h2,
};
use crate::tls;

pub struct FetchResponse {
    pub status: i32,
    pub body: Vec<u8>,
    pub error: String,
}

fn is_redirect(status: StatusCode) -> bool {
    matches!(status.as_u16(), 301 | 302 | 303 | 307 | 308)
}

fn decode_compressed(raw: &[u8], is_gzip: bool, max_body: usize) -> Result<Vec<u8>, String> {
    if raw.is_empty() {
        return Ok(Vec::new());
    }
    let mut out = Vec::with_capacity(raw.len().saturating_mul(3).min(max_body));
    let mut buf = [0u8; 16384];
    if is_gzip {
        let mut dec = GzDecoder::new(raw);
        loop {
            let n = dec
                .read(&mut buf)
                .map_err(|_| "gzip decode failed".to_owned())?;
            if n == 0 {
                break;
            }
            if out.len().saturating_add(n) > max_body {
                return Err("response too large".to_owned());
            }
            out.extend_from_slice(&buf[..n]);
        }
    } else {
        let mut dec = ZlibDecoder::new(raw);
        loop {
            let n = dec
                .read(&mut buf)
                .map_err(|_| "gzip decode failed".to_owned())?;
            if n == 0 {
                break;
            }
            if out.len().saturating_add(n) > max_body {
                return Err("response too large".to_owned());
            }
            out.extend_from_slice(&buf[..n]);
        }
    }
    Ok(out)
}

pub fn fetch_blocking(
    method: &str,
    url: &str,
    headers: &[(String, String)],
    body: &[u8],
    max_body: usize,
    cancel: Option<&CancelHandle>,
) -> FetchResponse {
    let t0 = Instant::now();
    let res = runtime().block_on(fetch_async(method, url, headers, body, max_body, cancel));
    prof_us(c"http.fetch", elapsed_us(t0));
    res
}

#[allow(clippy::too_many_lines)]
async fn fetch_async(
    method: &str,
    initial_url: &str,
    initial_headers: &[(String, String)],
    initial_body: &[u8],
    max_body: usize,
    cancel: Option<&CancelHandle>,
) -> FetchResponse {
    let mut cur_method = method.to_owned();
    let mut cur_url = initial_url.to_owned();
    let mut cur_headers = initial_headers.to_vec();
    let mut cur_body = Bytes::copy_from_slice(initial_body);

    let has_ae = cur_headers
        .iter()
        .any(|(k, _)| k.eq_ignore_ascii_case("accept-encoding"));
    if !has_ae {
        cur_headers.push(("Accept-Encoding".to_owned(), "gzip".to_owned()));
    }

    for redirects in 0..=5 {
        if cancel.is_some_and(CancelHandle::is_aborted) {
            return FetchResponse {
                status: 0,
                body: Vec::new(),
                error: "aborted".to_owned(),
            };
        }
        let parsed = match ParsedUrl::parse(&cur_url) {
            Ok(u) => u,
            Err(e) => {
                return FetchResponse {
                    status: 0,
                    body: Vec::new(),
                    error: e,
                };
            }
        };

        // One automatic retry for transient Wi-Fi/socket hiccups when not aborted.
        let mut resp = match send_h1_h2(
            &cur_method,
            &parsed,
            &cur_headers,
            cur_body.clone(),
            false,
            cancel,
        )
        .await
        {
            Ok(r) => r,
            Err(first_err) => {
                if first_err == "aborted" || cancel.is_some_and(CancelHandle::is_aborted) {
                    return FetchResponse {
                        status: 0,
                        body: Vec::new(),
                        error: "aborted".to_owned(),
                    };
                }
                match send_h1_h2(
                    &cur_method,
                    &parsed,
                    &cur_headers,
                    cur_body.clone(),
                    false,
                    cancel,
                )
                .await
                {
                    Ok(r) => r,
                    Err(e) => {
                        return FetchResponse {
                            status: 0,
                            body: Vec::new(),
                            error: e,
                        };
                    }
                }
            }
        };

        let status = resp.status;
        if is_redirect(status)
            && redirects < 5
            && let Some(loc) = resp
                .headers
                .get(http::header::LOCATION)
                .and_then(|v| v.to_str().ok())
            && !loc.is_empty()
        {
            cur_url = loc.to_owned();
            if status == StatusCode::SEE_OTHER {
                "GET".clone_into(&mut cur_method);
                cur_body = Bytes::new();
            }
            continue;
        }

        let encoding = resp
            .headers
            .get(http::header::CONTENT_ENCODING)
            .and_then(|v| v.to_str().ok())
            .unwrap_or("")
            .to_owned();
        let is_compressed = encoding.eq_ignore_ascii_case("gzip")
            || encoding.eq_ignore_ascii_case("x-gzip")
            || encoding.eq_ignore_ascii_case("deflate");

        let mut raw = Vec::new();
        loop {
            match resp.body.next_chunk(cancel).await {
                Ok(Some(chunk)) => {
                    if raw.len().saturating_add(chunk.len()) > max_body {
                        return FetchResponse {
                            status: i32::from(status.as_u16()),
                            body: Vec::new(),
                            error: "response too large".to_owned(),
                        };
                    }
                    raw.extend_from_slice(&chunk);
                }
                Ok(None) => break,
                Err(e) => {
                    return FetchResponse {
                        status: i32::from(status.as_u16()),
                        body: Vec::new(),
                        error: e,
                    };
                }
            }
        }

        if is_compressed {
            let is_gzip = !encoding.eq_ignore_ascii_case("deflate");
            match decode_compressed(&raw, is_gzip, max_body) {
                Ok(decoded) => {
                    return FetchResponse {
                        status: i32::from(status.as_u16()),
                        body: decoded,
                        error: String::new(),
                    };
                }
                Err(e) => {
                    return FetchResponse {
                        status: i32::from(status.as_u16()),
                        body: Vec::new(),
                        error: e,
                    };
                }
            }
        }

        return FetchResponse {
            status: i32::from(status.as_u16()),
            body: raw,
            error: String::new(),
        };
    }

    FetchResponse {
        status: 0,
        body: Vec::new(),
        error: "too many redirects".to_owned(),
    }
}

pub fn warmup() {
    let _ = tls::client_config_h2();
    let _ = tls::client_config_h3();
    runtime().block_on(async {
        for host in [
            "www.youtube.com",
            "i.ytimg.com",
            "sponsor.ajay.app",
            "oauth2.googleapis.com",
        ] {
            let _ = resolve_cached(host, 443, None).await;
        }
    });
}
