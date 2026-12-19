//! `SponsorBlock` skip-segment client using lenient `serde_json` parsing.

use std::fmt::Write;
use std::time::Instant;

use serde_json::Value;

use crate::fetch::fetch_blocking;
use crate::net_core::{CancelHandle, elapsed_us, prof_us};
use crate::{remote_config, tls};

const CATEGORIES: &str = "%5B%22sponsor%22,%22selfpromo%22,%22interaction%22,%22intro%22,\
                          %22outro%22,%22preview%22,%22music_offtopic%22,%22filler%22%5D";

#[derive(Debug, Clone, PartialEq)]
pub struct SkipSegment {
    pub category: String,
    pub start_s: f64,
    pub end_s: f64,
}

fn sha256_prefix4(video_id: &str) -> String {
    let digest = tls::sha256(video_id.as_bytes());
    let mut out = String::with_capacity(4);
    let _ = write!(&mut out, "{:02x}{:02x}", digest[0], digest[1]);
    out
}

fn parse_segments(body: &[u8], video_id: &str) -> Result<Vec<SkipSegment>, String> {
    let root: Value =
        serde_json::from_slice(body).map_err(|_| "sponsorblock: invalid json".to_owned())?;
    let Some(entries) = root.as_array() else {
        return Err("sponsorblock: invalid json".to_owned());
    };
    let mut out = Vec::new();
    for entry in entries {
        let Some(obj) = entry.as_object() else {
            continue;
        };
        let Some(vid) = obj.get("videoID").and_then(Value::as_str) else {
            continue;
        };
        if vid != video_id {
            continue;
        }
        let Some(segs) = obj.get("segments").and_then(Value::as_array) else {
            continue;
        };
        for seg in segs {
            let Some(sobj) = seg.as_object() else {
                continue;
            };
            let Some(pair) = sobj.get("segment").and_then(Value::as_array) else {
                continue;
            };
            if pair.len() != 2 {
                continue;
            }
            let (Some(start_s), Some(end_s)) = (pair[0].as_f64(), pair[1].as_f64()) else {
                continue;
            };
            if start_s.is_finite() && end_s.is_finite() && start_s >= 0.0 && end_s > start_s {
                let category = sobj
                    .get("category")
                    .and_then(Value::as_str)
                    .unwrap_or("")
                    .to_owned();
                out.push(SkipSegment {
                    category,
                    start_s,
                    end_s,
                });
            }
        }
    }
    out.sort_by(|a, b| a.start_s.total_cmp(&b.start_s));
    Ok(out)
}

pub fn fetch_segments(
    video_id: &str,
    cancel: Option<&CancelHandle>,
) -> Result<Vec<SkipSegment>, String> {
    let t0 = Instant::now();
    let res = fetch_segments_inner(video_id, cancel);
    prof_us(c"yt.sponsorblock", elapsed_us(t0));
    res
}

fn fetch_segments_inner(
    video_id: &str,
    cancel: Option<&CancelHandle>,
) -> Result<Vec<SkipSegment>, String> {
    let api = remote_config::str_path(&["sponsorblock", "api"], "");
    if api.is_empty() {
        return Ok(Vec::new());
    }
    let prefix = sha256_prefix4(video_id);
    let url = format!("{api}/api/skipSegments/{prefix}?categories={CATEGORIES}&actionType=skip");
    let headers = [("User-Agent".to_owned(), "forgetube".to_owned())];
    let res = fetch_blocking("GET", &url, &headers, &[], 4 * 1024 * 1024, cancel);
    if res.status == 404 {
        return Ok(Vec::new());
    }
    if !res.error.is_empty() || !(200..300).contains(&res.status) {
        let detail = if res.error.is_empty() {
            format!("http {}", res.status)
        } else {
            res.error
        };
        return Err(format!("sponsorblock: {detail}"));
    }
    parse_segments(&res.body, video_id)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_matching_video_segments_and_ignores_others() {
        let raw = br#"[
            {"videoID":"other","segments":[{"category":"sponsor","segment":[1.0,2.0]}]},
            {"videoID":"abc123","segments":[
                {"category":"sponsor","segment":[10.5,45.25],"UUID":"ignored"},
                {"category":"intro","segment":[0.0,5.0]},
                {"category":"zero","segment":[3.0,3.0]},
                {"category":"rev","segment":[8.0,4.0]},
                {"category":"neg","segment":[-1.0,2.0]},
                {"category":"bad","segment":[1.0]}
            ]}
        ]"#;
        let segs = parse_segments(raw, "abc123").unwrap();
        assert_eq!(segs.len(), 2);
        assert_eq!(segs[0].category, "intro");
        assert!((segs[0].start_s - 0.0).abs() < 1e-9);
        assert!((segs[0].end_s - 5.0).abs() < 1e-9);
        assert_eq!(segs[1].category, "sponsor");
        assert!((segs[1].start_s - 10.5).abs() < 1e-9);
        assert!((segs[1].end_s - 45.25).abs() < 1e-9);
    }

    #[test]
    fn sha256_prefix4_matches_standard() {
        assert_eq!(sha256_prefix4("abc"), "ba78");
    }

    #[test]
    fn tolerates_malformed_entries_in_same_bucket() {
        let raw = br#"[
            {"videoID":"other","segments":[{"category":null,"segment":["bad",2.0]}]},
            {"videoID":"abc123","segments":[
                {"category":null,"segment":[1.0,2.0]},
                {"category":"sponsor","segment":[10.0,20.0]},
                {"category":"bad","segment":["x",5.0]}
            ]}
        ]"#;
        let segs = parse_segments(raw, "abc123").expect("segments");
        assert_eq!(segs.len(), 2);
        assert_eq!(segs[0].category, "");
        assert_eq!(segs[1].category, "sponsor");
    }
}
