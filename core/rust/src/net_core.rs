//! Shared Tokio runtime, cancellation, Happy Eyeballs DNS cache, HTTP/1.1+2 pool, and HTTP/3 (QUIC) pool.

use std::collections::HashMap;
use std::ffi::{CStr, CString, c_char};
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, SocketAddr};
use std::pin::Pin;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::task::{Context, Poll};
use std::time::{Duration, Instant};

use bytes::{Buf, Bytes};
use http::{HeaderMap, HeaderName, HeaderValue, Method, Request, StatusCode, Uri};
use http_body_util::{BodyExt, Full};
use hyper::body::Incoming;
use hyper_util::rt::{TokioExecutor, TokioIo, TokioTimer};
use rustls::pki_types::ServerName;
use socket2::{Domain, Protocol, Socket, TcpKeepalive, Type};
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::net::TcpStream;
use tokio::runtime::{Builder, Runtime};
use tokio_rustls::TlsConnector;
use tokio_util::sync::CancellationToken;

use crate::http_parse;
use crate::tls;

pub type LogCallback = unsafe extern "C" fn(*const c_char);
pub type ProfUsCallback = unsafe extern "C" fn(*const c_char, i64);
pub type ProfCountCallback = unsafe extern "C" fn(*const c_char, u64);

static LOGGER: OnceLock<LogCallback> = OnceLock::new();
static PROF_US: OnceLock<ProfUsCallback> = OnceLock::new();
static PROF_COUNT: OnceLock<ProfCountCallback> = OnceLock::new();

pub fn set_logger(cb: LogCallback) {
    let _ = LOGGER.set(cb);
}

pub fn set_profiler(us_cb: ProfUsCallback, count_cb: ProfCountCallback) {
    let _ = PROF_US.set(us_cb);
    let _ = PROF_COUNT.set(count_cb);
}

pub fn log_msg(msg: &str) {
    if let Some(cb) = LOGGER.get()
        && let Ok(c) = CString::new(msg)
    {
        // SAFETY: Registered C logger expects a valid NUL-terminated string.
        unsafe { cb(c.as_ptr()) };
    }
}

pub fn prof_us(metric: &'static CStr, us: i64) {
    if let Some(cb) = PROF_US.get() {
        // SAFETY: `metric` is a `'static` NUL-terminated C string literal.
        unsafe { cb(metric.as_ptr(), us) };
    }
}

pub fn prof_count(metric: &'static CStr, delta: u64) {
    if let Some(cb) = PROF_COUNT.get() {
        // SAFETY: `metric` is a `'static` NUL-terminated C string literal.
        unsafe { cb(metric.as_ptr(), delta) };
    }
}

#[inline]
pub fn elapsed_us(t0: Instant) -> i64 {
    i64::try_from(t0.elapsed().as_micros()).unwrap_or(i64::MAX)
}

/// Process-wide lightweight 2-worker Tokio runtime with compact 512 KiB stacks and bounded blocking pool.
pub fn runtime() -> &'static Runtime {
    static RT: OnceLock<Runtime> = OnceLock::new();
    RT.get_or_init(|| {
        Builder::new_multi_thread()
            .worker_threads(2)
            .max_blocking_threads(8)
            .thread_stack_size(512 * 1024)
            .thread_keep_alive(Duration::from_secs(5))
            .thread_name("omega-net")
            .enable_all()
            .build()
            .expect("failed to build omega-net tokio runtime")
    })
}

/// Thread-safe cancellation handle shared between C++ `CancelToken` and Rust async tasks.
#[derive(Clone, Default)]
pub struct CancelHandle {
    aborted: Arc<AtomicBool>,
    token: CancellationToken,
}

impl CancelHandle {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn abort(&self) {
        self.aborted.store(true, Ordering::Release);
        self.token.cancel();
    }

    pub fn is_aborted(&self) -> bool {
        self.aborted.load(Ordering::Acquire)
    }

    pub fn token(&self) -> CancellationToken {
        self.token.clone()
    }
}

pub async fn cancellable<T, F>(cancel: Option<&CancelHandle>, fut: F) -> Result<T, String>
where
    F: std::future::Future<Output = Result<T, String>>,
{
    if let Some(c) = cancel {
        if c.is_aborted() {
            return Err("aborted".to_owned());
        }
        let tok = c.token();
        tokio::select! {
            biased;
            () = tok.cancelled() => Err("aborted".to_owned()),
            res = fut => res,
        }
    } else {
        fut.await
    }
}

// -----------------------------------------------------------------------------
// DNS Cache + Happy Eyeballs
// -----------------------------------------------------------------------------

const DNS_FRESH_TTL: Duration = Duration::from_secs(20 * 60);
const DNS_STALE_TTL: Duration = Duration::from_secs(2 * 60 * 60);
const DNS_MAX_ENTRIES: usize = 64;
const CONNECT_TIMEOUT: Duration = Duration::from_secs(4);
const HAPPY_EYEBALLS_DELAY: Duration = Duration::from_millis(250);
const IO_TIMEOUT: Duration = Duration::from_secs(15);
const MEDIA_HANDSHAKE_TIMEOUT: Duration = Duration::from_secs(5);
const MEDIA_REUSE_HEADER_TIMEOUT: Duration = Duration::from_millis(2500);
const MEDIA_HEADER_TIMEOUT: Duration = Duration::from_secs(5);
const MEDIA_IO_TIMEOUT: Duration = Duration::from_secs(6);
const MEDIA_CONN_IDLE_TTL: Duration = Duration::from_secs(12);

struct DnsEntry {
    key: String,
    addrs: Vec<SocketAddr>,
    ts: Instant,
}

#[derive(Default)]
struct DnsCache {
    entries: Vec<DnsEntry>,
}

impl DnsCache {
    fn lookup(&mut self, key: &str) -> Option<(Vec<SocketAddr>, bool)> {
        let now = Instant::now();
        let idx = self.entries.iter().position(|e| e.key == key)?;
        let age = now.saturating_duration_since(self.entries[idx].ts);
        if age < DNS_FRESH_TTL {
            return Some((self.entries[idx].addrs.clone(), false));
        }
        if age < DNS_STALE_TTL {
            return Some((self.entries[idx].addrs.clone(), true));
        }
        self.entries.remove(idx);
        None
    }

    fn put(&mut self, key: String, addrs: Vec<SocketAddr>) {
        if addrs.is_empty() {
            return;
        }
        let now = Instant::now();
        if let Some(entry) = self.entries.iter_mut().find(|e| e.key == key) {
            entry.addrs = addrs;
            entry.ts = now;
            return;
        }
        if self.entries.len() >= DNS_MAX_ENTRIES {
            self.entries.remove(0);
        }
        self.entries.push(DnsEntry {
            key,
            addrs,
            ts: now,
        });
    }

    fn invalidate(&mut self, key: &str) {
        self.entries.retain(|e| e.key != key);
    }
}

fn dns_cache() -> &'static Mutex<DnsCache> {
    static CACHE: OnceLock<Mutex<DnsCache>> = OnceLock::new();
    CACHE.get_or_init(|| Mutex::new(DnsCache::default()))
}

async fn resolve_raw(host: &str, port: u16) -> Result<Vec<SocketAddr>, String> {
    let t0 = Instant::now();
    let addrs: Vec<SocketAddr> = tokio::net::lookup_host((host, port))
        .await
        .map_err(|e| format!("dns {host}: {e}"))?
        .collect();
    prof_us(c"http.dns", elapsed_us(t0));
    if addrs.is_empty() {
        return Err(format!("dns {host}: no addresses"));
    }
    Ok(addrs)
}

pub async fn resolve_cached(
    host: &str,
    port: u16,
    cancel: Option<&CancelHandle>,
) -> Result<Vec<SocketAddr>, String> {
    if let Ok(ip) = host.parse::<IpAddr>() {
        return Ok(vec![SocketAddr::new(ip, port)]);
    }
    let key = format!("{host}:{port}");
    let hit = dns_cache().lock().ok().and_then(|mut c| c.lookup(&key));
    if let Some((addrs, needs_refresh)) = hit {
        prof_count(c"http.dns_hit", 1);
        if needs_refresh {
            static REFRESHING: AtomicBool = AtomicBool::new(false);
            if !REFRESHING.swap(true, Ordering::AcqRel) {
                let h = host.to_owned();
                let k = key;
                tokio::spawn(async move {
                    if let Ok(fresh) = resolve_raw(&h, port).await
                        && let Ok(mut c) = dns_cache().lock()
                    {
                        c.put(k, fresh);
                    }
                    REFRESHING.store(false, Ordering::Release);
                });
            }
        }
        return Ok(addrs);
    }
    prof_count(c"http.dns_miss", 1);
    let addrs = cancellable(cancel, resolve_raw(host, port)).await?;
    if let Ok(mut c) = dns_cache().lock() {
        c.put(key, addrs.clone());
    }
    Ok(addrs)
}

pub fn invalidate_dns(host: &str, port: u16) {
    let key = format!("{host}:{port}");
    if let Ok(mut c) = dns_cache().lock() {
        c.invalidate(&key);
    }
}

fn promote_addr(host: &str, port: u16, mut addrs: Vec<SocketAddr>, winner: SocketAddr) {
    if let Some(pos) = addrs.iter().position(|&a| a == winner)
        && pos > 0
    {
        addrs.swap(0, pos);
    }
    let key = format!("{host}:{port}");
    if let Ok(mut c) = dns_cache().lock() {
        c.put(key, addrs);
    }
}

async fn connect_single(addr: SocketAddr, large_rcvbuf: bool) -> Result<TcpStream, String> {
    let domain = if addr.is_ipv6() {
        Domain::IPV6
    } else {
        Domain::IPV4
    };
    let sock = Socket::new(domain, Type::STREAM, Some(Protocol::TCP))
        .map_err(|e| format!("socket {addr}: {e}"))?;
    let _ = sock.set_tcp_nodelay(true);
    let ka = TcpKeepalive::new()
        .with_time(Duration::from_secs(15))
        .with_interval(Duration::from_secs(5));
    let _ = sock.set_tcp_keepalive(&ka);
    let _ = sock.set_nonblocking(true);
    if large_rcvbuf {
        let _ = sock.set_recv_buffer_size(2 * 1024 * 1024);
    }
    let _ = sock.connect(&addr.into());
    let std_stream: std::net::TcpStream = sock.into();
    let stream = TcpStream::from_std(std_stream).map_err(|e| format!("tcp {addr}: {e}"))?;
    tokio::time::timeout(CONNECT_TIMEOUT, stream.writable())
        .await
        .map_err(|_| format!("connect {addr}: timed out"))?
        .map_err(|e| format!("connect {addr}: {e}"))?;
    if let Some(err) = stream
        .take_error()
        .map_err(|e| format!("connect {addr}: {e}"))?
    {
        return Err(format!("connect {addr}: {err}"));
    }
    Ok(stream)
}

async fn connect_tcp_addrs(
    addrs: &[SocketAddr],
    large_rcvbuf: bool,
) -> Result<(TcpStream, SocketAddr), String> {
    if addrs.is_empty() {
        return Err("no addresses".to_owned());
    }
    let primary = addrs[0];
    let alt_idx = addrs.iter().position(|a| a.is_ipv6() != primary.is_ipv6());

    let mut last_err = String::new();
    if let Some(ai) = alt_idx {
        let alt = addrs[ai];
        let p_fut = connect_single(primary, large_rcvbuf);
        tokio::pin!(p_fut);
        // Give primary family a 250 ms head-start (RFC 8305 Happy Eyeballs).
        match tokio::time::timeout(HAPPY_EYEBALLS_DELAY, &mut p_fut).await {
            Ok(Ok(s)) => return Ok((s, primary)),
            Ok(Err(_)) => match connect_single(alt, large_rcvbuf).await {
                Ok(s) => return Ok((s, alt)),
                Err(e2) => last_err = e2,
            },
            Err(_) => {
                let a_fut = connect_single(alt, large_rcvbuf);
                tokio::pin!(a_fut);
                let mut p_done = false;
                let mut a_done = false;
                while !p_done || !a_done {
                    tokio::select! {
                        res = &mut p_fut, if !p_done => {
                            p_done = true;
                            match res {
                                Ok(s) => return Ok((s, primary)),
                                Err(e) => last_err = e,
                            }
                        }
                        res = &mut a_fut, if !a_done => {
                            a_done = true;
                            match res {
                                Ok(s) => return Ok((s, alt)),
                                Err(e) => last_err = e,
                            }
                        }
                    }
                }
            }
        }
        for (i, &addr) in addrs.iter().enumerate().skip(1) {
            if i == ai {
                continue;
            }
            match connect_single(addr, large_rcvbuf).await {
                Ok(s) => return Ok((s, addr)),
                Err(e) => last_err = e,
            }
        }
    } else {
        for &addr in addrs {
            match connect_single(addr, large_rcvbuf).await {
                Ok(s) => return Ok((s, addr)),
                Err(e) => last_err = e,
            }
        }
    }
    Err(if last_err.is_empty() {
        "connect failed".to_owned()
    } else {
        last_err
    })
}

pub async fn connect_tcp(
    host: &str,
    port: u16,
    large_rcvbuf: bool,
    cancel: Option<&CancelHandle>,
) -> Result<TcpStream, String> {
    let addrs = resolve_cached(host, port, cancel).await?;
    let t0 = Instant::now();
    match cancellable(cancel, connect_tcp_addrs(&addrs, large_rcvbuf)).await {
        Ok((stream, winner)) => {
            prof_us(c"http.tcp_connect", elapsed_us(t0));
            promote_addr(host, port, addrs, winner);
            Ok(stream)
        }
        Err(err) => {
            if err == "aborted" {
                return Err(err);
            }
            invalidate_dns(host, port);
            let fresh = resolve_cached(host, port, cancel).await?;
            let t1 = Instant::now();
            let (stream, winner) =
                cancellable(cancel, connect_tcp_addrs(&fresh, large_rcvbuf)).await?;
            prof_us(c"http.tcp_connect", elapsed_us(t1));
            promote_addr(host, port, fresh, winner);
            Ok(stream)
        }
    }
}

// -----------------------------------------------------------------------------
// Unified Plain / TLS Stream for hyper
// -----------------------------------------------------------------------------

enum MaybeTls {
    Plain(TcpStream),
    Tls(Box<tokio_rustls::client::TlsStream<TcpStream>>),
}

impl AsyncRead for MaybeTls {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        match self.get_mut() {
            Self::Plain(s) => Pin::new(s).poll_read(cx, buf),
            Self::Tls(s) => Pin::new(s.as_mut()).poll_read(cx, buf),
        }
    }
}

impl AsyncWrite for MaybeTls {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        match self.get_mut() {
            Self::Plain(s) => Pin::new(s).poll_write(cx, buf),
            Self::Tls(s) => Pin::new(s.as_mut()).poll_write(cx, buf),
        }
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        match self.get_mut() {
            Self::Plain(s) => Pin::new(s).poll_flush(cx),
            Self::Tls(s) => Pin::new(s.as_mut()).poll_flush(cx),
        }
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        match self.get_mut() {
            Self::Plain(s) => Pin::new(s).poll_shutdown(cx),
            Self::Tls(s) => Pin::new(s.as_mut()).poll_shutdown(cx),
        }
    }
}

// -----------------------------------------------------------------------------
// Parsed URL Helper
// -----------------------------------------------------------------------------

#[derive(Clone, Debug)]
pub struct ParsedUrl {
    pub tls: bool,
    pub host: String,
    pub port: u16,
    pub path: String,
}

impl ParsedUrl {
    pub fn parse(raw: &str) -> Result<Self, String> {
        let bytes = raw.as_bytes();
        let Some(v) = http_parse::parse_url(bytes) else {
            return Err("bad url".to_owned());
        };
        let host = raw[v.host_off..v.host_off + v.host_len].to_owned();
        let port: u16 = if v.has_explicit_port {
            raw[v.port_off..v.port_off + v.port_len]
                .parse()
                .map_err(|_| "bad port".to_owned())?
        } else if v.tls {
            443
        } else {
            80
        };
        let path = if v.path_needs_leading_slash {
            let mut p = String::with_capacity(1 + v.path_len);
            p.push('/');
            if v.path_len > 0 {
                p.push_str(&raw[v.path_off..v.path_off + v.path_len]);
            }
            p
        } else {
            raw[v.path_off..v.path_off + v.path_len].to_owned()
        };
        Ok(Self {
            tls: v.tls,
            host,
            port,
            path,
        })
    }

    pub fn host_key(&self) -> String {
        format!(
            "{}:{}:{}",
            if self.tls { "s" } else { "p" },
            self.host,
            self.port
        )
    }

    pub fn authority(&self) -> String {
        let default_port = if self.tls { 443 } else { 80 };
        let host_fmt = if self.host.contains(':') {
            format!("[{}]", self.host)
        } else {
            self.host.clone()
        };
        if self.port == default_port {
            host_fmt
        } else {
            format!("{host_fmt}:{}", self.port)
        }
    }

    pub fn to_full_uri(&self) -> Result<Uri, String> {
        let scheme = if self.tls { "https" } else { "http" };
        let s = format!("{scheme}://{}{}", self.authority(), self.path);
        s.parse::<Uri>().map_err(|_| "bad uri".to_owned())
    }

    pub fn to_origin_uri(&self) -> Result<Uri, String> {
        self.path.parse::<Uri>().map_err(|_| "bad path".to_owned())
    }
}

pub fn build_request(
    method: &str,
    url: &ParsedUrl,
    headers: &[(String, String)],
    body: Bytes,
    h2_or_h3: bool,
) -> Result<Request<Full<Bytes>>, String> {
    let m = Method::from_bytes(method.as_bytes()).map_err(|_| "bad method".to_owned())?;
    let uri = if h2_or_h3 {
        url.to_full_uri()?
    } else {
        url.to_origin_uri()?
    };
    let mut builder = Request::builder().method(m).uri(uri);
    let mut has_ua = false;
    let mut has_host = false;
    for (k, v) in headers {
        if k.eq_ignore_ascii_case("user-agent") {
            has_ua = true;
        }
        if k.eq_ignore_ascii_case("host") {
            has_host = true;
            if h2_or_h3 {
                continue;
            }
        }
        if h2_or_h3 && k.eq_ignore_ascii_case("connection") {
            continue;
        }
        if let (Ok(name), Ok(val)) = (
            HeaderName::from_bytes(k.as_bytes()),
            HeaderValue::from_str(v),
        ) {
            builder = builder.header(name, val);
        }
    }
    if !has_ua {
        builder = builder.header(http::header::USER_AGENT, "forgetube");
    }
    if !h2_or_h3 && !has_host {
        builder = builder.header(http::header::HOST, url.authority());
    }
    builder
        .body(Full::new(body))
        .map_err(|e| format!("request build: {e}"))
}

// -----------------------------------------------------------------------------
// Unified Streaming Response Body (H1 / H2 / H3)
// -----------------------------------------------------------------------------

pub enum ResponseBody {
    Hyper {
        incoming: Incoming,
        h2_key: Option<String>,
        timeout: Duration,
    },
    H3 {
        stream: Box<h3::client::RequestStream<h3_quinn::BidiStream<Bytes>, Bytes>>,
        host_key: String,
        timeout: Duration,
    },
}

impl ResponseBody {
    pub async fn next_chunk(
        &mut self,
        cancel: Option<&CancelHandle>,
    ) -> Result<Option<Bytes>, String> {
        cancellable(cancel, async {
            match self {
                Self::Hyper {
                    incoming,
                    h2_key,
                    timeout,
                } => loop {
                    let Ok(frame_res) = tokio::time::timeout(*timeout, incoming.frame()).await
                    else {
                        if let Some(k) = h2_key.as_deref() {
                            remove_h2(k);
                        }
                        return Err("recv timeout".to_owned());
                    };
                    let Some(frame) = frame_res else {
                        return Ok(None);
                    };
                    let frame = match frame {
                        Ok(f) => f,
                        Err(e) => {
                            if let Some(k) = h2_key.as_deref() {
                                remove_h2(k);
                            }
                            return Err(format!("recv error: {e}"));
                        }
                    };
                    if let Ok(data) = frame.into_data()
                        && !data.is_empty()
                    {
                        return Ok(Some(data));
                    }
                },
                Self::H3 {
                    stream,
                    host_key,
                    timeout,
                } => loop {
                    let chunk = match tokio::time::timeout(*timeout, stream.recv_data()).await {
                        Ok(Ok(c)) => c,
                        Ok(Err(e)) => {
                            evict_h3_on_error(host_key);
                            return Err(format!("h3 recv error: {e}"));
                        }
                        Err(_) => {
                            evict_h3_on_error(host_key);
                            return Err("h3 recv timeout".to_owned());
                        }
                    };
                    let Some(mut buf) = chunk else {
                        return Ok(None);
                    };
                    if buf.has_remaining() {
                        return Ok(Some(buf.copy_to_bytes(buf.remaining())));
                    }
                },
            }
        })
        .await
    }
}

pub struct StreamResponse {
    pub status: StatusCode,
    pub headers: HeaderMap,
    pub body: ResponseBody,
}

// -----------------------------------------------------------------------------
// Multiplexed HTTP/2 Connection Pool (for API / non-streaming traffic)
// -----------------------------------------------------------------------------

const H2_IDLE_TTL: Duration = Duration::from_secs(45);
const H2_MAX_CONNS: usize = 8;

struct H2Entry {
    sender: hyper::client::conn::http2::SendRequest<Full<Bytes>>,
    last_used: Instant,
}

#[derive(Default)]
struct HttpPool {
    h2: HashMap<String, H2Entry>,
}

fn http_pool() -> &'static Mutex<HttpPool> {
    static POOL: OnceLock<Mutex<HttpPool>> = OnceLock::new();
    POOL.get_or_init(|| Mutex::new(HttpPool::default()))
}

fn take_h2(key: &str) -> Option<hyper::client::conn::http2::SendRequest<Full<Bytes>>> {
    let mut pool = http_pool().lock().ok()?;
    let now = Instant::now();
    pool.h2.retain(|_, e| {
        !e.sender.is_closed() && now.saturating_duration_since(e.last_used) < H2_IDLE_TTL
    });
    let entry = pool.h2.get_mut(key)?;
    if entry.sender.is_closed() {
        pool.h2.remove(key);
        return None;
    }
    entry.last_used = now;
    Some(entry.sender.clone())
}

fn put_h2(key: String, sender: hyper::client::conn::http2::SendRequest<Full<Bytes>>) {
    if sender.is_closed() {
        return;
    }
    if let Ok(mut pool) = http_pool().lock() {
        let now = Instant::now();
        pool.h2.retain(|_, e| {
            !e.sender.is_closed() && now.saturating_duration_since(e.last_used) < H2_IDLE_TTL
        });
        if !pool.h2.contains_key(&key)
            && pool.h2.len() >= H2_MAX_CONNS
            && let Some(oldest) = pool
                .h2
                .iter()
                .min_by_key(|(_, e)| e.last_used)
                .map(|(k, _)| k.clone())
        {
            pool.h2.remove(&oldest);
        }
        pool.h2.insert(
            key,
            H2Entry {
                sender,
                last_used: now,
            },
        );
    }
}

fn remove_h2(key: &str) {
    if let Ok(mut pool) = http_pool().lock() {
        pool.h2.remove(key);
    }
}

async fn connect_hyper(
    url: &ParsedUrl,
    large_rcvbuf: bool,
    handshake_timeout: Duration,
    cancel: Option<&CancelHandle>,
) -> Result<
    (
        bool,
        Option<hyper::client::conn::http2::SendRequest<Full<Bytes>>>,
        Option<hyper::client::conn::http1::SendRequest<Full<Bytes>>>,
    ),
    String,
> {
    let tcp = connect_tcp(&url.host, url.port, large_rcvbuf, cancel).await?;
    let (io, is_h2) = if url.tls {
        let cfg = tls::client_config_h2()?;
        let server_name = ServerName::try_from(url.host.clone())
            .map_err(|_| format!("tls bad hostname: {}", url.host))?;
        let connector = TlsConnector::from(cfg);
        let t0 = Instant::now();
        let tls_stream = cancellable(cancel, async {
            tokio::time::timeout(handshake_timeout, connector.connect(server_name, tcp))
                .await
                .map_err(|_| format!("tls handshake {}: timed out", url.host))?
                .map_err(|e| format!("tls handshake {}: {e}", url.host))
        })
        .await?;
        prof_us(c"http.tls_handshake", elapsed_us(t0));
        let (_, conn) = tls_stream.get_ref();
        let h2 = conn.alpn_protocol() == Some(b"h2");
        if let Some(suite) = conn.negotiated_cipher_suite() {
            tls::record_status(
                &url.host,
                tls::format_cipher(suite, if h2 { "H2" } else { "H1" }),
            );
        }
        (MaybeTls::Tls(Box::new(tls_stream)), h2)
    } else {
        (MaybeTls::Plain(tcp), false)
    };

    if is_h2 {
        let mut builder = hyper::client::conn::http2::Builder::new(TokioExecutor::new());
        builder.timer(TokioTimer::new());
        if large_rcvbuf || url.host.ends_with(".googlevideo.com") {
            builder.keep_alive_interval(Some(Duration::from_secs(8)));
            builder.keep_alive_timeout(Duration::from_secs(3));
            builder.keep_alive_while_idle(true);
            if large_rcvbuf {
                builder.initial_stream_window_size(1024 * 1024);
                builder.initial_connection_window_size(2 * 1024 * 1024);
            } else {
                builder.initial_stream_window_size(256 * 1024);
                builder.initial_connection_window_size(512 * 1024);
            }
        } else {
            builder.adaptive_window(true);
            builder.keep_alive_interval(Some(Duration::from_secs(10)));
            builder.keep_alive_timeout(Duration::from_secs(5));
            builder.keep_alive_while_idle(true);
        }
        let (sender, conn) = cancellable(cancel, async {
            tokio::time::timeout(
                handshake_timeout,
                builder.handshake::<_, Full<Bytes>>(TokioIo::new(io)),
            )
            .await
            .map_err(|_| "h2 handshake timeout".to_owned())?
            .map_err(|e| format!("h2 handshake: {e}"))
        })
        .await?;
        tokio::spawn(async move {
            let _ = conn.await;
        });
        Ok((true, Some(sender), None))
    } else {
        let (sender, conn) = cancellable(cancel, async {
            tokio::time::timeout(
                handshake_timeout,
                hyper::client::conn::http1::handshake::<_, Full<Bytes>>(TokioIo::new(io)),
            )
            .await
            .map_err(|_| "h1 handshake timeout".to_owned())?
            .map_err(|e| format!("h1 handshake: {e}"))
        })
        .await?;
        tokio::spawn(async move {
            let _ = conn.await;
        });
        Ok((false, None, Some(sender)))
    }
}

enum MediaSender {
    H2(hyper::client::conn::http2::SendRequest<Full<Bytes>>),
    H1(hyper::client::conn::http1::SendRequest<Full<Bytes>>),
}

/// Dedicated per-reader connection owned by a single `RangeReader` or `LiveReader`.
/// Keeps media streaming isolated from API traffic and other tracks so abandoning
/// a mid-body stream on seek never poisons a shared HTTP/2 connection.
pub struct MediaConn {
    host_key: String,
    sender: MediaSender,
    last_activity: Instant,
}

impl MediaConn {
    pub fn touch(&mut self) {
        self.last_activity = Instant::now();
    }

    fn is_closed(&self) -> bool {
        match &self.sender {
            MediaSender::H2(s) => s.is_closed(),
            MediaSender::H1(s) => s.is_closed(),
        }
    }

    fn is_h2(&self) -> bool {
        matches!(self.sender, MediaSender::H2(_))
    }

    async fn send_on(
        &mut self,
        url: &ParsedUrl,
        headers: &[(String, String)],
        timeout: Duration,
        cancel: Option<&CancelHandle>,
    ) -> Result<StreamResponse, String> {
        let req = build_request("GET", url, headers, Bytes::new(), self.is_h2())?;
        let resp = cancellable(cancel, async {
            tokio::time::timeout(timeout, async {
                match &mut self.sender {
                    MediaSender::H2(s) => {
                        s.ready().await.map_err(|_| "h2 closed".to_owned())?;
                        s.send_request(req)
                            .await
                            .map_err(|e| format!("h2 send: {e}"))
                    }
                    MediaSender::H1(s) => {
                        s.ready().await.map_err(|_| "h1 closed".to_owned())?;
                        s.send_request(req)
                            .await
                            .map_err(|e| format!("h1 send: {e}"))
                    }
                }
            })
            .await
            .map_err(|_| "media response timeout".to_owned())?
        })
        .await?;
        let (parts, incoming) = resp.into_parts();
        Ok(StreamResponse {
            status: parts.status,
            headers: parts.headers,
            body: ResponseBody::Hyper {
                incoming,
                h2_key: None,
                timeout: MEDIA_IO_TIMEOUT,
            },
        })
    }

    pub async fn send_get(
        slot: &mut Option<Self>,
        url: &ParsedUrl,
        headers: &[(String, String)],
        large_rcvbuf: bool,
        cancel: Option<&CancelHandle>,
    ) -> Result<StreamResponse, String> {
        let host_key = url.host_key();
        let reusable = slot.as_ref().is_some_and(|c| {
            c.host_key == host_key
                && c.last_activity.elapsed() < MEDIA_CONN_IDLE_TTL
                && !c.is_closed()
        });
        if reusable {
            if let Some(conn) = slot.as_mut() {
                match conn
                    .send_on(url, headers, MEDIA_REUSE_HEADER_TIMEOUT, cancel)
                    .await
                {
                    Ok(resp) => {
                        conn.touch();
                        return Ok(resp);
                    }
                    Err(e) if e == "aborted" => {
                        *slot = None;
                        return Err(e);
                    }
                    Err(_) => {
                        *slot = None;
                    }
                }
            }
        } else {
            *slot = None;
        }

        let (is_h2, h2_opt, h1_opt) =
            connect_hyper(url, large_rcvbuf, MEDIA_HANDSHAKE_TIMEOUT, cancel).await?;
        let sender = if is_h2 {
            MediaSender::H2(h2_opt.ok_or_else(|| "missing h2 sender".to_owned())?)
        } else {
            MediaSender::H1(h1_opt.ok_or_else(|| "missing h1 sender".to_owned())?)
        };
        let mut conn = Self {
            host_key,
            sender,
            last_activity: Instant::now(),
        };
        let resp = conn
            .send_on(url, headers, MEDIA_HEADER_TIMEOUT, cancel)
            .await?;
        conn.touch();
        *slot = Some(conn);
        Ok(resp)
    }
}

fn media_pool_key(url: &ParsedUrl, large_rcvbuf: bool) -> String {
    if !large_rcvbuf && url.host.ends_with(".googlevideo.com") {
        format!("audio:{}", url.host_key())
    } else {
        url.host_key()
    }
}

/// Sends an HTTP/2 or HTTP/1.1 request using the shared pool (retrying once on stale pooled socket).
pub async fn send_h1_h2(
    method: &str,
    url: &ParsedUrl,
    headers: &[(String, String)],
    body: Bytes,
    large_rcvbuf: bool,
    cancel: Option<&CancelHandle>,
) -> Result<StreamResponse, String> {
    send_h1_h2_with_timeout(method, url, headers, body, large_rcvbuf, IO_TIMEOUT, cancel).await
}

#[allow(clippy::too_many_lines)]
async fn send_h1_h2_with_timeout(
    method: &str,
    url: &ParsedUrl,
    headers: &[(String, String)],
    body: Bytes,
    large_rcvbuf: bool,
    timeout: Duration,
    cancel: Option<&CancelHandle>,
) -> Result<StreamResponse, String> {
    let key = media_pool_key(url, large_rcvbuf);

    // Fast path: reuse multiplexed HTTP/2 connection if open.
    if let Some(mut sender) = take_h2(&key) {
        let req = build_request(method, url, headers, body.clone(), true)?;
        let res = cancellable(cancel, async {
            tokio::time::timeout(timeout, async {
                sender.ready().await.map_err(|_| "h2 closed".to_owned())?;
                sender
                    .send_request(req)
                    .await
                    .map_err(|e| format!("h2 send: {e}"))
            })
            .await
            .map_err(|_| "h2 response timeout".to_owned())?
        })
        .await;
        match res {
            Ok(resp) => {
                let (parts, incoming) = resp.into_parts();
                return Ok(StreamResponse {
                    status: parts.status,
                    headers: parts.headers,
                    body: ResponseBody::Hyper {
                        incoming,
                        h2_key: Some(key),
                        timeout,
                    },
                });
            }
            Err(e) if e == "aborted" => return Err(e),
            Err(_) => {
                remove_h2(&key);
            }
        }
    }

    // Fresh TCP (+ TLS) connection.
    let (is_h2, h2_opt, h1_opt) = connect_hyper(url, large_rcvbuf, IO_TIMEOUT, cancel).await?;
    if is_h2 {
        let mut sender = h2_opt.ok_or_else(|| "missing h2 sender".to_owned())?;
        put_h2(key.clone(), sender.clone());
        let req = build_request(method, url, headers, body, true)?;
        let resp = cancellable(cancel, async {
            tokio::time::timeout(timeout, async {
                sender.ready().await.map_err(|e| format!("h2 ready: {e}"))?;
                sender
                    .send_request(req)
                    .await
                    .map_err(|e| format!("h2 send: {e}"))
            })
            .await
            .map_err(|_| "h2 response timeout".to_owned())?
        })
        .await;
        match resp {
            Ok(r) => {
                let (parts, incoming) = r.into_parts();
                Ok(StreamResponse {
                    status: parts.status,
                    headers: parts.headers,
                    body: ResponseBody::Hyper {
                        incoming,
                        h2_key: Some(key),
                        timeout,
                    },
                })
            }
            Err(e) => {
                remove_h2(&key);
                Err(e)
            }
        }
    } else {
        let mut sender = h1_opt.ok_or_else(|| "missing h1 sender".to_owned())?;
        let req = build_request(method, url, headers, body, false)?;
        let resp = cancellable(cancel, async {
            tokio::time::timeout(timeout, async {
                sender.ready().await.map_err(|e| format!("h1 ready: {e}"))?;
                sender
                    .send_request(req)
                    .await
                    .map_err(|e| format!("h1 send: {e}"))
            })
            .await
            .map_err(|_| "h1 response timeout".to_owned())?
        })
        .await?;
        let (parts, incoming) = resp.into_parts();
        Ok(StreamResponse {
            status: parts.status,
            headers: parts.headers,
            body: ResponseBody::Hyper {
                incoming,
                h2_key: None,
                timeout,
            },
        })
    }
}

// -----------------------------------------------------------------------------
// HTTP/3 (QUIC) Pool for *.googlevideo.com (with automatic H2 fallback)
// -----------------------------------------------------------------------------

const H3_CONNECT_TIMEOUT: Duration = Duration::from_millis(1500);
const H3_HEADER_TIMEOUT: Duration = Duration::from_secs(4);
const H3_BLOCK_COOLDOWN: Duration = Duration::from_secs(5 * 60);
const H3_ERROR_WINDOW: Duration = Duration::from_secs(60);
const H3_IDLE_TTL: Duration = Duration::from_secs(20);
const H3_MAX_CONNS: usize = 4;

struct H3Entry {
    sender: h3::client::SendRequest<h3_quinn::OpenStreams, Bytes>,
    last_used: Instant,
}

#[derive(Default)]
struct H3State {
    v4_endpoint: Option<quinn::Endpoint>,
    v6_endpoint: Option<quinn::Endpoint>,
    blocked_until: Option<Instant>,
    error_window_start: Option<Instant>,
    stream_errors: u32,
    conns: HashMap<String, H3Entry>,
}

fn h3_state() -> &'static Mutex<H3State> {
    static STATE: OnceLock<Mutex<H3State>> = OnceLock::new();
    STATE.get_or_init(|| Mutex::new(H3State::default()))
}

pub fn should_try_h3(url: &ParsedUrl) -> bool {
    if !url.tls || !url.host.ends_with(".googlevideo.com") {
        return false;
    }
    h3_state()
        .lock()
        .is_ok_and(|s| s.blocked_until.is_none_or(|t| Instant::now() >= t))
}

fn mark_h3_blocked() {
    if let Ok(mut s) = h3_state().lock() {
        s.blocked_until = Some(Instant::now() + H3_BLOCK_COOLDOWN);
        s.stream_errors = 0;
        s.error_window_start = None;
        s.conns.clear();
    }
}

fn evict_h3_on_error(key: &str) {
    let mut tripped = false;
    if let Ok(mut s) = h3_state().lock() {
        s.conns.remove(key);
        let now = Instant::now();
        let reset = s
            .error_window_start
            .is_none_or(|t| now.saturating_duration_since(t) > H3_ERROR_WINDOW);
        if reset {
            s.error_window_start = Some(now);
            s.stream_errors = 1;
        } else {
            s.stream_errors = s.stream_errors.saturating_add(1);
            if s.stream_errors >= 2 {
                s.blocked_until = Some(now + H3_BLOCK_COOLDOWN);
                s.stream_errors = 0;
                s.error_window_start = None;
                s.conns.clear();
                tripped = true;
            }
        }
    }
    if tripped {
        log_msg("net: repeated h3 stream errors, falling back to HTTP/2 for 5 min");
    }
}

fn make_quinn_client_config() -> Result<quinn::ClientConfig, String> {
    let tls_cfg = tls::client_config_h3()?;
    let quic_crypto = quinn::crypto::rustls::QuicClientConfig::try_from(tls_cfg)
        .map_err(|e| format!("h3 tls config: {e}"))?;
    let mut cfg = quinn::ClientConfig::new(Arc::new(quic_crypto));
    let mut transport = quinn::TransportConfig::default();
    if let Ok(idle) = Duration::from_secs(20).try_into() {
        transport.max_idle_timeout(Some(idle));
    }
    transport.keep_alive_interval(Some(Duration::from_secs(8)));
    // Connection window = 4x stream window so a paused 4K video stream never starves audio.
    transport.receive_window((8u32 * 1024 * 1024).into());
    transport.stream_receive_window((2u32 * 1024 * 1024).into());
    cfg.transport_config(Arc::new(transport));
    Ok(cfg)
}

fn get_quinn_endpoint(is_ipv6: bool) -> Result<quinn::Endpoint, String> {
    let mut guard = h3_state()
        .lock()
        .map_err(|_| "h3 state poisoned".to_owned())?;
    let slot = if is_ipv6 {
        &mut guard.v6_endpoint
    } else {
        &mut guard.v4_endpoint
    };
    if let Some(ep) = slot {
        return Ok(ep.clone());
    }
    let bind_addr = if is_ipv6 {
        SocketAddr::new(IpAddr::V6(Ipv6Addr::UNSPECIFIED), 0)
    } else {
        SocketAddr::new(IpAddr::V4(Ipv4Addr::UNSPECIFIED), 0)
    };
    let mut ep =
        quinn::Endpoint::client(bind_addr).map_err(|e| format!("h3 endpoint bind: {e}"))?;
    ep.set_default_client_config(make_quinn_client_config()?);
    *slot = Some(ep.clone());
    Ok(ep)
}

async fn send_h3_on(
    sender: &mut h3::client::SendRequest<h3_quinn::OpenStreams, Bytes>,
    host_key: &str,
    url: &ParsedUrl,
    headers: &[(String, String)],
    cancel: Option<&CancelHandle>,
) -> Result<StreamResponse, String> {
    let uri = url.to_full_uri()?;
    let mut builder = Request::builder().method(Method::GET).uri(uri);
    let mut has_ua = false;
    for (k, v) in headers {
        if k.eq_ignore_ascii_case("user-agent") {
            has_ua = true;
        }
        if k.eq_ignore_ascii_case("host") || k.eq_ignore_ascii_case("connection") {
            continue;
        }
        if let (Ok(name), Ok(val)) = (
            HeaderName::from_bytes(k.as_bytes()),
            HeaderValue::from_str(v),
        ) {
            builder = builder.header(name, val);
        }
    }
    if !has_ua {
        builder = builder.header(http::header::USER_AGENT, "forgetube");
    }
    let req = builder.body(()).map_err(|e| format!("h3 req: {e}"))?;

    cancellable(cancel, async {
        tokio::time::timeout(H3_HEADER_TIMEOUT, async {
            let mut stream = sender
                .send_request(req)
                .await
                .map_err(|e| format!("h3 send: {e}"))?;
            stream
                .finish()
                .await
                .map_err(|e| format!("h3 finish: {e}"))?;
            let resp = stream
                .recv_response()
                .await
                .map_err(|e| format!("h3 resp: {e}"))?;
            Ok(StreamResponse {
                status: resp.status(),
                headers: resp.headers().clone(),
                body: ResponseBody::H3 {
                    stream: Box::new(stream),
                    host_key: host_key.to_owned(),
                    timeout: MEDIA_IO_TIMEOUT,
                },
            })
        })
        .await
        .map_err(|_| "h3 header timeout".to_owned())?
    })
    .await
}

/// Attempts an HTTP/3 GET on `*.googlevideo.com`. Returns `Err` to let caller fall back to HTTP/2.
pub async fn try_send_h3_get(
    url: &ParsedUrl,
    headers: &[(String, String)],
    large_rcvbuf: bool,
    cancel: Option<&CancelHandle>,
) -> Result<StreamResponse, String> {
    let key = media_pool_key(url, large_rcvbuf);

    // Fast path: reuse multiplexed H3 connection.
    let cached = h3_state().lock().ok().and_then(|mut s| {
        let now = Instant::now();
        s.conns
            .retain(|_, e| now.saturating_duration_since(e.last_used) < H3_IDLE_TTL);
        s.conns.get_mut(&key).map(|e| {
            e.last_used = now;
            e.sender.clone()
        })
    });
    if let Some(mut sender) = cached {
        match send_h3_on(&mut sender, &key, url, headers, cancel).await {
            Ok(resp) => return Ok(resp),
            Err(e) if e == "aborted" => return Err(e),
            Err(_) => {
                evict_h3_on_error(&key);
                // Fall straight back to HTTP/2 on a stale/broken pooled H3 connection instead of
                // blocking another QUIC handshake on the same media read.
                return Err("pooled h3 failed".to_owned());
            }
        }
    }

    let addrs = resolve_cached(&url.host, url.port, cancel).await?;
    let addr = addrs[0];
    let ep = get_quinn_endpoint(addr.is_ipv6())?;
    let connecting = ep
        .connect(addr, &url.host)
        .map_err(|e| format!("h3 connect: {e}"))?;

    let t0 = Instant::now();
    let conn = match cancellable(cancel, async {
        tokio::time::timeout(H3_CONNECT_TIMEOUT, connecting)
            .await
            .map_err(|_| "h3 handshake timed out".to_owned())?
            .map_err(|e| format!("h3 handshake: {e}"))
    })
    .await
    {
        Ok(c) => c,
        Err(e) => {
            if e != "aborted" {
                mark_h3_blocked();
            }
            return Err(e);
        }
    };
    prof_us(c"http.tls_handshake", elapsed_us(t0));
    tls::record_h3_status(&url.host);

    let quinn_conn = h3_quinn::Connection::new(conn);
    let (mut driver, mut sender) = cancellable(cancel, async {
        tokio::time::timeout(H3_CONNECT_TIMEOUT, h3::client::new(quinn_conn))
            .await
            .map_err(|_| "h3 init timeout".to_owned())?
            .map_err(|e| format!("h3 init: {e}"))
    })
    .await?;
    tokio::spawn(async move {
        let _ = std::future::poll_fn(|cx| driver.poll_close(cx)).await;
    });

    if let Ok(mut s) = h3_state().lock() {
        let now = Instant::now();
        s.conns
            .retain(|_, e| now.saturating_duration_since(e.last_used) < H3_IDLE_TTL);
        if !s.conns.contains_key(&key)
            && s.conns.len() >= H3_MAX_CONNS
            && let Some(oldest) = s
                .conns
                .iter()
                .min_by_key(|(_, e)| e.last_used)
                .map(|(k, _)| k.clone())
        {
            s.conns.remove(&oldest);
        }
        s.conns.insert(
            key.clone(),
            H3Entry {
                sender: sender.clone(),
                last_used: now,
            },
        );
    }
    match send_h3_on(&mut sender, &key, url, headers, cancel).await {
        Ok(resp) => Ok(resp),
        Err(e) => {
            if e != "aborted" {
                evict_h3_on_error(&key);
            }
            Err(e)
        }
    }
}

/// Sends a media GET using HTTP/3 (QUIC) on `*.googlevideo.com` with transparent HTTP/2 fallback.
pub async fn send_media_get(
    url: &ParsedUrl,
    headers: &[(String, String)],
    large_rcvbuf: bool,
    prefer_h3: bool,
    cancel: Option<&CancelHandle>,
) -> Result<StreamResponse, String> {
    if prefer_h3 && should_try_h3(url) {
        match try_send_h3_get(url, headers, large_rcvbuf, cancel).await {
            Ok(resp) => return Ok(resp),
            Err(e) if e == "aborted" => return Err(e),
            Err(_) => {}
        }
    }
    send_h1_h2_with_timeout(
        "GET",
        url,
        headers,
        Bytes::new(),
        large_rcvbuf,
        MEDIA_IO_TIMEOUT,
        cancel,
    )
    .await
}
