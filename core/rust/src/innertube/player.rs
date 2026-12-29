use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

use serde_json::{Map, Value, json};

use crate::auth;
use crate::fetch::fetch_blocking;
use crate::net_core::{CancelHandle, log_msg};
use crate::remote_config::{self, ClientConfig};

use super::{
    CaptionTrack, Format, HdrMode, MAX_BODY_BYTES, ProfScope, VideoCodec, VideoInfo, YtClient,
    client_def_from, client_headers, icontains, make_context_body, parse_leading_i64,
    parse_yt_json, res_ok, seed_visitor_from_response, yarr, ybool, yint, yobj, ystr, ystr_opt,
    ysv, ytext,
};

const UNAUTH_BOT_BACKOFF_SECS: [u64; 4] = [600, 1800, 7200, 21_600];
const UNAUTH_BOT_STRIKE_DECAY: Duration = Duration::from_secs(12 * 3600);

#[derive(Default)]
struct UnauthBotCooldownState {
    until: Option<Instant>,
    last_hit: Option<Instant>,
    strikes: u32,
}

impl UnauthBotCooldownState {
    fn is_cooled_down(&mut self, now: Instant) -> bool {
        if let Some(until) = self.until {
            if now < until {
                return true;
            }
            self.until = None;
        }
        false
    }

    fn mark(&mut self, now: Instant) -> Duration {
        if let Some(last) = self.last_hit
            && now.saturating_duration_since(last) >= UNAUTH_BOT_STRIKE_DECAY
        {
            self.strikes = 0;
        }
        let should_escalate = self.until.is_none_or(|until| now >= until)
            || self
                .last_hit
                .is_none_or(|last| now.saturating_duration_since(last) >= Duration::from_secs(120));
        if should_escalate {
            self.strikes = self.strikes.saturating_add(1).min(4);
        }
        let idx = usize::try_from(self.strikes.saturating_sub(1))
            .unwrap_or(0)
            .min(UNAUTH_BOT_BACKOFF_SECS.len() - 1);
        let ttl = Duration::from_secs(UNAUTH_BOT_BACKOFF_SECS[idx]);
        self.last_hit = Some(now);
        self.until = Some(now + ttl);
        ttl
    }

    fn clear(&mut self) {
        self.until = None;
        self.last_hit = None;
        self.strikes = 0;
    }
}

fn unauth_bot_cooldown() -> &'static Mutex<UnauthBotCooldownState> {
    static COOLDOWN: OnceLock<Mutex<UnauthBotCooldownState>> = OnceLock::new();
    COOLDOWN.get_or_init(|| Mutex::new(UnauthBotCooldownState::default()))
}

fn unauth_bot_cooled_down() -> bool {
    let mut g = unauth_bot_cooldown()
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    g.is_cooled_down(Instant::now())
}

fn mark_unauth_bot_cooldown() {
    let mut g = unauth_bot_cooldown()
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    g.mark(Instant::now());
}

fn clear_unauth_bot_cooldown() {
    let mut g = unauth_bot_cooldown()
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    g.clear();
}

pub trait DecipherOps {
    fn ensure(&self, sts_v8: bool) -> Result<(), String>;
    fn signature_timestamp(&self, sts_v8: bool) -> i32;
    fn stream_url(&self, sts_v8: bool, url: &str, signature_cipher: &str)
    -> Result<String, String>;
}

pub(crate) fn is_bot_login_refusal(status: &str, reason: &str) -> bool {
    if status != "LOGIN_REQUIRED" {
        return false;
    }
    !icontains(reason, "age")
        && !reason.contains("âge")
        && !reason.contains("Âge")
        && !icontains(reason, "edad")
        && !icontains(reason, "alter")
        && !icontains(reason, "leeftijd")
}

pub(crate) fn classify_video_codec(mime: &str, codecs: &str) -> VideoCodec {
    if mime == "video/mp4" && codecs.starts_with("avc1") {
        return VideoCodec::H264;
    }
    if (mime == "video/webm" || mime == "video/mp4")
        && (codecs == "vp9" || codecs.starts_with("vp09."))
    {
        return VideoCodec::VP9;
    }
    if (mime == "video/mp4" || mime == "video/webm") && codecs.starts_with("av01.") {
        return VideoCodec::AV1;
    }
    VideoCodec::Unknown
}

pub(crate) fn split_mime(full: &str) -> (String, String) {
    let (mime, rest) = match full.find(';') {
        Some(idx) => (&full[..idx], &full[idx..]),
        None => (full, full),
    };
    let codecs = rest
        .find('"')
        .and_then(|q1| {
            let after = &rest[q1 + 1..];
            after.find('"').map(|q2| after[..q2].to_owned())
        })
        .unwrap_or_default();
    (mime.to_owned(), codecs)
}

pub(crate) fn parse_captions(captions: Option<&Value>, out: &mut VideoInfo) {
    out.captions.clear();
    out.translations.clear();
    let Some(list) = captions.and_then(|c| yobj(c, "playerCaptionsTracklistRenderer")) else {
        return;
    };
    if let Some(tracks) = yarr(list, "captionTracks") {
        for t in tracks {
            let mut url = ystr(t, "baseUrl");
            if url.is_empty() {
                continue;
            }
            if url.starts_with('/') {
                url.insert_str(0, "https://www.youtube.com");
            }
            let lang = ystr(t, "languageCode");
            let mut name = ytext(yobj(t, "name"));
            if name.is_empty() {
                name.clone_from(&lang);
            }
            out.captions.push(CaptionTrack {
                url,
                lang,
                name,
                automatic: ystr_opt(t, "kind") == "asr",
                translatable: ybool(t, "isTranslatable", false),
            });
        }
    }
    if let Some(langs) = yarr(list, "translationLanguages") {
        for l in langs {
            let code = ystr(l, "languageCode");
            if !code.is_empty() {
                out.translations
                    .push((code, ytext(yobj(l, "languageName"))));
            }
        }
    }
}

fn add_instream_ads(node: &Value, seen_ids: &mut Vec<String>, total_ms: &mut i64) {
    match node {
        Value::Object(map) => {
            if let Some(iva) = map.get("instreamVideoAdRenderer").filter(|v| v.is_object()) {
                let ext_id = ystr(iva, "externalVideoId");
                if !ext_id.is_empty() {
                    if seen_ids.iter().any(|s| s == &ext_id) {
                        return;
                    }
                    seen_ids.push(ext_id);
                }
                if iva.get("skipOffsetMilliseconds").is_some() {
                    *total_ms += yint(iva, "skipOffsetMilliseconds").max(0);
                } else {
                    let pv = ystr_opt(iva, "playerVars");
                    let mut search = pv;
                    while let Some(pos) = search.find("length_seconds=") {
                        let boundary_ok = pos == 0 || search.as_bytes()[pos - 1] == b'&';
                        let after = &search[pos + 15..];
                        if boundary_ok {
                            if let Some(sec) = parse_leading_i64(after)
                                && sec > 0
                            {
                                *total_ms += sec.saturating_mul(1000);
                            }
                            break;
                        }
                        search = after;
                    }
                }
                return;
            }
            for child in map.values() {
                add_instream_ads(child, seen_ids, total_ms);
            }
        }
        Value::Array(arr) => {
            for child in arr {
                add_instream_ads(child, seen_ids, total_ms);
            }
        }
        _ => {}
    }
}

#[allow(clippy::cast_possible_truncation)]
pub(crate) fn parse_preroll_ad_wait_ms(root: &Value) -> i32 {
    if !root.is_object() {
        return 0;
    }
    let mut total_ms: i64 = 0;
    let mut seen_ids = Vec::new();
    if let Some(placements) = yarr(root, "adPlacements") {
        for p in placements {
            if let Some(apr) = yobj(p, "adPlacementRenderer") {
                let kind = yobj(apr, "config")
                    .and_then(|c| yobj(c, "adPlacementConfig"))
                    .map_or("", |c| ystr_opt(c, "kind"));
                if kind == "AD_PLACEMENT_KIND_START"
                    && let Some(renderer) = yobj(apr, "renderer")
                {
                    add_instream_ads(renderer, &mut seen_ids, &mut total_ms);
                }
            }
        }
    }
    if let Some(slots) = yarr(root, "adSlots") {
        for s in slots {
            if let Some(asr) = yobj(s, "adSlotRenderer") {
                let trig = yobj(asr, "adSlotMetadata").map_or("", |m| ystr_opt(m, "triggerEvent"));
                if trig == "SLOT_TRIGGER_EVENT_BEFORE_CONTENT"
                    && let Some(fc) = yobj(asr, "fulfillmentContent")
                {
                    add_instream_ads(fc, &mut seen_ids, &mut total_ms);
                }
            }
        }
    }
    total_ms.clamp(0, 30_000) as i32
}

#[derive(Default, Debug, PartialEq, Eq)]
pub(crate) struct XTagsInfo {
    pub acont: String,
    pub lang: String,
}

fn hex_val(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

fn url_decode_lossy(input: &str) -> String {
    let bytes = input.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'%'
            && i + 2 < bytes.len()
            && let (Some(hi), Some(lo)) = (hex_val(bytes[i + 1]), hex_val(bytes[i + 2]))
        {
            out.push((hi << 4) | lo);
            i += 3;
            continue;
        }
        if bytes[i] == b'+' {
            out.push(b' ');
        } else {
            out.push(bytes[i]);
        }
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn base64url_decode(input: &str) -> Vec<u8> {
    let mut out = Vec::with_capacity((input.len() * 3) / 4);
    let mut acc: u32 = 0;
    let mut bits = 0u32;
    for b in input.bytes() {
        if b == b'=' {
            break;
        }
        let v = match b {
            b'A'..=b'Z' => u32::from(b - b'A'),
            b'a'..=b'z' => u32::from(b - b'a' + 26),
            b'0'..=b'9' => u32::from(b - b'0' + 52),
            b'+' | b'-' => 62,
            b'/' | b'_' => 63,
            _ => continue,
        };
        acc = (acc << 6) | v;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push(((acc >> bits) & 0xFF) as u8);
        }
    }
    out
}

fn read_varint(data: &[u8], pos: &mut usize) -> Option<u64> {
    let mut out: u64 = 0;
    let mut shift = 0u32;
    while *pos < data.len() && shift < 64 {
        let b = data[*pos];
        *pos += 1;
        out |= u64::from(b & 0x7F) << shift;
        if (b & 0x80) == 0 {
            return Some(out);
        }
        shift += 7;
    }
    None
}

fn skip_pb_field(data: &[u8], pos: &mut usize, wire_type: u64) -> bool {
    match wire_type {
        0 => read_varint(data, pos).is_some(),
        1 => {
            if data.len().saturating_sub(*pos) < 8 {
                return false;
            }
            *pos += 8;
            true
        }
        2 => {
            let Some(v) = read_varint(data, pos) else {
                return false;
            };
            let Ok(n) = usize::try_from(v) else {
                return false;
            };
            if n > data.len().saturating_sub(*pos) {
                return false;
            }
            *pos += n;
            true
        }
        5 => {
            if data.len().saturating_sub(*pos) < 4 {
                return false;
            }
            *pos += 4;
            true
        }
        _ => false,
    }
}

pub(crate) fn parse_url_xtags(url: &str) -> XTagsInfo {
    let mut info = XTagsInfo::default();
    let Some((_, query)) = url.split_once('?') else {
        return info;
    };
    let Some(raw) = query.split('&').find_map(|p| p.strip_prefix("xtags=")) else {
        return info;
    };
    if raw.is_empty() {
        return info;
    }

    let decoded = url_decode_lossy(raw);
    let mut apply_kv = |key: &str, val: &str| {
        if key == "acont" {
            val.clone_into(&mut info.acont);
        } else if key == "lang" {
            val.clone_into(&mut info.lang);
        }
    };

    if decoded.starts_with("acont=")
        || decoded.contains(":acont=")
        || decoded.starts_with("lang=")
        || decoded.contains(":lang=")
    {
        for kv in decoded.split(':') {
            if let Some((k, v)) = kv.split_once('=') {
                apply_kv(k, v);
            }
        }
        return info;
    }

    let pb = base64url_decode(&decoded);
    let mut p = 0;
    while p < pb.len() {
        let Some(tag) = read_varint(&pb, &mut p) else {
            break;
        };
        let (field_num, wire_type) = (tag >> 3, tag & 7);
        if field_num == 1 && wire_type == 2 {
            let Some(mlen) = read_varint(&pb, &mut p).and_then(|v| usize::try_from(v).ok()) else {
                break;
            };
            if mlen > pb.len().saturating_sub(p) {
                break;
            }
            let slice = &pb[p..p + mlen];
            p += mlen;
            let mut ip = 0;
            let mut key = "";
            let mut val = "";
            while ip < slice.len() {
                let Some(itag) = read_varint(slice, &mut ip) else {
                    break;
                };
                let (ifn, iwt) = (itag >> 3, itag & 7);
                if (ifn == 1 || ifn == 2) && iwt == 2 {
                    let Some(slen) =
                        read_varint(slice, &mut ip).and_then(|v| usize::try_from(v).ok())
                    else {
                        break;
                    };
                    if slen > slice.len().saturating_sub(ip) {
                        break;
                    }
                    let sv = std::str::from_utf8(&slice[ip..ip + slen]).unwrap_or("");
                    if ifn == 1 {
                        key = sv;
                    } else {
                        val = sv;
                    }
                    ip += slen;
                } else if !skip_pb_field(slice, &mut ip, iwt) {
                    break;
                }
            }
            if !key.is_empty() {
                apply_kv(key, val);
            }
        } else if !skip_pb_field(&pb, &mut p, wire_type) {
            break;
        }
    }
    info
}

fn audio_track_id_type(id: &str) -> i32 {
    id.rsplit_once('.')
        .and_then(|(_, suf)| suf.parse::<i32>().ok())
        .unwrap_or(-1)
}

fn is_playable_audio_raw(is_live: bool, f: &Format) -> bool {
    if !f.is_audio() || f.audio_channels > 8 {
        return false;
    }
    if f.mime == "audio/mp4" && f.codecs.starts_with("mp4a") {
        return true;
    }
    !is_live && f.mime == "audio/webm" && f.codecs == "opus"
}

struct RawAudioMeta {
    fmt_idx: usize,
    xt: XTagsInfo,
    explicit_dub: bool,
}

fn finalize_audio_tracks(out: &mut VideoInfo, raw_audio: &[RawAudioMeta]) {
    let has_any_track_id = raw_audio
        .iter()
        .any(|m| !out.formats[m.fmt_idx].audio_track_id.is_empty());
    if !has_any_track_id && !raw_audio.is_empty() {
        let mut distinct_keys: Vec<String> = Vec::new();
        for m in raw_audio {
            if m.xt.lang.is_empty() {
                continue;
            }
            let k = format!("{}|{}", m.xt.lang, m.xt.acont);
            if !distinct_keys.iter().any(|x| x == &k) {
                distinct_keys.push(k);
            }
        }
        if distinct_keys.len() > 1 {
            for m in raw_audio {
                if m.xt.lang.is_empty() {
                    continue;
                }
                let suf = match m.xt.acont.as_str() {
                    "original" => ".4",
                    "dubbed-auto" => ".10",
                    "descriptive" => ".2",
                    "dubbed" => ".3",
                    _ => "",
                };
                out.formats[m.fmt_idx].audio_track_id = format!("{}{suf}", m.xt.lang);
            }
        }
    }

    let mut has_multi_playable = false;
    let mut has_original = false;
    for m in raw_audio {
        let f = &out.formats[m.fmt_idx];
        if !f.audio_track_id.is_empty() && is_playable_audio_raw(out.is_live, f) {
            has_multi_playable = true;
            if f.audio_original {
                has_original = true;
                break;
            }
        }
    }
    if has_multi_playable && !has_original {
        let mut best_score = -1;
        let mut fallback_orig_id = String::new();
        for m in raw_audio {
            let f = &out.formats[m.fmt_idx];
            if f.audio_track_id.is_empty() || !is_playable_audio_raw(out.is_live, f) {
                continue;
            }
            let score = if f.audio_descriptive { 0 } else { 1000 }
                + if m.explicit_dub { 0 } else { 500 }
                + if f.audio_auto_dubbed { 0 } else { 100 }
                + if f.audio_default { 10 } else { 0 };
            if score > best_score {
                best_score = score;
                fallback_orig_id.clone_from(&f.audio_track_id);
            }
        }
        if !fallback_orig_id.is_empty() {
            for m in raw_audio {
                let f = &mut out.formats[m.fmt_idx];
                if f.audio_track_id == fallback_orig_id {
                    f.audio_original = true;
                }
            }
        }
    }
}

fn apply_audio_track_meta(f: &Value, fmt: &mut Format) -> (XTagsInfo, bool) {
    let xt = parse_url_xtags(&fmt.url);
    if let Some(track) = yobj(f, "audioTrack") {
        fmt.audio_track_id = ystr(track, "id");
        fmt.audio_track_name = ystr(track, "displayName");
        fmt.audio_default = ybool(track, "audioIsDefault", false);
        let json_auto_dub = ybool(track, "isAutoDubbed", false);
        let id_type = audio_track_id_type(&fmt.audio_track_id);
        fmt.audio_descriptive = xt.acont == "descriptive"
            || id_type == 2
            || icontains(&fmt.audio_track_name, "descriptive");
        fmt.audio_auto_dubbed = json_auto_dub
            || xt.acont == "dubbed-auto"
            || id_type == 6
            || id_type == 10
            || fmt.audio_track_id.starts_with("ml.")
            || icontains(&fmt.audio_track_name, "auto-dub")
            || icontains(&fmt.audio_track_name, "autodub");
        let explicit_dub = fmt.audio_descriptive
            || fmt.audio_auto_dubbed
            || xt.acont == "dubbed"
            || id_type == 3
            || icontains(&fmt.audio_track_name, "dubbed")
            || icontains(&fmt.audio_track_name, "doublage");
        fmt.audio_original = !explicit_dub
            && (xt.acont == "original"
                || icontains(&fmt.audio_track_name, "original")
                || id_type == 4);
        return (xt, explicit_dub);
    }
    fmt.audio_descriptive = xt.acont == "descriptive";
    fmt.audio_auto_dubbed = xt.acont == "dubbed-auto";
    let explicit_dub = fmt.audio_descriptive || fmt.audio_auto_dubbed || xt.acont == "dubbed";
    fmt.audio_original = !explicit_dub && xt.acont == "original";
    (xt, explicit_dub)
}

#[allow(clippy::cast_possible_truncation)]
fn parse_adaptive_formats(
    root: &Value,
    c: &ClientConfig,
    decipher_ops: &dyn DecipherOps,
    out: &mut VideoInfo,
) -> Option<String> {
    let mut failed: usize = 0;
    let mut drm_skipped: usize = 0;
    let mut total_adaptive: usize = 0;
    let mut first_err = String::new();

    if let Some(af) = yobj(root, "streamingData").and_then(|sd| yarr(sd, "adaptiveFormats")) {
        let mut raw_audio = Vec::new();
        for f in af {
            if !f.is_object() {
                continue;
            }
            total_adaptive += 1;
            if yarr(f, "drmFamilies").is_some_and(|d| !d.is_empty()) {
                drm_skipped += 1;
                continue;
            }
            if ystr_opt(f, "type") == "FORMAT_STREAM_TYPE_OTF" {
                continue;
            }
            if ybool(f, "isDrc", false) {
                continue;
            }
            let url = if c.decipher {
                let mut sc = ystr(f, "signatureCipher");
                if sc.is_empty() {
                    sc = ystr(f, "cipher");
                }
                match decipher_ops.stream_url(c.sts_v8, ystr_opt(f, "url"), &sc) {
                    Ok(u) => u,
                    Err(err) => {
                        if failed == 0 {
                            log_msg(&format!("yt: decipher itag {}: {err}", yint(f, "itag")));
                            first_err = err;
                        }
                        failed += 1;
                        continue;
                    }
                }
            } else {
                let u = ystr(f, "url");
                if u.is_empty() {
                    continue;
                }
                u
            };
            let (mime, codecs) = split_mime(ystr_opt(f, "mimeType"));
            let avg_br = yint(f, "averageBitrate");
            let ch = yint(f, "audioChannels") as i32;
            let mut fmt = Format {
                itag: yint(f, "itag") as i32,
                url,
                mime,
                codecs,
                width: yint(f, "width") as i32,
                height: yint(f, "height") as i32,
                fps: yint(f, "fps") as i32,
                bitrate: if avg_br > 0 {
                    avg_br
                } else {
                    yint(f, "bitrate")
                },
                content_length: yint(f, "contentLength"),
                audio_sample_rate: yint(f, "audioSampleRate") as i32,
                audio_channels: if ch > 0 { ch } else { 2 },
                ..Format::default()
            };

            if fmt.is_audio() {
                let (xt, explicit_dub) = apply_audio_track_meta(f, &mut fmt);
                raw_audio.push(RawAudioMeta {
                    fmt_idx: out.formats.len(),
                    xt,
                    explicit_dub,
                });
            } else if fmt.is_video() {
                fmt.codec = classify_video_codec(&fmt.mime, &fmt.codecs);
                let tc = yobj(f, "colorInfo")
                    .and_then(|ci| ci.get("transferCharacteristics"))
                    .map_or("", ysv);
                if tc.contains("SMPTEST2084") {
                    fmt.hdr_mode = HdrMode::Hdr10;
                } else if tc.contains("ARIB_STD_B67") {
                    fmt.hdr_mode = HdrMode::Hlg;
                }
            }
            out.formats.push(fmt);
        }
        finalize_audio_tracks(out, &raw_audio);
    }

    if out.formats.is_empty() {
        let err = if total_adaptive == 0 {
            "no adaptiveFormats in streamingData".to_owned()
        } else if drm_skipped > 0 && failed == 0 {
            format!("0 usable of {total_adaptive} adaptiveFormats ({drm_skipped} DRM)")
        } else if failed > 0 {
            format!("{failed}/{total_adaptive} decipher failed: {first_err}")
        } else {
            format!("0 usable of {total_adaptive} adaptiveFormats")
        };
        return Some(err);
    }
    None
}

fn append_client_error(errors: &mut String, video_id: &str, cid: &str, err: &str, quiet: bool) {
    if !quiet {
        log_msg(&format!("yt: {video_id} via {cid}: {err}"));
    }
    if !errors.is_empty() {
        errors.push_str("; ");
    }
    errors.push_str(cid);
    errors.push_str(": ");
    errors.push_str(err);
}

fn build_player_request_body(
    def: &super::ClientDef,
    c: &ClientConfig,
    video_id: &str,
    decipher_ops: &dyn DecipherOps,
) -> Vec<u8> {
    let mut body = make_context_body(def);
    body.insert("videoId".to_owned(), Value::String(video_id.to_owned()));
    body.insert("contentCheckOk".to_owned(), Value::Bool(true));
    body.insert("racyCheckOk".to_owned(), Value::Bool(true));
    let mut cpc = Map::new();
    cpc.insert(
        "html5Preference".to_owned(),
        Value::String("HTML5_PREF_WANTS".to_owned()),
    );
    if c.decipher {
        cpc.insert(
            "signatureTimestamp".to_owned(),
            Value::from(decipher_ops.signature_timestamp(c.sts_v8)),
        );
    }
    body.insert(
        "playbackContext".to_owned(),
        json!({
            "contentPlaybackContext": Value::Object(cpc),
            "devicePlaybackCapabilities": {
                "supportsAv1": true,
                "supportsVp9": true,
                "hdrCapable": true
            }
        }),
    );
    serde_json::to_vec(&Value::Object(body)).unwrap_or_else(|_| b"{}".to_vec())
}

impl YtClient {
    fn player_with(
        &self,
        c: &ClientConfig,
        video_id: &str,
        visitor: &str,
        access_token: &str,
        decipher_ops: &dyn DecipherOps,
        cancel: Option<&CancelHandle>,
    ) -> Result<(VideoInfo, Option<String>), String> {
        let eff_visitor = if access_token.is_empty() { visitor } else { "" };
        let def = client_def_from(c, eff_visitor, "");
        let body_bytes = build_player_request_body(&def, c, video_id, decipher_ops);
        let mut headers = client_headers(&def, eff_visitor);
        if !access_token.is_empty() {
            headers.push(("Authorization".to_owned(), format!("Bearer {access_token}")));
        }
        let res = fetch_blocking(
            "POST",
            "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
            &headers,
            &body_bytes,
            MAX_BODY_BYTES,
            cancel,
        );
        let minted_at = Instant::now();
        if !res_ok(&res) {
            let err = if res.error.is_empty() {
                format!("player: http {}", res.status)
            } else {
                format!("player: {}", res.error)
            };
            if res.status > 0 {
                self.set_refusal(format!("HTTP_{}", res.status), "");
            } else {
                self.set_refusal("NETWORK", res.error);
            }
            return Err(err);
        }

        self.record_response(&res.body);
        let Ok(root) = parse_yt_json(&res.body, true) else {
            return Err("player: invalid json".to_owned());
        };
        if !root.is_object() {
            return Err("player: invalid json".to_owned());
        }
        seed_visitor_from_response(&root);
        let ps = yobj(&root, "playabilityStatus");
        let status = ps.map_or_else(String::new, |p| ystr(p, "status"));
        if status != "OK" {
            let reason = ps.map_or_else(String::new, |p| ystr(p, "reason"));
            let err = format!("playability {status}: {reason}");
            self.set_refusal(status, reason);
            return Err(err);
        }
        self.clear_refusal();

        let details = yobj(&root, "videoDetails");
        let mut out = VideoInfo {
            id: video_id.to_owned(),
            title: details.map_or_else(String::new, |d| ystr(d, "title")),
            author: details.map_or_else(String::new, |d| ystr(d, "author")),
            length_s: details.map_or(0, |d| yint(d, "lengthSeconds")),
            is_live: details.is_some_and(|d| ybool(d, "isLive", false)),
            description: details.map_or_else(String::new, |d| ystr(d, "shortDescription")),
            channel_id: details.map_or_else(String::new, |d| ystr(d, "channelId")),
            views: details.map_or_else(String::new, |d| ystr(d, "viewCount")),
            user_agent: def.user_agent,
            client: def.name,
            client_id: c.effective_id().to_owned(),
            client_version: def.version,
            used_auth: !access_token.is_empty(),
            deciphered: c.decipher,
            ad_wait_ms: parse_preroll_ad_wait_ms(&root),
            ..VideoInfo::default()
        };
        if let Some(ld) = yobj(&root, "playerConfig")
            .and_then(|pc| yobj(pc, "audioConfig"))
            .and_then(|ac| ac.get("loudnessDb"))
            .and_then(Value::as_f64)
        {
            out.has_audio_loudness = true;
            out.audio_loudness_db = ld;
        }
        parse_captions(yobj(&root, "captions"), &mut out);
        if let Some(sb) =
            yobj(&root, "storyboards").and_then(|s| yobj(s, "playerStoryboardSpecRenderer"))
        {
            out.storyboard_spec = ystr(sb, "spec");
        }
        if !access_token.is_empty()
            && let Some(pt) = yobj(&root, "playbackTracking")
        {
            if let Some(pb) = yobj(pt, "videostatsPlaybackUrl") {
                out.tracking_playback = ystr(pb, "baseUrl");
            }
            if let Some(wt) = yobj(pt, "videostatsWatchtimeUrl") {
                out.tracking_watchtime = ystr(wt, "baseUrl");
            }
        }
        let empty_err = parse_adaptive_formats(&root, c, decipher_ops, &mut out);
        if out.ad_wait_ms > 0 {
            let parse_ms = i32::try_from(minted_at.elapsed().as_millis()).unwrap_or(0);
            out.ad_wait_ms = (out.ad_wait_ms - parse_ms).max(250);
        }
        Ok((out, empty_err))
    }

    fn try_client(
        &self,
        c: &ClientConfig,
        video_id: &str,
        visitor: &str,
        prefer_auth: bool,
        decipher_ops: &dyn DecipherOps,
        cancel: Option<&CancelHandle>,
    ) -> Result<VideoInfo, String> {
        if c.decipher {
            decipher_ops.ensure(c.sts_v8)?;
        }
        let token = if c.auth != "never" && auth::signed_in() {
            auth::access_token(cancel).unwrap_or_default()
        } else {
            String::new()
        };
        let no_formats_msg = || {
            if c.decipher {
                "no playable formats".to_owned()
            } else {
                "no direct formats".to_owned()
            }
        };

        if (c.auth == "always" || (c.auth == "retry" && prefer_auth)) && !token.is_empty() {
            match self.player_with(c, video_id, visitor, &token, decipher_ops, cancel) {
                Ok((info, _)) if !info.formats.is_empty() => return Ok(info),
                Ok((_, empty_err)) => {
                    if c.auth == "always" {
                        return Err(empty_err.unwrap_or_else(no_formats_msg));
                    }
                }
                Err(e) => {
                    if c.auth == "always" {
                        return Err(e);
                    }
                }
            }
            return match self.player_with(c, video_id, visitor, "", decipher_ops, cancel) {
                Ok((info, _)) if !info.formats.is_empty() => Ok(info),
                Ok((_, empty_err)) => Err(empty_err.unwrap_or_else(no_formats_msg)),
                Err(e) => Err(e),
            };
        }

        let first_err = match self.player_with(c, video_id, visitor, "", decipher_ops, cancel) {
            Ok((info, _)) if !info.formats.is_empty() => return Ok(info),
            Ok((_, empty_err)) => empty_err.unwrap_or_default(),
            Err(e) => e,
        };
        let refusal = self.refusal();
        let bot_login_refusal = is_bot_login_refusal(&refusal.status, &refusal.reason);
        let account_may_help =
            refusal.status == "LOGIN_REQUIRED" || refusal.status.starts_with("AGE_");
        if c.auth == "retry" && account_may_help && !token.is_empty() {
            match self.player_with(c, video_id, visitor, &token, decipher_ops, cancel) {
                Ok((info, _)) if !info.formats.is_empty() => {
                    if bot_login_refusal {
                        // Remember that unauthenticated calls are currently bot-gated even when
                        // auth=="never" clients were already skipped by googlevideo refusal TTL.
                        mark_unauth_bot_cooldown();
                    }
                    if !self.is_quiet() {
                        log_msg(&format!("yt: {video_id} resolved as the signed-in account"));
                    }
                    return Ok(info);
                }
                Ok((_, empty_err)) => {
                    return Err(empty_err.unwrap_or_else(no_formats_msg));
                }
                Err(e) => return Err(e),
            }
        }
        Err(if first_err.is_empty() {
            no_formats_msg()
        } else {
            first_err
        })
    }

    #[allow(clippy::too_many_lines)]
    pub fn player(
        &self,
        video_id: &str,
        only_client: &str,
        prefer_auth: bool,
        decipher_ops: &dyn DecipherOps,
        cancel: Option<&CancelHandle>,
    ) -> Result<VideoInfo, String> {
        let _prof = ProfScope::new(c"yt.player");
        self.clear_refusal();
        let (have_visitor, visitor, visitor_err) = match super::ensure_visitor(cancel) {
            Ok((v, _)) => (true, v, String::new()),
            Err(e) => (false, String::new(), e),
        };
        if !have_visitor && !auth::signed_in() {
            self.set_refusal("NETWORK", &visitor_err);
            return Err(visitor_err);
        }

        let quiet = self.is_quiet();
        let clients = remote_config::player_clients(!only_client.is_empty());
        let skipped = self.skipped_clients();
        let signed_in = auth::signed_in();
        let has_auth_client = clients
            .iter()
            .any(|c| c.auth != "never" && !skipped.iter().any(|s| s == c.effective_id()));
        let skip_unauth =
            only_client.is_empty() && signed_in && has_auth_client && unauth_bot_cooled_down();
        let mut prior_auth_needed = !have_visitor || prefer_auth || skip_unauth;
        let mut saw_bot_login_on_unauth = false;
        let mut skipped_any_unauth = false;
        let mut errors = String::new();

        for (i, c) in clients.iter().enumerate() {
            if cancel.is_some_and(CancelHandle::is_aborted) {
                return Err("cancelled".to_owned());
            }
            let cid = c.effective_id();
            if !only_client.is_empty() && cid != only_client {
                continue;
            }
            if skipped.iter().any(|s| s == cid) {
                continue;
            }
            if !have_visitor && c.auth == "never" {
                continue;
            }
            if c.auth == "never"
                && only_client.is_empty()
                && signed_in
                && has_auth_client
                && (skip_unauth || prior_auth_needed)
            {
                skipped_any_unauth = true;
                continue;
            }
            match self.try_client(
                c,
                video_id,
                &visitor,
                prior_auth_needed,
                decipher_ops,
                cancel,
            ) {
                Ok(mut info) => {
                    info.client.clone_from(&c.client_name);
                    cid.clone_into(&mut info.client_id);
                    if c.auth == "never" {
                        clear_unauth_bot_cooldown();
                    } else if saw_bot_login_on_unauth && info.used_auth {
                        mark_unauth_bot_cooldown();
                    }
                    if i > 0 && !quiet {
                        log_msg(&format!("yt: {video_id} resolved via {cid}"));
                    }
                    return Ok(info);
                }
                Err(err) => {
                    let refusal = self.refusal();
                    if c.auth == "never" && is_bot_login_refusal(&refusal.status, &refusal.reason) {
                        saw_bot_login_on_unauth = true;
                    }
                    if refusal.status == "LOGIN_REQUIRED" || refusal.status.starts_with("AGE_") {
                        prior_auth_needed = true;
                    }
                    append_client_error(&mut errors, video_id, cid, &err, quiet);
                }
            }
        }

        if skipped_any_unauth
            && let Some(res) = self.retry_skipped_unauth(
                &clients,
                &skipped,
                have_visitor,
                video_id,
                &visitor,
                decipher_ops,
                cancel,
                &mut errors,
            )
        {
            return res;
        }

        Err(if errors.is_empty() {
            if have_visitor {
                "no player client".to_owned()
            } else {
                visitor_err
            }
        } else {
            errors
        })
    }

    #[allow(clippy::too_many_arguments)]
    fn retry_skipped_unauth(
        &self,
        clients: &[ClientConfig],
        skipped: &[String],
        have_visitor: bool,
        video_id: &str,
        visitor: &str,
        decipher_ops: &dyn DecipherOps,
        cancel: Option<&CancelHandle>,
        errors: &mut String,
    ) -> Option<Result<VideoInfo, String>> {
        let quiet = self.is_quiet();
        clear_unauth_bot_cooldown();
        for c in clients {
            if cancel.is_some_and(CancelHandle::is_aborted) {
                return Some(Err("cancelled".to_owned()));
            }
            if c.auth != "never" || !have_visitor {
                continue;
            }
            let cid = c.effective_id();
            if skipped.iter().any(|s| s == cid) {
                continue;
            }
            match self.try_client(c, video_id, visitor, false, decipher_ops, cancel) {
                Ok(mut info) => {
                    info.client.clone_from(&c.client_name);
                    cid.clone_into(&mut info.client_id);
                    if !quiet {
                        log_msg(&format!("yt: {video_id} resolved via {cid}"));
                    }
                    return Some(Ok(info));
                }
                Err(err) => {
                    append_client_error(errors, video_id, cid, &err, quiet);
                }
            }
        }
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn split_mime_parses_codec_string() {
        let (m, c) = split_mime("video/mp4; codecs=\"avc1.64002A\"");
        assert_eq!(m, "video/mp4");
        assert_eq!(c, "avc1.64002A");
        assert_eq!(classify_video_codec(&m, &c), VideoCodec::H264);
    }

    #[test]
    fn xtags_parses_colon_and_protobuf_variants() {
        let xt = parse_url_xtags(
            "https://rr1.googlevideo.com/videoplayback?xtags=acont%3Doriginal%3Alang%3Dta&itag=251",
        );
        assert_eq!(xt.acont, "original");
        assert_eq!(xt.lang, "ta");

        // Protobuf: tag 1 { 1="acont", 2="dubbed-auto" }, tag 1 { 1="lang", 2="en" }
        // 0x0a 0x14  0x0a 0x05 "acont"  0x12 0x0b "dubbed-auto"
        // 0x0a 0x0a  0x0a 0x04 "lang"   0x12 0x02 "en"
        let url = "https://rr1.googlevideo.com/videoplayback?xtags=ChQKBWFjb250EgtkdWJiZWQtYXV0bwoKCgRsYW5nEgJlbg";
        let pb = parse_url_xtags(url);
        assert_eq!(pb.acont, "dubbed-auto");
        assert_eq!(pb.lang, "en");
    }

    #[test]
    fn preroll_ad_wait_dedupes_and_clamps() {
        let doc = json!({
            "adPlacements": [{
                "adPlacementRenderer": {
                    "config": { "adPlacementConfig": { "kind": "AD_PLACEMENT_KIND_START" } },
                    "renderer": {
                        "instreamVideoAdRenderer": {
                            "externalVideoId": "ad1",
                            "skipOffsetMilliseconds": 5000
                        }
                    }
                }
            }],
            "adSlots": [{
                "adSlotRenderer": {
                    "adSlotMetadata": { "triggerEvent": "SLOT_TRIGGER_EVENT_BEFORE_CONTENT" },
                    "fulfillmentContent": {
                        "instreamVideoAdRenderer": {
                            "externalVideoId": "ad2",
                            "playerVars": "foo=1&length_seconds=6&bar=2"
                        }
                    }
                }
            }]
        });
        assert_eq!(parse_preroll_ad_wait_ms(&doc), 11_000);
    }

    #[test]
    fn bot_login_refusal_distinguishes_age_gate() {
        assert!(is_bot_login_refusal(
            "LOGIN_REQUIRED",
            "Sign in to confirm you're not a bot"
        ));
        assert!(!is_bot_login_refusal(
            "LOGIN_REQUIRED",
            "Sign in to confirm your age"
        ));
        assert!(!is_bot_login_refusal(
            "LOGIN_REQUIRED",
            "Connectez-vous pour confirmer votre âge"
        ));
    }

    #[test]
    fn unauth_bot_cooldown_backs_off_and_resets() {
        let mut st = UnauthBotCooldownState::default();
        let t0 = Instant::now();
        assert!(!st.is_cooled_down(t0));

        assert_eq!(st.mark(t0), Duration::from_secs(600));
        assert!(st.is_cooled_down(t0 + Duration::from_secs(599)));
        assert!(!st.is_cooled_down(t0 + Duration::from_secs(600)));

        let t1 = t0 + Duration::from_secs(601);
        assert_eq!(st.mark(t1), Duration::from_secs(1800));
        let t2 = t1 + Duration::from_secs(1801);
        assert_eq!(st.mark(t2), Duration::from_secs(7200));
        let t3 = t2 + Duration::from_secs(7201);
        assert_eq!(st.mark(t3), Duration::from_secs(21_600));
        let t4 = t3 + Duration::from_secs(21_601);
        assert_eq!(st.mark(t4), Duration::from_secs(21_600));

        st.clear();
        assert!(!st.is_cooled_down(t4));
        assert_eq!(st.mark(t4), Duration::from_secs(600));
    }
}
