use std::borrow::Cow;
use std::ffi::CStr;
use std::fmt;
use std::future::Future;
use std::sync::{Arc, Condvar, Mutex, OnceLock};
use std::time::{Duration, Instant};

use serde::de::{DeserializeSeed, Deserializer, IgnoredAny, MapAccess, SeqAccess, Visitor};
use serde_json::{Map, Number, Value};
use tokio::sync::Notify;

use crate::fetch::{FetchResponse, fetch_async, fetch_blocking};
use crate::net_core::{CancelHandle, log_msg, prof_count, prof_us, runtime};
use crate::remote_config::{self, ClientConfig};

pub mod comments;
pub mod details;
pub mod feeds;
pub mod ffi;
pub mod player;

pub const WATCH_NEXT_TTL: Duration = Duration::from_secs(60);
const WATCH_NEXT_MAX_ENTRIES: usize = 6;
pub const MAX_BODY_BYTES: usize = 32 * 1024 * 1024;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum VideoCodec {
    #[default]
    Unknown = 0,
    H264 = 1,
    VP9 = 2,
    AV1 = 3,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum HdrMode {
    #[default]
    None = 0,
    Hdr10 = 1,
    Hlg = 2,
}

#[derive(Clone, Debug, Default)]
#[allow(clippy::struct_excessive_bools)]
pub struct Format {
    pub itag: i32,
    pub url: String,
    pub mime: String,
    pub codecs: String,
    pub width: i32,
    pub height: i32,
    pub fps: i32,
    pub bitrate: i64,
    pub content_length: i64,
    pub audio_sample_rate: i32,
    pub audio_channels: i32,
    pub audio_track_id: String,
    pub audio_track_name: String,
    pub audio_default: bool,
    pub audio_original: bool,
    pub audio_auto_dubbed: bool,
    pub audio_descriptive: bool,
    pub codec: VideoCodec,
    pub hdr_mode: HdrMode,
}

impl Format {
    #[must_use]
    pub fn is_video(&self) -> bool {
        self.mime.starts_with("video/")
    }

    #[must_use]
    pub fn is_audio(&self) -> bool {
        self.mime.starts_with("audio/")
    }
}

#[derive(Clone, Debug, Default)]
pub struct FeedItem {
    pub video_id: String,
    pub title: String,
    pub channel: String,
    pub channel_avatar: String,
    pub duration: String,
    pub views: String,
    pub published: String,
    pub thumbnail: String,
    pub playlist_id: String,
    pub kind: String,
    pub is_live: bool,
    pub watched_percent: i32,
}

impl FeedItem {
    #[must_use]
    pub fn new_video() -> Self {
        Self {
            kind: "video".to_owned(),
            ..Self::default()
        }
    }
}

#[derive(Clone, Debug, Default)]
pub struct Shelf {
    pub title: String,
    pub items: Vec<FeedItem>,
    pub continuation: String,
}

#[derive(Clone, Debug, Default)]
pub struct Feed {
    pub items: Vec<FeedItem>,
    pub highlights: Vec<FeedItem>,
    pub shelves: Vec<Shelf>,
    pub continuation: String,
}

#[derive(Clone, Debug, Default)]
pub struct CaptionTrack {
    pub url: String,
    pub lang: String,
    pub name: String,
    pub automatic: bool,
    pub translatable: bool,
}

#[derive(Clone, Debug, Default)]
pub struct CaptionCue {
    pub start_ms: i64,
    pub end_ms: i64,
    pub text: String,
}

#[derive(Clone, Debug, Default)]
#[allow(clippy::struct_excessive_bools)]
pub struct VideoInfo {
    pub id: String,
    pub title: String,
    pub author: String,
    pub description: String,
    pub views: String,
    pub channel_id: String,
    pub length_s: i64,
    pub is_live: bool,
    pub has_audio_loudness: bool,
    pub audio_loudness_db: f64,
    pub user_agent: String,
    pub client: String,
    pub client_id: String,
    pub client_version: String,
    pub used_auth: bool,
    pub deciphered: bool,
    pub ad_wait_ms: i32,
    pub tracking_playback: String,
    pub tracking_watchtime: String,
    pub storyboard_spec: String,
    pub formats: Vec<Format>,
    pub captions: Vec<CaptionTrack>,
    pub translations: Vec<(String, String)>,
}

#[derive(Clone, Debug, Default)]
pub struct Chapter {
    pub start_ms: i64,
    pub title: String,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ChannelBadge {
    pub id: String,
    pub name: String,
    pub avatar: String,
    pub subscribers: String,
}

#[derive(Clone, Debug)]
pub struct VideoDetails {
    pub channel_id: String,
    pub channel: String,
    pub channel_avatar: String,
    pub subscribers: String,
    pub date: String,
    pub like_count: String,
    pub subscribed: i32,
    pub chapters: Vec<Chapter>,
    pub channels: Vec<ChannelBadge>,
}

impl Default for VideoDetails {
    fn default() -> Self {
        Self {
            channel_id: String::new(),
            channel: String::new(),
            channel_avatar: String::new(),
            subscribers: String::new(),
            date: String::new(),
            like_count: String::new(),
            subscribed: -1,
            chapters: Vec::new(),
            channels: Vec::new(),
        }
    }
}

#[derive(Clone, Debug, Default)]
pub struct ChannelInfo {
    pub title: String,
    pub avatar: String,
    pub subscribers: String,
    pub banner: String,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ChannelAbout {
    pub name: String,
    pub description: String,
    pub joined_date: String,
    pub view_count: String,
    pub subscribers: String,
}

#[derive(Clone, Debug, Default)]
#[allow(clippy::struct_excessive_bools)]
pub struct Comment {
    pub id: String,
    pub author: String,
    pub avatar: String,
    pub text: String,
    pub published: String,
    pub likes: String,
    pub replies: String,
    pub pinned: bool,
    pub creator: bool,
    pub reply_token: String,
    pub liked: bool,
    pub disliked: bool,
}

#[derive(Clone, Debug, Default)]
pub struct CommentPage {
    pub items: Vec<Comment>,
    pub continuation: String,
    pub count: String,
    pub sort_top: String,
    pub sort_newest: String,
    pub create_params: String,
    pub disabled: bool,
}

#[derive(Clone, Debug, Default)]
pub struct AccountInfo {
    pub name: String,
    pub handle: String,
    pub photo: String,
}

#[derive(Clone, Debug, Default)]
pub struct Refusal {
    pub status: String,
    pub reason: String,
}

pub(crate) struct ProfScope {
    metric: &'static CStr,
    started: Instant,
}

impl ProfScope {
    #[inline]
    pub(crate) fn new(metric: &'static CStr) -> Self {
        Self {
            metric,
            started: Instant::now(),
        }
    }
}

impl Drop for ProfScope {
    fn drop(&mut self) {
        let us = i64::try_from(self.started.elapsed().as_micros()).unwrap_or(i64::MAX);
        prof_us(self.metric, us);
    }
}

#[derive(Default)]
pub(crate) struct YtClientInner {
    pub capture_response: bool,
    pub quiet: bool,
    pub last_response: String,
    pub refusal: Refusal,
    pub skipped_clients: Vec<String>,
    pub cached_comments_video_id: String,
    pub cached_comments_token: String,
    pub cached_comments_at: Option<Instant>,
    pub cached_about_channel_id: String,
    pub cached_about_token: String,
    pub cached_about_title: String,
    pub cached_about_desc: String,
    pub cached_about_at: Option<Instant>,
}

pub struct YtClient {
    pub(crate) inner: Mutex<YtClientInner>,
}

impl Default for YtClient {
    fn default() -> Self {
        Self::new()
    }
}

impl YtClient {
    #[must_use]
    pub fn new() -> Self {
        Self {
            inner: Mutex::new(YtClientInner::default()),
        }
    }

    pub fn skip_client(&self, name: &str) {
        let mut g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.skipped_clients.push(name.to_owned());
    }

    pub fn set_skipped_clients(&self, names: Vec<String>) {
        let mut g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.skipped_clients = names;
    }

    #[must_use]
    pub fn skipped_clients(&self) -> Vec<String> {
        let g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.skipped_clients.clone()
    }

    pub fn set_capture_response(&self, v: bool) {
        let mut g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.capture_response = v;
    }

    pub fn set_quiet(&self, v: bool) {
        let mut g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.quiet = v;
    }

    #[must_use]
    pub fn is_quiet(&self) -> bool {
        let g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.quiet
    }

    #[must_use]
    pub fn last_response(&self) -> String {
        let g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.last_response.clone()
    }

    #[must_use]
    pub fn refusal(&self) -> Refusal {
        let g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.refusal.clone()
    }

    pub(crate) fn set_refusal(&self, status: impl Into<String>, reason: impl Into<String>) {
        let mut g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.refusal = Refusal {
            status: status.into(),
            reason: reason.into(),
        };
    }

    pub(crate) fn clear_refusal(&self) {
        self.set_refusal("", "");
    }

    pub(crate) fn record_response(&self, body: &[u8]) {
        let mut g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if g.capture_response {
            g.last_response = String::from_utf8_lossy(body).into_owned();
        }
    }

    pub(crate) fn cached_comments_token(&self, video_id: &str) -> Option<String> {
        let g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if g.cached_comments_video_id == video_id
            && !g.cached_comments_token.is_empty()
            && let Some(at) = g.cached_comments_at
            && at.elapsed() < Duration::from_secs(600)
        {
            return Some(g.cached_comments_token.clone());
        }
        None
    }

    pub(crate) fn store_comments_token(&self, video_id: &str, token: &str) {
        let mut g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        video_id.clone_into(&mut g.cached_comments_video_id);
        token.clone_into(&mut g.cached_comments_token);
        g.cached_comments_at = Some(Instant::now());
    }

    pub(crate) fn cached_about_hint(&self, channel_id: &str) -> (String, String, String) {
        let g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if g.cached_about_channel_id == channel_id
            && let Some(at) = g.cached_about_at
            && at.elapsed() < Duration::from_secs(600)
        {
            return (
                g.cached_about_token.clone(),
                g.cached_about_title.clone(),
                g.cached_about_desc.clone(),
            );
        }
        (String::new(), String::new(), String::new())
    }

    pub(crate) fn store_about_hint(&self, channel_id: &str, token: &str, title: &str, desc: &str) {
        let mut g = self
            .inner
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        channel_id.clone_into(&mut g.cached_about_channel_id);
        token.clone_into(&mut g.cached_about_token);
        title.clone_into(&mut g.cached_about_title);
        desc.clone_into(&mut g.cached_about_desc);
        g.cached_about_at = Some(Instant::now());
    }

    pub fn warm_visitor(&self, cancel: Option<&CancelHandle>) -> Result<(), String> {
        ensure_visitor(cancel).map(|_| ())
    }
}

pub(crate) struct ClientDef {
    pub name: String,
    pub user_agent: String,
    pub version: String,
    pub name_id: String,
    pub visitor: String,
    pub context: Map<String, Value>,
}

pub(crate) fn client_def_from(
    c: &ClientConfig,
    visitor: &str,
    version_override: &str,
) -> ClientDef {
    ClientDef {
        name: c.client_name.clone(),
        user_agent: c.user_agent.clone(),
        version: if version_override.is_empty() {
            c.client_version.clone()
        } else {
            version_override.to_owned()
        },
        name_id: c.client_name_id.to_string(),
        visitor: visitor.to_owned(),
        context: c.context.clone(),
    }
}

pub(crate) fn client_def(role: &str, visitor: &str, version_override: &str) -> ClientDef {
    client_def_from(&remote_config::client(role), visitor, version_override)
}

pub(crate) fn make_context_body(d: &ClientDef) -> Map<String, Value> {
    let mut client: Map<String, Value> = d.context.clone();
    client.insert("clientName".to_owned(), Value::String(d.name.clone()));
    client.insert("clientVersion".to_owned(), Value::String(d.version.clone()));
    client.insert("hl".to_owned(), Value::String(remote_config::language()));
    client.insert("gl".to_owned(), Value::String(remote_config::region()));
    if !d.visitor.is_empty() {
        client.insert("visitorData".to_owned(), Value::String(d.visitor.clone()));
    }
    let mut ctx = Map::new();
    ctx.insert("client".to_owned(), Value::Object(client));
    let mut body = Map::new();
    body.insert("context".to_owned(), Value::Object(ctx));
    body
}

pub(crate) fn dump_body(d: &ClientDef, fields: &[(&str, &str)]) -> Vec<u8> {
    let mut body = make_context_body(d);
    for &(k, v) in fields {
        body.insert(k.to_owned(), Value::String(v.to_owned()));
    }
    serde_json::to_vec(&Value::Object(body)).unwrap_or_else(|_| b"{}".to_vec())
}

pub(crate) fn client_headers(d: &ClientDef, visitor: &str) -> Vec<(String, String)> {
    let mut h = vec![
        ("Content-Type".to_owned(), "application/json".to_owned()),
        ("User-Agent".to_owned(), d.user_agent.clone()),
        ("X-YouTube-Client-Name".to_owned(), d.name_id.clone()),
        ("X-YouTube-Client-Version".to_owned(), d.version.clone()),
        ("Origin".to_owned(), "https://www.youtube.com".to_owned()),
    ];
    if !visitor.is_empty() {
        h.push(("X-Goog-Visitor-Id".to_owned(), visitor.to_owned()));
    }
    h
}

pub(crate) fn res_ok(res: &FetchResponse) -> bool {
    res.error.is_empty() && (200..300).contains(&res.status)
}

pub(crate) fn http_error(what: &str, res: &FetchResponse) -> String {
    if res.error.is_empty() {
        format!("{what}: http {}", res.status)
    } else {
        format!("{what}: {}", res.error)
    }
}

pub(crate) fn post_as_account_fn<F>(
    endpoint: &str,
    access_token: &str,
    cancel: Option<&CancelHandle>,
    fill: F,
) -> FetchResponse
where
    F: FnOnce(&mut Map<String, Value>),
{
    let def = client_def("browse", "", "");
    let mut body = make_context_body(&def);
    fill(&mut body);
    let body_bytes = serde_json::to_vec(&Value::Object(body)).unwrap_or_else(|_| b"{}".to_vec());
    let url = format!("https://www.youtube.com/youtubei/v1/{endpoint}?prettyPrint=false");
    let mut headers = client_headers(&def, "");
    headers.push(("Authorization".to_owned(), format!("Bearer {access_token}")));
    fetch_blocking("POST", &url, &headers, &body_bytes, MAX_BODY_BYTES, cancel)
}

pub(crate) async fn post_as_account_async(
    endpoint: &str,
    fields: &[(&str, &str)],
    access_token: &str,
    cancel: Option<&CancelHandle>,
) -> FetchResponse {
    let def = client_def("browse", "", "");
    let mut body = make_context_body(&def);
    for &(k, v) in fields {
        body.insert(k.to_owned(), Value::String(v.to_owned()));
    }
    let body_bytes = serde_json::to_vec(&Value::Object(body)).unwrap_or_else(|_| b"{}".to_vec());
    let url = format!("https://www.youtube.com/youtubei/v1/{endpoint}?prettyPrint=false");
    let mut headers = client_headers(&def, "");
    headers.push(("Authorization".to_owned(), format!("Bearer {access_token}")));
    fetch_async("POST", &url, &headers, &body_bytes, MAX_BODY_BYTES, cancel).await
}

pub(crate) fn post_as_account(
    endpoint: &str,
    fields: &[(&str, &str)],
    access_token: &str,
    cancel: Option<&CancelHandle>,
) -> FetchResponse {
    post_as_account_fn(endpoint, access_token, cancel, |body| {
        for &(k, v) in fields {
            body.insert(k.to_owned(), Value::String(v.to_owned()));
        }
    })
}

// -----------------------------------------------------------------------------
// Single-flight async WatchNextCache
// -----------------------------------------------------------------------------

struct WatchNextEntry {
    key: String,
    expires_at: Option<Instant>,
    response: Option<Arc<FetchResponse>>,
    in_flight: bool,
    ready: bool,
}

struct WatchNextCache {
    mu: Mutex<Vec<WatchNextEntry>>,
    notify: Notify,
}

fn watch_next_cache() -> &'static WatchNextCache {
    static CACHE: OnceLock<WatchNextCache> = OnceLock::new();
    CACHE.get_or_init(|| WatchNextCache {
        mu: Mutex::new(Vec::new()),
        notify: Notify::new(),
    })
}

struct WatchNextInFlightGuard<'a> {
    cache: &'static WatchNextCache,
    key: &'a str,
    committed: bool,
}

impl Drop for WatchNextInFlightGuard<'_> {
    fn drop(&mut self) {
        if self.committed {
            return;
        }
        let mut entries = self
            .cache
            .mu
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        entries.retain(|e| !(e.key == self.key && e.in_flight));
        drop(entries);
        self.cache.notify.notify_waiters();
    }
}

pub(crate) fn watch_next_tv_key(video_id: &str, access_token: &str) -> String {
    let digest = crate::tls::sha256(access_token.as_bytes());
    let tag = u64::from_le_bytes([
        digest[0], digest[1], digest[2], digest[3], digest[4], digest[5], digest[6], digest[7],
    ]);
    format!("tv:{video_id}:{tag:016x}")
}

pub(crate) fn invalidate_watch_next_tv() {
    let mut entries = watch_next_cache()
        .mu
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    entries.retain(|e| e.in_flight || !e.key.starts_with("tv:"));
}

#[allow(clippy::too_many_lines)]
async fn fetch_watch_next_inner<F, Fut>(
    key: &str,
    cancel: Option<&CancelHandle>,
    force_fresh: bool,
    fetcher: F,
) -> Arc<FetchResponse>
where
    F: FnOnce() -> Fut,
    Fut: Future<Output = FetchResponse>,
{
    let cache = watch_next_cache();
    let mut waited_in_flight = false;
    loop {
        if cancel.is_some_and(CancelHandle::is_aborted) {
            return Arc::new(FetchResponse {
                status: 0,
                body: Vec::new(),
                error: "cancelled".to_owned(),
            });
        }
        let mut notified = std::pin::pin!(cache.notify.notified());
        let waiting = {
            let mut entries = cache
                .mu
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            let now = Instant::now();
            entries.retain(|e| e.in_flight || (e.ready && e.expires_at.is_some_and(|ex| now < ex)));
            if let Some(pos) = entries.iter().position(|e| e.key == key) {
                if entries[pos].ready
                    && let Some(resp) = entries[pos].response.as_ref()
                {
                    if !force_fresh || waited_in_flight {
                        prof_count(c"yt.watch_next_hit", 1);
                        return Arc::clone(resp);
                    }
                    // `force_fresh` refuses an older completed entry and starts a fresh
                    // single-flight fetch that concurrent callers can still coalesce onto.
                    entries.remove(pos);
                    prof_count(c"yt.watch_next_miss", 1);
                    entries.push(WatchNextEntry {
                        key: key.to_owned(),
                        expires_at: None,
                        response: None,
                        in_flight: true,
                        ready: false,
                    });
                    false
                } else if entries[pos].in_flight {
                    notified.as_mut().enable();
                    waited_in_flight = true;
                    true
                } else {
                    entries.remove(pos);
                    prof_count(c"yt.watch_next_miss", 1);
                    entries.push(WatchNextEntry {
                        key: key.to_owned(),
                        expires_at: None,
                        response: None,
                        in_flight: true,
                        ready: false,
                    });
                    false
                }
            } else {
                prof_count(c"yt.watch_next_miss", 1);
                if entries.len() >= WATCH_NEXT_MAX_ENTRIES
                    && let Some(pos) = entries.iter().position(|e| !e.in_flight)
                {
                    entries.remove(pos);
                }
                entries.push(WatchNextEntry {
                    key: key.to_owned(),
                    expires_at: None,
                    response: None,
                    in_flight: true,
                    ready: false,
                });
                false
            }
        };
        if waiting {
            if let Some(c) = cancel {
                let tok = c.token();
                tokio::select! {
                    biased;
                    () = tok.cancelled() => {
                        return Arc::new(FetchResponse {
                            status: 0,
                            body: Vec::new(),
                            error: "cancelled".to_owned(),
                        });
                    }
                    () = notified => {}
                    () = tokio::time::sleep(Duration::from_millis(100)) => {}
                }
            } else {
                tokio::select! {
                    () = notified => {}
                    () = tokio::time::sleep(Duration::from_millis(100)) => {}
                }
            }
            continue;
        }
        break;
    }

    let mut guard = WatchNextInFlightGuard {
        cache,
        key,
        committed: false,
    };

    // Shared across concurrent details()/related()/comments(): fetcher must not carry caller cancel.
    let res = Arc::new(fetcher().await);

    {
        let mut entries = cache
            .mu
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if let Some(pos) = entries.iter().position(|e| e.key == key && e.in_flight) {
            if res_ok(&res) {
                entries[pos].response = Some(Arc::clone(&res));
                entries[pos].expires_at = Some(Instant::now() + WATCH_NEXT_TTL);
                entries[pos].in_flight = false;
                entries[pos].ready = true;
            } else {
                entries.remove(pos);
            }
        }
    }
    guard.committed = true;
    cache.notify.notify_waiters();

    if cancel.is_some_and(CancelHandle::is_aborted) {
        return Arc::new(FetchResponse {
            status: 0,
            body: Vec::new(),
            error: "cancelled".to_owned(),
        });
    }
    res
}

pub(crate) async fn fetch_watch_next_cached_async<F, Fut>(
    key: &str,
    cancel: Option<&CancelHandle>,
    fetcher: F,
) -> Arc<FetchResponse>
where
    F: FnOnce() -> Fut,
    Fut: Future<Output = FetchResponse>,
{
    fetch_watch_next_inner(key, cancel, false, fetcher).await
}

pub(crate) async fn fetch_watch_next_fresh_async<F, Fut>(
    key: &str,
    cancel: Option<&CancelHandle>,
    fetcher: F,
) -> Arc<FetchResponse>
where
    F: FnOnce() -> Fut,
    Fut: Future<Output = FetchResponse>,
{
    fetch_watch_next_inner(key, cancel, true, fetcher).await
}

pub(crate) fn fetch_watch_next_cached<F, Fut>(
    key: &str,
    cancel: Option<&CancelHandle>,
    fetcher: F,
) -> Arc<FetchResponse>
where
    F: FnOnce() -> Fut,
    Fut: Future<Output = FetchResponse>,
{
    runtime().block_on(fetch_watch_next_cached_async(key, cancel, fetcher))
}

// -----------------------------------------------------------------------------
// Single-flight VisitorState
// -----------------------------------------------------------------------------

#[derive(Default)]
struct VisitorInner {
    loading: bool,
    visitor_data: String,
    web_client_version: String,
}

struct VisitorState {
    mu: Mutex<VisitorInner>,
    cv: Condvar,
}

fn visitor_state() -> &'static VisitorState {
    static STATE: OnceLock<VisitorState> = OnceLock::new();
    STATE.get_or_init(|| VisitorState {
        mu: Mutex::new(VisitorInner::default()),
        cv: Condvar::new(),
    })
}

pub(crate) fn seed_visitor_from_response(root: &Value) {
    let Some(v) = root
        .get("responseContext")
        .and_then(|rc| rc.get("visitorData"))
        .and_then(Value::as_str)
    else {
        return;
    };
    if v.is_empty() {
        return;
    }
    let st = visitor_state();
    let mut g = st
        .mu
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    if g.visitor_data.is_empty() {
        v.clone_into(&mut g.visitor_data);
        if g.web_client_version.is_empty() {
            g.web_client_version =
                remote_config::str_path(&["innertube", "search", "clientVersion"], "");
        }
    }
}

struct VisitorLoadingGuard<'a>(&'a VisitorState);

impl Drop for VisitorLoadingGuard<'_> {
    fn drop(&mut self) {
        let mut g = self
            .0
            .mu
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.loading = false;
        drop(g);
        self.0.cv.notify_all();
    }
}

pub(crate) fn ensure_visitor(cancel: Option<&CancelHandle>) -> Result<(String, String), String> {
    let st = visitor_state();
    {
        let mut g = st
            .mu
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        while g.loading {
            if cancel.is_some_and(CancelHandle::is_aborted) {
                return Err("cancelled".to_owned());
            }
            let (next, _) = st
                .cv
                .wait_timeout(g, Duration::from_millis(100))
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            g = next;
        }
        if !g.visitor_data.is_empty() {
            return Ok((g.visitor_data.clone(), g.web_client_version.clone()));
        }
        if cancel.is_some_and(CancelHandle::is_aborted) {
            return Err("cancelled".to_owned());
        }
        g.loading = true;
    }
    let _guard = VisitorLoadingGuard(st);

    let ua = remote_config::str_path(&["innertube", "search", "userAgent"], "");
    let headers = [
        ("User-Agent".to_owned(), ua),
        ("Accept-Language".to_owned(), "en-US".to_owned()),
    ];
    // Shared across screens: never pass caller cancel to the shared visitor fetch.
    let res = fetch_blocking(
        "GET",
        "https://www.youtube.com/",
        &headers,
        &[],
        MAX_BODY_BYTES,
        None,
    );
    if !res_ok(&res) {
        return Err(http_error("youtube.com", &res));
    }
    let body = String::from_utf8_lossy(&res.body);
    let key = "\"VISITOR_DATA\":\"";
    let Some(at) = body.find(key) else {
        return Err("VISITOR_DATA not found".to_owned());
    };
    let rest = &body[at + key.len()..];
    let Some(end) = rest.find('"') else {
        return Err("VISITOR_DATA malformed".to_owned());
    };
    if end == 0 {
        return Err("VISITOR_DATA malformed".to_owned());
    }
    let visitor = rest[..end].to_owned();
    let ver_key = "\"INNERTUBE_CLIENT_VERSION\":\"";
    let mut web_ver = body
        .find(ver_key)
        .and_then(|v| {
            let r = &body[v + ver_key.len()..];
            r.find('"').filter(|&e| e > 0).map(|e| r[..e].to_owned())
        })
        .unwrap_or_default();
    if web_ver.is_empty() {
        web_ver = remote_config::str_path(&["innertube", "search", "clientVersion"], "");
    }

    {
        let mut g = st
            .mu
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        g.visitor_data.clone_from(&visitor);
        g.web_client_version.clone_from(&web_ver);
    }

    if cancel.is_some_and(CancelHandle::is_aborted) {
        return Err("cancelled".to_owned());
    }
    Ok((visitor, web_ver))
}

// -----------------------------------------------------------------------------
// JSON traversal helpers
// -----------------------------------------------------------------------------

#[inline]
pub(crate) fn yobj<'a>(v: &'a Value, key: &str) -> Option<&'a Value> {
    v.as_object()?.get(key).filter(|x| x.is_object())
}

#[inline]
pub(crate) fn yarr<'a>(v: &'a Value, key: &str) -> Option<&'a [Value]> {
    v.as_object()?.get(key)?.as_array().map(Vec::as_slice)
}

#[inline]
pub(crate) fn ysv(v: &Value) -> &str {
    v.as_str().unwrap_or("")
}

#[inline]
pub(crate) fn ystr(v: &Value, key: &str) -> String {
    v.as_object()
        .and_then(|o| o.get(key))
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_owned()
}

#[inline]
pub(crate) fn ystr_opt<'a>(v: &'a Value, key: &str) -> &'a str {
    v.as_object()
        .and_then(|o| o.get(key))
        .and_then(Value::as_str)
        .unwrap_or("")
}

#[inline]
pub(crate) fn ybool(v: &Value, key: &str, def: bool) -> bool {
    v.as_object()
        .and_then(|o| o.get(key))
        .and_then(Value::as_bool)
        .unwrap_or(def)
}

#[allow(clippy::cast_possible_truncation, clippy::cast_possible_wrap)]
pub(crate) fn yint(v: &Value, key: &str) -> i64 {
    let Some(val) = v.as_object().and_then(|o| o.get(key)) else {
        return 0;
    };
    if let Some(n) = val.as_i64() {
        return n;
    }
    if let Some(u) = val.as_u64() {
        return u as i64;
    }
    if let Some(f) = val.as_f64() {
        return f as i64;
    }
    if let Some(s) = val.as_str() {
        return parse_leading_i64(s).unwrap_or(0);
    }
    0
}

pub(crate) fn parse_leading_i64(s: &str) -> Option<i64> {
    let b = s.as_bytes();
    if b.is_empty() {
        return None;
    }
    let mut i = usize::from(b[0] == b'-');
    let start = i;
    while i < b.len() && b[i].is_ascii_digit() {
        i += 1;
    }
    if i == start {
        return None;
    }
    s[..i].parse::<i64>().ok()
}

pub(crate) fn ytext(v: Option<&Value>) -> String {
    let Some(obj) = v.and_then(Value::as_object) else {
        return String::new();
    };
    if let Some(st) = obj.get("simpleText").and_then(Value::as_str) {
        return st.to_owned();
    }
    let mut out = String::new();
    if let Some(runs) = obj.get("runs").and_then(Value::as_array) {
        for run in runs {
            if let Some(t) = run.get("text").and_then(Value::as_str) {
                out.push_str(t);
            }
        }
    }
    if out.is_empty()
        && let Some(ct) = obj.get("content").and_then(Value::as_str)
    {
        out.push_str(ct);
    }
    out
}

pub(crate) fn trimmed(s: &str) -> String {
    s.trim_start_matches([' ', '\t', '\n', '\u{00A0}'])
        .trim_end_matches([' ', '\t', '\n'])
        .to_owned()
}

pub(crate) fn yfind<'a>(v: &'a Value, key: &str) -> Option<&'a Value> {
    match v {
        Value::Object(map) => {
            if let Some(hit) = map.get(key) {
                return Some(hit);
            }
            for (k, child) in map {
                if is_ignored_branch(k) {
                    continue;
                }
                if let Some(found) = yfind(child, key) {
                    return Some(found);
                }
            }
            None
        }
        Value::Array(arr) => {
            for child in arr {
                if let Some(found) = yfind(child, key) {
                    return Some(found);
                }
            }
            None
        }
        _ => None,
    }
}

pub(crate) fn ythumb(thumbs: Option<&Value>) -> String {
    thumbs
        .and_then(|t| yarr(t, "thumbnails"))
        .and_then(|list| list.last())
        .map_or_else(String::new, |last| ystr(last, "url"))
}

pub(crate) fn ycontains_str(v: &Value, needle: &str) -> bool {
    match v {
        Value::String(s) => s.contains(needle),
        Value::Object(map) => map.values().any(|c| ycontains_str(c, needle)),
        Value::Array(arr) => arr.iter().any(|c| ycontains_str(c, needle)),
        _ => false,
    }
}

#[allow(clippy::cast_possible_truncation)]
pub(crate) fn ywatched(v: Option<&Value>) -> i32 {
    let Some(root) = v else {
        return 0;
    };
    for key in ["percentDurationWatched", "startPercent"] {
        if let Some(found) = yfind(root, key) {
            let pct = if let Some(n) = found.as_i64() {
                n as i32
            } else if let Some(f) = found.as_f64() {
                f as i32
            } else if let Some(s) = found.as_str() {
                parse_leading_i64(s.trim()).unwrap_or(0) as i32
            } else {
                0
            };
            return pct.clamp(0, 100);
        }
    }
    0
}

pub(crate) fn is_ignored_branch(k: &str) -> bool {
    matches!(
        k,
        "responseContext"
            | "trackingParams"
            | "clickTrackingParams"
            | "adPlacements"
            | "adSlots"
            | "playerAds"
            | "adSlotRenderer"
            | "storyboards"
            | "microformat"
            | "loggingDirectives"
    )
}

pub(crate) fn icontains(hay: &str, needle_lower: &str) -> bool {
    if needle_lower.is_empty() {
        return true;
    }
    let hb = hay.as_bytes();
    let nb = needle_lower.as_bytes();
    if hb.len() < nb.len() {
        return false;
    }
    hb.windows(nb.len())
        .any(|w| w.iter().zip(nb).all(|(a, b)| a.to_ascii_lowercase() == *b))
}

pub(crate) fn ypath_str(v: &Value, path: &[&str]) -> String {
    let mut at = v;
    for &k in path {
        let Some(next) = at.as_object().and_then(|o| o.get(k)) else {
            return String::new();
        };
        at = next;
    }
    at.as_str().unwrap_or("").to_owned()
}

pub(crate) fn log_preview(body: &[u8], max_bytes: usize) -> String {
    let end = body.len().min(max_bytes);
    String::from_utf8_lossy(&body[..end]).into_owned()
}

pub(crate) fn log_err_preview(err: &str, body: &[u8], max_bytes: usize) {
    let preview = log_preview(body, max_bytes);
    log_msg(&format!("yt: {err} {preview}"));
}

// -----------------------------------------------------------------------------
// Streaming-filter JSON parser (skips unused YouTube metadata/tracking subtrees)
// -----------------------------------------------------------------------------

#[inline]
fn should_skip_json_key(key: &str, keep_ads: bool) -> bool {
    match key {
        "trackingParams"
        | "clickTrackingParams"
        | "loggingDirectives"
        | "serviceTrackingParams"
        | "microformat"
        | "playerAds"
        | "commandMetadata"
        | "webResponseContextExtensionData"
        | "topbar"
        | "reelShelfRenderer"
        | "shortsLockupViewModel" => true,
        "adPlacements" | "adSlots" | "adSlotRenderer" | "storyboards" => !keep_ads,
        _ => false,
    }
}

#[derive(Clone, Copy)]
struct FilteredValue {
    keep_ads: bool,
}

impl<'de> DeserializeSeed<'de> for FilteredValue {
    type Value = Value;

    fn deserialize<D>(self, deserializer: D) -> Result<Self::Value, D::Error>
    where
        D: Deserializer<'de>,
    {
        deserializer.deserialize_any(self)
    }
}

impl<'de> Visitor<'de> for FilteredValue {
    type Value = Value;

    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("any valid JSON value")
    }

    fn visit_bool<E>(self, v: bool) -> Result<Self::Value, E> {
        Ok(Value::Bool(v))
    }

    fn visit_i64<E>(self, v: i64) -> Result<Self::Value, E> {
        Ok(Value::Number(v.into()))
    }

    fn visit_u64<E>(self, v: u64) -> Result<Self::Value, E> {
        Ok(Value::Number(v.into()))
    }

    fn visit_f64<E>(self, v: f64) -> Result<Self::Value, E> {
        Ok(Number::from_f64(v).map_or(Value::Null, Value::Number))
    }

    fn visit_str<E>(self, v: &str) -> Result<Self::Value, E> {
        Ok(Value::String(v.to_owned()))
    }

    fn visit_string<E>(self, v: String) -> Result<Self::Value, E> {
        Ok(Value::String(v))
    }

    fn visit_none<E>(self) -> Result<Self::Value, E> {
        Ok(Value::Null)
    }

    fn visit_some<D>(self, deserializer: D) -> Result<Self::Value, D::Error>
    where
        D: Deserializer<'de>,
    {
        self.deserialize(deserializer)
    }

    fn visit_unit<E>(self) -> Result<Self::Value, E> {
        Ok(Value::Null)
    }

    fn visit_seq<A>(self, mut seq: A) -> Result<Self::Value, A::Error>
    where
        A: SeqAccess<'de>,
    {
        let mut vec = Vec::with_capacity(seq.size_hint().unwrap_or(0).min(64));
        while let Some(elem) = seq.next_element_seed(self)? {
            vec.push(elem);
        }
        Ok(Value::Array(vec))
    }

    fn visit_map<A>(self, mut map: A) -> Result<Self::Value, A::Error>
    where
        A: MapAccess<'de>,
    {
        let mut obj = Map::new();
        while let Some(key) = map.next_key::<Cow<'de, str>>()? {
            if should_skip_json_key(&key, self.keep_ads) {
                let _ = map.next_value::<IgnoredAny>()?;
            } else {
                let val = map.next_value_seed(self)?;
                obj.insert(key.into_owned(), val);
            }
        }
        Ok(Value::Object(obj))
    }
}

/// Parses `YouTube` `InnerTube` JSON while skipping large unused tracking/logging/ad subtrees during
/// deserialization so they are never allocated into the `serde_json::Value` DOM.
pub(crate) fn parse_yt_json(bytes: &[u8], keep_ads: bool) -> Result<Value, serde_json::Error> {
    let mut de = serde_json::Deserializer::from_slice(bytes);
    let val = FilteredValue { keep_ads }.deserialize(&mut de)?;
    de.end()?;
    Ok(val)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_yt_json_drops_ignored_subtrees_and_keeps_visitor_and_ads_when_requested() {
        let raw = br#"{
            "responseContext": {
                "visitorData": "VIS123",
                "serviceTrackingParams": [{"service":"GFEEDBACK","params":[{"key":"a","value":"b"}]}]
            },
            "trackingParams": "HUGE_TOKEN",
            "loggingDirectives": {"trackingParams": "x", "visibility": {}},
            "adPlacements": [{"adPlacementRenderer": {"x": 1}}],
            "storyboards": {"playerStoryboardSpecRenderer": {"spec": "https://example/sb|48#27#10#5#2#1000#M$M#S"}},
            "videoDetails": {"title": "Keep Me"}
        }"#;
        let feed_val = parse_yt_json(raw, false).expect("parse feed");
        assert_eq!(feed_val["responseContext"]["visitorData"], "VIS123");
        assert!(
            feed_val["responseContext"]
                .get("serviceTrackingParams")
                .is_none()
        );
        assert!(feed_val.get("trackingParams").is_none());
        assert!(feed_val.get("loggingDirectives").is_none());
        assert!(feed_val.get("adPlacements").is_none());
        assert!(feed_val.get("storyboards").is_none());
        assert_eq!(feed_val["videoDetails"]["title"], "Keep Me");

        let player_val = parse_yt_json(raw, true).expect("parse player");
        assert!(player_val.get("adPlacements").is_some());
        assert!(player_val.get("storyboards").is_some());
        assert!(player_val.get("trackingParams").is_none());
    }

    // Serialize tests that exercise the process-wide 2-slot `watch_next_cache()` so parallel
    // `cargo test` threads cannot evict each other's freshly completed entries mid-wakeup.
    async fn watch_next_test_lock() -> tokio::sync::MutexGuard<'static, ()> {
        static LOCK: OnceLock<tokio::sync::Mutex<()>> = OnceLock::new();
        LOCK.get_or_init(|| tokio::sync::Mutex::new(()))
            .lock()
            .await
    }

    #[tokio::test]
    async fn watch_next_cache_coalesces_concurrent_callers() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let _lock = watch_next_test_lock().await;
        let calls = Arc::new(AtomicUsize::new(0));
        let key = "test_coalesce_unique_key";
        let mut handles = Vec::new();
        for _ in 0..8 {
            let calls_c = Arc::clone(&calls);
            handles.push(tokio::spawn(async move {
                fetch_watch_next_cached_async(key, None, move || async move {
                    calls_c.fetch_add(1, Ordering::SeqCst);
                    tokio::time::sleep(Duration::from_millis(25)).await;
                    FetchResponse {
                        status: 200,
                        body: b"ok-coalesced".to_vec(),
                        error: String::new(),
                    }
                })
                .await
            }));
        }
        for h in handles {
            let resp = h.await.expect("join");
            assert_eq!(resp.status, 200);
            assert_eq!(resp.body, b"ok-coalesced");
        }
        assert_eq!(calls.load(Ordering::SeqCst), 1);
    }

    #[tokio::test]
    async fn watch_next_cache_drop_guard_recovers_after_cancelled_leader() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let _lock = watch_next_test_lock().await;
        let key = "test_drop_guard_unique_key";
        let started = Arc::new(Notify::new());
        let started_leader = Arc::clone(&started);
        let calls = Arc::new(AtomicUsize::new(0));
        let calls_leader = Arc::clone(&calls);

        let leader = tokio::spawn(async move {
            fetch_watch_next_cached_async(key, None, move || async move {
                calls_leader.fetch_add(1, Ordering::SeqCst);
                started_leader.notify_one();
                tokio::time::sleep(Duration::from_secs(30)).await;
                FetchResponse {
                    status: 200,
                    body: b"never".to_vec(),
                    error: String::new(),
                }
            })
            .await
        });

        started.notified().await;
        // Abort leader mid-flight; `WatchNextInFlightGuard::drop` must clear `in_flight` and notify.
        leader.abort();
        let _ = leader.await;

        let calls_next = Arc::clone(&calls);
        let resp = tokio::time::timeout(
            Duration::from_secs(1),
            fetch_watch_next_cached_async(key, None, move || async move {
                calls_next.fetch_add(1, Ordering::SeqCst);
                FetchResponse {
                    status: 200,
                    body: b"recovered".to_vec(),
                    error: String::new(),
                }
            }),
        )
        .await
        .expect("recovered promptly");
        assert_eq!(resp.status, 200);
        assert_eq!(resp.body, b"recovered");
        assert_eq!(calls.load(Ordering::SeqCst), 2);
    }

    #[tokio::test]
    async fn watch_next_cache_evicts_failed_response_and_retries() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let _lock = watch_next_test_lock().await;
        let key = "test_evict_fail_unique_key";
        let calls = Arc::new(AtomicUsize::new(0));

        let c1 = Arc::clone(&calls);
        let r1 = fetch_watch_next_cached_async(key, None, move || async move {
            c1.fetch_add(1, Ordering::SeqCst);
            FetchResponse {
                status: 503,
                body: Vec::new(),
                error: "upstream 503".to_owned(),
            }
        })
        .await;
        assert_eq!(r1.status, 503);

        let c2 = Arc::clone(&calls);
        let r2 = fetch_watch_next_cached_async(key, None, move || async move {
            c2.fetch_add(1, Ordering::SeqCst);
            FetchResponse {
                status: 200,
                body: b"retry-ok".to_vec(),
                error: String::new(),
            }
        })
        .await;
        assert_eq!(r2.status, 200);
        assert_eq!(r2.body, b"retry-ok");
        assert_eq!(calls.load(Ordering::SeqCst), 2);
    }

    #[test]
    fn watch_next_tv_key_hashes_bearer_token_and_preserves_tv_prefix() {
        let raw_tok = "ya29.a0AfH6SM_super_secret_bearer_token";
        let k1 = watch_next_tv_key("dQw4w9WgXcQ", raw_tok);
        let k2 = watch_next_tv_key("dQw4w9WgXcQ", "ya29.other_account_token");
        assert!(k1.starts_with("tv:dQw4w9WgXcQ:"));
        assert!(!k1.contains(raw_tok));
        assert!(!k1.contains("ya29"));
        assert_ne!(k1, k2);
    }

    #[tokio::test]
    async fn watch_next_fresh_coalesces_in_flight_and_replaces_stale_ready() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let _lock = watch_next_test_lock().await;
        let key = "tv:test_fresh_coalesce:tok";
        let calls = Arc::new(AtomicUsize::new(0));

        // Concurrent `details()` (fresh) + `related_tv()` (cached) must share a single POST.
        let c1 = Arc::clone(&calls);
        let c2 = Arc::clone(&calls);
        let (fresh_res, cached_res) = tokio::join!(
            fetch_watch_next_fresh_async(key, None, move || async move {
                c1.fetch_add(1, Ordering::SeqCst);
                tokio::time::sleep(Duration::from_millis(25)).await;
                FetchResponse {
                    status: 200,
                    body: b"live-v1".to_vec(),
                    error: String::new(),
                }
            }),
            async move {
                tokio::time::sleep(Duration::from_millis(5)).await;
                fetch_watch_next_cached_async(key, None, move || async move {
                    c2.fetch_add(1, Ordering::SeqCst);
                    FetchResponse {
                        status: 200,
                        body: b"dup-never".to_vec(),
                        error: String::new(),
                    }
                })
                .await
            }
        );
        assert_eq!(fresh_res.body, b"live-v1");
        assert_eq!(cached_res.body, b"live-v1");
        assert_eq!(calls.load(Ordering::SeqCst), 1);

        // A later `force_fresh` call must NOT reuse the completed entry (live subscription state).
        let c3 = Arc::clone(&calls);
        let refreshed = fetch_watch_next_fresh_async(key, None, move || async move {
            c3.fetch_add(1, Ordering::SeqCst);
            FetchResponse {
                status: 200,
                body: b"live-v2".to_vec(),
                error: String::new(),
            }
        })
        .await;
        assert_eq!(refreshed.body, b"live-v2");
        assert_eq!(calls.load(Ordering::SeqCst), 2);

        // And a cached follower immediately sees the refreshed entry without another POST.
        let c4 = Arc::clone(&calls);
        let follower = fetch_watch_next_cached_async(key, None, move || async move {
            c4.fetch_add(1, Ordering::SeqCst);
            FetchResponse {
                status: 200,
                body: b"unused".to_vec(),
                error: String::new(),
            }
        })
        .await;
        assert_eq!(follower.body, b"live-v2");
        assert_eq!(calls.load(Ordering::SeqCst), 2);

        // `invalidate_watch_next_tv()` drops completed `tv:` entries.
        invalidate_watch_next_tv();
        let c5 = Arc::clone(&calls);
        let after_inv = fetch_watch_next_cached_async(key, None, move || async move {
            c5.fetch_add(1, Ordering::SeqCst);
            FetchResponse {
                status: 200,
                body: b"live-v3".to_vec(),
                error: String::new(),
            }
        })
        .await;
        assert_eq!(after_inv.body, b"live-v3");
        assert_eq!(calls.load(Ordering::SeqCst), 3);
    }
}

/// Loom model check for `WatchNextCache` single-flight coalescing and `WatchNextInFlightGuard`
/// cleanup. Run with `cargo test --lib innertube::loom_tests` when built with the `loom` crate
/// and `RUSTFLAGS="--cfg loom"`.
#[cfg(loom)]
mod loom_tests {
    use loom::sync::atomic::{AtomicUsize, Ordering};
    use loom::sync::{Arc, Condvar, Mutex};
    use loom::thread;

    struct ModelEntry {
        in_flight: bool,
        ready: bool,
    }

    struct ModelCache {
        mu: Mutex<Option<ModelEntry>>,
        cv: Condvar,
        fetches: AtomicUsize,
    }

    struct Guard<'a> {
        cache: &'a ModelCache,
        committed: bool,
    }

    impl Drop for Guard<'_> {
        fn drop(&mut self) {
            if !self.committed {
                let mut g = self.cache.mu.lock().unwrap();
                *g = None;
                self.cache.cv.notify_all();
            }
        }
    }

    fn run_caller(cache: &ModelCache, fail_first: bool) -> bool {
        loop {
            let mut g = cache.mu.lock().unwrap();
            match g.as_ref() {
                Some(e) if e.ready => return true,
                Some(e) if e.in_flight => {
                    let _ = cache.cv.wait(g).unwrap();
                    continue;
                }
                _ => {
                    *g = Some(ModelEntry {
                        in_flight: true,
                        ready: false,
                    });
                    break;
                }
            }
        }
        let mut guard = Guard {
            cache,
            committed: false,
        };
        let n = cache.fetches.fetch_add(1, Ordering::SeqCst);
        if fail_first && n == 0 {
            return false;
        }
        let mut g = cache.mu.lock().unwrap();
        *g = Some(ModelEntry {
            in_flight: false,
            ready: true,
        });
        guard.committed = true;
        cache.cv.notify_all();
        true
    }

    #[test]
    fn single_flight_coalesces_and_guard_cleans_up() {
        loom::model(|| {
            let cache = Arc::new(ModelCache {
                mu: Mutex::new(None),
                cv: Condvar::new(),
                fetches: AtomicUsize::new(0),
            });
            let c1 = Arc::clone(&cache);
            let c2 = Arc::clone(&cache);
            let t1 = thread::spawn(move || run_caller(&c1, false));
            let t2 = thread::spawn(move || run_caller(&c2, false));
            assert!(t1.join().unwrap());
            assert!(t2.join().unwrap());
            assert_eq!(cache.fetches.load(Ordering::SeqCst), 1);
        });
    }
}
