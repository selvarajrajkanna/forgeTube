//! Multiplexed HTTP/2 thumbnail & avatar fetcher with bounded disk + in-memory LRU cache.
//!
//! Fetches `i.ytimg.com` / `yt3.ggpht.com` images over the shared warm Rust HTTP/2 + TLS 1.3 pool
//! instead of `DALi`'s cold `libcurl` pool, and caches compressed bytes as local files so `DALi`'s
//! NEON `libjpeg-turbo` / WebP decoder reads straight from disk on scroll-back with zero network RTT.

use std::collections::HashMap;
use std::fmt::Write as _;
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::SystemTime;

use tokio::sync::{Semaphore, watch};

use crate::fetch::fetch_async;
use crate::net_core::{CancelHandle, prof_count, runtime};
use crate::tls;

const MAX_CACHE_BYTES: u64 = 16 * 1024 * 1024;
const MAX_CACHE_ENTRIES: usize = 1024;
const MAX_THUMB_BYTES: usize = 2 * 1024 * 1024;
const MAX_CONCURRENT_FETCHES: usize = 8;

#[derive(Clone)]
struct CacheEntry {
    path: String,
    size: u64,
    last_used: u64,
}

struct ThumbCache {
    dir: Option<PathBuf>,
    entries: HashMap<String, CacheEntry>,
    total_bytes: u64,
    seq: u64,
    max_bytes: u64,
    max_entries: usize,
}

impl ThumbCache {
    fn new(max_bytes: u64, max_entries: usize) -> Self {
        Self {
            dir: None,
            entries: HashMap::new(),
            total_bytes: 0,
            seq: 0,
            max_bytes,
            max_entries,
        }
    }

    fn init(&mut self, cache_root: &Path) {
        let dir = cache_root.join("thumbs");
        if fs::create_dir_all(&dir).is_err() {
            return;
        }
        self.dir = Some(dir.clone());
        self.entries.clear();
        self.total_bytes = 0;

        let mut loaded: Vec<(SystemTime, String, String, u64)> = Vec::new();
        if let Ok(rd) = fs::read_dir(&dir) {
            for entry in rd.flatten() {
                let path = entry.path();
                let Some(fname) = path.file_name().and_then(|s| s.to_str()) else {
                    continue;
                };
                if path
                    .extension()
                    .is_some_and(|ext| ext.eq_ignore_ascii_case("tmp"))
                {
                    let _ = fs::remove_file(&path);
                    continue;
                }
                let Ok(meta) = entry.metadata() else {
                    continue;
                };
                if !meta.is_file() {
                    continue;
                }
                let Some((stem, _ext)) = fname.rsplit_once('.') else {
                    let _ = fs::remove_file(&path);
                    continue;
                };
                let size = meta.len();
                if size == 0 || size > MAX_THUMB_BYTES as u64 {
                    let _ = fs::remove_file(&path);
                    continue;
                }
                let mtime = meta.modified().unwrap_or(SystemTime::UNIX_EPOCH);
                loaded.push((
                    mtime,
                    stem.to_owned(),
                    path.to_string_lossy().into_owned(),
                    size,
                ));
            }
        }
        loaded.sort_by_key(|(mtime, _, _, _)| *mtime);
        for (_, key, path, size) in loaded {
            self.seq = self.seq.saturating_add(1);
            let seq = self.seq;
            self.total_bytes = self.total_bytes.saturating_add(size);
            self.entries.insert(
                key,
                CacheEntry {
                    path,
                    size,
                    last_used: seq,
                },
            );
        }
        self.evict_if_needed();
    }

    fn get(&mut self, key: &str) -> Option<String> {
        let entry = self.entries.get_mut(key)?;
        self.seq = self.seq.saturating_add(1);
        entry.last_used = self.seq;
        Some(entry.path.clone())
    }

    fn insert(&mut self, key: String, path: String, size: u64) {
        if let Some(old) = self.entries.remove(&key) {
            self.total_bytes = self.total_bytes.saturating_sub(old.size);
            if old.path != path {
                let _ = fs::remove_file(&old.path);
            }
        }
        self.seq = self.seq.saturating_add(1);
        let seq = self.seq;
        self.total_bytes = self.total_bytes.saturating_add(size);
        self.entries.insert(
            key,
            CacheEntry {
                path,
                size,
                last_used: seq,
            },
        );
        self.evict_if_needed();
    }

    fn evict_if_needed(&mut self) {
        while self.total_bytes > self.max_bytes || self.entries.len() > self.max_entries {
            let Some(oldest_key) = self
                .entries
                .iter()
                .min_by_key(|(_, e)| e.last_used)
                .map(|(k, _)| k.clone())
            else {
                break;
            };
            if let Some(removed) = self.entries.remove(&oldest_key) {
                self.total_bytes = self.total_bytes.saturating_sub(removed.size);
                let _ = fs::remove_file(&removed.path);
            }
        }
    }
}

type InFlightTx = watch::Sender<Option<Option<String>>>;

struct ThumbState {
    cache: Mutex<ThumbCache>,
    in_flight: Mutex<HashMap<String, InFlightTx>>,
    sem: Arc<Semaphore>,
    tmp_seq: AtomicU64,
}

fn state() -> &'static ThumbState {
    static STATE: OnceLock<ThumbState> = OnceLock::new();
    STATE.get_or_init(|| ThumbState {
        cache: Mutex::new(ThumbCache::new(MAX_CACHE_BYTES, MAX_CACHE_ENTRIES)),
        in_flight: Mutex::new(HashMap::new()),
        sem: Arc::new(Semaphore::new(MAX_CONCURRENT_FETCHES)),
        tmp_seq: AtomicU64::new(1),
    })
}

fn url_key(url: &str) -> String {
    let hash = tls::sha256(url.as_bytes());
    let mut key = String::with_capacity(20);
    for &b in &hash[..10] {
        let _ = write!(key, "{b:02x}");
    }
    key
}

fn sniff_image_ext(data: &[u8]) -> Option<&'static str> {
    if data.len() < 12 {
        return None;
    }
    if data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF {
        return Some("jpg");
    }
    if data.starts_with(b"\x89PNG\r\n\x1a\n") {
        return Some("png");
    }
    if data.starts_with(b"RIFF") && &data[8..12] == b"WEBP" {
        return Some("webp");
    }
    if data.starts_with(b"GIF87a") || data.starts_with(b"GIF89a") {
        return Some("gif");
    }
    if &data[4..8] == b"ftyp" {
        return Some("avif");
    }
    None
}

fn is_fetchable_url(url: &str) -> bool {
    url.starts_with("https://") || url.starts_with("http://")
}

/// Initializes the disk-backed thumbnail LRU cache under `<cache_dir>/thumbs`.
pub fn init(cache_dir: &str) {
    if cache_dir.is_empty() {
        return;
    }
    if let Ok(mut g) = state().cache.lock() {
        g.init(Path::new(cache_dir));
    }
}

/// Fast O(1) in-memory cache lookup. Returns the local file path if already cached.
pub fn try_cached(url: &str) -> Option<String> {
    if !is_fetchable_url(url) {
        return None;
    }
    let key = url_key(url);
    let hit = state().cache.lock().ok()?.get(&key);
    if hit.is_some() {
        prof_count(c"thumb.hit", 1);
    }
    hit
}

/// Fetches a thumbnail over the shared HTTP/2 pool (coalescing concurrent requests) and caches it.
pub fn fetch_blocking(url: &str, cancel: Option<&CancelHandle>) -> Option<String> {
    if !is_fetchable_url(url) {
        return None;
    }
    if let Some(path) = try_cached(url) {
        return Some(path);
    }
    runtime().block_on(fetch_cached_async(url, cancel))
}

/// Fire-and-forget background prefetch over the shared HTTP/2 pool.
pub fn prefetch(url: &str) {
    if !is_fetchable_url(url) {
        return;
    }
    let key = url_key(url);
    {
        let Ok(g) = state().cache.lock() else {
            return;
        };
        if g.dir.is_none() || g.entries.contains_key(&key) {
            return;
        }
    }
    if let Ok(g) = state().in_flight.lock()
        && g.contains_key(&key)
    {
        return;
    }
    let owned = url.to_owned();
    runtime().spawn(async move {
        let _ = fetch_cached_async(&owned, None).await;
    });
}

async fn fetch_cached_async(url: &str, cancel: Option<&CancelHandle>) -> Option<String> {
    let key = url_key(url);
    let dir = {
        let mut g = state().cache.lock().ok()?;
        if let Some(path) = g.get(&key) {
            prof_count(c"thumb.hit", 1);
            return Some(path);
        }
        g.dir.clone()?
    };

    // Coalesce concurrent requests for the same URL (e.g. shared channel avatars or prefetch + Fill).
    let (leader_tx, mut waiter_rx) = {
        let mut inflight = state().in_flight.lock().ok()?;
        if let Some(tx) = inflight.get(&key) {
            (None, Some(tx.subscribe()))
        } else {
            let (tx, _rx) = watch::channel(None);
            inflight.insert(key.clone(), tx.clone());
            (Some(tx), None)
        }
    };

    if let Some(ref mut rx) = waiter_rx {
        loop {
            if let Some(res) = rx.borrow().clone() {
                return res;
            }
            if let Some(c) = cancel {
                let tok = c.token();
                tokio::select! {
                    biased;
                    () = tok.cancelled() => return None,
                    changed = rx.changed() => {
                        if changed.is_err() {
                            return try_cached(url);
                        }
                    }
                }
            } else if rx.changed().await.is_err() {
                return try_cached(url);
            }
        }
    }

    let tx = leader_tx?;
    let result = download_and_store(url, &key, &dir, cancel).await;
    if let Ok(mut inflight) = state().in_flight.lock() {
        inflight.remove(&key);
    }
    let _ = tx.send(Some(result.clone()));
    result
}

async fn download_and_store(
    url: &str,
    key: &str,
    dir: &Path,
    cancel: Option<&CancelHandle>,
) -> Option<String> {
    let _permit = if let Some(c) = cancel {
        let tok = c.token();
        tokio::select! {
            biased;
            () = tok.cancelled() => return None,
            p = state().sem.clone().acquire_owned() => p.ok()?,
        }
    } else {
        state().sem.clone().acquire_owned().await.ok()?
    };

    let resp = fetch_async("GET", url, &[], &[], MAX_THUMB_BYTES, cancel).await;
    if resp.status != 200 || resp.body.is_empty() {
        return None;
    }
    let ext = sniff_image_ext(&resp.body)?;
    let size = resp.body.len() as u64;
    let final_path = dir.join(format!("{key}.{ext}"));
    let tmp_id = state().tmp_seq.fetch_add(1, Ordering::Relaxed);
    let tmp_path = dir.join(format!("{key}.{tmp_id}.tmp"));
    let body = resp.body;
    let write_final = final_path.clone();

    let wrote = tokio::task::spawn_blocking(move || -> bool {
        if fs::write(&tmp_path, &body).is_err() {
            let _ = fs::remove_file(&tmp_path);
            return false;
        }
        if fs::rename(&tmp_path, &write_final).is_err() {
            let _ = fs::remove_file(&tmp_path);
            return false;
        }
        true
    })
    .await
    .unwrap_or(false);

    if !wrote {
        return None;
    }

    let path_str = final_path.to_string_lossy().into_owned();
    if let Ok(mut g) = state().cache.lock() {
        g.insert(key.to_owned(), path_str.clone(), size);
    }
    prof_count(c"thumb.miss", 1);
    Some(path_str)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp_dir(name: &str) -> PathBuf {
        let dir =
            std::env::temp_dir().join(format!("omega-thumb-test-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).expect("create temp dir");
        dir
    }

    #[test]
    fn magic_ext_detects_formats_and_rejects_html() {
        let mut jpg = vec![0xFF, 0xD8, 0xFF, 0xE0];
        jpg.resize(32, 0);
        assert_eq!(sniff_image_ext(&jpg), Some("jpg"));

        let mut png = b"\x89PNG\r\n\x1a\n".to_vec();
        png.resize(32, 0);
        assert_eq!(sniff_image_ext(&png), Some("png"));

        let mut webp = b"RIFF\x00\x00\x00\x00WEBP".to_vec();
        webp.resize(32, 0);
        assert_eq!(sniff_image_ext(&webp), Some("webp"));

        assert_eq!(sniff_image_ext(b"<html><body>404</body></html>"), None);
        assert_eq!(sniff_image_ext(b"short"), None);
    }

    #[test]
    fn lru_cache_evicts_oldest_over_byte_and_entry_limits() {
        let root = temp_dir("lru");
        let thumbs = root.join("thumbs");
        fs::create_dir_all(&thumbs).unwrap();

        let mut cache = ThumbCache::new(100, 2);
        cache.dir = Some(thumbs.clone());

        let p1 = thumbs.join("a.jpg");
        let p2 = thumbs.join("b.jpg");
        let p3 = thumbs.join("c.jpg");
        fs::write(&p1, vec![1u8; 40]).unwrap();
        fs::write(&p2, vec![2u8; 40]).unwrap();
        fs::write(&p3, vec![3u8; 40]).unwrap();

        cache.insert("a".into(), p1.to_string_lossy().into_owned(), 40);
        cache.insert("b".into(), p2.to_string_lossy().into_owned(), 40);
        // Touch "a" so "b" becomes the LRU entry.
        assert!(cache.get("a").is_some());
        cache.insert("c".into(), p3.to_string_lossy().into_owned(), 40);

        assert!(cache.entries.contains_key("a"));
        assert!(!cache.entries.contains_key("b"));
        assert!(cache.entries.contains_key("c"));
        assert!(p1.exists());
        assert!(!p2.exists());
        assert!(p3.exists());

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn init_loads_existing_files_and_cleans_tmp_files() {
        let root = temp_dir("init");
        let thumbs = root.join("thumbs");
        fs::create_dir_all(&thumbs).unwrap();

        let good = thumbs.join("0123456789abcdef0123.jpg");
        let stale_tmp = thumbs.join("deadbeef.1.tmp");
        fs::write(&good, vec![0xFFu8; 64]).unwrap();
        fs::write(&stale_tmp, vec![0u8; 16]).unwrap();

        let mut cache = ThumbCache::new(MAX_CACHE_BYTES, MAX_CACHE_ENTRIES);
        cache.init(&root);

        assert!(cache.get("0123456789abcdef0123").is_some());
        assert!(!stale_tmp.exists());
        assert_eq!(cache.total_bytes, 64);

        let _ = fs::remove_dir_all(&root);
    }
}
