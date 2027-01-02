//! One-shot HTTP/2 + HTTP/1.1 `fetch()` with redirect following, streaming gzip/deflate, and `warmup()`.

use std::io::{self, Write};
use std::time::Instant;

use bytes::Bytes;
use flate2::write::{GzDecoder, ZlibDecoder};
use http::StatusCode;

use crate::net_core::{
    CancelHandle, ParsedUrl, elapsed_us, prof_us, resolve_cached, runtime, send_h1_h2,
};
use crate::tls;

const MAX_PREALLOC_BYTES: usize = 256 * 1024;

pub struct FetchResponse {
    pub status: i32,
    pub body: Vec<u8>,
    pub error: String,
}

fn is_redirect(status: StatusCode) -> bool {
    matches!(status.as_u16(), 301 | 302 | 303 | 307 | 308)
}

struct BoundedVecWriter {
    buf: Vec<u8>,
    max: usize,
    overflowed: bool,
}

impl BoundedVecWriter {
    fn new(initial_cap: usize, max: usize) -> Self {
        Self {
            buf: Vec::with_capacity(initial_cap.min(max).min(MAX_PREALLOC_BYTES)),
            max,
            overflowed: false,
        }
    }
}

impl Write for BoundedVecWriter {
    fn write(&mut self, data: &[u8]) -> io::Result<usize> {
        if self.buf.len().saturating_add(data.len()) > self.max {
            self.overflowed = true;
            return Err(io::Error::other("response too large"));
        }
        self.buf.extend_from_slice(data);
        Ok(data.len())
    }

    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}

enum BodyDecoder {
    Plain(BoundedVecWriter),
    Gzip(GzDecoder<BoundedVecWriter>),
    Deflate(ZlibDecoder<BoundedVecWriter>),
}

impl BodyDecoder {
    fn new(encoding: &str, content_len: Option<usize>, max_body: usize) -> Self {
        if encoding.eq_ignore_ascii_case("gzip") || encoding.eq_ignore_ascii_case("x-gzip") {
            let cap = content_len.map_or(16 * 1024, |n| n.saturating_mul(3));
            Self::Gzip(GzDecoder::new(BoundedVecWriter::new(cap, max_body)))
        } else if encoding.eq_ignore_ascii_case("deflate") {
            let cap = content_len.map_or(16 * 1024, |n| n.saturating_mul(3));
            Self::Deflate(ZlibDecoder::new(BoundedVecWriter::new(cap, max_body)))
        } else {
            let cap = content_len.unwrap_or(0);
            Self::Plain(BoundedVecWriter::new(cap, max_body))
        }
    }

    fn write_chunk(&mut self, chunk: &[u8]) -> Result<(), String> {
        let res = match self {
            Self::Plain(w) => w.write_all(chunk),
            Self::Gzip(d) => d.write_all(chunk),
            Self::Deflate(d) => d.write_all(chunk),
        };
        if res.is_ok() {
            return Ok(());
        }
        let overflowed = match self {
            Self::Plain(w) => w.overflowed,
            Self::Gzip(d) => d.get_ref().overflowed,
            Self::Deflate(d) => d.get_ref().overflowed,
        };
        if overflowed {
            Err("response too large".to_owned())
        } else {
            Err("gzip decode failed".to_owned())
        }
    }

    fn finish(self) -> Result<Vec<u8>, String> {
        match self {
            Self::Plain(w) => Ok(w.buf),
            Self::Gzip(d) => {
                let is_empty = d.get_ref().buf.is_empty() && d.header().is_none();
                if is_empty {
                    return Ok(Vec::new());
                }
                match d.finish() {
                    Ok(w) => Ok(w.buf),
                    Err(e) if e.to_string().contains("response too large") => {
                        Err("response too large".to_owned())
                    }
                    Err(_) => Err("gzip decode failed".to_owned()),
                }
            }
            Self::Deflate(d) => match d.finish() {
                Ok(w) => Ok(w.buf),
                Err(e) if e.to_string().contains("response too large") => {
                    Err("response too large".to_owned())
                }
                Err(_) => Err("gzip decode failed".to_owned()),
            },
        }
    }
}

pub fn fetch_blocking(
    method: &str,
    url: &str,
    headers: &[(String, String)],
    body: &[u8],
    max_body: usize,
    cancel: Option<&CancelHandle>,
) -> FetchResponse {
    runtime().block_on(fetch_async(method, url, headers, body, max_body, cancel))
}

#[allow(clippy::too_many_lines)]
pub(crate) async fn fetch_async(
    method: &str,
    initial_url: &str,
    initial_headers: &[(String, String)],
    initial_body: &[u8],
    max_body: usize,
    cancel: Option<&CancelHandle>,
) -> FetchResponse {
    let t0 = Instant::now();
    let res = fetch_async_inner(
        method,
        initial_url,
        initial_headers,
        initial_body,
        max_body,
        cancel,
    )
    .await;
    prof_us(c"http.fetch", elapsed_us(t0));
    res
}

#[allow(clippy::too_many_lines)]
async fn fetch_async_inner(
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
            && let Some(loc) = resp
                .headers
                .get(http::header::LOCATION)
                .and_then(|v| v.to_str().ok())
            && !loc.is_empty()
        {
            if redirects == 5 {
                return FetchResponse {
                    status: 0,
                    body: Vec::new(),
                    error: "too many redirects".to_owned(),
                };
            }
            cur_url = resolve_redirect_url(&parsed, loc);
            if let Ok(next_parsed) = ParsedUrl::parse(&cur_url)
                && next_parsed.host_key() != parsed.host_key()
            {
                cur_headers.retain(|(k, _)| !k.eq_ignore_ascii_case("authorization"));
            }
            if status == StatusCode::SEE_OTHER {
                "GET".clone_into(&mut cur_method);
                cur_body = Bytes::new();
                cur_headers.retain(|(k, _)| {
                    !k.eq_ignore_ascii_case("content-type")
                        && !k.eq_ignore_ascii_case("content-length")
                });
            }
            continue;
        }

        let encoding = resp
            .headers
            .get(http::header::CONTENT_ENCODING)
            .and_then(|v| v.to_str().ok())
            .unwrap_or("")
            .to_owned();
        let content_len = resp
            .headers
            .get(http::header::CONTENT_LENGTH)
            .and_then(|v| v.to_str().ok())
            .and_then(|s| s.trim().parse::<usize>().ok());

        let mut decoder = BodyDecoder::new(&encoding, content_len, max_body);
        let mut saw_any_bytes = false;
        loop {
            match resp.body.next_chunk(cancel).await {
                Ok(Some(chunk)) => {
                    if !chunk.is_empty() {
                        saw_any_bytes = true;
                        if let Err(e) = decoder.write_chunk(&chunk) {
                            return FetchResponse {
                                status: i32::from(status.as_u16()),
                                body: Vec::new(),
                                error: e,
                            };
                        }
                    }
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

        if !saw_any_bytes {
            return FetchResponse {
                status: i32::from(status.as_u16()),
                body: Vec::new(),
                error: String::new(),
            };
        }

        return match decoder.finish() {
            Ok(body) => FetchResponse {
                status: i32::from(status.as_u16()),
                body,
                error: String::new(),
            },
            Err(e) => FetchResponse {
                status: i32::from(status.as_u16()),
                body: Vec::new(),
                error: e,
            },
        };
    }

    FetchResponse {
        status: 0,
        body: Vec::new(),
        error: "too many redirects".to_owned(),
    }
}

fn resolve_redirect_url(base: &ParsedUrl, location: &str) -> String {
    if location.starts_with("http://") || location.starts_with("https://") {
        return location.to_owned();
    }
    let scheme = if base.tls { "https" } else { "http" };
    if location.starts_with("//") {
        return format!("{scheme}:{location}");
    }
    if location.starts_with('/') {
        return format!("{scheme}://{}{location}", base.authority());
    }
    let path_only = base
        .path
        .split_once(['?', '#'])
        .map_or(base.path.as_str(), |(p, _)| p);
    let dir = path_only.rfind('/').map_or("/", |i| &path_only[..=i]);
    format!("{scheme}://{}{dir}{location}", base.authority())
}

pub fn warmup() {
    let _ = tls::client_config_h2();
    runtime().block_on(async {
        for host in [
            "www.youtube.com",
            "i.ytimg.com",
            "yt3.ggpht.com",
            "sponsor.ajay.app",
            "oauth2.googleapis.com",
        ] {
            let _ = resolve_cached(host, 443, None).await;
        }
    });
}

#[cfg(test)]
mod tests {
    use flate2::Compression;
    use flate2::write::{GzEncoder, ZlibEncoder};

    use super::*;

    #[test]
    fn streaming_gzip_and_deflate_roundtrip() {
        let payload = b"hello world from streaming decoder!".repeat(50);

        let mut gz_enc = GzEncoder::new(Vec::new(), Compression::default());
        gz_enc.write_all(&payload).expect("gz write");
        let gz_bytes = gz_enc.finish().expect("gz finish");

        let mut dec = BodyDecoder::new("gzip", Some(gz_bytes.len()), 1024 * 1024);
        for chunk in gz_bytes.chunks(17) {
            dec.write_chunk(chunk).expect("chunk decode");
        }
        assert_eq!(dec.finish().expect("finish"), payload);

        let mut zl_enc = ZlibEncoder::new(Vec::new(), Compression::default());
        zl_enc.write_all(&payload).expect("zl write");
        let zl_bytes = zl_enc.finish().expect("zl finish");

        let mut dec2 = BodyDecoder::new("deflate", Some(zl_bytes.len()), 1024 * 1024);
        for chunk in zl_bytes.chunks(13) {
            dec2.write_chunk(chunk).expect("chunk decode");
        }
        assert_eq!(dec2.finish().expect("finish"), payload);
    }

    #[test]
    fn streaming_decoder_enforces_max_body() {
        let payload = vec![b'A'; 4096];
        let mut gz_enc = GzEncoder::new(Vec::new(), Compression::default());
        gz_enc.write_all(&payload).expect("gz write");
        let gz_bytes = gz_enc.finish().expect("gz finish");

        let mut dec = BodyDecoder::new("gzip", Some(gz_bytes.len()), 1024);
        let err = dec
            .write_chunk(&gz_bytes)
            .and_then(|()| dec.finish().map(|_| ()))
            .expect_err("should overflow");
        assert_eq!(err, "response too large");
    }
}
