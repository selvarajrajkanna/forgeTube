use std::sync::Arc;

use serde_json::Value;

use crate::fetch::{FetchResponse, fetch_async, fetch_blocking};
use crate::net_core::{CancelHandle, log_msg, runtime};
use crate::remote_config;

use super::{
    CaptionCue, ChannelBadge, Chapter, MAX_BODY_BYTES, VideoDetails, YtClient, client_def,
    client_headers, dump_body, ensure_visitor, fetch_watch_next_cached_async,
    fetch_watch_next_fresh_async, http_error, is_ignored_branch, parse_yt_json, post_as_account,
    post_as_account_async, res_ok, trimmed, yarr, yfind, yint, yobj, ystr, ystr_opt, ysv, ytext,
    ythumb,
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
    if *best_rank >= 3 {
        return;
    }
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
            for (k, v) in map {
                if is_ignored_branch(k) {
                    continue;
                }
                walk_chapter_entities(v, best_rank, best);
                if *best_rank >= 3 {
                    return;
                }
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
            for (k, v) in map {
                if is_ignored_branch(k) {
                    continue;
                }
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

fn text_value(v: &Value) -> String {
    if let Some(s) = v.as_str() {
        return trimmed(s);
    }
    trimmed(&ytext(Some(v)))
}

fn extract_sub_from_text(raw: &str) -> String {
    let raw = trimmed(raw);
    if raw.is_empty() {
        return String::new();
    }
    let mut fallback = String::new();
    for part in raw.split(['\u{2022}', '\u{00B7}', '\n']) {
        let p = trimmed(part);
        if p.is_empty() || p.starts_with('@') {
            continue;
        }
        if p.bytes().any(|b| b.is_ascii_digit()) {
            return p;
        }
        if fallback.is_empty() {
            fallback = p;
        }
    }
    fallback
}

fn extract_channel_subscribers(item: &Value) -> String {
    if let Some(sub) = item.as_object().and_then(|o| o.get("subtitle")) {
        let s = extract_sub_from_text(&text_value(sub));
        if !s.is_empty() {
            return s;
        }
    }
    if let Some(subs) = yarr(item, "subtitles") {
        for entry in subs {
            let s = extract_sub_from_text(&text_value(entry));
            if !s.is_empty() {
                return s;
            }
        }
    }
    if let Some(sct) = item.as_object().and_then(|o| o.get("subscriberCountText")) {
        let s = extract_sub_from_text(&text_value(sct));
        if !s.is_empty() {
            return s;
        }
    }
    if let Some(meta) = yobj(item, "metadata")
        && let Some(parts) = yfind(meta, "metadataParts").and_then(Value::as_array)
    {
        for part in parts {
            let text = part
                .as_object()
                .and_then(|o| o.get("text"))
                .map_or_else(String::new, text_value);
            let s = extract_sub_from_text(&text);
            if !s.is_empty() {
                return s;
            }
        }
    }
    String::new()
}

fn parse_channel_header_subscribers(root: &Value) -> (String, String) {
    let mut subscribers = String::new();
    let mut avatar = String::new();
    if let Some(meta) = yfind(root, "channelMetadataRenderer") {
        avatar = normalize_url(ythumb(yobj(meta, "avatar")));
    }
    if let Some(page) = yfind(root, "pageHeaderViewModel")
        && let Some(rows) = yfind(page, "metadataRows").and_then(Value::as_array)
    {
        'rows: for row in rows {
            if let Some(parts) = yarr(row, "metadataParts") {
                for part in parts {
                    let t = part
                        .as_object()
                        .and_then(|o| o.get("text"))
                        .map_or_else(String::new, text_value);
                    let lower = t.to_ascii_lowercase();
                    if lower.contains("subscriber") || lower.contains("abonn") {
                        subscribers = t;
                        break 'rows;
                    }
                }
            }
        }
    }
    if subscribers.is_empty()
        && let Some(c4) = yfind(root, "c4TabbedHeaderRenderer")
    {
        subscribers = trimmed(&ytext(yobj(c4, "subscriberCountText")));
        if avatar.is_empty() {
            avatar = normalize_url(ythumb(yobj(c4, "avatar")));
        }
    }
    (subscribers, avatar)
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
    if let Some(first) = out.channels.first_mut() {
        if first.avatar.is_empty() && !out.channel_avatar.is_empty() {
            first.avatar.clone_from(&out.channel_avatar);
        }
        if first.subscribers.is_empty() && !out.subscribers.is_empty() {
            first.subscribers.clone_from(&out.subscribers);
        }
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

fn find_subscription_entity(
    node: &Value,
    target_key: &str,
    expected_channel_id: &str,
    best: &mut Option<(u8, bool)>,
) {
    if best.is_some_and(|(b, _)| b >= 3) {
        return;
    }
    match node {
        Value::Object(map) => {
            if let Some(sse) = yobj(node, "subscriptionStateEntity")
                && let Some(subscribed) = sse.get("subscribed").and_then(Value::as_bool)
            {
                let key = ystr_opt(sse, "key");
                let score = if !target_key.is_empty() && key == target_key {
                    3
                } else if !expected_channel_id.is_empty() && key.contains(expected_channel_id) {
                    2
                } else {
                    1
                };
                if best.is_none_or(|(b, _)| score > b) {
                    *best = Some((score, subscribed));
                }
            }
            for (k, v) in map {
                if is_ignored_branch(k) {
                    continue;
                }
                find_subscription_entity(v, target_key, expected_channel_id, best);
            }
        }
        Value::Array(arr) => {
            for v in arr {
                find_subscription_entity(v, target_key, expected_channel_id, best);
            }
        }
        _ => {}
    }
}

fn find_subscribe_toggle(
    node: &Value,
    expected_channel_id: &str,
    best: &mut Option<(u8, bool, String)>,
) {
    match node {
        Value::Object(map) => {
            if let Some(tbr) = yobj(node, "toggleButtonRenderer")
                && let Some(toggled) = tbr.get("isToggled").and_then(Value::as_bool)
            {
                let sub_ep =
                    yobj(tbr, "defaultServiceEndpoint").and_then(|e| yobj(e, "subscribeEndpoint"));
                let unsub_ep = yobj(tbr, "toggledServiceEndpoint")
                    .and_then(|e| yobj(e, "unsubscribeEndpoint"));
                if sub_ep.is_some() || unsub_ep.is_some() {
                    let cid = sub_ep
                        .or(unsub_ep)
                        .and_then(|ep| yarr(ep, "channelIds"))
                        .and_then(|ids| ids.first())
                        .and_then(Value::as_str)
                        .unwrap_or("")
                        .to_owned();
                    let score = if !expected_channel_id.is_empty() && cid == expected_channel_id {
                        2
                    } else {
                        u8::from(cid.is_empty() || expected_channel_id.is_empty())
                    };
                    if score > 0 && best.as_ref().is_none_or(|(b, _, _)| score > *b) {
                        *best = Some((score, toggled, cid));
                    }
                }
            }
            for (k, v) in map {
                if is_ignored_branch(k) || k == "secondaryResults" || k == "pivot" {
                    continue;
                }
                find_subscribe_toggle(v, expected_channel_id, best);
            }
        }
        Value::Array(arr) => {
            for v in arr {
                find_subscribe_toggle(v, expected_channel_id, best);
            }
        }
        _ => {}
    }
}

pub(crate) fn parse_tv_subscription_state(
    root: &Value,
    expected_channel_id: &str,
) -> (i32, String) {
    let mut found_channel_id = String::new();
    let mut state_key = String::new();

    if let Some(sub) = yfind(root, "subscribeButtonRenderer").filter(|s| s.is_object()) {
        found_channel_id = ystr(sub, "channelId");
        if let Some(b) = sub.get("subscribed").and_then(Value::as_bool)
            && (expected_channel_id.is_empty()
                || found_channel_id.is_empty()
                || found_channel_id == expected_channel_id)
        {
            return (i32::from(b), found_channel_id);
        }
    }

    if let Some(vm) = yfind(root, "subscribeButtonViewModel").filter(|s| s.is_object()) {
        let vm_cid = ystr(vm, "channelId");
        if found_channel_id.is_empty() {
            found_channel_id = vm_cid;
        }
        state_key = ystr(vm, "subscribeStateEntityKey");
    }

    let mut entity_best = None;
    find_subscription_entity(root, &state_key, expected_channel_id, &mut entity_best);
    if let Some((_, subscribed)) = entity_best {
        return (i32::from(subscribed), found_channel_id);
    }

    let mut toggle_best = None;
    find_subscribe_toggle(root, expected_channel_id, &mut toggle_best);
    if let Some((_, toggled, cid)) = toggle_best {
        if found_channel_id.is_empty() {
            found_channel_id = cid;
        }
        return (i32::from(toggled), found_channel_id);
    }

    (-1, found_channel_id)
}

fn fill_missing_channel_subscribers(
    def: &super::ClientDef,
    headers: &[(String, String)],
    channels: &mut [ChannelBadge],
    cancel: Option<&CancelHandle>,
) {
    if channels.len() < 2
        || !channels
            .iter()
            .any(|c| !c.id.is_empty() && c.subscribers.is_empty())
    {
        return;
    }
    let missing: Vec<(usize, Vec<u8>)> = channels
        .iter()
        .enumerate()
        .take(10)
        .filter(|(_, c)| !c.id.is_empty() && c.subscribers.is_empty())
        .map(|(idx, c)| (idx, dump_body(def, &[("browseId", &c.id)])))
        .collect();
    let fetched: Vec<(usize, FetchResponse)> = runtime().block_on(async {
        let mut set = tokio::task::JoinSet::new();
        for (idx, req_body) in missing {
            let hdrs = headers.to_vec();
            let cancel_tok = cancel.cloned();
            set.spawn(async move {
                let r = fetch_async(
                    "POST",
                    "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false",
                    &hdrs,
                    &req_body,
                    MAX_BODY_BYTES,
                    cancel_tok.as_ref(),
                )
                .await;
                (idx, r)
            });
        }
        let mut results = Vec::new();
        while let Some(Ok(item)) = set.join_next().await {
            results.push(item);
        }
        results
    });
    for (idx, ch_res) in fetched {
        if res_ok(&ch_res)
            && let Ok(ch_root) = parse_yt_json(&ch_res.body, false)
        {
            let (subs, avatar) = parse_channel_header_subscribers(&ch_root);
            if !subs.is_empty() {
                channels[idx].subscribers = subs;
            }
            if channels[idx].avatar.is_empty() && !avatar.is_empty() {
                channels[idx].avatar = avatar;
            }
        }
    }
}

fn parse_web_watch_next(root: &Value) -> (VideoDetails, String) {
    let results_scope = yobj(root, "contents")
        .and_then(|c| yobj(c, "twoColumnWatchNextResults"))
        .and_then(|t| yobj(t, "results"));
    let primary_scope = results_scope.unwrap_or(root);

    let mut out = VideoDetails::default();
    parse_owner_details(primary_scope, &mut out);
    if results_scope.is_some() && out.channel_id.is_empty() && out.channel.is_empty() {
        parse_owner_details(root, &mut out);
    }
    out.like_count = parse_like_count(primary_scope);
    if results_scope.is_some() && out.like_count.is_empty() {
        out.like_count = parse_like_count(root);
    }
    let mut comments_tok = find_comments_token(primary_scope);
    if results_scope.is_some() && comments_tok.is_empty() {
        comments_tok = find_comments_token(root);
    }
    out.chapters = extract_chapters(root);
    (out, comments_tok)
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
                    // Fetch live signed-in account state (ignoring older completed cache entries),
                    // while coalescing with any concurrent TV /next (e.g. related_tv) and publishing
                    // the fresh response to WatchNextCache so related_tv reuses it without a duplicate POST.
                    let tv_key = super::watch_next_tv_key(video_id, access_token);
                    let tv_fields = [("videoId", video_id)];
                    let tv_fut = fetch_watch_next_fresh_async(&tv_key, cancel, || async {
                        post_as_account_async("next", &tv_fields, access_token, None).await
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
        let (mut out, comments_tok) = parse_web_watch_next(&root);
        if !comments_tok.is_empty() {
            self.store_comments_token(video_id, &comments_tok);
        }
        drop(root);

        // For multi-channel videos where YouTube's dialog omitted per-channel subscriber counts,
        // resolve the missing channel headers concurrently so the picker shows every channel's sub count.
        fill_missing_channel_subscribers(&def, &headers, &mut out.channels, cancel);

        if !access_token.is_empty() {
            if let Some(tv_res) = tv.as_ref()
                && res_ok(tv_res)
                && let Ok(t) = parse_yt_json(&tv_res.body, false)
                && t.is_object()
            {
                let (sub_state, tv_cid) = parse_tv_subscription_state(&t, &out.channel_id);
                if sub_state >= 0 {
                    out.subscribed = sub_state;
                }
                if out.channel_id.is_empty() && !tv_cid.is_empty() {
                    out.channel_id = tv_cid;
                }
            } else {
                let diag = tv
                    .as_ref()
                    .map_or_else(|| "failed".to_owned(), |r| http_error("tv next", r));
                log_msg(&format!("yt: details {video_id}: account state {diag}"));
            }
            // If TV /next did not include subscription state for this single-channel video,
            // fall back to a fresh signed-in TV /browse on the channel.
            if out.subscribed < 0 && out.channels.len() < 2 && !out.channel_id.is_empty() {
                let br = post_as_account(
                    "browse",
                    &[("browseId", &out.channel_id)],
                    access_token,
                    cancel,
                );
                if res_ok(&br)
                    && let Ok(b) = parse_yt_json(&br.body, false)
                    && b.is_object()
                {
                    let (sub_state, _) = parse_tv_subscription_state(&b, &out.channel_id);
                    if sub_state >= 0 {
                        out.subscribed = sub_state;
                    }
                }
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

    #[test]
    fn parse_tv_subscription_state_handles_renderer_viewmodel_and_toggle() {
        let renderer_doc = json!({
            "subscribeButtonRenderer": {
                "channelId": "UC_MAIN",
                "subscribed": true
            }
        });
        assert_eq!(
            parse_tv_subscription_state(&renderer_doc, "UC_MAIN"),
            (1, "UC_MAIN".to_owned())
        );

        let viewmodel_doc = json!({
            "subscribeButtonViewModel": {
                "channelId": "UC_VM",
                "subscribeStateEntityKey": "E_TARGET"
            },
            "frameworkUpdates": {
                "entityBatchUpdate": {
                    "mutations": [
                        { "payload": { "subscriptionStateEntity": { "key": "E_OTHER", "subscribed": false } } },
                        { "payload": { "subscriptionStateEntity": { "key": "E_TARGET", "subscribed": true } } }
                    ]
                }
            }
        });
        assert_eq!(
            parse_tv_subscription_state(&viewmodel_doc, "UC_VM"),
            (1, "UC_VM".to_owned())
        );

        let toggle_doc = json!({
            "contents": {
                "toggleButtonRenderer": {
                    "isToggled": false,
                    "defaultServiceEndpoint": {
                        "subscribeEndpoint": { "channelIds": ["UC_TOG"] }
                    }
                }
            }
        });
        assert_eq!(
            parse_tv_subscription_state(&toggle_doc, "UC_TOG"),
            (0, "UC_TOG".to_owned())
        );
    }

    #[test]
    fn extract_channel_subscribers_handles_subtitles_array_and_header_fallback() {
        let item_arr = json!({
            "subtitles": [
                { "content": "@handle" },
                { "content": "3.4M subscribers" }
            ]
        });
        assert_eq!(extract_channel_subscribers(&item_arr), "3.4M subscribers");

        let item_str = json!({ "subtitle": "520K subscribers" });
        assert_eq!(extract_channel_subscribers(&item_str), "520K subscribers");

        let header = json!({
            "channelMetadataRenderer": {
                "avatar": { "thumbnails": [{ "url": "//yt3.ggpht.com/ch.jpg" }] }
            },
            "pageHeaderViewModel": {
                "metadata": {
                    "contentMetadataViewModel": {
                        "metadataRows": [
                            { "metadataParts": [{ "text": { "content": "@acme" } }] },
                            {
                                "metadataParts": [
                                    { "text": { "content": "4.2M subscribers" } },
                                    { "text": { "content": "120 videos" } }
                                ]
                            }
                        ]
                    }
                }
            }
        });
        assert_eq!(
            parse_channel_header_subscribers(&header),
            (
                "4.2M subscribers".to_owned(),
                "https://yt3.ggpht.com/ch.jpg".to_owned()
            )
        );
    }
}
