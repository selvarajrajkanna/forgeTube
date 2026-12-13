//! Google OAuth 2.0 device flow, multi-account store, and single-flight token refresh.

use std::fmt::Write as _;
use std::fs;
use std::path::Path;
use std::sync::{Condvar, Mutex, OnceLock};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

use crate::fetch::fetch_blocking;
use crate::net_core::{CancelHandle, log_msg};
use crate::remote_config;

const DEVICE_CODE_URL: &str = "https://oauth2.googleapis.com/device/code";
const TOKEN_URL: &str = "https://oauth2.googleapis.com/token";
const TV_PAGE: &str = "https://www.youtube.com/tv";

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct DeviceCode {
    pub device_code: String,
    pub user_code: String,
    pub verification_url: String,
    pub interval_s: i32,
    pub expires_in_s: i32,
}

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PollResult {
    Pending = 0,
    SlowDown = 1,
    Done = 2,
    Denied = 3,
    Expired = 4,
    Failed = 5,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct Account {
    #[serde(default)]
    pub id: String,
    #[serde(default)]
    pub refresh_token: String,
    #[serde(default)]
    pub client_id: String,
    #[serde(default)]
    pub client_secret: String,
    #[serde(default)]
    pub name: String,
    #[serde(default)]
    pub handle: String,
    #[serde(default)]
    pub photo: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub access_token: String,
    #[serde(
        rename = "access_expires_at",
        default,
        skip_serializing_if = "is_nonpositive_i64"
    )]
    pub access_expires_epoch: i64,
}

#[allow(clippy::trivially_copy_pass_by_ref)]
const fn is_nonpositive_i64(v: &i64) -> bool {
    *v <= 0
}

#[derive(Serialize, Deserialize)]
struct AccountStoreFile {
    #[serde(default)]
    v: i32,
    #[serde(default)]
    active: String,
    #[serde(default)]
    accounts: Vec<Account>,
}

#[derive(Deserialize)]
struct LegacyAuthFile {
    #[serde(default)]
    refresh_token: String,
    #[serde(default)]
    client_id: String,
    #[serde(default)]
    client_secret: String,
}

#[derive(Deserialize, Default)]
struct DeviceCodeResp {
    #[serde(default)]
    device_code: String,
    #[serde(default)]
    user_code: String,
    #[serde(default)]
    verification_url: String,
    interval: Option<i32>,
    expires_in: Option<i32>,
    #[serde(default)]
    error: String,
    #[serde(default)]
    error_description: String,
}

#[derive(Deserialize, Default)]
struct TokenResp {
    #[serde(default)]
    refresh_token: String,
    #[serde(default)]
    access_token: String,
    expires_in: Option<i32>,
    #[serde(default)]
    error: String,
    #[serde(default)]
    error_description: String,
}

#[derive(Default)]
struct AuthInner {
    identity_loading: bool,
    token_loading: bool,
    store_path: String,
    legacy_path: String,
    client_id: String,
    client_secret: String,
    accounts: Vec<Account>,
    active_id: String,
    access_token: String,
    access_expires_at: Option<Instant>,
}

struct AuthStore {
    mu: Mutex<AuthInner>,
    cv: Condvar,
}

fn shared_store() -> &'static AuthStore {
    static STORE: OnceLock<AuthStore> = OnceLock::new();
    STORE.get_or_init(|| AuthStore {
        mu: Mutex::new(AuthInner::default()),
        cv: Condvar::new(),
    })
}

fn tv_user_agent() -> String {
    remote_config::str_path(&["oauth", "userAgent"], "")
}

fn fallback_id() -> String {
    remote_config::str_path(&["oauth", "fallbackClientId"], "")
}

fn fallback_secret() -> String {
    remote_config::str_path(&["oauth", "fallbackClientSecret"], "")
}

pub fn form_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for b in s.bytes() {
        if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.' | b'~') {
            out.push(char::from(b));
        } else {
            let _ = write!(&mut out, "%{b:02X}");
        }
    }
    out
}

fn now_epoch_s() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .ok()
        .and_then(|d| i64::try_from(d.as_secs()).ok())
        .unwrap_or(0)
}

fn dir_of(path: &str) -> String {
    path.rfind('/')
        .map_or_else(String::new, |idx| path[..=idx].to_owned())
}

fn oauth_err_msg(err_desc: &str, err_code: &str, status: i32) -> String {
    if !err_desc.is_empty() {
        return err_desc.to_owned();
    }
    if !err_code.is_empty() {
        return err_code.to_owned();
    }
    format!("http {status}")
}

fn post_form(
    url: &str,
    body: &str,
    cancel: Option<&CancelHandle>,
) -> Result<(i32, Vec<u8>), String> {
    let headers = [
        (
            "Content-Type".to_owned(),
            "application/x-www-form-urlencoded".to_owned(),
        ),
        ("User-Agent".to_owned(), tv_user_agent()),
    ];
    let res = fetch_blocking(
        "POST",
        url,
        &headers,
        body.as_bytes(),
        4 * 1024 * 1024,
        cancel,
    );
    if !res.error.is_empty() {
        return Err(res.error);
    }
    Ok((res.status, res.body))
}

fn scrape_identity() -> Result<(String, String), String> {
    let headers = [("User-Agent".to_owned(), tv_user_agent())];
    let page = fetch_blocking("GET", TV_PAGE, &headers, &[], 16 * 1024 * 1024, None);
    if !page.error.is_empty() || !(200..300).contains(&page.status) {
        let detail = if page.error.is_empty() {
            format!("http {}", page.status)
        } else {
            page.error
        };
        return Err(format!("tv page: {detail}"));
    }
    let page_str = String::from_utf8_lossy(&page.body);
    let at = page_str
        .find("id=\"base-js\"")
        .ok_or_else(|| "base-js not found".to_owned())?;
    let src_rel = page_str[at..]
        .find("src=\"")
        .ok_or_else(|| "base-js not found".to_owned())?;
    let src_start = at + src_rel + 5;
    let src_len = page_str[src_start..]
        .find('"')
        .filter(|&n| n > 0)
        .ok_or_else(|| "base-js src malformed".to_owned())?;
    let raw_url = &page_str[src_start..src_start + src_len];
    let bundle_url = if raw_url.starts_with("//") {
        format!("https:{raw_url}")
    } else if raw_url.starts_with('/') {
        format!("https://www.youtube.com{raw_url}")
    } else {
        raw_url.to_owned()
    };

    let bundle = fetch_blocking("GET", &bundle_url, &headers, &[], 32 * 1024 * 1024, None);
    if !bundle.error.is_empty() || !(200..300).contains(&bundle.status) {
        return Err(format!("base-js: http {}", bundle.status));
    }
    let bstr = String::from_utf8_lossy(&bundle.body);
    let marker = "clientId:\"";
    let c = bstr
        .find(marker)
        .ok_or_else(|| "clientId not found".to_owned())?;
    let id_start = c + marker.len();
    let id_len = bstr[id_start..]
        .find('"')
        .filter(|&n| n > 0)
        .ok_or_else(|| "client secret not found".to_owned())?;
    let id_end = id_start + id_len;
    let key_rel = bstr[id_end..]
        .find(":\"")
        .ok_or_else(|| "client secret not found".to_owned())?;
    let secret_start = id_end + key_rel + 2;
    let secret_len = bstr[secret_start..]
        .find('"')
        .filter(|&n| n > 0)
        .ok_or_else(|| "client secret malformed".to_owned())?;
    let id = bstr[id_start..id_end].to_owned();
    let secret = bstr[secret_start..secret_start + secret_len].to_owned();
    Ok((id, secret))
}

impl AuthInner {
    fn active(&self) -> Option<&Account> {
        self.accounts.iter().find(|a| a.id == self.active_id)
    }

    fn next_id(&self) -> String {
        let max = self
            .accounts
            .iter()
            .filter_map(|a| a.id.parse::<i32>().ok())
            .max()
            .unwrap_or(0);
        (max + 1).to_string()
    }

    fn load_active_token(&mut self) {
        self.access_token.clear();
        self.access_expires_at = None;
        let Some(a) = self.active() else {
            return;
        };
        if a.access_token.is_empty() || a.access_expires_epoch <= 0 {
            return;
        }
        let now = now_epoch_s();
        let rem = a.access_expires_epoch - now;
        if now > 1_700_000_000 && rem > 60 && rem <= 7200 {
            self.access_token = a.access_token.clone();
            self.access_expires_at =
                Some(Instant::now() + Duration::from_secs(rem.cast_unsigned()));
        }
    }

    fn save(&self) {
        if self.store_path.is_empty() {
            return;
        }
        let file = AccountStoreFile {
            v: 2,
            active: self.active_id.clone(),
            accounts: self.accounts.clone(),
        };
        let Ok(payload) = serde_json::to_vec(&file) else {
            return;
        };
        let tmp = format!("{}.tmp", self.store_path);
        if fs::write(&tmp, &payload).is_ok() {
            let _ = fs::rename(&tmp, &self.store_path);
        }
    }

    fn load_store(&mut self) {
        if let Ok(raw) = fs::read(&self.store_path) {
            if let Ok(store) = serde_json::from_slice::<AccountStoreFile>(&raw)
                && !store.accounts.is_empty()
            {
                for acc in store.accounts {
                    if !acc.id.is_empty() && !acc.refresh_token.is_empty() {
                        self.accounts.push(acc);
                    }
                }
                self.active_id = store.active;
            } else if let Ok(legacy) = serde_json::from_slice::<LegacyAuthFile>(&raw)
                && !legacy.refresh_token.is_empty()
            {
                let acc = Account {
                    id: "1".to_owned(),
                    refresh_token: legacy.refresh_token,
                    client_id: legacy.client_id,
                    client_secret: legacy.client_secret,
                    ..Account::default()
                };
                self.active_id.clone_from(&acc.id);
                self.accounts.push(acc);
                self.save();
            }
        } else if Path::new(&self.legacy_path).exists()
            && let Ok(raw) = fs::read(&self.legacy_path)
            && let Ok(legacy) = serde_json::from_slice::<LegacyAuthFile>(&raw)
            && !legacy.refresh_token.is_empty()
        {
            let acc = Account {
                id: "1".to_owned(),
                refresh_token: legacy.refresh_token,
                client_id: legacy.client_id,
                client_secret: legacy.client_secret,
                ..Account::default()
            };
            self.active_id.clone_from(&acc.id);
            self.accounts.push(acc);
            self.save();
        }

        if self.active().is_none() {
            self.active_id = self
                .accounts
                .first()
                .map_or_else(String::new, |a| a.id.clone());
        }
        self.load_active_token();
    }
}

pub fn init(store_path: &str) {
    let store = shared_store();
    if let Ok(mut g) = store.mu.lock() {
        store_path.clone_into(&mut g.store_path);
        g.legacy_path = format!("{}auth.json", dir_of(store_path));
        g.accounts.clear();
        g.active_id.clear();
        g.access_token.clear();
        g.access_expires_at = None;
        g.load_store();
    }
}

fn ensure_identity(cancel: Option<&CancelHandle>) -> Option<(String, String)> {
    let store = shared_store();
    {
        let mut g = store.mu.lock().ok()?;
        while g.identity_loading {
            if cancel.is_some_and(CancelHandle::is_aborted) {
                return None;
            }
            let (next, _) = store.cv.wait_timeout(g, Duration::from_millis(100)).ok()?;
            g = next;
        }
        if !g.client_id.is_empty() {
            return Some((g.client_id.clone(), g.client_secret.clone()));
        }
        if cancel.is_some_and(CancelHandle::is_aborted) {
            return None;
        }
        g.identity_loading = true;
    }

    let (scraped_id, scraped_secret) = match scrape_identity() {
        Ok(pair) => pair,
        Err(e) => {
            log_msg(&format!("auth: {e}, using fallback client id"));
            (fallback_id(), fallback_secret())
        }
    };

    let pair = {
        let mut g = store.mu.lock().ok()?;
        if g.client_id.is_empty() {
            g.client_id = scraped_id;
            g.client_secret = scraped_secret;
        }
        g.identity_loading = false;
        let out = (g.client_id.clone(), g.client_secret.clone());
        store.cv.notify_all();
        out
    };
    if cancel.is_some_and(CancelHandle::is_aborted) {
        None
    } else {
        Some(pair)
    }
}

pub fn begin(cancel: Option<&CancelHandle>) -> Result<DeviceCode, String> {
    let Some((cid, _)) = ensure_identity(cancel) else {
        return Err("cancelled".to_owned());
    };
    let scope = remote_config::str_path(&["oauth", "scope"], "");
    let body = format!(
        "client_id={}&scope={}",
        form_escape(&cid),
        form_escape(&scope)
    );
    let (status, raw) = post_form(DEVICE_CODE_URL, &body, cancel)?;
    let resp: DeviceCodeResp = serde_json::from_slice(&raw).unwrap_or_default();
    if status != 200 || resp.device_code.is_empty() {
        return Err(oauth_err_msg(&resp.error_description, &resp.error, status));
    }
    Ok(DeviceCode {
        device_code: resp.device_code,
        user_code: resp.user_code,
        verification_url: if resp.verification_url.is_empty() {
            "https://www.google.com/device".to_owned()
        } else {
            resp.verification_url
        },
        interval_s: resp.interval.unwrap_or(5),
        expires_in_s: resp.expires_in.unwrap_or(1800),
    })
}

pub fn poll(device_code: &str, cancel: Option<&CancelHandle>) -> (PollResult, String) {
    let Some((cid, csec)) = ensure_identity(cancel) else {
        return (PollResult::Failed, String::new());
    };
    let body = format!(
        "client_id={}&client_secret={}&device_code={}&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code",
        form_escape(&cid),
        form_escape(&csec),
        form_escape(device_code)
    );
    let (status, raw) = match post_form(TOKEN_URL, &body, cancel) {
        Ok(r) => r,
        Err(e) => return (PollResult::Failed, e),
    };
    let resp: TokenResp = serde_json::from_slice(&raw).unwrap_or_default();
    if status == 200 && !resp.refresh_token.is_empty() {
        let store = shared_store();
        if let Ok(mut g) = store.mu.lock() {
            let ttl = (resp.expires_in.unwrap_or(3600) - 60).max(60);
            let exp_epoch = if resp.access_token.is_empty() {
                0
            } else {
                now_epoch_s() + i64::from(ttl)
            };
            let acc = Account {
                id: g.next_id(),
                refresh_token: resp.refresh_token,
                client_id: cid,
                client_secret: csec,
                access_token: resp.access_token.clone(),
                access_expires_epoch: exp_epoch,
                ..Account::default()
            };
            g.active_id.clone_from(&acc.id);
            g.access_token = resp.access_token;
            g.access_expires_at =
                Some(Instant::now() + Duration::from_secs(u64::from(ttl.cast_unsigned())));
            g.accounts.push(acc);
            g.save();
        }
        return (PollResult::Done, String::new());
    }
    match resp.error.as_str() {
        "authorization_pending" => (PollResult::Pending, String::new()),
        "slow_down" => (PollResult::SlowDown, String::new()),
        "access_denied" => (PollResult::Denied, String::new()),
        "expired_token" => (PollResult::Expired, String::new()),
        _ => (
            PollResult::Failed,
            oauth_err_msg(&resp.error_description, &resp.error, status),
        ),
    }
}

pub fn access_token(cancel: Option<&CancelHandle>) -> Result<String, String> {
    let store = shared_store();
    let (req_id, refresh_tok, cid, csec) = {
        let mut g = store
            .mu
            .lock()
            .map_err(|_| "auth lock poisoned".to_owned())?;
        while g.token_loading {
            if cancel.is_some_and(CancelHandle::is_aborted) {
                return Err("cancelled".to_owned());
            }
            let (next, _) = store
                .cv
                .wait_timeout(g, Duration::from_millis(100))
                .map_err(|_| "auth lock poisoned".to_owned())?;
            g = next;
        }
        let Some(a) = g.active() else {
            return Ok(String::new());
        };
        if a.refresh_token.is_empty() {
            return Ok(String::new());
        }
        if !g.access_token.is_empty() && g.access_expires_at.is_some_and(|exp| Instant::now() < exp)
        {
            return Ok(g.access_token.clone());
        }
        if cancel.is_some_and(CancelHandle::is_aborted) {
            return Err("cancelled".to_owned());
        }
        let id = a.id.clone();
        let rt = a.refresh_token.clone();
        let cid = if a.client_id.is_empty() {
            fallback_id()
        } else {
            a.client_id.clone()
        };
        let csec = if a.client_secret.is_empty() {
            fallback_secret()
        } else {
            a.client_secret.clone()
        };
        g.token_loading = true;
        (id, rt, cid, csec)
    };

    // Shared refresh: leaving a screen must not cancel another screen's token refresh.
    let body = format!(
        "grant_type=refresh_token&refresh_token={}&client_id={}&client_secret={}",
        form_escape(&refresh_tok),
        form_escape(&cid),
        form_escape(&csec)
    );
    let fetch_res = post_form(TOKEN_URL, &body, None);

    let mut g = store
        .mu
        .lock()
        .map_err(|_| "auth lock poisoned".to_owned())?;
    g.token_loading = false;
    store.cv.notify_all();

    let (status, raw) = fetch_res?;
    let resp: TokenResp = serde_json::from_slice(&raw).unwrap_or_default();
    if status == 200 && !resp.access_token.is_empty() {
        let ttl = (resp.expires_in.unwrap_or(3600) - 60).max(60);
        let exp_epoch = now_epoch_s() + i64::from(ttl);
        for a in &mut g.accounts {
            if a.id == req_id {
                a.access_token.clone_from(&resp.access_token);
                a.access_expires_epoch = exp_epoch;
                break;
            }
        }
        if g.active_id == req_id {
            g.access_token.clone_from(&resp.access_token);
            g.access_expires_at =
                Some(Instant::now() + Duration::from_secs(u64::from(ttl.cast_unsigned())));
        }
        g.save();
        if cancel.is_some_and(CancelHandle::is_aborted) {
            return Err("cancelled".to_owned());
        }
        return Ok(resp.access_token);
    }

    let err_msg = oauth_err_msg(&resp.error_description, &resp.error, status);
    if (status == 400 || status == 401) && resp.error == "invalid_grant" {
        log_msg(&format!(
            "auth: refresh rejected ({err_msg}), removing account"
        ));
        g.accounts.retain(|x| x.id != req_id);
        if g.active_id == req_id {
            g.active_id = g
                .accounts
                .first()
                .map_or_else(String::new, |a| a.id.clone());
            g.access_token.clear();
            g.access_expires_at = None;
        }
        g.save();
    }
    Err(err_msg)
}

pub fn signed_in() -> bool {
    shared_store()
        .mu
        .lock()
        .is_ok_and(|g| g.active().is_some_and(|a| !a.refresh_token.is_empty()))
}

pub fn sign_out() {
    if let Ok(mut g) = shared_store().mu.lock() {
        let cur = g.active_id.clone();
        g.accounts.retain(|a| a.id != cur);
        g.active_id = g
            .accounts
            .first()
            .map_or_else(String::new, |a| a.id.clone());
        g.load_active_token();
        g.save();
    }
}

pub fn accounts() -> Vec<Account> {
    shared_store()
        .mu
        .lock()
        .map_or_else(|_| Vec::new(), |g| g.accounts.clone())
}

pub fn active_id() -> String {
    shared_store()
        .mu
        .lock()
        .map_or_else(|_| String::new(), |g| g.active_id.clone())
}

pub fn switch_to(id: &str) -> bool {
    let Ok(mut g) = shared_store().mu.lock() else {
        return false;
    };
    if g.accounts.iter().any(|a| a.id == id) {
        id.clone_into(&mut g.active_id);
        g.load_active_token();
        g.save();
        return true;
    }
    false
}

pub fn cache_profile(id: &str, name: &str, handle: &str, photo: &str) {
    if let Ok(mut g) = shared_store().mu.lock() {
        for a in &mut g.accounts {
            if a.id == id {
                name.clone_into(&mut a.name);
                handle.clone_into(&mut a.handle);
                photo.clone_into(&mut a.photo);
                g.save();
                return;
            }
        }
    }
}

pub fn prefilled_verification_url(verification_url: &str, user_code: &str) -> String {
    let mut url = if verification_url.is_empty() {
        "https://www.google.com/device".to_owned()
    } else {
        verification_url.to_owned()
    };
    if !url.contains("://") {
        url = format!("https://{url}");
    }
    let sep = if url.contains('?') { '&' } else { '?' };
    format!("{url}{sep}user_code={}", form_escape(user_code))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn form_escape_and_prefilled_url_work() {
        assert_eq!(form_escape("A B+C~1"), "A%20B%2BC~1");
        assert_eq!(
            prefilled_verification_url("google.com/device", "ABCD-EFGH"),
            "https://google.com/device?user_code=ABCD-EFGH"
        );
        assert_eq!(
            prefilled_verification_url("https://example.com/dev?x=1", "12 34"),
            "https://example.com/dev?x=1&user_code=12%2034"
        );
    }
}
