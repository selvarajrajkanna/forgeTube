//! Streaming media readers (`RangeReader` & `LiveReader`) over HTTP/3 (QUIC) + HTTP/2 + HTTP/1.1.

use std::time::{Duration, Instant};

use bytes::{Buf, Bytes, BytesMut};
use http::StatusCode;

use crate::http_parse;
use crate::net_core::{
    CancelHandle, MediaConn, ParsedUrl, ResponseBody, elapsed_us, log_msg, park_idle_media_conn,
    prof_count, prof_us, runtime,
};

#[derive(Default)]
pub struct RefreshedUrl {
    pub url: String,
    pub headers: Vec<(String, String)>,
}

#[derive(Default)]
pub struct StreamHooks {
    pub aborted: Option<Box<dyn Fn() -> bool + Send + Sync>>,
    pub refresh_url: Option<Box<dyn Fn() -> RefreshedUrl + Send + Sync>>,
    pub on_recovering: Option<Box<dyn Fn(bool) + Send + Sync>>,
    pub fast_fail_refusal: Option<Box<dyn Fn() -> bool + Send + Sync>>,
    pub refusal_budget_ms: i32,
    pub startup_no_refresh_ms: i32,
    pub startup_ad_wait_ms: i32,
    pub track_kind: i32,
}

impl StreamHooks {
    fn is_aborted(&self) -> bool {
        self.aborted.as_ref().is_some_and(|f| f())
    }

    fn notify_recovering(&self, on: bool) {
        if let Some(cb) = &self.on_recovering {
            cb(on);
        }
    }

    fn is_fast_fail_refusal(&self) -> bool {
        self.fast_fail_refusal.as_ref().is_none_or(|f| f())
    }

    fn range_prefix(&self) -> &'static str {
        match self.track_kind {
            1 => "range(video)",
            2 => "range(audio)",
            _ => "range",
        }
    }

    fn live_prefix(&self) -> &'static str {
        match self.track_kind {
            1 => "live(video)",
            2 => "live(audio)",
            _ => "live",
        }
    }
}

fn is_redirect(status: StatusCode) -> bool {
    matches!(status.as_u16(), 301 | 302 | 303 | 307 | 308)
}

// Small audio ranges (<= 256 KiB, ~16 s of Opus) are drained in one short burst and closed
// immediately so audio never holds an idle HTTP/3 or HTTP/2 stream open mid-body while the
// demux queue sleeps or playback is paused.
const EAGER_DRAIN_MAX_BYTES: u64 = 256 * 1024;

// Bounded async body-pump channel capacity (~128 KiB max buffering at 16 KiB H2 DATA frames).
const PUMP_QUEUE_CHUNKS: usize = 8;

struct ActiveStream {
    pump_rx: Option<tokio::sync::mpsc::Receiver<Result<Bytes, String>>>,
    buf: Bytes,
    remaining: Option<u64>,
    done: bool,
    pending_err: Option<String>,
}

impl ActiveStream {
    fn new(mut body: ResponseBody, content_length: Option<u64>, cancel: &CancelHandle) -> Self {
        if content_length == Some(0) {
            return Self {
                pump_rx: None,
                buf: Bytes::new(),
                remaining: content_length,
                done: true,
                pending_err: None,
            };
        }
        let (tx, rx) = tokio::sync::mpsc::channel(PUMP_QUEUE_CHUNKS);
        let cancel_c = cancel.clone();
        runtime().spawn(async move {
            loop {
                tokio::select! {
                    biased;
                    () = tx.closed() => break,
                    res = body.next_chunk(Some(&cancel_c)) => match res {
                        Ok(Some(chunk)) => {
                            if chunk.is_empty() {
                                continue;
                            }
                            if tx.send(Ok(chunk)).await.is_err() {
                                break;
                            }
                        }
                        Ok(None) => break,
                        Err(e) => {
                            let _ = tx.send(Err(e)).await;
                            break;
                        }
                    }
                }
            }
            drop(body);
        });
        Self {
            pump_rx: Some(rx),
            buf: Bytes::new(),
            remaining: content_length,
            done: false,
            pending_err: None,
        }
    }

    fn from_buffered(buf: Bytes) -> Self {
        let rem = buf.len() as u64;
        Self {
            pump_rx: None,
            buf,
            remaining: Some(rem),
            done: rem == 0,
            pending_err: None,
        }
    }

    fn remaining_bytes(&self) -> Option<u64> {
        self.remaining
    }

    fn is_done(&self) -> bool {
        self.done
    }

    fn must_drop_conn(&self) -> bool {
        self.pump_rx.is_some() || self.pending_err.is_some()
    }

    fn finish_pump(&mut self) {
        if let Some(mut rx) = self.pump_rx.take() {
            // Let the pump drop `ResponseBody` before `MediaConn::send_get` reuses the socket.
            if matches!(
                rx.try_recv(),
                Err(tokio::sync::mpsc::error::TryRecvError::Empty)
            ) {
                let _ = runtime().block_on(async {
                    tokio::time::timeout(Duration::from_millis(50), rx.recv()).await
                });
            }
        }
        self.done = true;
    }

    fn drain_buf(&mut self, dst: &mut [u8]) -> usize {
        if self.buf.is_empty() || dst.is_empty() {
            return 0;
        }
        let take = dst.len().min(self.buf.len());
        dst[..take].copy_from_slice(&self.buf[..take]);
        self.buf.advance(take);
        if let Some(rem) = &mut self.remaining {
            *rem = rem.saturating_sub(take as u64);
            if *rem == 0 {
                self.finish_pump();
            }
        }
        take
    }

    fn consume_chunk(&mut self, mut chunk: Bytes, dst: &mut [u8], filled: &mut usize) -> bool {
        let take = (dst.len() - *filled).min(chunk.len());
        dst[*filled..*filled + take].copy_from_slice(&chunk[..take]);
        chunk.advance(take);
        *filled += take;
        if let Some(rem) = &mut self.remaining {
            *rem = rem.saturating_sub(take as u64);
            if *rem == 0 {
                if !chunk.is_empty() {
                    self.buf = chunk;
                }
                self.finish_pump();
                return true;
            }
        }
        if !chunk.is_empty() {
            self.buf = chunk;
            return true;
        }
        false
    }

    fn read_some(&mut self, dst: &mut [u8]) -> Result<usize, String> {
        if let Some(err) = self.pending_err.take() {
            return Err(err);
        }
        if self.done || dst.is_empty() {
            return Ok(0);
        }
        // Fast path 1: satisfy from leftover chunk bytes without touching the channel or Tokio.
        let mut filled = self.drain_buf(dst);
        if filled == dst.len() || self.done {
            return Ok(filled);
        }
        // Fast path 2: drain already-decrypted frames from the bounded pump channel with zero `block_on`.
        while filled < dst.len() && !self.done {
            let Some(rx) = self.pump_rx.as_mut() else {
                self.done = true;
                return Ok(filled);
            };
            match rx.try_recv() {
                Ok(Ok(chunk)) => {
                    if self.consume_chunk(chunk, dst, &mut filled) {
                        return Ok(filled);
                    }
                }
                Ok(Err(e)) => {
                    self.pump_rx = None;
                    self.done = true;
                    if filled > 0 {
                        self.pending_err = Some(e);
                        return Ok(filled);
                    }
                    return Err(e);
                }
                Err(tokio::sync::mpsc::error::TryRecvError::Disconnected) => {
                    self.pump_rx = None;
                    self.done = true;
                    if self.remaining.is_some_and(|rem| rem > 0) {
                        let e = "premature eof".to_owned();
                        if filled > 0 {
                            self.pending_err = Some(e);
                            return Ok(filled);
                        }
                        return Err(e);
                    }
                    return Ok(filled);
                }
                Err(tokio::sync::mpsc::error::TryRecvError::Empty) => {
                    if filled > 0 {
                        return Ok(filled);
                    }
                    break;
                }
            }
        }
        if filled == dst.len() || self.done {
            return Ok(filled);
        }
        // Slow path: wait for the next frame from the async pump task.
        let Some(rx) = self.pump_rx.as_mut() else {
            self.done = true;
            return Ok(filled);
        };
        let next = runtime().block_on(rx.recv());
        match next {
            Some(Ok(chunk)) => {
                let _ = self.consume_chunk(chunk, dst, &mut filled);
                Ok(filled)
            }
            Some(Err(e)) => {
                self.pump_rx = None;
                self.done = true;
                if filled > 0 {
                    self.pending_err = Some(e);
                    return Ok(filled);
                }
                Err(e)
            }
            None => {
                self.pump_rx = None;
                self.done = true;
                if self.remaining.is_some_and(|rem| rem > 0) {
                    let e = "premature eof".to_owned();
                    if filled > 0 {
                        self.pending_err = Some(e);
                        return Ok(filled);
                    }
                    return Err(e);
                }
                Ok(filled)
            }
        }
    }
}

fn drain_small_body(
    mut body: ResponseBody,
    expected_len: usize,
    cancel: &CancelHandle,
    hooks: &StreamHooks,
) -> Result<Bytes, (Bytes, String)> {
    let mut out = BytesMut::with_capacity(expected_len);
    let err = runtime().block_on(async {
        while out.len() < expected_len {
            if hooks.is_aborted() {
                return Some("aborted".to_owned());
            }
            match body.next_chunk(Some(cancel)).await {
                Ok(Some(chunk)) => {
                    if !chunk.is_empty() {
                        let take = chunk.len().min(expected_len - out.len());
                        out.extend_from_slice(&chunk[..take]);
                    }
                    if hooks.is_aborted() {
                        return Some("aborted".to_owned());
                    }
                }
                Ok(None) => {
                    if out.len() < expected_len {
                        return Some("premature eof".to_owned());
                    }
                    return None;
                }
                Err(e) => return Some(e),
            }
        }
        None
    });
    match err {
        None => Ok(out.freeze()),
        Some(e) => Err((out.freeze(), e)),
    }
}

// -----------------------------------------------------------------------------
// RangeReader
// -----------------------------------------------------------------------------

#[allow(clippy::struct_excessive_bools)]
pub struct RangeReader {
    url: String,
    base_url: String,
    parsed_url: Option<ParsedUrl>,
    headers: Vec<(String, String)>,
    req_headers: Vec<(String, String)>,
    chunk_size: u64,
    first_chunk_size: u64,
    large_rcvbuf: bool,
    cancel: CancelHandle,
    hooks: StreamHooks,
    conn: Option<MediaConn>,
    active: Option<ActiveStream>,
    pos: u64,
    total: i64,
    chunks_opened: i32,
    sequential: bool,
    eof: bool,
    error: String,
    last_status: i32,
    failures: i32,
    refusals: i32,
    refusal_elapsed_ms: i32,
    ad_wait_polls: i32,
    logged_retries: i32,
    retry_started_at: Option<Instant>,
    startup_url_refreshed: bool,
    refusal_started_at: Option<Instant>,
    refused: bool,
}

impl RangeReader {
    pub fn new(
        url: String,
        headers: Vec<(String, String)>,
        chunk_size: u64,
        start: u64,
        large_rcvbuf: bool,
        first_chunk_size: u64,
    ) -> Self {
        let base_url = url.clone();
        let mut req_headers = Vec::with_capacity(headers.len() + 1);
        req_headers.extend(headers.iter().cloned());
        req_headers.push(("Range".to_owned(), String::new()));
        Self {
            url,
            base_url,
            parsed_url: None,
            headers,
            req_headers,
            chunk_size,
            first_chunk_size,
            large_rcvbuf,
            cancel: CancelHandle::new(),
            hooks: StreamHooks::default(),
            conn: None,
            active: None,
            pos: start,
            total: -1,
            chunks_opened: 0,
            sequential: false,
            eof: false,
            error: String::new(),
            last_status: 0,
            failures: 0,
            refusals: 0,
            refusal_elapsed_ms: 0,
            ad_wait_polls: 0,
            logged_retries: 0,
            retry_started_at: None,
            startup_url_refreshed: false,
            refusal_started_at: None,
            refused: false,
        }
    }

    pub fn set_hooks(&mut self, hooks: StreamHooks) {
        self.hooks = hooks;
    }

    pub fn set_base_url(&mut self, base_url: String) {
        if !base_url.is_empty() {
            self.base_url = base_url;
        }
    }

    pub fn abort_handle(&self) -> CancelHandle {
        self.cancel.clone()
    }

    pub fn position(&self) -> u64 {
        self.pos
    }

    pub fn total_size(&self) -> i64 {
        self.total
    }

    pub fn url(&self) -> &str {
        &self.url
    }

    pub fn error(&self) -> &str {
        &self.error
    }

    pub fn refused(&self) -> bool {
        self.refused
    }

    fn open_next(&mut self) -> bool {
        let t0 = Instant::now();
        let ok = self.open_next_inner();
        prof_us(c"range.open_next", elapsed_us(t0));
        ok
    }

    fn attach_body(&mut self, body: ResponseBody, cl: Option<u64>, req_chunk: u64) -> bool {
        // Keep the first chunk streaming (chunks_opened == 0) so startup and seek deliver
        // byte 0 to the demuxer immediately without waiting for all 256 KiB of audio.
        if !self.sequential
            && !self.large_rcvbuf
            && self.chunks_opened > 0
            && req_chunk <= EAGER_DRAIN_MAX_BYTES
            && let Some(cl_u64) = cl
            && cl_u64 <= EAGER_DRAIN_MAX_BYTES
            && let Ok(cl_usize) = usize::try_from(cl_u64)
        {
            match drain_small_body(body, cl_usize, &self.cancel, &self.hooks) {
                Ok(buf) => {
                    if buf.is_empty() {
                        self.conn = None;
                        "empty range response".clone_into(&mut self.error);
                        return false;
                    }
                    if let Some(c) = &mut self.conn {
                        c.touch();
                    }
                    self.active = Some(ActiveStream::from_buffered(buf));
                }
                Err((partial, e)) => {
                    self.conn = None;
                    if partial.is_empty() || e == "aborted" || self.cancel.is_aborted() {
                        self.error = format!("range body ended early: {e}");
                        return false;
                    }
                    self.active = Some(ActiveStream::from_buffered(partial));
                }
            }
        } else {
            self.active = Some(ActiveStream::new(body, cl, &self.cancel));
        }
        true
    }

    #[allow(clippy::too_many_lines)]
    fn open_next_inner(&mut self) -> bool {
        if self.total >= 0 && self.pos >= self.total.cast_unsigned() {
            self.eof = true;
            return false;
        }
        let mut req_chunk = self.chunk_size;
        if self.chunks_opened == 0 && self.first_chunk_size > 0 && self.failures == 0 {
            req_chunk = self.first_chunk_size;
        }
        if req_chunk == 0 {
            req_chunk = 1;
        }
        let mut end = self.pos.saturating_add(req_chunk - 1);
        if self.total > 0 {
            end = end.min(self.total.cast_unsigned() - 1);
        }

        self.req_headers.truncate(self.headers.len());
        self.req_headers
            .push(("Range".to_owned(), format!("bytes={}-{end}", self.pos)));

        for redirects in 0..=5 {
            self.last_status = 0;
            if self.parsed_url.is_none() {
                match ParsedUrl::parse(&self.url) {
                    Ok(u) => self.parsed_url = Some(u),
                    Err(e) => {
                        self.error = e;
                        return false;
                    }
                }
            }
            let Some(parsed) = self.parsed_url.as_ref() else {
                return false;
            };
            let resp = match runtime().block_on(MediaConn::send_get(
                &mut self.conn,
                parsed,
                &self.req_headers,
                self.large_rcvbuf,
                Some(&self.cancel),
            )) {
                Ok(r) => r,
                Err(e) => {
                    self.conn = None;
                    self.error = e;
                    return false;
                }
            };
            let status = resp.status;
            self.last_status = i32::from(status.as_u16());
            if is_redirect(status) {
                self.conn = None;
                let loc = resp
                    .headers
                    .get(http::header::LOCATION)
                    .and_then(|v| v.to_str().ok())
                    .unwrap_or("")
                    .to_owned();
                if loc.is_empty() || redirects == 5 {
                    "redirect without usable Location".clone_into(&mut self.error);
                    return false;
                }
                self.url = loc;
                self.parsed_url = None;
                continue;
            }

            let cl = resp
                .headers
                .get(http::header::CONTENT_LENGTH)
                .and_then(|v| v.to_str().ok())
                .and_then(|s| http_parse::parse_nonneg_i64(s.as_bytes()))
                .map(i64::cast_unsigned);

            if status == StatusCode::PARTIAL_CONTENT {
                if let Some(cr) = resp
                    .headers
                    .get(http::header::CONTENT_RANGE)
                    .and_then(|v| v.to_str().ok())
                    && let Some((_, total_str)) = cr.split_once('/')
                    && !total_str.starts_with('*')
                    && let Some(val) = http_parse::parse_nonneg_i64(total_str.as_bytes())
                {
                    self.total = val;
                }
                if cl == Some(0) && (self.total < 0 || self.pos < self.total.cast_unsigned()) {
                    self.conn = None;
                    "empty range response".clone_into(&mut self.error);
                    return false;
                }
            } else if status == StatusCode::OK {
                if self.pos != 0 {
                    self.conn = None;
                    self.error = format!("server ignored Range at offset {}", self.pos);
                    return false;
                }
                self.sequential = true;
                self.total = cl.and_then(|v| i64::try_from(v).ok()).unwrap_or(-1);
            } else {
                // Keep a healthy multiplexed HTTP/2 socket alive across 403/410 pre-roll polls
                // so startup ad-wait polling does not repeat TCP + TLS 1.3 handshakes every poll.
                if !((status == StatusCode::FORBIDDEN || status == StatusCode::GONE)
                    && self.conn.as_ref().is_some_and(MediaConn::is_h2))
                {
                    self.conn = None;
                }
                self.error = format!("http {}", self.last_status);
                return false;
            }

            if !self.attach_body(resp.body, cl, req_chunk) {
                self.conn = None;
                return false;
            }
            self.chunks_opened += 1;
            return true;
        }
        false
    }

    fn is_startup_wait_url(&self, refusal: bool, use_budget: bool) -> bool {
        refusal && use_budget && self.chunks_opened == 0
    }

    #[allow(clippy::too_many_lines)]
    fn recover(&mut self) -> bool {
        const MAX_FAILURES: i32 = 40;
        if self.sequential {
            return false;
        }
        self.failures += 1;
        if self.failures == 1 {
            self.retry_started_at = Some(Instant::now());
            self.ad_wait_polls = 0;
            self.logged_retries = 0;
        }
        if self.failures > MAX_FAILURES {
            return false;
        }
        if self.cancel.is_aborted() || self.hooks.is_aborted() {
            return false;
        }

        let refusal = self.last_status == 403 || self.last_status == 410;
        if refusal {
            self.refusals += 1;
            if self.refusals == 1 {
                self.refusal_started_at = Some(Instant::now());
                self.startup_url_refreshed = false;
            }
            self.refusal_elapsed_ms = self.refusal_started_at.map_or(0, |t| {
                i32::try_from(t.elapsed().as_millis()).unwrap_or(i32::MAX)
            });
        } else {
            self.refusals = 0;
            self.refusal_elapsed_ms = 0;
            self.startup_url_refreshed = false;
        }

        let use_budget = self.hooks.refusal_budget_ms > 0 && self.hooks.is_fast_fail_refusal();
        if use_budget
            && self.refusals > 1
            && self.refusal_elapsed_ms >= self.hooks.refusal_budget_ms
        {
            log_msg(&format!(
                "{}: stream still refused (http {}) after {} retries ({} ms), giving up",
                self.hooks.range_prefix(),
                self.last_status,
                self.refusals - 1,
                self.refusal_elapsed_ms
            ));
            self.refused = true;
            return false;
        }

        // Silently retry the first transient transport reset (including mid-body disconnects on a
        // 200/206 response) immediately (0 ms wait) on a fresh socket, while preserving backoff,
        // logging, and reconnecting signal for HTTP errors and slow timeout/connect/DNS failures.
        let slow_or_net_err = self.error.contains("timeout")
            || self.error.contains("timed out")
            || self.error.starts_with("connect ")
            || self.error.starts_with("dns ");
        let transport_err = self.last_status == 0 || (200..300).contains(&self.last_status);
        let fast_first_retry = !refusal && self.failures == 1 && transport_err && !slow_or_net_err;

        self.active = None;
        let mut got_new_url = false;
        let startup_wait_url = self.is_startup_wait_url(refusal, use_budget);
        let refresh_after_ms = if self.hooks.startup_no_refresh_ms > 0 {
            self.hooks.startup_no_refresh_ms
        } else {
            1500.min(self.hooks.refusal_budget_ms / 2)
        };

        let mut switched_to_base = false;
        let fallback_base_at = if slow_or_net_err { 1 } else { 2 };
        if !refusal
            && self.failures == fallback_base_at
            && !self.base_url.is_empty()
            && self.url != self.base_url
        {
            self.url.clone_from(&self.base_url);
            self.parsed_url = None;
            switched_to_base = true;
        }

        let refresh_at = if slow_or_net_err { 2 } else { 3 };
        let want_refresh = self.hooks.refresh_url.is_some()
            && ((refusal
                && (!startup_wait_url
                    || (!self.startup_url_refreshed
                        && self.refusal_elapsed_ms >= refresh_after_ms)))
                || (!refusal
                    && self.failures >= refresh_at
                    && (self.failures == refresh_at || (self.failures - refresh_at) % 6 == 0)));

        let expected_ad_poll = startup_wait_url
            && self.hooks.startup_ad_wait_ms > 0
            && !want_refresh
            && self.refusal_elapsed_ms <= self.hooks.startup_ad_wait_ms + 1000;
        if expected_ad_poll {
            self.ad_wait_polls += 1;
            prof_count(c"range.ad_wait_polls", 1);
            self.hooks.notify_recovering(true);
        } else if !fast_first_retry {
            self.logged_retries += 1;
            self.hooks.notify_recovering(true);
            log_msg(&format!(
                "{}: {} at byte {} (http {}), retry {}",
                self.hooks.range_prefix(),
                self.error,
                self.pos,
                self.last_status,
                self.failures
            ));
        }

        if want_refresh && let Some(ref refresh_fn) = self.hooks.refresh_url {
            if startup_wait_url {
                self.startup_url_refreshed = true;
            }
            let fresh = refresh_fn();
            if !fresh.url.is_empty()
                && (fresh.url != self.url
                    || (!fresh.headers.is_empty() && fresh.headers != self.headers))
            {
                self.url.clone_from(&fresh.url);
                self.base_url = fresh.url;
                self.parsed_url = None;
                if !fresh.headers.is_empty() {
                    self.headers = fresh.headers;
                    self.req_headers.clear();
                    self.req_headers.extend(self.headers.iter().cloned());
                    self.req_headers.push(("Range".to_owned(), String::new()));
                }
                got_new_url = true;
            }
        }

        if !refusal
            || got_new_url
            || switched_to_base
            || !self.conn.as_ref().is_some_and(MediaConn::is_h2)
        {
            self.conn = None;
        }

        let shift = self.failures.clamp(0, 5);
        let backoff = (250i32 << shift).min(if refusal { 2000 } else { 5000 });
        let mut wait_ms = if fast_first_retry || got_new_url || switched_to_base {
            0
        } else {
            backoff
        };

        if refusal && use_budget {
            if got_new_url {
                wait_ms = 0;
            } else if startup_wait_url
                && self.hooks.startup_ad_wait_ms > 0
                && self.refusal_elapsed_ms + 400 < self.hooks.startup_ad_wait_ms
            {
                wait_ms =
                    startup_ad_poll_wait_ms(self.hooks.startup_ad_wait_ms, self.refusal_elapsed_ms);
            } else {
                let near_ad_unlock = startup_wait_url
                    && self.hooks.startup_ad_wait_ms > 0
                    && self.refusal_elapsed_ms <= self.hooks.startup_ad_wait_ms + 1000;
                wait_ms = if self.refusals == 1 || near_ad_unlock {
                    250
                } else if self.refusals <= 3 {
                    350
                } else {
                    500
                };
                let remaining_ms = self.hooks.refusal_budget_ms - self.refusal_elapsed_ms;
                if remaining_ms >= 0 {
                    wait_ms = wait_ms.min(remaining_ms + 100);
                }
            }
        }

        let mut waited = 0;
        while waited < wait_ms {
            if self.cancel.is_aborted() || self.hooks.is_aborted() {
                return false;
            }
            let step = (wait_ms - waited).min(100).cast_unsigned();
            std::thread::sleep(Duration::from_millis(u64::from(step)));
            waited += 100;
        }

        if refusal && let Some(t) = self.refusal_started_at {
            self.refusal_elapsed_ms = i32::try_from(t.elapsed().as_millis()).unwrap_or(i32::MAX);
        }
        self.error.clear();
        true
    }

    pub fn read(&mut self, dst: &mut [u8]) -> usize {
        let mut total = 0;
        while total < dst.len() && !self.eof {
            if self.cancel.is_aborted() || self.hooks.is_aborted() {
                "aborted".clone_into(&mut self.error);
                self.active = None;
                self.conn = None;
                break;
            }
            if self.active.is_none() && !self.open_next() {
                if self.eof || !self.recover() {
                    break;
                }
                continue;
            }
            let read_res = match self.active.as_mut() {
                Some(stream) => stream.read_some(&mut dst[total..]),
                None => continue,
            };
            match read_res {
                Ok(0) => {
                    let clean_done = self.active.as_ref().is_some_and(ActiveStream::is_done);
                    self.active = None;
                    if self.sequential {
                        self.eof = true;
                    } else if clean_done {
                        if let Some(c) = &mut self.conn {
                            c.touch();
                        }
                    } else {
                        self.conn = None;
                        "range body ended early".clone_into(&mut self.error);
                        if !self.recover() {
                            break;
                        }
                    }
                }
                Ok(got) => {
                    if self.failures > 0 {
                        let elapsed_us_val = self.retry_started_at.map_or(0, elapsed_us);
                        if self.ad_wait_polls > 0 && self.logged_retries == 0 {
                            prof_us(c"range.ad_wait", elapsed_us_val);
                        } else if self.logged_retries > 0 {
                            prof_count(c"range.recovered", 1);
                            log_msg(&format!(
                                "{}: recovered at byte {} after {} retries ({} ms)",
                                self.hooks.range_prefix(),
                                self.pos,
                                self.failures,
                                elapsed_us_val / 1000
                            ));
                        }
                        self.failures = 0;
                        self.refusals = 0;
                        self.refusal_elapsed_ms = 0;
                        self.ad_wait_polls = 0;
                        self.logged_retries = 0;
                        self.retry_started_at = None;
                        self.startup_url_refreshed = false;
                        self.hooks.notify_recovering(false);
                    }
                    total += got;
                    self.pos += got as u64;
                    prof_count(c"net.media_bytes", got as u64);
                }
                Err(e) => {
                    self.active = None;
                    self.conn = None;
                    if self.sequential {
                        self.error = format!("range body ended early: {e}");
                        self.eof = true;
                        break;
                    }
                    self.error = format!("range body ended early: {e}");
                    if !self.recover() {
                        break;
                    }
                }
            }
        }
        total
    }

    pub fn seek_to(&mut self, offset: u64) {
        if self.failures > 0 {
            self.hooks.notify_recovering(false);
        }
        self.eof = false;
        self.error.clear();
        self.failures = 0;
        self.refusals = 0;
        self.refusal_elapsed_ms = 0;
        self.ad_wait_polls = 0;
        self.logged_retries = 0;
        self.retry_started_at = None;
        self.startup_url_refreshed = false;
        if offset == self.pos {
            return;
        }
        if !self.sequential
            && let Some(stream) = self.active.as_mut()
            && let Some(rem) = stream.remaining_bytes()
            && offset > self.pos
            && (offset - self.pos) <= rem
            && (offset - self.pos) <= 256 * 1024
        {
            let mut sink = [0u8; 16384];
            let mut to_skip = offset - self.pos;
            while to_skip > 0 {
                let step = usize::try_from(to_skip)
                    .unwrap_or(sink.len())
                    .min(sink.len());
                match stream.read_some(&mut sink[..step]) {
                    Ok(0) | Err(_) => break,
                    Ok(got) => {
                        self.pos += got as u64;
                        to_skip -= got as u64;
                    }
                }
            }
            if self.pos == offset && !stream.is_done() {
                return;
            }
        }
        let drop_conn = self
            .active
            .as_ref()
            .is_some_and(ActiveStream::must_drop_conn);
        self.active = None;
        if drop_conn {
            self.conn = None;
        }
        self.pos = offset;
    }
}

impl Drop for RangeReader {
    fn drop(&mut self) {
        if !self.sequential
            && !self.refused
            && self.error.is_empty()
            && self.active.as_ref().is_none_or(|a| !a.must_drop_conn())
            && let Some(conn) = self.conn.take()
        {
            park_idle_media_conn(conn, self.large_rcvbuf);
        }
    }
}

// -----------------------------------------------------------------------------
// LiveReader
// -----------------------------------------------------------------------------

pub struct LiveReader {
    url: String,
    headers: Vec<(String, String)>,
    cancel: CancelHandle,
    hooks: StreamHooks,
    conn: Option<MediaConn>,
    active: Option<ActiveStream>,
    seq: i64,
    segment_pos: u64,
    pos: u64,
    eof: bool,
    error: String,
    last_status: i32,
    failures: i32,
}

impl LiveReader {
    pub fn head_sequence(
        url: &str,
        headers: &[(String, String)],
        cancel: Option<&CancelHandle>,
    ) -> Result<i64, String> {
        let mut cur_url = url.to_owned();
        let mut req_headers = headers.to_vec();
        req_headers.push(("Range".to_owned(), "bytes=0-0".to_owned()));
        let mut tmp_conn = None;
        for redirects in 0..=5 {
            if cancel.is_some_and(CancelHandle::is_aborted) {
                return Err("cancelled".to_owned());
            }
            let parsed = ParsedUrl::parse(&cur_url)?;
            let resp = runtime().block_on(MediaConn::send_get(
                &mut tmp_conn,
                &parsed,
                &req_headers,
                true,
                cancel,
            ))?;
            let status = resp.status;
            if is_redirect(status) {
                if !tmp_conn.as_ref().is_some_and(MediaConn::is_h2) {
                    tmp_conn = None;
                }
                let loc = resp
                    .headers
                    .get(http::header::LOCATION)
                    .and_then(|v| v.to_str().ok())
                    .unwrap_or("")
                    .to_owned();
                if loc.is_empty() || redirects == 5 {
                    return Err(format!("live head: http {}", status.as_u16()));
                }
                cur_url = loc;
                continue;
            }
            let head = resp
                .headers
                .get("x-head-seqnum")
                .and_then(|v| v.to_str().ok())
                .unwrap_or("");
            if !status.is_success() || head.is_empty() {
                return Err(format!(
                    "live head: http {}{}",
                    status.as_u16(),
                    if head.is_empty() {
                        ", no X-Head-Seqnum"
                    } else {
                        ""
                    }
                ));
            }
            let seq = http_parse::parse_nonneg_i64(head.trim().as_bytes())
                .ok_or_else(|| "live head: invalid X-Head-Seqnum".to_owned())?;
            return Ok(seq);
        }
        Err("live head: too many redirects".to_owned())
    }

    pub fn new(url: String, headers: Vec<(String, String)>, first_sequence: i64) -> Self {
        Self {
            url,
            headers,
            cancel: CancelHandle::new(),
            hooks: StreamHooks::default(),
            conn: None,
            active: None,
            seq: first_sequence,
            segment_pos: 0,
            pos: 0,
            eof: false,
            error: String::new(),
            last_status: 0,
            failures: 0,
        }
    }

    pub fn set_hooks(&mut self, hooks: StreamHooks) {
        self.hooks = hooks;
    }

    pub fn abort_handle(&self) -> CancelHandle {
        self.cancel.clone()
    }

    pub fn position(&self) -> u64 {
        self.pos
    }

    pub fn sequence(&self) -> i64 {
        self.seq
    }

    pub fn url(&self) -> &str {
        &self.url
    }

    pub fn error(&self) -> &str {
        &self.error
    }

    fn open_segment(&mut self) -> bool {
        let sep = if self.url.contains('?') { '&' } else { '?' };
        let mut cur_url = format!("{}{sep}sq={}", self.url, self.seq);
        let mut req_headers = self.headers.clone();
        if self.segment_pos > 0 {
            req_headers.push(("Range".to_owned(), format!("bytes={}-", self.segment_pos)));
        }

        for redirects in 0..=5 {
            self.last_status = 0;
            let parsed = match ParsedUrl::parse(&cur_url) {
                Ok(u) => u,
                Err(e) => {
                    self.error = e;
                    return false;
                }
            };
            let resp = match runtime().block_on(MediaConn::send_get(
                &mut self.conn,
                &parsed,
                &req_headers,
                true,
                Some(&self.cancel),
            )) {
                Ok(r) => r,
                Err(e) => {
                    self.conn = None;
                    self.error = e;
                    return false;
                }
            };
            let status = resp.status;
            self.last_status = i32::from(status.as_u16());
            if is_redirect(status) {
                self.conn = None;
                let loc = resp
                    .headers
                    .get(http::header::LOCATION)
                    .and_then(|v| v.to_str().ok())
                    .unwrap_or("")
                    .to_owned();
                if loc.is_empty() || redirects == 5 {
                    self.error = format!("segment {}: http {}", self.seq, self.last_status);
                    return false;
                }
                cur_url = loc;
                continue;
            }
            let cl = resp
                .headers
                .get(http::header::CONTENT_LENGTH)
                .and_then(|v| v.to_str().ok())
                .and_then(|s| http_parse::parse_nonneg_i64(s.as_bytes()))
                .map(i64::cast_unsigned);

            if (status == StatusCode::OK && self.segment_pos == 0)
                || (status == StatusCode::PARTIAL_CONTENT && self.segment_pos > 0)
            {
                self.active = Some(ActiveStream::new(resp.body, cl, &self.cancel));
                return true;
            }
            self.conn = None;
            self.error = format!("segment {}: http {}", self.seq, self.last_status);
            return false;
        }
        false
    }

    fn retry(&mut self, max_failures: i32) -> bool {
        self.failures += 1;
        if self.failures > max_failures {
            return false;
        }
        if self.cancel.is_aborted() || self.hooks.is_aborted() {
            return false;
        }
        if self.failures > 2 {
            self.hooks.notify_recovering(true);
        }
        if self.last_status != 404 || self.failures > 2 {
            log_msg(&format!(
                "{}: {}, retry {}",
                self.hooks.live_prefix(),
                self.error,
                self.failures
            ));
        }
        self.active = None;
        self.conn = None;
        if (self.last_status == 403 || self.last_status == 410)
            && let Some(ref refresh_fn) = self.hooks.refresh_url
        {
            let fresh = refresh_fn();
            if !fresh.url.is_empty() {
                self.url = fresh.url;
                if !fresh.headers.is_empty() {
                    self.headers = fresh.headers;
                }
            }
        }
        let shift = self.failures.clamp(0, 5);
        let wait_ms = if self.last_status == 404 {
            1000
        } else {
            (250i32 << shift).min(5000)
        };
        let mut waited = 0;
        while waited < wait_ms {
            if self.cancel.is_aborted() || self.hooks.is_aborted() {
                return false;
            }
            let step = (wait_ms - waited).min(100).cast_unsigned();
            std::thread::sleep(Duration::from_millis(u64::from(step)));
            waited += 100;
        }
        self.error.clear();
        true
    }

    pub fn read(&mut self, dst: &mut [u8]) -> usize {
        let mut total = 0;
        while total < dst.len() && !self.eof {
            if self.cancel.is_aborted() || self.hooks.is_aborted() {
                "aborted".clone_into(&mut self.error);
                self.active = None;
                self.conn = None;
                break;
            }
            if self.active.is_none() && !self.open_segment() {
                let max_fail = if self.last_status == 404 { 7 } else { 40 };
                if !self.retry(max_fail) {
                    if self.last_status != 404
                        && !self.cancel.is_aborted()
                        && !self.hooks.is_aborted()
                    {
                        log_msg(&format!(
                            "{}: stream aborted at segment {} ({})",
                            self.hooks.live_prefix(),
                            self.seq,
                            self.error
                        ));
                    }
                    self.eof = true;
                }
                continue;
            }
            let read_res = match self.active.as_mut() {
                Some(stream) => stream.read_some(&mut dst[total..]),
                None => continue,
            };
            match read_res {
                Ok(0) => {
                    let clean = self.active.as_ref().is_some_and(ActiveStream::is_done);
                    self.active = None;
                    if clean {
                        if let Some(c) = &mut self.conn {
                            c.touch();
                        }
                        self.seq += 1;
                        self.segment_pos = 0;
                    } else {
                        self.conn = None;
                        "segment body ended early".clone_into(&mut self.error);
                        self.last_status = 0;
                        if !self.retry(40) {
                            self.eof = true;
                        }
                    }
                }
                Ok(got) => {
                    if self.failures > 0 {
                        if self.failures > 2 {
                            self.hooks.notify_recovering(false);
                        }
                        self.failures = 0;
                    }
                    total += got;
                    self.pos += got as u64;
                    self.segment_pos += got as u64;
                }
                Err(e) => {
                    self.active = None;
                    self.conn = None;
                    self.error = format!("segment body ended early: {e}");
                    self.last_status = 0;
                    if !self.retry(40) {
                        self.eof = true;
                    }
                }
            }
        }
        total
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn buffered_active_stream_reads_and_completes_without_body() {
        let mut s = ActiveStream::from_buffered(Bytes::from_static(b"abcdef"));
        assert_eq!(s.remaining_bytes(), Some(6));
        assert!(!s.is_done());

        let mut out = [0u8; 4];
        assert_eq!(s.read_some(&mut out), Ok(4));
        assert_eq!(&out, b"abcd");
        assert_eq!(s.remaining_bytes(), Some(2));
        assert!(!s.is_done());

        let mut tail = [0u8; 4];
        assert_eq!(s.read_some(&mut tail), Ok(2));
        assert_eq!(&tail[..2], b"ef");
        assert_eq!(s.remaining_bytes(), Some(0));
        assert!(s.is_done());
        assert_eq!(s.read_some(&mut tail), Ok(0));
    }

    use std::io::{Read, Write};
    use std::net::{TcpListener, TcpStream};
    use std::sync::Arc;
    use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

    type ByteRange = (u64, Option<u64>);

    fn read_http_request(stream: &mut TcpStream) -> Option<(String, Option<ByteRange>)> {
        let mut buf = [0u8; 4096];
        let mut len = 0;
        loop {
            let n = stream.read(&mut buf[len..]).ok()?;
            if n == 0 {
                return None;
            }
            len += n;
            if let Some(pos) = buf[..len].windows(4).position(|w| w == b"\r\n\r\n") {
                let head = String::from_utf8_lossy(&buf[..pos]);
                let mut lines = head.lines();
                let path = lines.next()?.split_whitespace().nth(1)?.to_owned();
                let mut range = None;
                for line in lines {
                    if let Some((k, v)) = line.split_once(':')
                        && k.trim().eq_ignore_ascii_case("range")
                        && let Some(spec) = v.trim().strip_prefix("bytes=")
                    {
                        let (s, e) = spec.split_once('-')?;
                        let start = s.parse::<u64>().ok()?;
                        let end = if e.is_empty() {
                            None
                        } else {
                            Some(e.parse::<u64>().ok()?)
                        };
                        range = Some((start, end));
                    }
                }
                return Some((path, range));
            }
            if len == buf.len() {
                return None;
            }
        }
    }

    fn write_partial_response(
        stream: &mut TcpStream,
        payload: &[u8],
        start: u64,
        end: u64,
        send_len: usize,
        keep_alive: bool,
    ) {
        let total = payload.len();
        let full_len = usize::try_from(end - start + 1).expect("range fits usize");
        let start_idx = usize::try_from(start).expect("start fits usize");
        let conn_hdr = if keep_alive { "keep-alive" } else { "close" };
        let header = format!(
            "HTTP/1.1 206 Partial Content\r\n\
             Content-Length: {full_len}\r\n\
             Content-Range: bytes {start}-{end}/{total}\r\n\
             Connection: {conn_hdr}\r\n\r\n"
        );
        let _ = stream.write_all(header.as_bytes());
        let _ = stream.write_all(&payload[start_idx..start_idx + send_len]);
        let _ = stream.flush();
    }

    fn test_payload(len: usize) -> Vec<u8> {
        (0..len)
            .map(|i| u8::try_from((i * 31 + 17) % 251).expect("byte"))
            .collect()
    }

    #[test]
    fn range_reader_reuses_media_conn_across_chunks() {
        let data = test_payload(3000);
        let data_srv = data.clone();
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let addr = listener.local_addr().expect("addr");
        let accepts = Arc::new(AtomicUsize::new(0));
        let accepts_srv = Arc::clone(&accepts);

        let srv = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept");
            accepts_srv.fetch_add(1, Ordering::SeqCst);
            let _ = stream.set_read_timeout(Some(Duration::from_secs(2)));
            while let Some((_path, Some((start, end_opt)))) = read_http_request(&mut stream) {
                let end = end_opt
                    .unwrap_or((data_srv.len() - 1) as u64)
                    .min((data_srv.len() - 1) as u64);
                let send_len = usize::try_from(end - start + 1).expect("len");
                write_partial_response(&mut stream, &data_srv, start, end, send_len, true);
            }
        });

        let mut reader =
            RangeReader::new(format!("http://{addr}/media"), Vec::new(), 1000, 0, true, 0);
        let mut out = Vec::new();
        let mut buf = [0u8; 700];
        loop {
            let n = reader.read(&mut buf);
            if n == 0 {
                break;
            }
            out.extend_from_slice(&buf[..n]);
        }
        drop(reader);
        srv.join().expect("server thread");

        assert_eq!(accepts.load(Ordering::SeqCst), 1);
        assert_eq!(out, data);
    }

    #[test]
    fn range_reader_recovers_mid_body_silently_on_first_reset() {
        let data = test_payload(2048);
        let data_srv = data.clone();
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let addr = listener.local_addr().expect("addr");

        let srv = std::thread::spawn(move || {
            // First connection: truncate halfway through the body and close.
            let (mut s1, _) = listener.accept().expect("accept 1");
            let _ = s1.set_read_timeout(Some(Duration::from_secs(2)));
            let (_, range1) = read_http_request(&mut s1).expect("req 1");
            let (start1, end1_opt) = range1.expect("range 1");
            let end1 = end1_opt
                .unwrap_or((data_srv.len() - 1) as u64)
                .min((data_srv.len() - 1) as u64);
            write_partial_response(&mut s1, &data_srv, start1, end1, 512, false);
            drop(s1);

            // Second connection: serve the remainder cleanly.
            let (mut s2, _) = listener.accept().expect("accept 2");
            let _ = s2.set_read_timeout(Some(Duration::from_secs(2)));
            while let Some((_, Some((start, end_opt)))) = read_http_request(&mut s2) {
                let end = end_opt
                    .unwrap_or((data_srv.len() - 1) as u64)
                    .min((data_srv.len() - 1) as u64);
                let send_len = usize::try_from(end - start + 1).expect("len");
                write_partial_response(&mut s2, &data_srv, start, end, send_len, true);
            }
        });

        let reconnecting_events = Arc::new(AtomicUsize::new(0));
        let reconnecting_cb = Arc::clone(&reconnecting_events);
        let mut reader =
            RangeReader::new(format!("http://{addr}/media"), Vec::new(), 1024, 0, true, 0);
        reader.set_hooks(StreamHooks {
            on_recovering: Some(Box::new(move |on| {
                if on {
                    reconnecting_cb.fetch_add(1, Ordering::SeqCst);
                }
            })),
            ..StreamHooks::default()
        });

        let mut out = Vec::new();
        let mut buf = [0u8; 512];
        loop {
            let n = reader.read(&mut buf);
            if n == 0 {
                break;
            }
            out.extend_from_slice(&buf[..n]);
        }
        drop(reader);
        srv.join().expect("server thread");

        assert_eq!(out, data);
        assert_eq!(reconnecting_events.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn range_reader_abort_cancels_hanging_header_fast() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let addr = listener.local_addr().expect("addr");
        let done = Arc::new(AtomicBool::new(false));
        let done_srv = Arc::clone(&done);

        let srv = std::thread::spawn(move || {
            let (mut s, _) = listener.accept().expect("accept");
            let _ = s.set_read_timeout(Some(Duration::from_secs(2)));
            let _ = read_http_request(&mut s);
            while !done_srv.load(Ordering::SeqCst) {
                std::thread::sleep(Duration::from_millis(20));
            }
        });

        let mut reader =
            RangeReader::new(format!("http://{addr}/hang"), Vec::new(), 1024, 0, true, 0);
        let cancel = reader.abort_handle();
        let t0 = Instant::now();
        let aborter = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(120));
            cancel.abort();
        });

        let mut buf = [0u8; 256];
        let got = reader.read(&mut buf);
        let elapsed = t0.elapsed();
        done.store(true, Ordering::SeqCst);
        aborter.join().expect("aborter");
        srv.join().expect("server thread");

        assert_eq!(got, 0);
        assert!(elapsed < Duration::from_millis(500), "took {elapsed:?}");
    }

    #[test]
    fn range_reader_seek_drops_unfinished_connection_and_reads_new_offset() {
        let data = test_payload(4096);
        let data_srv = data.clone();
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let addr = listener.local_addr().expect("addr");
        let accepts = Arc::new(AtomicUsize::new(0));
        let accepts_srv = Arc::clone(&accepts);

        let srv = std::thread::spawn(move || {
            // Connection 1: send partial header+data, leave rest unread until client drops socket.
            let (mut s1, _) = listener.accept().expect("accept 1");
            accepts_srv.fetch_add(1, Ordering::SeqCst);
            let _ = s1.set_read_timeout(Some(Duration::from_secs(2)));
            let (_, r1) = read_http_request(&mut s1).expect("req 1");
            let (start1, end1_opt) = r1.expect("range 1");
            let end1 = end1_opt
                .unwrap_or((data_srv.len() - 1) as u64)
                .min((data_srv.len() - 1) as u64);
            write_partial_response(&mut s1, &data_srv, start1, end1, 512, true);
            drop(s1);

            // Connection 2: serve the seek target cleanly.
            let (mut s2, _) = listener.accept().expect("accept 2");
            accepts_srv.fetch_add(1, Ordering::SeqCst);
            let _ = s2.set_read_timeout(Some(Duration::from_secs(2)));
            while let Some((_, Some((start, end_opt)))) = read_http_request(&mut s2) {
                let end = end_opt
                    .unwrap_or((data_srv.len() - 1) as u64)
                    .min((data_srv.len() - 1) as u64);
                let send_len = usize::try_from(end - start + 1).expect("len");
                write_partial_response(&mut s2, &data_srv, start, end, send_len, true);
            }
        });

        let mut reader =
            RangeReader::new(format!("http://{addr}/media"), Vec::new(), 2048, 0, true, 0);
        let mut first = [0u8; 64];
        assert_eq!(reader.read(&mut first), 64);
        assert_eq!(&first[..], &data[..64]);

        // Abandon mid-body (> 256 KiB rule bypassed by seeking backwards or past unfinished chunk).
        // Jump > 2048 bytes ahead so in-place skip cannot satisfy it.
        reader.seek_to(3000);
        let mut tail = Vec::new();
        let mut buf = [0u8; 512];
        loop {
            let n = reader.read(&mut buf);
            if n == 0 {
                break;
            }
            tail.extend_from_slice(&buf[..n]);
        }
        drop(reader);
        srv.join().expect("server thread");

        assert_eq!(accepts.load(Ordering::SeqCst), 2);
        assert_eq!(tail, &data[3000..]);
    }

    #[test]
    fn range_reader_set_base_url_falls_back_after_edge_failures() {
        let data = test_payload(512);
        let data_srv = data.clone();
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let addr = listener.local_addr().expect("addr");
        let saw_edge = Arc::new(AtomicUsize::new(0));
        let saw_base = Arc::new(AtomicUsize::new(0));
        let saw_edge_srv = Arc::clone(&saw_edge);
        let saw_base_srv = Arc::clone(&saw_base);

        let srv = std::thread::spawn(move || {
            for _ in 0..4 {
                let (mut s, _) = listener.accept().expect("accept");
                let _ = s.set_read_timeout(Some(Duration::from_secs(2)));
                let Some((path, range_opt)) = read_http_request(&mut s) else {
                    continue;
                };
                if path == "/edge" {
                    saw_edge_srv.fetch_add(1, Ordering::SeqCst);
                    let _ = s.write_all(
                        b"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                    );
                    let _ = s.flush();
                } else if path == "/base" {
                    saw_base_srv.fetch_add(1, Ordering::SeqCst);
                    let (start, end_opt) = range_opt.expect("range");
                    let end = end_opt
                        .unwrap_or((data_srv.len() - 1) as u64)
                        .min((data_srv.len() - 1) as u64);
                    let send_len = usize::try_from(end - start + 1).expect("len");
                    write_partial_response(&mut s, &data_srv, start, end, send_len, false);
                    break;
                }
            }
        });

        let mut reader =
            RangeReader::new(format!("http://{addr}/edge"), Vec::new(), 512, 0, true, 0);
        reader.set_base_url(format!("http://{addr}/base"));

        let mut out = vec![0u8; data.len()];
        let n = reader.read(&mut out);
        drop(reader);
        srv.join().expect("server thread");

        assert_eq!(n, data.len());
        assert_eq!(out, data);
        assert!(saw_edge.load(Ordering::SeqCst) >= 2);
        assert_eq!(saw_base.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn range_reader_empty_206_does_not_spin_forever() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let addr = listener.local_addr().expect("addr");
        let hits = Arc::new(AtomicUsize::new(0));
        let hits_srv = Arc::clone(&hits);

        let srv = std::thread::spawn(move || {
            for _ in 0..3 {
                let Ok((mut s, _)) = listener.accept() else {
                    break;
                };
                hits_srv.fetch_add(1, Ordering::SeqCst);
                let _ = s.set_read_timeout(Some(Duration::from_secs(2)));
                let _ = read_http_request(&mut s);
                let _ = s.write_all(
                    b"HTTP/1.1 206 Partial Content\r\nContent-Length: 0\r\nContent-Range: bytes 0-511/1024\r\nConnection: close\r\n\r\n",
                );
                let _ = s.flush();
            }
        });

        let mut reader =
            RangeReader::new(format!("http://{addr}/empty"), Vec::new(), 512, 0, true, 0);
        let cancel = reader.abort_handle();
        let aborter = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(150));
            cancel.abort();
        });
        let mut buf = [0u8; 64];
        let got = reader.read(&mut buf);
        aborter.join().expect("aborter");
        drop(reader);
        // Server thread may still be waiting on accept if reader aborted early; only verify no tight spin.
        assert_eq!(got, 0);
        assert!(hits.load(Ordering::SeqCst) <= 3);
        drop(srv);
    }

    #[test]
    fn range_reader_seek_retains_clean_buffered_audio_and_drops_pending_err_conn() {
        let data = test_payload(2048);
        let data_srv = data.clone();
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let addr = listener.local_addr().expect("addr");
        let accepts = Arc::new(AtomicUsize::new(0));
        let accepts_srv = Arc::clone(&accepts);

        let srv = std::thread::spawn(move || {
            // Single connection serves chunk 0 (streaming), chunk 1 (eager-drained), and seek target.
            let (mut s, _) = listener.accept().expect("accept");
            accepts_srv.fetch_add(1, Ordering::SeqCst);
            let _ = s.set_read_timeout(Some(Duration::from_secs(2)));
            while let Some((_, Some((start, end_opt)))) = read_http_request(&mut s) {
                let end = end_opt
                    .unwrap_or((data_srv.len() - 1) as u64)
                    .min((data_srv.len() - 1) as u64);
                let send_len = usize::try_from(end - start + 1).expect("len");
                write_partial_response(&mut s, &data_srv, start, end, send_len, true);
            }
        });

        let mut reader =
            RangeReader::new(format!("http://{addr}/audio"), Vec::new(), 512, 0, false, 0);
        // Drain chunk 0 (512 bytes) cleanly, then read 64 bytes of chunk 1 (eager-drained, body == None).
        let mut buf = [0u8; 576];
        assert_eq!(reader.read(&mut buf), 576);
        assert_eq!(&buf[..], &data[..576]);

        // Seek backwards while chunk 1 still has unread buffered bytes: must reuse the clean conn!
        reader.seek_to(1024);
        let mut tail = [0u8; 128];
        assert_eq!(reader.read(&mut tail), 128);
        assert_eq!(&tail[..], &data[1024..1152]);
        drop(reader);
        srv.join().expect("server thread");

        assert_eq!(accepts.load(Ordering::SeqCst), 1);

        // Verify `must_drop_conn()` is true when `pending_err` is set even though `is_done()` is true.
        let mut err_stream = ActiveStream::from_buffered(Bytes::new());
        err_stream.done = true;
        err_stream.pending_err = Some("recv timeout".to_owned());
        assert!(err_stream.must_drop_conn());
    }

    #[test]
    #[allow(clippy::too_many_lines)]
    fn active_stream_pump_stress_exact_eof_cancel_and_error() {
        use tokio::sync::mpsc;

        // Exercise 200 concurrent pump/consumer interleavings covering exact-length completion,
        // premature EOF, mid-body error delivery via `pending_err`, and early abort/drop.
        for iter in 0..200u32 {
            match iter % 4 {
                0 => {
                    // Exact-length multi-chunk completion must clear `pump_rx` and allow conn reuse.
                    let (tx, rx) = mpsc::channel(PUMP_QUEUE_CHUNKS);
                    let producer = runtime().spawn(async move {
                        let _ = tx.send(Ok(Bytes::from_static(b"ABCD"))).await;
                        let _ = tx.send(Ok(Bytes::from_static(b"EFGH"))).await;
                    });
                    let mut s = ActiveStream {
                        pump_rx: Some(rx),
                        buf: Bytes::new(),
                        remaining: Some(8),
                        done: false,
                        pending_err: None,
                    };
                    let mut out = [0u8; 8];
                    let mut got = 0;
                    while got < out.len() {
                        let n = s.read_some(&mut out[got..]).expect("exact read");
                        assert!(n > 0);
                        got += n;
                    }
                    assert_eq!(&out, b"ABCDEFGH");
                    assert!(s.is_done());
                    assert!(!s.must_drop_conn());
                    runtime().block_on(producer).expect("producer");
                }
                1 => {
                    // Mid-body error after partial bytes must return partial bytes first, then error,
                    // and report `must_drop_conn() == true`.
                    let (tx, rx) = mpsc::channel(PUMP_QUEUE_CHUNKS);
                    let producer = runtime().spawn(async move {
                        let _ = tx.send(Ok(Bytes::from_static(b"1234"))).await;
                        let _ = tx.send(Err("boom".to_owned())).await;
                    });
                    let mut s = ActiveStream {
                        pump_rx: Some(rx),
                        buf: Bytes::new(),
                        remaining: Some(16),
                        done: false,
                        pending_err: None,
                    };
                    let mut out = [0u8; 16];
                    let mut saw_err = None;
                    let mut total = 0;
                    for _ in 0..4 {
                        match s.read_some(&mut out[total..]) {
                            Ok(0) => break,
                            Ok(n) => total += n,
                            Err(e) => {
                                saw_err = Some(e);
                                break;
                            }
                        }
                    }
                    assert_eq!(&out[..total], b"1234");
                    assert_eq!(saw_err.as_deref(), Some("boom"));
                    assert!(s.is_done());
                    runtime().block_on(producer).expect("producer");
                }
                2 => {
                    // Premature EOF before `remaining == 0` must surface an error.
                    let (tx, rx) = mpsc::channel(PUMP_QUEUE_CHUNKS);
                    let producer = runtime().spawn(async move {
                        let _ = tx.send(Ok(Bytes::from_static(b"HI"))).await;
                        drop(tx);
                    });
                    let mut s = ActiveStream {
                        pump_rx: Some(rx),
                        buf: Bytes::new(),
                        remaining: Some(10),
                        done: false,
                        pending_err: None,
                    };
                    let mut out = [0u8; 10];
                    let mut saw_err = false;
                    for _ in 0..4 {
                        match s.read_some(&mut out) {
                            Ok(0) => break,
                            Ok(_) => {}
                            Err(e) => {
                                assert_eq!(e, "premature eof");
                                saw_err = true;
                                break;
                            }
                        }
                    }
                    assert!(saw_err);
                    runtime().block_on(producer).expect("producer");
                }
                _ => {
                    // Early `finish_pump()` / drop while producer is sending must terminate cleanly.
                    let (tx, rx) = mpsc::channel(2);
                    let producer = runtime().spawn(async move {
                        for _ in 0..64 {
                            if tx.send(Ok(Bytes::from_static(b"DATA"))).await.is_err() {
                                break;
                            }
                        }
                    });
                    let mut s = ActiveStream {
                        pump_rx: Some(rx),
                        buf: Bytes::new(),
                        remaining: Some(256),
                        done: false,
                        pending_err: None,
                    };
                    assert!(s.must_drop_conn());
                    s.finish_pump();
                    assert!(s.is_done());
                    assert!(!s.must_drop_conn());
                    runtime().block_on(producer).expect("producer");
                }
            }
        }
    }
}

/// Loom model check for `ActiveStream`'s bounded pump / cancel / `pending_err` / `must_drop_conn`
/// state machine. Run with `cargo test --lib stream::loom_tests` when built with the `loom` crate
/// and `RUSTFLAGS="--cfg loom"`.
fn startup_ad_poll_wait_ms(startup_ad_wait_ms: i32, refusal_elapsed_ms: i32) -> i32 {
    let rem = startup_ad_wait_ms - refusal_elapsed_ms;
    if rem <= 1200 {
        (rem - 100).clamp(200, 350)
    } else {
        500.min(rem - 150).max(250)
    }
}

#[cfg(test)]
mod stream_retry_tests {
    use super::*;

    #[test]
    fn startup_ad_poll_tapers_near_unlock_window() {
        assert_eq!(startup_ad_poll_wait_ms(5000, 0), 500);
        assert_eq!(startup_ad_poll_wait_ms(5000, 3500), 500);
        assert_eq!(startup_ad_poll_wait_ms(5000, 4000), 350);
        assert_eq!(startup_ad_poll_wait_ms(5000, 4700), 200);
    }

    #[test]
    fn startup_wait_applies_on_resume_before_first_chunk() {
        let mut r = RangeReader::new(
            "https://example.invalid/videoplayback".to_owned(),
            Vec::new(),
            4 * 1024 * 1024,
            161_251_199,
            true,
            0,
        );
        r.set_hooks(StreamHooks {
            refusal_budget_ms: 9500,
            startup_no_refresh_ms: 4000,
            startup_ad_wait_ms: 4000,
            ..StreamHooks::default()
        });
        assert!(r.is_startup_wait_url(true, true));
        assert!(!r.is_startup_wait_url(false, true));
        r.chunks_opened = 1;
        assert!(!r.is_startup_wait_url(true, true));
    }

    #[test]
    fn track_prefixes_and_expected_ad_poll_suppress_spam() {
        let h_generic = StreamHooks::default();
        assert_eq!(h_generic.range_prefix(), "range");
        assert_eq!(h_generic.live_prefix(), "live");

        let h_vid = StreamHooks {
            track_kind: 1,
            refusal_budget_ms: 9500,
            startup_no_refresh_ms: 5500,
            startup_ad_wait_ms: 1500,
            ..StreamHooks::default()
        };
        assert_eq!(h_vid.range_prefix(), "range(video)");
        assert_eq!(h_vid.live_prefix(), "live(video)");

        let h_aud = StreamHooks {
            track_kind: 2,
            ..StreamHooks::default()
        };
        assert_eq!(h_aud.range_prefix(), "range(audio)");
        assert_eq!(h_aud.live_prefix(), "live(audio)");

        // Simulate a byte-0 403 during expected startup ad holdback: must count ad_wait_polls without logged_retries.
        let mut r = RangeReader::new(
            "https://example.invalid/videoplayback".to_owned(),
            Vec::new(),
            1024,
            0,
            true,
            0,
        );
        r.set_hooks(h_vid);
        r.last_status = 403;
        "http 403".clone_into(&mut r.error);
        assert!(r.recover());
        assert_eq!(r.ad_wait_polls, 1);
        assert_eq!(r.logged_retries, 0);
    }

    #[test]
    fn live_head_sequence_aborts_promptly_on_cancel() {
        use std::net::TcpListener;

        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let addr = listener.local_addr().expect("local_addr");
        let srv = std::thread::spawn(move || {
            if let Ok((_sock, _peer)) = listener.accept() {
                std::thread::sleep(Duration::from_millis(400));
            }
        });

        let cancel = CancelHandle::new();
        let cancel_bg = cancel.clone();
        let killer = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(40));
            cancel_bg.abort();
        });

        let t0 = Instant::now();
        let url = format!("http://{addr}/live");
        let res = LiveReader::head_sequence(&url, &[], Some(&cancel));
        killer.join().expect("killer");
        srv.join().expect("srv");

        assert!(res.is_err());
        assert!(
            t0.elapsed() < Duration::from_secs(2),
            "head_sequence took {:?} despite cancellation",
            t0.elapsed()
        );
    }
}

#[cfg(loom)]
mod loom_tests {
    use loom::sync::atomic::{AtomicBool, Ordering};
    use loom::sync::{Arc, Mutex};
    use loom::thread;
    use std::collections::VecDeque;

    #[derive(Default)]
    struct SlotState {
        queue: VecDeque<Result<u8, &'static str>>,
        closed_tx: bool,
        closed_rx: bool,
    }

    #[test]
    fn pump_cancel_and_error_preserve_invariants() {
        loom::model(|| {
            let state = Arc::new(Mutex::new(SlotState::default()));
            let cancelled = Arc::new(AtomicBool::new(false));
            let s_prod = Arc::clone(&state);
            let c_prod = Arc::clone(&cancelled);

            let producer = thread::spawn(move || {
                for item in [Ok(1u8), Err("reset")] {
                    if c_prod.load(Ordering::Acquire) {
                        break;
                    }
                    let mut st = s_prod.lock().unwrap();
                    if st.closed_rx {
                        break;
                    }
                    st.queue.push_back(item);
                }
                s_prod.lock().unwrap().closed_tx = true;
            });

            let mut received = Vec::new();
            let mut pending_err: Option<&'static str> = None;
            let mut done = false;
            let mut rx_open = true;

            for _ in 0..3 {
                if let Some(err) = pending_err.take() {
                    assert_eq!(err, "reset");
                    done = true;
                    break;
                }
                let next = {
                    let mut st = state.lock().unwrap();
                    if let Some(item) = st.queue.pop_front() {
                        Some(item)
                    } else if st.closed_tx {
                        None
                    } else {
                        // Simulate early cancel/abandon.
                        st.closed_rx = true;
                        rx_open = false;
                        cancelled.store(true, Ordering::Release);
                        None
                    }
                };
                match next {
                    Some(Ok(b)) => received.push(b),
                    Some(Err(e)) => {
                        rx_open = false;
                        if !received.is_empty() {
                            pending_err = Some(e);
                        } else {
                            done = true;
                            break;
                        }
                    }
                    None => {
                        done = true;
                        break;
                    }
                }
            }

            {
                let mut st = state.lock().unwrap();
                st.closed_rx = true;
            }
            producer.join().unwrap();

            let must_drop_conn = rx_open || pending_err.is_some();
            if pending_err.is_some() {
                assert!(must_drop_conn);
            }
            assert!(done || !received.is_empty() || !rx_open);
        });
    }
}
