//! `YouTube` watch-history playback & watchtime pings (`WatchReporter`).

use std::collections::VecDeque;
use std::sync::{Arc, Condvar, Mutex, OnceLock};
use std::time::{Duration, Instant};

use serde::Deserialize;
use serde_json::{Map, Value, json};

use crate::fetch::fetch_async;
use crate::net_core::{CancelHandle, log_msg, runtime};
use crate::{auth, remote_config};

#[derive(Debug, Clone, Default)]
pub struct TrackingUrls {
    pub playback: String,
    pub watchtime: String,
    pub client_name: String,
    pub client_version: String,
    pub user_agent: String,
}

#[derive(Deserialize, Default)]
struct TrackingPlayerResp {
    #[serde(rename = "playbackTracking")]
    playback_tracking: Option<PlaybackTracking>,
    #[serde(rename = "playabilityStatus")]
    playability_status: Option<PlayabilityStatus>,
}

#[derive(Deserialize, Default)]
struct PlaybackTracking {
    #[serde(rename = "videostatsPlaybackUrl")]
    playback_url: Option<BaseUrlObj>,
    #[serde(rename = "videostatsWatchtimeUrl")]
    watchtime_url: Option<BaseUrlObj>,
}

#[derive(Deserialize, Default)]
struct BaseUrlObj {
    #[serde(rename = "baseUrl", default)]
    base_url: String,
}

#[derive(Deserialize, Default)]
struct PlayabilityStatus {
    #[serde(default)]
    status: String,
    #[serde(default)]
    reason: String,
}

fn make_cpn() -> String {
    const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    let mut rnd = [0u8; 16];
    let _ = aws_lc_rs::rand::fill(&mut rnd);
    rnd.iter()
        .map(|&b| char::from(ALPHABET[usize::from(b & 63)]))
        .collect()
}

/// Locale-independent `"12.345"` formatting (never uses `,` on European locales).
pub fn seconds_text(seconds: f64) -> String {
    #[allow(clippy::cast_possible_truncation)]
    let ms = if seconds < 0.0 {
        0i64
    } else {
        (seconds * 1000.0).round() as i64
    };
    format!("{}.{:03}", ms / 1000, ms % 1000)
}

/// Rewrites `base` with `fields` (replacing matching keys) and strips `fexp`.
pub fn stats_url(base: &str, fields: &[(&str, String)]) -> String {
    let (path, existing_q) = base.split_once('?').map_or((base, ""), |(p, q)| (p, q));
    let mut query = String::new();
    if !existing_q.is_empty() {
        for pair in existing_q.split('&') {
            let key = pair.split_once('=').map_or(pair, |(k, _)| k);
            let drop = key.is_empty() || key == "fexp" || fields.iter().any(|(fk, _)| *fk == key);
            if !drop {
                if !query.is_empty() {
                    query.push('&');
                }
                query.push_str(pair);
            }
        }
    }
    for (k, v) in fields {
        if !query.is_empty() {
            query.push('&');
        }
        query.push_str(k);
        query.push('=');
        query.push_str(v);
    }
    if query.is_empty() {
        path.to_owned()
    } else {
        format!("{path}?{query}")
    }
}

/// Rewrites `https://s.youtube.com/...` to `https://www.youtube.com/...` so OAuth Bearer works.
pub fn account_host(url: &str) -> String {
    url.strip_prefix("https://s.youtube.com/").map_or_else(
        || url.to_owned(),
        |rest| format!("https://www.youtube.com/{rest}"),
    )
}

fn add_client(fields: &mut Vec<(&'static str, String)>, client_name: &str, version: &str) {
    fields.push((
        "c",
        if client_name.is_empty() {
            "TVHTML5".to_owned()
        } else {
            client_name.to_owned()
        },
    ));
    fields.push(("cver", version.to_owned()));
    fields.push(("cplayer", "UNIPLAYER".to_owned()));
    fields.push(("cplatform", "TV".to_owned()));
    fields.push(("hl", "en_US".to_owned()));
}

async fn ping_async(
    url: &str,
    token: &str,
    user_agent: &str,
    cancel: Option<&CancelHandle>,
) -> i32 {
    let ua = if user_agent.is_empty() {
        remote_config::str_path(&["innertube", "browse", "userAgent"], "")
    } else {
        user_agent.to_owned()
    };
    let headers = [
        ("User-Agent".to_owned(), ua),
        ("Authorization".to_owned(), format!("Bearer {token}")),
    ];
    let res = fetch_async(
        "GET",
        &account_host(url),
        &headers,
        &[],
        1024 * 1024,
        cancel,
    )
    .await;
    if res.error.is_empty() { res.status } else { -1 }
}

fn build_tracking_player_body(
    c: &remote_config::ClientConfig,
    video_id: &str,
    sts: i32,
) -> Result<Vec<u8>, String> {
    let mut client_obj: Map<String, Value> = c.context.clone();
    client_obj.insert(
        "clientName".to_owned(),
        Value::String(c.client_name.clone()),
    );
    client_obj.insert(
        "clientVersion".to_owned(),
        Value::String(c.client_version.clone()),
    );
    client_obj.insert("hl".to_owned(), Value::String(remote_config::language()));
    client_obj.insert("gl".to_owned(), Value::String(remote_config::region()));

    let mut cpc = Map::new();
    cpc.insert(
        "html5Preference".to_owned(),
        Value::String("HTML5_PREF_WANTS".to_owned()),
    );
    if sts > 0 {
        cpc.insert("signatureTimestamp".to_owned(), Value::from(sts));
    }

    let body = json!({
        "context": { "client": Value::Object(client_obj) },
        "videoId": video_id,
        "contentCheckOk": true,
        "racyCheckOk": true,
        "playbackContext": {
            "contentPlaybackContext": Value::Object(cpc),
            "devicePlaybackCapabilities": {
                "supportsAv1": true,
                "supportsVp9": true,
                "hdrCapable": true
            }
        }
    });
    serde_json::to_vec(&body).map_err(|e| format!("json encode: {e}"))
}

async fn tracking_urls_with_async(
    c: &remote_config::ClientConfig,
    video_id: &str,
    token: &str,
    sts: i32,
    cancel: Option<&CancelHandle>,
) -> Result<TrackingUrls, String> {
    if c.client_name.is_empty() {
        return Err("empty clientName".to_owned());
    }
    let body_bytes = build_tracking_player_body(c, video_id, sts)?;

    let client_id_hdr = if c.client_name_id > 0 {
        c.client_name_id.to_string()
    } else {
        "7".to_owned()
    };
    let headers = [
        ("Content-Type".to_owned(), "application/json".to_owned()),
        ("User-Agent".to_owned(), c.user_agent.clone()),
        ("X-YouTube-Client-Name".to_owned(), client_id_hdr),
        (
            "X-YouTube-Client-Version".to_owned(),
            c.client_version.clone(),
        ),
        ("Authorization".to_owned(), format!("Bearer {token}")),
        ("Origin".to_owned(), "https://www.youtube.com".to_owned()),
    ];
    let res = fetch_async(
        "POST",
        "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
        &headers,
        &body_bytes,
        16 * 1024 * 1024,
        cancel,
    )
    .await;
    if !res.error.is_empty() || !(200..300).contains(&res.status) {
        let diag = if res.error.is_empty() {
            format!("http {}", res.status)
        } else {
            format!("http {} {}", res.status, res.error)
        };
        log_msg(&format!(
            "history: tracking player ({} {}) {diag}",
            c.client_name, c.client_version
        ));
        return Err(diag);
    }

    let parsed: TrackingPlayerResp =
        serde_json::from_slice(&res.body).map_err(|_| "invalid json".to_owned())?;
    let (pb, wt) = parsed.playback_tracking.map_or_else(
        || (String::new(), String::new()),
        |pt| {
            (
                pt.playback_url.map_or_else(String::new, |u| u.base_url),
                pt.watchtime_url.map_or_else(String::new, |u| u.base_url),
            )
        },
    );
    if !pb.is_empty() {
        return Ok(TrackingUrls {
            playback: pb,
            watchtime: wt,
            client_name: c.client_name.clone(),
            client_version: c.client_version.clone(),
            user_agent: c.user_agent.clone(),
        });
    }
    let diag = parsed.playability_status.map_or_else(
        || "no playbackTracking".to_owned(),
        |ps| {
            if ps.status.is_empty() {
                "no playbackTracking".to_owned()
            } else if ps.reason.is_empty() {
                ps.status
            } else {
                format!("{}: {}", ps.status, ps.reason)
            }
        },
    );
    log_msg(&format!(
        "history: tracking player ({} {}) {diag}",
        c.client_name, c.client_version
    ));
    Err(diag)
}

async fn access_token_async(cancel: &CancelHandle) -> String {
    let cancel_c = cancel.clone();
    runtime()
        .spawn_blocking(move || auth::access_token(Some(&cancel_c)).unwrap_or_default())
        .await
        .unwrap_or_default()
}

async fn fetch_tracking_urls_async(
    video_id: &str,
    token: &str,
    sts_fn: Arc<dyn Fn() -> i32 + Send + Sync>,
    cancel: &CancelHandle,
) -> Result<TrackingUrls, String> {
    if cancel.is_aborted() {
        return Err("aborted".to_owned());
    }
    let sts = runtime()
        .spawn_blocking(move || sts_fn())
        .await
        .unwrap_or(0);
    if cancel.is_aborted() {
        return Err("aborted".to_owned());
    }
    let mut candidates = Vec::new();
    for entry in remote_config::player_clients(false) {
        if entry.client_name == "TVHTML5" {
            candidates.push(entry);
            break;
        }
    }
    if candidates.is_empty() {
        let fb = remote_config::client("playerFallback");
        if !fb.client_name.is_empty() {
            candidates.push(fb);
        }
    }
    let br = remote_config::client("browse");
    if !br.client_name.is_empty() {
        candidates.push(br);
    }

    let mut last_diag = "unknown".to_owned();
    for c in &candidates {
        match tracking_urls_with_async(c, video_id, token, sts, Some(cancel)).await {
            Ok(tr) => return Ok(tr),
            Err(d) => last_diag = d,
        }
    }
    Err(last_diag)
}

async fn wait_500ms_or_cancel(cancel: &CancelHandle) -> bool {
    if cancel.is_aborted() {
        return true;
    }
    let tok = cancel.token();
    tokio::select! {
        biased;
        () = tok.cancelled() => true,
        () = tokio::time::sleep(Duration::from_millis(500)) => false,
    }
}

struct DoneGuard(Arc<(Mutex<bool>, Condvar)>);

impl Drop for DoneGuard {
    fn drop(&mut self) {
        let (mu, cv) = &*self.0;
        if let Ok(mut g) = mu.lock() {
            *g = true;
            cv.notify_all();
        }
    }
}

struct FinalPingJob {
    video_id: String,
    url: String,
    token: String,
    user_agent: String,
    span_start_ms: i64,
    span_end_ms: i64,
}

#[derive(Default)]
struct FinalPingState {
    pending: VecDeque<FinalPingJob>,
    running: bool,
}

fn final_ping_queue() -> &'static Mutex<FinalPingState> {
    static Q: OnceLock<Mutex<FinalPingState>> = OnceLock::new();
    Q.get_or_init(|| Mutex::new(FinalPingState::default()))
}

fn enqueue_final_ping(job: FinalPingJob) {
    const MAX_PENDING: usize = 4;
    let should_spawn = {
        let Ok(mut q) = final_ping_queue().lock() else {
            return;
        };
        if q.pending.len() >= MAX_PENDING {
            q.pending.pop_front();
        }
        q.pending.push_back(job);
        if q.running {
            false
        } else {
            q.running = true;
            true
        }
    };
    if should_spawn {
        runtime().spawn(drain_final_pings());
    }
}

#[allow(clippy::cast_precision_loss)]
async fn drain_final_pings() {
    loop {
        let next = {
            let Ok(mut q) = final_ping_queue().lock() else {
                return;
            };
            let Some(job) = q.pending.pop_front() else {
                q.running = false;
                return;
            };
            job
        };
        let mut headers = Vec::with_capacity(2);
        headers.push(("Authorization".to_owned(), format!("Bearer {}", next.token)));
        if !next.user_agent.is_empty() {
            headers.push(("User-Agent".to_owned(), next.user_agent));
        }
        let res = fetch_async("GET", &next.url, &headers, &[], 64 * 1024, None).await;
        let st = if res.error.is_empty() { res.status } else { 0 };
        if !(200..300).contains(&st) {
            log_msg(&format!(
                "history: final watchtime {} {:.0}-{:.0} s -> failed (http {st})",
                next.video_id,
                (next.span_start_ms as f64) / 1000.0,
                (next.span_end_ms as f64) / 1000.0
            ));
        }
    }
}

pub struct WatchReporter {
    cancel: CancelHandle,
    done: Arc<(Mutex<bool>, Condvar)>,
}

impl WatchReporter {
    pub fn start(
        video_id: String,
        length_ms: i64,
        position_fn: Box<dyn Fn() -> i64 + Send + Sync>,
        sts_fn: Box<dyn Fn() -> i32 + Send + Sync>,
        initial: TrackingUrls,
    ) -> Self {
        let cancel = CancelHandle::new();
        let done = Arc::new((Mutex::new(false), Condvar::new()));
        let cancel_c = cancel.clone();
        let done_c = Arc::clone(&done);
        let pos_fn: Arc<dyn Fn() -> i64 + Send + Sync> = Arc::from(position_fn);
        let sts_arc: Arc<dyn Fn() -> i32 + Send + Sync> = Arc::from(sts_fn);
        runtime().spawn(async move {
            let _guard = DoneGuard(done_c);
            run_loop(&video_id, length_ms, pos_fn, sts_arc, initial, &cancel_c).await;
        });
        Self { cancel, done }
    }
}

impl Drop for WatchReporter {
    fn drop(&mut self) {
        self.cancel.abort();
        let (mu, cv) = &*self.done;
        if let Ok(mut g) = mu.lock() {
            while !*g {
                let Ok(next) = cv.wait(g) else {
                    break;
                };
                g = next;
            }
        }
    }
}

#[allow(clippy::too_many_lines, clippy::cast_precision_loss)]
async fn run_loop(
    video_id: &str,
    length_ms: i64,
    position_fn: Arc<dyn Fn() -> i64 + Send + Sync>,
    sts_fn: Arc<dyn Fn() -> i32 + Send + Sync>,
    initial: TrackingUrls,
    cancel: &CancelHandle,
) {
    let token = access_token_async(cancel).await;
    if token.is_empty() || cancel.is_aborted() {
        return;
    }
    let tr = if initial.playback.is_empty() {
        match fetch_tracking_urls_async(video_id, &token, sts_fn, cancel).await {
            Ok(urls) => urls,
            Err(diag) => {
                log_msg(&format!(
                    "history: no tracking URLs for {video_id} ({diag})"
                ));
                return;
            }
        }
    } else {
        initial
    };
    if cancel.is_aborted() {
        return;
    }

    let cpn = make_cpn();
    let cname = if tr.client_name.is_empty() {
        remote_config::str_path(&["innertube", "browse", "clientName"], "")
    } else {
        tr.client_name
    };
    let version = if tr.client_version.is_empty() {
        remote_config::str_path(&["innertube", "browse", "clientVersion"], "")
    } else {
        tr.client_version
    };
    let ua = if tr.user_agent.is_empty() {
        remote_config::str_path(&["innertube", "browse", "userAgent"], "")
    } else {
        tr.user_agent
    };

    let mut pf = vec![
        ("ver", "2".to_owned()),
        ("cpn", cpn.clone()),
        ("cmt", "0".to_owned()),
        ("el", "detailpage".to_owned()),
    ];
    add_client(&mut pf, &cname, &version);
    pf.push(("rt", "0.000".to_owned()));
    pf.push(("fs", "0".to_owned()));
    pf.push(("muted", "0".to_owned()));
    pf.push(("volume", "100".to_owned()));

    let pb_status = ping_async(&stats_url(&tr.playback, &pf), &token, &ua, Some(cancel)).await;
    if !(200..300).contains(&pb_status) {
        log_msg(&format!(
            "history: playback ping {video_id} -> failed (http {pb_status})"
        ));
    }

    let started = Instant::now();
    let mut span_start: i64 = -1;
    let mut last: i64 = -1;
    let mut waited = 0;

    while !cancel.is_aborted() {
        let final_report = wait_500ms_or_cancel(cancel).await;
        let pos = position_fn();
        if pos >= 0 {
            if span_start < 0 || pos < last || pos - last > 5000 {
                span_start = pos;
            }
            last = pos;
        }
        waited += 1;
        if waited < 40 && !final_report {
            continue;
        }
        waited = 0;
        if span_start < 0 || (last <= span_start && !final_report) {
            continue;
        }
        if tr.watchtime.is_empty() {
            continue;
        }
        let tok = access_token_async(cancel).await;
        if tok.is_empty() {
            return;
        }
        let elapsed = started.elapsed().as_secs_f64();
        let mut wf = vec![
            ("ver", "2".to_owned()),
            ("cpn", cpn.clone()),
            ("st", seconds_text((span_start as f64) / 1000.0)),
            ("et", seconds_text((last as f64) / 1000.0)),
            ("cmt", seconds_text((last as f64) / 1000.0)),
            ("len", seconds_text((length_ms as f64) / 1000.0)),
            ("el", "detailpage".to_owned()),
            (
                "state",
                if final_report { "paused" } else { "playing" }.to_owned(),
            ),
        ];
        if final_report {
            wf.push(("final", "1".to_owned()));
        }
        add_client(&mut wf, &cname, &version);
        wf.push(("rt", seconds_text(elapsed)));
        wf.push(("muted", "0".to_owned()));
        wf.push(("volume", "100".to_owned()));
        let final_url = stats_url(&tr.watchtime, &wf);

        if final_report {
            // Send the final resume-point ping via a bounded async FIFO queue without blocking
            // Player teardown or holding threads from Tokio's DNS blocking pool.
            enqueue_final_ping(FinalPingJob {
                video_id: video_id.to_owned(),
                url: final_url,
                token: tok,
                user_agent: ua.clone(),
                span_start_ms: span_start,
                span_end_ms: last,
            });
            break;
        }
        let wt_status = ping_async(&final_url, &tok, &ua, Some(cancel)).await;
        if !(200..300).contains(&wt_status) {
            log_msg(&format!(
                "history: watchtime {video_id} {:.0}-{:.0} s -> failed (http {wt_status})",
                (span_start as f64) / 1000.0,
                (last as f64) / 1000.0
            ));
        }
        span_start = last;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn stats_url_replaces_fields_and_drops_fexp() {
        let base = "https://s.youtube.com/api/stats/watchtime?ns=yt&fexp=1234&cmt=0";
        let out = stats_url(
            base,
            &[("cmt", "12.500".to_owned()), ("cpn", "abc".to_owned())],
        );
        assert_eq!(
            out,
            "https://s.youtube.com/api/stats/watchtime?ns=yt&cmt=12.500&cpn=abc"
        );
        assert_eq!(
            account_host(&out),
            "https://www.youtube.com/api/stats/watchtime?ns=yt&cmt=12.500&cpn=abc"
        );
    }

    #[test]
    fn seconds_text_uses_dot_decimal() {
        assert_eq!(seconds_text(12.3456), "12.346");
        assert_eq!(seconds_text(-5.0), "0.000");
        assert_eq!(seconds_text(0.05), "0.050");
    }

    #[test]
    fn watch_reporter_async_teardown_is_fast() {
        let t0 = Instant::now();
        let reporter = WatchReporter::start(
            "vid12345678".to_owned(),
            60_000,
            Box::new(|| -1),
            Box::new(|| 0),
            TrackingUrls::default(),
        );
        drop(reporter);
        assert!(t0.elapsed() < Duration::from_millis(500));
    }
}
