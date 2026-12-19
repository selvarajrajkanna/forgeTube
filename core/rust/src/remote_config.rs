//! Runtime configuration (`remote-config.json`): built-in defaults merged with in-memory GitHub refresh.

use std::sync::{Mutex, OnceLock};
use std::time::Instant;

use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};

use crate::fetch::fetch_blocking;
use crate::net_core::{elapsed_us, log_msg, prof_us};

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
#[allow(clippy::struct_excessive_bools)]
pub struct ClientConfig {
    pub id: String,
    pub client_name: String,
    pub client_version: String,
    pub client_name_id: i32,
    pub user_agent: String,
    pub context_json: String,
    #[serde(skip)]
    pub context: Map<String, Value>,
    pub auth: String,
    pub enabled: bool,
    pub decipher: bool,
    pub sts_v8: bool,
}

impl ClientConfig {
    #[must_use]
    pub fn effective_id(&self) -> &str {
        if self.id.is_empty() {
            &self.client_name
        } else {
            &self.id
        }
    }
}

impl Default for ClientConfig {
    fn default() -> Self {
        Self {
            id: String::new(),
            client_name: String::new(),
            client_version: String::new(),
            client_name_id: 0,
            user_agent: String::new(),
            context_json: String::new(),
            context: Map::new(),
            auth: "never".to_owned(),
            enabled: true,
            decipher: false,
            sts_v8: false,
        }
    }
}

struct CfgState {
    root: Value,
    built_in_version: i64,
    language: String,
    region: String,
}

impl Default for CfgState {
    fn default() -> Self {
        Self {
            root: Value::Object(Map::new()),
            built_in_version: 0,
            language: "en".to_owned(),
            region: "IN".to_owned(),
        }
    }
}

fn state() -> &'static Mutex<CfgState> {
    static STATE: OnceLock<Mutex<CfgState>> = OnceLock::new();
    STATE.get_or_init(|| Mutex::new(CfgState::default()))
}

fn merge_value(base: &mut Value, over: Value) {
    match (base, over) {
        (Value::Object(bmap), Value::Object(omap)) => {
            for (k, v) in omap {
                match bmap.get_mut(&k) {
                    Some(existing) if existing.is_object() && v.is_object() => {
                        merge_value(existing, v);
                    }
                    _ => {
                        bmap.insert(k, v);
                    }
                }
            }
        }
        (slot, other) => *slot = other,
    }
}

fn lookup<'a>(root: &'a Value, path: &[&str]) -> Option<&'a Value> {
    let mut node = root;
    for &key in path {
        node = node.as_object()?.get(key)?;
    }
    Some(node)
}

fn val_i32(obj: &Map<String, Value>, key: &str, default: i32) -> i32 {
    let Some(v) = obj.get(key) else {
        return default;
    };
    if let Some(i) = v.as_i64() {
        return i32::try_from(i).unwrap_or(default);
    }
    if let Some(u) = v.as_u64() {
        return i32::try_from(u).unwrap_or(default);
    }
    if let Some(f) = v.as_f64() {
        #[allow(clippy::cast_possible_truncation)]
        return f as i32;
    }
    default
}

fn parse_client_cfg(val: Option<&Value>) -> ClientConfig {
    let Some(obj) = val.and_then(Value::as_object) else {
        return ClientConfig::default();
    };
    let client_name = obj
        .get("clientName")
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_owned();
    let raw_id = obj.get("id").and_then(Value::as_str).unwrap_or("");
    let id = if raw_id.is_empty() {
        client_name.clone()
    } else {
        raw_id.to_owned()
    };
    let (context, context_json) = match obj.get("context").and_then(Value::as_object) {
        Some(map) => (map.clone(), serde_json::to_string(map).unwrap_or_default()),
        None => (Map::new(), String::new()),
    };

    ClientConfig {
        id,
        client_name,
        client_version: obj
            .get("clientVersion")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_owned(),
        client_name_id: val_i32(obj, "clientNameId", 0),
        user_agent: obj
            .get("userAgent")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_owned(),
        context_json,
        context,
        auth: obj
            .get("auth")
            .and_then(Value::as_str)
            .unwrap_or("never")
            .to_owned(),
        enabled: obj.get("enabled").and_then(Value::as_bool).unwrap_or(true),
        decipher: obj
            .get("decipher")
            .and_then(Value::as_bool)
            .unwrap_or(false),
        sts_v8: obj.get("stsV8").and_then(Value::as_bool).unwrap_or(false),
    }
}

#[allow(clippy::cast_possible_truncation)]
fn val_i64(v: &Value) -> Option<i64> {
    v.as_i64()
        .or_else(|| v.as_f64().filter(|f| f.is_finite()).map(|f| f as i64))
}

pub fn init(default_json: &str) {
    let parsed: Value = serde_json::from_str(default_json)
        .ok()
        .filter(Value::is_object)
        .unwrap_or_else(|| Value::Object(Map::new()));
    let built_in_ver = parsed
        .as_object()
        .and_then(|o| o.get("version"))
        .and_then(val_i64)
        .unwrap_or(0);
    if let Ok(mut s) = state().lock() {
        s.built_in_version = built_in_ver;
        s.root = parsed;
    }
}

pub fn refresh() -> Result<(), String> {
    let t0 = Instant::now();
    let res = refresh_inner();
    prof_us(c"cfg.refresh", elapsed_us(t0));
    res
}

fn refresh_inner() -> Result<(), String> {
    let repo = str_path(&["updates", "repo"], "");
    if repo.is_empty() {
        return Err("no repo configured".to_owned());
    }
    let url = format!("https://raw.githubusercontent.com/{repo}/main/remote-config.json");
    let res = fetch_blocking("GET", &url, &[], &[], 4 * 1024 * 1024, None);
    if !res.error.is_empty() || !(200..300).contains(&res.status) {
        let detail = if res.error.is_empty() {
            format!("http {}", res.status)
        } else {
            res.error
        };
        return Err(format!("remote config: {detail}"));
    }
    let remote: Value = serde_json::from_slice(&res.body)
        .ok()
        .filter(Value::is_object)
        .ok_or_else(|| "remote config: invalid json".to_owned())?;

    let remote_ver = remote
        .as_object()
        .and_then(|o| o.get("version"))
        .and_then(val_i64)
        .unwrap_or(0);

    let mut s = state()
        .lock()
        .map_err(|_| "remote config: lock poisoned".to_owned())?;
    if remote_ver > 0 && s.built_in_version > 0 && remote_ver < s.built_in_version {
        log_msg(&format!(
            "remote config: ignoring older version {remote_ver} (built-in {})",
            s.built_in_version
        ));
        return Ok(());
    }
    if !s.root.is_object() {
        s.root = Value::Object(Map::new());
    }
    merge_value(&mut s.root, remote);
    Ok(())
}

pub fn str_path(path: &[&str], fallback: &str) -> String {
    let Ok(s) = state().lock() else {
        return fallback.to_owned();
    };
    lookup(&s.root, path)
        .and_then(Value::as_str)
        .map_or_else(|| fallback.to_owned(), str::to_owned)
}

pub fn client(role: &str) -> ClientConfig {
    let Ok(s) = state().lock() else {
        return ClientConfig::default();
    };
    parse_client_cfg(lookup(&s.root, &["innertube", role]))
}

pub fn player_clients(include_disabled: bool) -> Vec<ClientConfig> {
    let Ok(s) = state().lock() else {
        return Vec::new();
    };
    let mut out = Vec::new();
    if let Some(arr) = lookup(&s.root, &["innertube", "playerClients"]).and_then(Value::as_array) {
        for entry in arr {
            let c = parse_client_cfg(Some(entry));
            if !c.client_name.is_empty() && (include_disabled || c.enabled) {
                out.push(c);
            }
        }
        if !out.is_empty() {
            return out;
        }
    }
    let primary = parse_client_cfg(lookup(&s.root, &["innertube", "player"]));
    if !primary.client_name.is_empty() {
        out.push(primary);
    }
    let mut fallback = parse_client_cfg(lookup(&s.root, &["innertube", "playerFallback"]));
    if !fallback.client_name.is_empty() {
        fallback.decipher = true;
        "retry".clone_into(&mut fallback.auth);
        out.push(fallback);
    }
    out
}

pub fn set_locale(language: &str, region: &str) {
    if let Ok(mut s) = state().lock() {
        if !language.is_empty() {
            language.clone_into(&mut s.language);
        }
        if !region.is_empty() {
            region.clone_into(&mut s.region);
        }
    }
}

pub fn language() -> String {
    state()
        .lock()
        .map_or_else(|_| "en".to_owned(), |s| s.language.clone())
}

pub fn region() -> String {
    state()
        .lock()
        .map_or_else(|_| "IN".to_owned(), |s| s.region.clone())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn merge_overwrites_leaves_and_preserves_siblings() {
        let mut base: Value = serde_json::from_str(
            r#"{"version":3,"innertube":{"browse":{"clientName":"TVHTML5","clientVersion":"7.0"}}}"#,
        )
        .unwrap();
        let over: Value =
            serde_json::from_str(r#"{"innertube":{"browse":{"clientVersion":"7.1"}}}"#).unwrap();
        merge_value(&mut base, over);
        assert_eq!(
            lookup(&base, &["innertube", "browse", "clientName"]).and_then(Value::as_str),
            Some("TVHTML5")
        );
        assert_eq!(
            lookup(&base, &["innertube", "browse", "clientVersion"]).and_then(Value::as_str),
            Some("7.1")
        );
    }

    #[test]
    fn parse_client_defaults_id_and_serializes_context() {
        let v: Value = serde_json::from_str(
            r#"{"clientName":"TVHTML5","clientVersion":"5.2","clientNameId":7,"stsV8":true,"context":{"deviceMake":"Samsung"}}"#,
        )
        .unwrap();
        let cfg = parse_client_cfg(Some(&v));
        assert_eq!(cfg.id, "TVHTML5");
        assert_eq!(cfg.client_name_id, 7);
        assert!(cfg.enabled);
        assert!(cfg.sts_v8);
        assert_eq!(cfg.context_json, r#"{"deviceMake":"Samsung"}"#);
    }
}
