use std::sync::Arc;

use serde_json::Value;

use crate::fetch::{FetchResponse, fetch_async, fetch_blocking};
use crate::net_core::{CancelHandle, log_msg, runtime};
use crate::remote_config;

use super::{
    CaptionCue, ChannelBadge, Chapter, MAX_BODY_BYTES, VideoDetails, YtClient, client_def,
    client_headers, dump_body, ensure_visitor, fetch_watch_next_cached_async, http_error,
    is_ignored_branch, parse_yt_json, post_as_account_async, res_ok, trimmed, yarr, ybool, yfind,
    yint, yobj, ystr, ystr_opt, ysv, ytext, ythumb,
};

pub(crate) fn continuation_token(node: &Value) -> String {
    yfind(node, "continuationCommand")
        .filter(|c| c.is_object())
        .map_or_else(String::new, |c| ystr(c, "token"))
}

pub(crate) fn find_comments_token(node: &Value) -> String {
    match node {
        Value::Object(map) => {
            if let Some(isr) = yobj(node, "itemSectionRenderer")
                && ystr_opt(isr, "sectionIdentifier") == "comment-item-section"
            {
                return continuation_token(isr);
            }
            for (k, v) in map {
                if is_ignored_branch(k) {
                    continue;
                }
                let tok = find_comments_token(v);
                if !tok.is_empty() {
                    return tok;
                }
            }
            String::new()
        }
        Value::Array(arr) => {
            for v in arr {
                let tok = find_comments_token(v);
                if !tok.is_empty() {
                    return tok;
                }
            }
            String::new()
        }
        _ => String::new(),
    }
}

fn chapter_title_of(obj: &Value, key: &str) -> String {
    let Some(v) = obj.as_object().and_then(|o| o.get(key)) else {
        return String::new();
    };
    if let Some(s) = v.as_str() {
        return trimmed(s);
    }
    if v.is_object() {
        return trimmed(&ytext(Some(v)));
    }
    String::new()
}

pub(crate) fn parse_timestamp_ms(s: &str) -> Option<i64> {
    let s = s.trim_matches([' ', '\t']);
    if s.is_empty() {
        return None;
    }
    let mut parts = [0i64; 3];
    let mut count = 0usize;
    for seg in s.split(':') {
        if count >= 3 || seg.is_empty() || (count > 0 && seg.len() != 2) {
            return None;
        }
        if !seg.bytes().all(|b| b.is_ascii_digit()) {
            return None;
        }
        parts[count] = seg.parse::<i64>().ok()?;
        count += 1;
    }
    match count {
        2 if (0..=240).contains(&parts[0]) && (0..60).contains(&parts[1]) => {
            Some((parts[0] * 60 + parts[1]) * 1000)
        }
        3 if (0..=99).contains(&parts[0])
            && (0..60).contains(&parts[1])
            && (0..60).contains(&parts[2]) =>
        {
            Some((parts[0] * 3600 + parts[1] * 60 + parts[2]) * 1000)
        }
        _ => None,
    }
}

fn collect_chapters_from_markers_map(bar: &Value, out: &mut Vec<Chapter>) {
    let Some(map) = yarr(bar, "markersMap") else {
        return;
    };
    let mut best_rank = 0;
    let mut best = Vec::new();
    for entry in map {
        let rank = match ystr_opt(entry, "key") {
            "DESCRIPTION_CHAPTERS" => 3,
            "AUTO_CHAPTERS" => 2,
            _ => 1,
        };
        if rank <= best_rank {
            continue;
        }
        let Some(chapters) = yobj(entry, "value").and_then(|v| yarr(v, "chapters")) else {
            continue;
        };
        let mut cand = Vec::new();
        for item in chapters {
            let Some(cr) = yobj(item, "chapterRenderer") else {
                continue;
            };
            let title = chapter_title_of(cr, "title");
            let start_ms = yint(cr, "timeRangeStartMillis");
            if !title.is_empty() && start_ms >= 0 {
                cand.push(Chapter { start_ms, title });
            }
        }
        if !cand.is_empty() {
            best_rank = rank;
            best = cand;
        }
    }
    *out = best;
}

fn walk_chapter_entities(node: &Value, best_rank: &mut i32, best: &mut Vec<Chapter>) {
    match node {
        Value::Object(map) => {
            if let Some(ent) = yobj(node, "macroMarkersListEntity")
                && let Some(ml) = yobj(ent, "markersList")
            {
                let mtype = ystr_opt(ml, "markerType");
                if mtype != "MARKER_TYPE_HEATMAP" {
                    let rank = match mtype {
                        "MARKER_TYPE_CHAPTERS" => 3,
                        "MARKER_TYPE_TIMESTAMPS" => 2,
                        _ => 1,
                    };
                    if rank > *best_rank
                        && let Some(markers) = yarr(ml, "markers")
                    {
                        let mut cand = Vec::new();
                        for m in markers {
                            let title = chapter_title_of(m, "title");
                            let start_ms = yint(m, "startMillis");
                            if !title.is_empty() && start_ms >= 0 {
                                cand.push(Chapter { start_ms, title });
                            }
                        }
                        if !cand.is_empty() {
                            *best_rank = rank;
                            *best = cand;
                        }
                    }
                }
            }
            for v in map.values() {
                walk_chapter_entities(v, best_rank, best);
            }
        }
        Value::Array(arr) => {
            for v in arr {
                walk_chapter_entities(v, best_rank, best);
            }
        }
        _ => {}
    }
}

#[allow(clippy::cast_possible_truncation)]
fn walk_macro_markers_renderers(node: &Value, out: &mut Vec<Chapter>) {
    if !out.is_empty() {
        return;
    }
    match node {
        Value::Object(map) => {
            if let Some(mm) = yobj(node, "macroMarkersListRenderer")
                && let Some(contents) = yarr(mm, "contents")
            {
                let mut cand = Vec::new();
                for item in contents {
                    let Some(ir) = yobj(item, "macroMarkersListItemRenderer") else {
                        continue;
                    };
                    let title = chapter_title_of(ir, "title");
                    if title.is_empty() {
                        continue;
                    }
                    let mut start_ms: i64 = -1;
                    if let Some(we) = yobj(ir, "onTap").and_then(|o| yobj(o, "watchEndpoint"))
                        && let Some(sts) = we.get("startTimeSeconds")
                    {
                        if let Some(f) = sts.as_f64()
                            && !sts.is_i64()
                            && !sts.is_u64()
                        {
                            start_ms = (f * 1000.0 + 0.5) as i64;
                        } else if sts.is_number() || sts.is_string() {
                            start_ms = yint(we, "startTimeSeconds").saturating_mul(1000);
                        }
                    }
                    if start_ms < 0
                        && let Some(ms) =
                            parse_timestamp_ms(&chapter_title_of(ir, "timeDescription"))
                    {
                        start_ms = ms;
                    }
                    if start_ms >= 0 {
                        cand.push(Chapter { start_ms, title });
                    }
                }
                if !cand.is_empty() {
                    *out = cand;
                    return;
                }
            }
            for v in map.values() {
                walk_macro_markers_renderers(v, out);
                if !out.is_empty() {
                    return;
                }
            }
        }
        Value::Array(arr) => {
            for v in arr {
                walk_macro_markers_renderers(v, out);
                if !out.is_empty() {
                    return;
                }
            }
        }
        _ => {}
    }
}

pub(crate) fn extract_chapters(root: &Value) -> Vec<Chapter> {
    let mut chapters = Vec::new();
    if let Some(bar) = yfind(root, "multiMarkersPlayerBarRenderer") {
        collect_chapters_from_markers_map(bar, &mut chapters);
    }
    if chapters.is_empty() {
        let mut best_rank = 0;
        if let Some(muts) = yobj(root, "frameworkUpdates")
            .and_then(|fu| yobj(fu, "entityBatchUpdate"))
            .and_then(|ebu| ebu.get("mutations"))
            .filter(|m| m.is_array())
        {
            walk_chapter_entities(muts, &mut best_rank, &mut chapters);
        } else {
            walk_chapter_entities(root, &mut best_rank, &mut chapters);
        }
    }
    if chapters.is_empty() {
        walk_macro_markers_renderers(root, &mut chapters);
    }
    chapters.retain(|c| c.start_ms >= 0 && !c.title.is_empty());
    chapters.sort_by_key(|c| c.start_ms);
    chapters.dedup_by_key(|c| c.start_ms);
    chapters.truncate(500);
    chapters
}

fn normalize_url(mut url: String) -> String {
    if url.starts_with("//") {
        url.insert_str(0, "https:");
    }
    url
}

fn avatar_url_from_node(node: &Value) -> String {
    if let Some(av) = yfind(node, "avatarViewModel")
        && let Some(sources) = yobj(av, "image").and_then(|img| yarr(img, "sources"))
        && let Some(last) = sources.last()
    {
        let u = ystr(last, "url");
        if !u.is_empty() {
            return normalize_url(u);
        }
    }
    if let Some(sources) = yfind(node, "sources").and_then(Value::as_array)
        && let Some(last) = sources.last()
    {
        let u = ystr(last, "url");
        if !u.is_empty() {
            return normalize_url(u);
        }
    }
    let u = ythumb(yfind(node, "thumbnail"));
    if !u.is_empty() {
        return normalize_url(u);
    }
    normalize_url(ythumb(Some(node)))
}

fn collect_stack_avatars(owner: &Value) -> Vec<String> {
    let mut out = Vec::new();
    let Some(avatars) = yfind(owner, "avatarStackViewModel").and_then(|s| yarr(s, "avatars"))
    else {
        return out;
    };
    for av in avatars {
        let u = avatar_url_from_node(av);
        if !u.is_empty() {
            out.push(u);
        }
    }
    out
}

fn extract_channel_subscribers(item: &Value) -> String {
    let raw = trimmed(&ytext(yobj(item, "subtitle")));
    if raw.is_empty() {
        return String::new();
    }
    if raw.contains('\u{2022}') || raw.contains('\u{00B7}') {
        for part in raw.split(['\u{2022}', '\u{00B7}']) {
            let p = trimmed(part);
            if !p.is_empty() && !p.starts_with('@') {
                return p;
            }
        }
    }
    if raw.starts_with('@') {
        return String::new();
    }
    raw
}

fn push_unique_channel(out: &mut Vec<ChannelBadge>, badge: ChannelBadge) {
    if badge.id.is_empty() && badge.name.is_empty() {
        return;
    }
    if let Some(existing) = out.iter_mut().find(|c| {
        (!badge.id.is_empty() && c.id == badge.id) || (badge.id.is_empty() && c.name == badge.name)
    }) {
        if existing.name.is_empty() {
            existing.name = badge.name;
        }
        if existing.avatar.is_empty() {
            existing.avatar = badge.avatar;
        }
        if existing.subscribers.is_empty() {
            existing.subscribers = badge.subscribers;
        }
        return;
    }
    out.push(badge);
}

pub(crate) fn extract_owner_channels(owner: &Value) -> Vec<ChannelBadge> {
    let mut out = Vec::new();

    // 1. YouTube Collaborations dialog (showDialogCommand -> dialogViewModel -> listViewModel -> listItems).
    if let Some(list_items) = yfind(owner, "listViewModel").and_then(|lv| yarr(lv, "listItems")) {
        for entry in list_items {
            let item = yobj(entry, "listItemViewModel").unwrap_or(entry);
            let id =
                yfind(item, "browseEndpoint").map_or_else(String::new, |be| ystr(be, "browseId"));
            let name = trimmed(&ytext(yobj(item, "title")));
            let avatar = avatar_url_from_node(item);
            let subscribers = extract_channel_subscribers(item);
            if !id.is_empty() || !name.is_empty() {
                push_unique_channel(
                    &mut out,
                    ChannelBadge {
                        id,
                        name,
                        avatar,
                        subscribers,
                    },
                );
            }
        }
    }

    // 2. Fallback: multiple runs in `title.runs` with distinct `browseEndpoint.browseId`s,
    // paired with avatars from `avatarStackViewModel`.
    let stack_avatars = collect_stack_avatars(owner);
    if out.len() < 2
        && let Some(runs) = yobj(owner, "title").and_then(|t| yarr(t, "runs"))
    {
        let mut run_channels = Vec::new();
        for run in runs {
            let Some(be) = yfind(run, "browseEndpoint") else {
                continue;
            };
            let id = ystr(be, "browseId");
            if id.is_empty() {
                continue;
            }
            let name = trimmed(ystr_opt(run, "text"));
            let avatar = stack_avatars
                .get(run_channels.len())
                .cloned()
                .unwrap_or_default();
            push_unique_channel(
                &mut run_channels,
                ChannelBadge {
                    id,
                    name,
                    avatar,
                    subscribers: String::new(),
                },
            );
        }
        if run_channels.len() >= 2 && run_channels.len() > out.len() {
            out = run_channels;
        }
    }

    // Fill any missing avatars from avatarStackViewModel by index.
    for (idx, ch) in out.iter_mut().enumerate() {
        if ch.avatar.is_empty()
            && let Some(u) = stack_avatars.get(idx)
        {
            ch.avatar.clone_from(u);
        }
    }
    out
}

fn parse_owner_details(root: &Value, out: &mut VideoDetails) {
    if let Some(primary) = yfind(root, "videoPrimaryInfoRenderer") {
        out.date = ytext(yobj(primary, "dateText"));
    }
    if let Some(owner) = yfind(root, "videoOwnerRenderer") {
        out.channel = ytext(yobj(owner, "title"));
        out.channel_avatar = normalize_url(ythumb(yobj(owner, "thumbnail")));
        out.subscribers = ytext(yobj(owner, "subscriberCountText"));
        if let Some(browse) = yfind(owner, "browseId").and_then(Value::as_str) {
            browse.clone_into(&mut out.channel_id);
        }
        out.channels = extract_owner_channels(owner);
        if out.channel_avatar.is_empty() {
            if let Some(first) = out.channels.first()
                && !first.avatar.is_empty()
            {
                out.channel_avatar.clone_from(&first.avatar);
            } else if let Some(first_stack) = collect_stack_avatars(owner).into_iter().next() {
                out.channel_avatar = first_stack;
            }
        }
        if let Some(first) = out.channels.first() {
            if out.channel_id.is_empty() && !first.id.is_empty() {
                out.channel_id.clone_from(&first.id);
            }
            if out.channel.is_empty() && !first.name.is_empty() {
                out.channel.clone_from(&first.name);
            }
        }
    }
    if out.channel_id.is_empty()
        && let Some(sub) = yfind(root, "subscribeButtonRenderer").filter(|s| s.is_object())
    {
        out.channel_id = ystr(sub, "channelId");
    }
    out.channel_avatar = normalize_url(std::mem::take(&mut out.channel_avatar));
    if let Some(first) = out.channels.first_mut()
        && first.avatar.is_empty()
        && !out.channel_avatar.is_empty()
    {
        first.avatar.clone_from(&out.channel_avatar);
    }
    if out.channels.is_empty() && (!out.channel_id.is_empty() || !out.channel.is_empty()) {
        out.channels.push(ChannelBadge {
            id: out.channel_id.clone(),
            name: out.channel.clone(),
            avatar: out.channel_avatar.clone(),
            subscribers: out.subscribers.clone(),
        });
    }
}

fn parse_like_count(root: &Value) -> String {
    let mut like_count = String::new();
    if let Some(lb) = yfind(root, "likeButtonViewModel") {
        if let Some(t) = yfind(lb, "defaultButtonViewModel")
            .and_then(|b| yfind(b, "buttonViewModel"))
            .map(|vm| ystr(vm, "title"))
            && !t.is_empty()
        {
            like_count = trimmed(&t);
        }
        if like_count.is_empty()
            && let Some(txt) =
                yfind(lb, "likeCountEntity").and_then(|ent| yfind(ent, "likeCountIfIndifferent"))
        {
            like_count = ytext(Some(txt));
        }
    } else if let Some(seg) = yfind(root, "segmentedLikeDislikeButtonRenderer")
        && let Some(lb) = yfind(seg, "likeButton")
    {
        like_count = ytext(yobj(lb, "toggleButtonRenderer").and_then(|t| yobj(t, "defaultText")));
    }
    if !like_count.bytes().any(|b| b.is_ascii_digit()) {
        like_count.clear();
    }
    like_count
}

impl YtClient {
    pub fn details(
        &self,
        video_id: &str,
        access_token: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<VideoDetails, String> {
        let (visitor, web_ver) = ensure_visitor(cancel)?;
        let def = client_def("search", &visitor, &web_ver);
        let headers = client_headers(&def, &visitor);
        let body = dump_body(&def, &[("videoId", video_id)]);

        let (res, tv): (Arc<FetchResponse>, Option<Arc<FetchResponse>>) =
            runtime().block_on(async {
                let web_key = format!("web:{video_id}");
                let web_fut = fetch_watch_next_cached_async(&web_key, cancel, || async {
                    fetch_async(
                        "POST",
                        "https://www.youtube.com/youtubei/v1/next?prettyPrint=false",
                        &headers,
                        &body,
                        MAX_BODY_BYTES,
                        None,
                    )
                    .await
                });
                if access_token.is_empty() {
                    (web_fut.await, None)
                } else {
                    let tv_key = format!("tv:{video_id}:{access_token}");
                    let tv_fut = fetch_watch_next_cached_async(&tv_key, cancel, || async {
                        post_as_account_async("next", &[("videoId", video_id)], access_token, None)
                            .await
                    });
                    let (w, t) = tokio::join!(web_fut, tv_fut);
                    (w, Some(t))
                }
            });

        if !res_ok(&res) {
            return Err(http_error("next", &res));
        }
        let Ok(root) = parse_yt_json(&res.body, false) else {
            return Err("next: invalid json".to_owned());
        };
        let mut out = VideoDetails::default();
        parse_owner_details(&root, &mut out);
        out.like_count = parse_like_count(&root);
        let comments_tok = find_comments_token(&root);
        if !comments_tok.is_empty() {
            self.store_comments_token(video_id, &comments_tok);
        }
        out.chapters = extract_chapters(&root);
        drop(root);

        if !access_token.is_empty() {
            if let Some(tv_res) = tv.as_ref()
                && res_ok(tv_res)
                && let Ok(t) = parse_yt_json(&tv_res.body, false)
                && t.is_object()
            {
                if let Some(sub) = yfind(&t, "subscribeButtonRenderer").filter(|s| s.is_object()) {
                    if sub.get("subscribed").is_some() {
                        out.subscribed = i32::from(ybool(sub, "subscribed", false));
                    }
                    if out.channel_id.is_empty() {
                        out.channel_id = ystr(sub, "channelId");
                    }
                }
                if out.subscribed < 0
                    && let Some(sse) =
                        yfind(&t, "subscriptionStateEntity").filter(|s| s.is_object())
                    && sse.get("subscribed").is_some()
                {
                    out.subscribed = i32::from(ybool(sse, "subscribed", false));
                }
            } else {
                let diag = tv
                    .as_ref()
                    .map_or_else(|| "failed".to_owned(), |r| http_error("tv next", r));
                log_msg(&format!("yt: details {video_id}: account state {diag}"));
            }
        }
        Ok(out)
    }
}

pub(crate) fn drop_param(url: &str, name: &str) -> String {
    let Some((base, query)) = url.split_once('?') else {
        return url.to_owned();
    };
    let mut out = String::with_capacity(url.len());
    out.push_str(base);
    out.push('?');
    let mut first = true;
    for pair in query.split('&') {
        if pair.is_empty() {
            continue;
        }
        let key = pair.split_once('=').map_or(pair, |(k, _)| k);
        if key != name {
            if !first {
                out.push('&');
            }
            out.push_str(pair);
            first = false;
        }
    }
    out
}

pub(crate) fn parse_json3_captions(root: &Value) -> Vec<CaptionCue> {
    let mut out = Vec::new();
    if let Some(events) = yarr(root, "events") {
        out.reserve(events.len());
        for e in events {
            let Some(segs) = yarr(e, "segs") else {
                continue;
            };
            let mut text = String::new();
            for seg in segs {
                if let Some(u) = seg.get("utf8") {
                    text.push_str(ysv(u));
                }
            }
            let trimmed_text = text.trim_matches([' ', '\r', '\n', '\t']);
            if trimmed_text.is_empty() {
                continue;
            }
            let start_ms = yint(e, "tStartMs");
            let dur = yint(e, "dDurationMs");
            let end_ms = if dur > 0 { start_ms + dur } else { 0 };
            out.push(CaptionCue {
                start_ms,
                end_ms,
                text: trimmed_text.to_owned(),
            });
        }
    }
    for i in 0..out.len() {
        if out[i].end_ms > out[i].start_ms {
            continue;
        }
        if i + 1 < out.len() && out[i + 1].start_ms > out[i].start_ms {
            out[i].end_ms = out[i + 1].start_ms.min(out[i].start_ms + 5000);
        } else {
            out[i].end_ms = out[i].start_ms + 3000;
        }
    }
    out
}

pub fn fetch_captions(
    url: &str,
    translate_to: &str,
    cancel: Option<&CancelHandle>,
) -> Result<Vec<CaptionCue>, String> {
    let mut base = drop_param(&drop_param(url, "fmt"), "tlang");
    if !base.contains('?') {
        base.push_str("?fmt=json3");
    } else if base.ends_with('?') || base.ends_with('&') {
        base.push_str("fmt=json3");
    } else {
        base.push_str("&fmt=json3");
    }
    if !translate_to.is_empty() {
        base.push_str("&tlang=");
        base.push_str(translate_to);
    }
    let headers = [(
        "User-Agent".to_owned(),
        remote_config::str_path(&["innertube", "search", "userAgent"], ""),
    )];
    let res = fetch_blocking("GET", &base, &headers, &[], MAX_BODY_BYTES, cancel);
    if !res_ok(&res) {
        return Err(http_error("captions", &res));
    }
    if res.body.is_empty() {
        return Err("captions: empty answer".to_owned());
    }
    let Ok(root) = serde_json::from_slice::<Value>(&res.body) else {
        return Err("captions: invalid json".to_owned());
    };
    if !root.is_object() {
        return Err("captions: invalid json".to_owned());
    }
    Ok(parse_json3_captions(&root))
}

#[cfg(test)]
mod tests {
    use serde_json::json;

    use super::*;

    #[test]
    fn parse_timestamp_handles_mmss_and_hhmmss() {
        assert_eq!(parse_timestamp_ms("0:00"), Some(0));
        assert_eq!(parse_timestamp_ms("12:34"), Some((12 * 60 + 34) * 1000));
        assert_eq!(
            parse_timestamp_ms("1:02:03"),
            Some((3600 + 2 * 60 + 3) * 1000)
        );
        assert_eq!(parse_timestamp_ms("1:5"), None);
        assert_eq!(parse_timestamp_ms("bad"), None);
    }

    #[test]
    fn extract_chapters_prefers_description_chapters() {
        let doc = json!({
            "multiMarkersPlayerBarRenderer": {
                "markersMap": [
                    {
                        "key": "AUTO_CHAPTERS",
                        "value": { "chapters": [{ "chapterRenderer": { "title": { "simpleText": "Auto" }, "timeRangeStartMillis": 0 } }] }
                    },
                    {
                        "key": "DESCRIPTION_CHAPTERS",
                        "value": {
                            "chapters": [
                                { "chapterRenderer": { "title": { "simpleText": "Part 2" }, "timeRangeStartMillis": 60000 } },
                                { "chapterRenderer": { "title": { "simpleText": "Intro" }, "timeRangeStartMillis": 0 } }
                            ]
                        }
                    }
                ]
            }
        });
        let ch = extract_chapters(&doc);
        assert_eq!(ch.len(), 2);
        assert_eq!(ch[0].title, "Intro");
        assert_eq!(ch[0].start_ms, 0);
        assert_eq!(ch[1].title, "Part 2");
        assert_eq!(ch[1].start_ms, 60_000);
    }

    #[test]
    fn drop_param_and_json3_infer_duration() {
        assert_eq!(
            drop_param("https://yt/timedtext?v=1&fmt=srv3&lang=en", "fmt"),
            "https://yt/timedtext?v=1&lang=en"
        );
        let j = json!({
            "events": [
                { "tStartMs": 1000, "segs": [{ "utf8": "Hello " }, { "utf8": "world" }] },
                { "tStartMs": 3500, "dDurationMs": 2000, "segs": [{ "utf8": "Next" }] }
            ]
        });
        let cues = parse_json3_captions(&j);
        assert_eq!(cues.len(), 2);
        assert_eq!(cues[0].text, "Hello world");
        assert_eq!(cues[0].end_ms, 3500);
        assert_eq!(cues[1].end_ms, 5500);
    }

    #[test]
    fn parse_owner_details_extracts_collaborator_channels_from_dialog() {
        let doc = json!({
            "videoOwnerRenderer": {
                "title": { "runs": [{ "text": "Creator A and Creator B" }] },
                "subscriberCountText": { "simpleText": "2.1M subscribers" },
                "avatarStack": {
                    "avatarStackViewModel": {
                        "avatars": [
                            { "avatarViewModel": { "image": { "sources": [{ "url": "//yt3.ggpht.com/a.jpg" }] } } },
                            { "avatarViewModel": { "image": { "sources": [{ "url": "https://yt3.ggpht.com/b.jpg" }] } } }
                        ]
                    }
                },
                "navigationEndpoint": {
                    "showDialogCommand": {
                        "panelLoadingStrategy": {
                            "inlineContent": {
                                "dialogViewModel": {
                                    "customContent": {
                                        "listViewModel": {
                                            "listItems": [
                                                {
                                                    "listItemViewModel": {
                                                        "title": { "content": "Creator A" },
                                                        "subtitle": { "content": "1.2M subscribers" },
                                                        "leadingAccessory": {
                                                            "avatarViewModel": {
                                                                "image": { "sources": [{ "url": "//yt3.ggpht.com/a.jpg" }] }
                                                            }
                                                        },
                                                        "rendererContext": {
                                                            "commandContext": {
                                                                "onTap": {
                                                                    "innertubeCommand": {
                                                                        "browseEndpoint": { "browseId": "UC_A" }
                                                                    }
                                                                }
                                                            }
                                                        }
                                                    }
                                                },
                                                {
                                                    "listItemViewModel": {
                                                        "title": { "content": "Creator B" },
                                                        "subtitle": { "content": "@creatorb \u{00B7} 850K subscribers" },
                                                        "leadingAccessory": {
                                                            "avatarViewModel": {
                                                                "image": { "sources": [{ "url": "https://yt3.ggpht.com/b.jpg" }] }
                                                            }
                                                        },
                                                        "rendererContext": {
                                                            "commandContext": {
                                                                "onTap": {
                                                                    "innertubeCommand": {
                                                                        "browseEndpoint": { "browseId": "UC_B" }
                                                                    }
                                                                }
                                                            }
                                                        }
                                                    }
                                                }
                                            ]
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        });
        let mut details = VideoDetails::default();
        parse_owner_details(&doc, &mut details);
        assert_eq!(details.channel_id, "UC_A");
        assert_eq!(details.channel_avatar, "https://yt3.ggpht.com/a.jpg");
        assert_eq!(details.channels.len(), 2);
        assert_eq!(details.channels[0].id, "UC_A");
        assert_eq!(details.channels[0].name, "Creator A");
        assert_eq!(details.channels[0].avatar, "https://yt3.ggpht.com/a.jpg");
        assert_eq!(details.channels[0].subscribers, "1.2M subscribers");
        assert_eq!(details.channels[1].id, "UC_B");
        assert_eq!(details.channels[1].name, "Creator B");
        assert_eq!(details.channels[1].avatar, "https://yt3.ggpht.com/b.jpg");
        assert_eq!(details.channels[1].subscribers, "850K subscribers");
    }

    #[test]
    fn parse_owner_details_handles_single_channel_and_run_fallback() {
        let single = json!({
            "videoOwnerRenderer": {
                "title": { "runs": [{ "text": "Solo", "navigationEndpoint": { "browseEndpoint": { "browseId": "UC_SOLO" } } }] },
                "thumbnail": { "thumbnails": [{ "url": "//yt3.ggpht.com/solo.jpg" }] }
            }
        });
        let mut d1 = VideoDetails::default();
        parse_owner_details(&single, &mut d1);
        assert_eq!(d1.channels.len(), 1);
        assert_eq!(d1.channels[0].id, "UC_SOLO");
        assert_eq!(d1.channels[0].avatar, "https://yt3.ggpht.com/solo.jpg");

        let runs_collab = json!({
            "videoOwnerRenderer": {
                "title": {
                    "runs": [
                        { "text": "Ch1", "navigationEndpoint": { "browseEndpoint": { "browseId": "UC_1" } } },
                        { "text": " and " },
                        { "text": "Ch2", "navigationEndpoint": { "browseEndpoint": { "browseId": "UC_2" } } }
                    ]
                },
                "avatarStack": {
                    "avatarStackViewModel": {
                        "avatars": [
                            { "avatarViewModel": { "image": { "sources": [{ "url": "https://img/1.jpg" }] } } },
                            { "avatarViewModel": { "image": { "sources": [{ "url": "https://img/2.jpg" }] } } }
                        ]
                    }
                }
            }
        });
        let mut d2 = VideoDetails::default();
        parse_owner_details(&runs_collab, &mut d2);
        assert_eq!(d2.channels.len(), 2);
        assert_eq!(d2.channels[0].id, "UC_1");
        assert_eq!(d2.channels[0].avatar, "https://img/1.jpg");
        assert_eq!(d2.channels[1].id, "UC_2");
        assert_eq!(d2.channels[1].avatar, "https://img/2.jpg");
    }
}
