use std::collections::HashSet;
use std::fmt::Write as _;
use std::sync::Arc;

use serde_json::Value;

use crate::fetch::{FetchResponse, fetch_async, fetch_blocking};
use crate::net_core::{CancelHandle, log_msg};
use crate::remote_config;

use super::{
    ChannelAbout, ChannelInfo, Feed, FeedItem, MAX_BODY_BYTES, ProfScope, Shelf, YtClient,
    client_def, client_headers, dump_body, ensure_visitor, fetch_watch_next_cached, http_error,
    is_ignored_branch, parse_yt_json, post_as_account, post_as_account_async, res_ok,
    seed_visitor_from_response, trimmed, yarr, ybool, ycontains_str, yfind, yobj, ystr, ystr_opt,
    ysv, ytext, ythumb, ywatched,
};

fn already_listed(out: &Feed, item: &FeedItem, seen: Option<&HashSet<(String, String)>>) -> bool {
    if let Some(set) = seen {
        return set.contains(&(item.video_id.clone(), item.playlist_id.clone()));
    }
    out.items
        .iter()
        .any(|e| e.video_id == item.video_id && e.playlist_id == item.playlist_id)
}

fn playlist_kind(playlist_id: &str) -> String {
    if playlist_id.starts_with("RD") {
        "mix".to_owned()
    } else {
        "playlist".to_owned()
    }
}

fn normalize_avatar_url(mut url: String) -> String {
    if url.starts_with("//") {
        url.insert_str(0, "https:");
    }
    url
}

fn extract_feed_channel_avatar(node: &Value) -> String {
    if let Some(t) = yobj(node, "channelThumbnailSupportedRenderers")
        .and_then(|r| yobj(r, "channelThumbnailWithLinkRenderer"))
        .and_then(|r| yobj(r, "thumbnail"))
    {
        let u = ythumb(Some(t));
        if !u.is_empty() {
            return normalize_avatar_url(u);
        }
    }
    if let Some(t) = yobj(node, "channelThumbnail") {
        let u = ythumb(Some(t));
        if !u.is_empty() {
            return normalize_avatar_url(u);
        }
    }
    if let Some(av) = yfind(node, "avatarViewModel")
        && let Some(last) = yobj(av, "image")
            .and_then(|img| yarr(img, "sources"))
            .and_then(|s| s.last())
    {
        let u = ystr(last, "url");
        if !u.is_empty() {
            return normalize_avatar_url(u);
        }
    }
    if let Some(av) = yfind(node, "avatar") {
        let u = ythumb(Some(av));
        if !u.is_empty() {
            return normalize_avatar_url(u);
        }
    }
    String::new()
}

fn push_meta_parts(text: &str, parts: &mut Vec<String>) {
    for seg in text.split(['\u{2022}', '\u{00B7}']) {
        let clean = trimmed(seg);
        if !clean.is_empty() {
            parts.push(clean);
        }
    }
}

fn is_relative_time_unit(w: &str) -> bool {
    matches!(
        w.to_ascii_lowercase().as_str(),
        "second"
            | "seconds"
            | "minute"
            | "minutes"
            | "hour"
            | "hours"
            | "day"
            | "days"
            | "week"
            | "weeks"
            | "month"
            | "months"
            | "year"
            | "years"
    )
}

fn extract_relative_date(text: &str) -> String {
    let words: Vec<&str> = text.split_whitespace().collect();
    for win in words.windows(3) {
        let num = win[0];
        let unit = win[1];
        let tail = win[2].trim_end_matches([',', '.', ';', ')']);
        if !num.is_empty()
            && num.bytes().all(|b| b.is_ascii_digit())
            && is_relative_time_unit(unit)
            && tail.eq_ignore_ascii_case("ago")
        {
            return format!("{num} {unit} ago");
        }
    }
    String::new()
}

fn parse_video_renderer(v: &Value, out: &mut Feed) {
    if !v.is_object() {
        return;
    }
    let video_id = ystr(v, "videoId");
    if video_id.is_empty() {
        return;
    }
    let mut item = FeedItem::new_video();
    item.title = ytext(yobj(v, "title"));
    let owner = yobj(v, "ownerText").or_else(|| yobj(v, "longBylineText"));
    item.channel = ytext(owner);
    item.channel_avatar = extract_feed_channel_avatar(v);
    item.duration = ytext(yobj(v, "lengthText"));
    let views_obj = yobj(v, "shortViewCountText").or_else(|| yobj(v, "viewCountText"));
    item.views = ytext(views_obj);
    item.published = ytext(yobj(v, "publishedTimeText"));
    item.thumbnail = format!("https://i.ytimg.com/vi/{video_id}/mqdefault.jpg");
    if let Some(badges) = yarr(v, "badges")
        && badges.iter().any(|b| ycontains_str(b, "LIVE"))
    {
        item.is_live = true;
    }
    if item.duration.is_empty()
        && (item.views.contains("spectateur") || item.views.contains("watching"))
    {
        item.is_live = true;
    }
    item.watched_percent = ywatched(v.get("thumbnailOverlays"));
    item.video_id = video_id;
    out.items.push(item);
}

fn parse_playlist_video(v: &Value, out: &mut Feed) {
    if !v.is_object() || !ybool(v, "isPlayable", true) {
        return;
    }
    let video_id = ystr(v, "videoId");
    if video_id.is_empty() {
        return;
    }
    let mut item = FeedItem::new_video();
    item.title = ytext(yobj(v, "title"));
    item.channel = ytext(yobj(v, "shortBylineText"));
    item.duration = ytext(yobj(v, "lengthText"));
    if let Some(runs) = yobj(v, "videoInfo").and_then(|vi| yarr(vi, "runs")) {
        if let Some(r0) = runs.first() {
            item.views = ystr(r0, "text");
        }
        if let Some(r2) = runs.get(2) {
            item.published = ystr(r2, "text");
        }
    }
    item.thumbnail = format!("https://i.ytimg.com/vi/{video_id}/mqdefault.jpg");
    item.watched_percent = ywatched(v.get("thumbnailOverlays"));
    item.video_id = video_id;
    out.items.push(item);
}

#[cfg(test)]
fn parse_tile(t: &Value, out: &mut Feed) {
    parse_tile_with_seen(t, out, None);
}

fn parse_tile_with_seen(t: &Value, out: &mut Feed, seen: Option<&mut HashSet<(String, String)>>) {
    let Some(watch) = yobj(t, "onSelectCommand").and_then(|c| yobj(c, "watchEndpoint")) else {
        return;
    };
    let video_id = ystr(watch, "videoId");
    if video_id.is_empty() {
        return;
    }
    let mut item = FeedItem::new_video();
    item.video_id = video_id;
    if ystr_opt(t, "contentType") == "TILE_CONTENT_TYPE_PLAYLIST" {
        item.playlist_id = ystr(watch, "playlistId");
        if item.playlist_id.is_empty() {
            return;
        }
        item.kind = playlist_kind(&item.playlist_id);
    }
    if already_listed(out, &item, seen.as_deref()) {
        return;
    }
    let meta = yobj(t, "metadata").and_then(|m| yobj(m, "tileMetadataRenderer"));
    let header = yobj(t, "header").and_then(|h| yobj(h, "tileHeaderRenderer"));
    item.title = ytext(meta.and_then(|m| yobj(m, "title")));
    if item.title.is_empty() {
        return;
    }
    let mut parts = Vec::new();
    if let Some(lines) = meta.and_then(|m| yarr(m, "lines")) {
        for line in lines {
            if let Some(items) = yobj(line, "lineRenderer").and_then(|lr| yarr(lr, "items")) {
                for li in items {
                    let text =
                        ytext(yobj(li, "lineItemRenderer").and_then(|lir| yobj(lir, "text")));
                    push_meta_parts(&text, &mut parts);
                }
            }
        }
    }
    let mut it = parts.into_iter();
    if let Some(ch) = it.next() {
        item.channel = ch;
    }
    if let Some(vw) = it.next() {
        item.views = vw;
    }
    if let Some(pb) = it.next() {
        item.published = pb;
    }
    if item.published.is_empty()
        && let Some(label) = yfind(t, "accessibilityData")
            .and_then(|a| a.get("label"))
            .and_then(Value::as_str)
    {
        item.published = extract_relative_date(label);
    }
    item.channel_avatar = meta
        .map(extract_feed_channel_avatar)
        .filter(|u| !u.is_empty())
        .unwrap_or_else(|| extract_feed_channel_avatar(t));
    item.thumbnail = format!("https://i.ytimg.com/vi/{}/mqdefault.jpg", item.video_id);
    let overlays_val = header.and_then(|h| h.get("thumbnailOverlays"));
    if let Some(overlays) = overlays_val.and_then(Value::as_array) {
        for o in overlays {
            if let Some(ts) = yobj(o, "thumbnailOverlayTimeStatusRenderer") {
                item.duration = ytext(yobj(ts, "text"));
                if ystr_opt(ts, "style") == "LIVE" {
                    item.is_live = true;
                }
            }
        }
    }
    item.watched_percent = ywatched(overlays_val);
    if let Some(set) = seen {
        set.insert((item.video_id.clone(), item.playlist_id.clone()));
    }
    out.items.push(item);
}

#[cfg(test)]
fn parse_lockup(l: &Value, out: &mut Feed) {
    parse_lockup_with_seen(l, out, None);
}

fn parse_lockup_with_seen(
    l: &Value,
    out: &mut Feed,
    seen: Option<&mut HashSet<(String, String)>>,
) {
    if !l.is_object() {
        return;
    }
    let mut item = FeedItem::new_video();
    match ystr_opt(l, "contentType") {
        "LOCKUP_CONTENT_TYPE_PLAYLIST" => {
            item.playlist_id = ystr(l, "contentId");
            let Some(watch) = yfind(l, "watchEndpoint").filter(|w| w.is_object()) else {
                return;
            };
            if item.playlist_id.is_empty() {
                return;
            }
            item.video_id = ystr(watch, "videoId");
            item.kind = playlist_kind(&item.playlist_id);
        }
        "LOCKUP_CONTENT_TYPE_VIDEO" => {
            item.video_id = ystr(l, "contentId");
        }
        _ => return,
    }
    if item.video_id.len() != 11 || already_listed(out, &item, seen.as_deref()) {
        return;
    }
    let meta = yobj(l, "metadata").and_then(|m| yobj(m, "lockupMetadataViewModel"));
    item.title = ytext(meta.and_then(|m| yobj(m, "title")));
    if item.title.is_empty() {
        return;
    }
    let mut parts = Vec::new();
    if let Some(rows) = meta
        .and_then(|m| yobj(m, "metadata"))
        .and_then(|m| yobj(m, "contentMetadataViewModel"))
        .and_then(|cm| yarr(cm, "metadataRows"))
    {
        for (row_idx, row) in rows.iter().enumerate() {
            if let Some(mparts) = yarr(row, "metadataParts") {
                for part in mparts {
                    let text = ytext(yobj(part, "text"));
                    if row_idx == 0 {
                        // Keep channel names containing '·' or '•' intact so views/published never shift.
                        let clean = trimmed(&text);
                        if !clean.is_empty() {
                            parts.push(clean);
                        }
                    } else {
                        push_meta_parts(&text, &mut parts);
                    }
                }
            }
        }
    }
    let mut it = parts.into_iter();
    if let Some(ch) = it.next() {
        item.channel = ch;
    }
    if let Some(vw) = it.next() {
        item.views = vw;
    }
    if let Some(pb) = it.next() {
        item.published = pb;
    }
    item.channel_avatar = meta
        .map(extract_feed_channel_avatar)
        .filter(|u| !u.is_empty())
        .unwrap_or_else(|| extract_feed_channel_avatar(l));
    item.thumbnail = format!("https://i.ytimg.com/vi/{}/mqdefault.jpg", item.video_id);
    let content_image = yobj(l, "contentImage");
    if let Some(badge) = content_image.and_then(|ci| yfind(ci, "thumbnailBadgeViewModel"))
        && let Some(txt) = yfind(badge, "text").and_then(Value::as_str)
    {
        txt.clone_into(&mut item.duration);
        if item.duration == "LIVE" || item.duration == "EN DIRECT" {
            item.is_live = true;
        }
    }
    if item.kind == "mix" {
        "MIX".clone_into(&mut item.duration);
    }
    if item.views == "Playlist" {
        item.views.clear();
    }
    item.watched_percent = ywatched(content_image);
    if let Some(set) = seen {
        set.insert((item.video_id.clone(), item.playlist_id.clone()));
    }
    out.items.push(item);
}

pub(crate) fn collect(node: &Value, out: &mut Feed, highlights: Option<&mut Feed>) {
    let mut seen: HashSet<(String, String)> = out
        .items
        .iter()
        .map(|e| (e.video_id.clone(), e.playlist_id.clone()))
        .collect();
    collect_inner(node, out, &mut seen, highlights);
}

fn collect_inner(
    node: &Value,
    out: &mut Feed,
    seen: &mut HashSet<(String, String)>,
    mut highlights: Option<&mut Feed>,
) {
    match node {
        Value::Object(map) => {
            for (key, val) in map {
                if is_ignored_branch(key)
                    || key == "reelShelfRenderer"
                    || key == "shortsLockupViewModel"
                {
                    continue;
                }
                match key.as_str() {
                    "shelfRenderer" if val.is_object() => {
                        if ystr_opt(val, "tvhtml5ShelfRendererType")
                            == "TVHTML5_SHELF_RENDERER_TYPE_SHORTS"
                        {
                            continue;
                        }
                        if val.get("headerRenderer").is_some()
                            && let Some(hl) = highlights.as_deref_mut()
                        {
                            collect(val, hl, None);
                        } else {
                            collect_inner(val, out, seen, highlights.as_deref_mut());
                        }
                    }
                    "videoRenderer" | "compactVideoRenderer" => {
                        let prev = out.items.len();
                        parse_video_renderer(val, out);
                        for item in &out.items[prev..] {
                            seen.insert((item.video_id.clone(), item.playlist_id.clone()));
                        }
                    }
                    "lockupViewModel" => parse_lockup_with_seen(val, out, Some(seen)),
                    "playlistVideoRenderer" => {
                        let prev = out.items.len();
                        parse_playlist_video(val, out);
                        for item in &out.items[prev..] {
                            seen.insert((item.video_id.clone(), item.playlist_id.clone()));
                        }
                    }
                    "tileRenderer" => parse_tile_with_seen(val, out, Some(seen)),
                    "nextContinuationData" if out.continuation.is_empty() => {
                        out.continuation = ystr(val, "continuation");
                    }
                    "continuationCommand"
                        if out.continuation.is_empty()
                            && val.is_object()
                            && val.get("token").is_some() =>
                    {
                        out.continuation = ystr(val, "token");
                    }
                    _ => collect_inner(val, out, seen, highlights.as_deref_mut()),
                }
            }
        }
        Value::Array(arr) => {
            for e in arr {
                collect_inner(e, out, seen, highlights.as_deref_mut());
            }
        }
        _ => {}
    }
}

pub(crate) fn collect_shelves(node: &Value, out: &mut Feed) {
    match node {
        Value::Object(map) => {
            for (key, val) in map {
                if is_ignored_branch(key) {
                    continue;
                }
                if key == "shelfRenderer" && val.is_object() {
                    if ystr_opt(val, "tvhtml5ShelfRendererType")
                        == "TVHTML5_SHELF_RENDERER_TYPE_SHORTS"
                    {
                        continue;
                    }
                    let title = val
                        .get("headerRenderer")
                        .and_then(|hdr| yfind(hdr, "title"))
                        .map_or_else(String::new, |t| ytext(Some(t)));
                    let mut row = Feed::default();
                    if let Some(content) = yobj(val, "content") {
                        collect(content, &mut row, None);
                    }
                    if row.items.is_empty() {
                        continue;
                    }
                    out.shelves.push(Shelf {
                        title,
                        items: row.items,
                        continuation: row.continuation,
                    });
                } else if key == "nextContinuationData" && out.continuation.is_empty() {
                    out.continuation = ystr(val, "continuation");
                } else {
                    collect_shelves(val, out);
                }
            }
        }
        Value::Array(arr) => {
            for e in arr {
                collect_shelves(e, out);
            }
        }
        _ => {}
    }
}

fn texts_under(node: &Value, key: &str, out: &mut Vec<String>) {
    match node {
        Value::Object(map) => {
            for (k, val) in map {
                if k == key
                    && let Some(arr) = val.as_array()
                {
                    for part in arr {
                        out.push(ytext(yobj(part, "text")));
                    }
                } else {
                    texts_under(val, key, out);
                }
            }
        }
        Value::Array(arr) => {
            for e in arr {
                texts_under(e, key, out);
            }
        }
        _ => {}
    }
}

fn field_text(obj: &Value, key: &str) -> String {
    let Some(v) = obj.as_object().and_then(|o| o.get(key)) else {
        return String::new();
    };
    if let Some(s) = v.as_str() {
        return trimmed(s);
    }
    trimmed(&ytext(Some(v)))
}

pub(crate) fn extract_about_token(root: &Value) -> String {
    if let Some(page) = yfind(root, "pageHeaderViewModel") {
        // Modern YouTube web puts the "About" continuation token on the description preview
        // (or attribution) showEngagementPanelEndpoint / showDialogCommand inside pageHeaderViewModel.
        for key in [
            "description",
            "attribution",
            "showEngagementPanelEndpoint",
            "showDialogCommand",
        ] {
            if let Some(branch) = yfind(page, key)
                && let Some(cc) = yfind(branch, "continuationCommand")
            {
                let tok = ystr(cc, "token");
                if !tok.is_empty() {
                    return tok;
                }
            }
        }
        if let Some(cc) = yfind(page, "continuationCommand") {
            let tok = ystr(cc, "token");
            if !tok.is_empty() {
                return tok;
            }
        }
    }
    String::new()
}

pub(crate) fn parse_channel_about(root: &Value, out: &mut ChannelAbout) {
    if let Some(meta) = yfind(root, "channelMetadataRenderer") {
        if out.name.is_empty() {
            out.name = field_text(meta, "title");
        }
        if out.description.is_empty() {
            out.description = field_text(meta, "description");
        }
    }
    if let Some(about) = yfind(root, "aboutChannelViewModel") {
        let desc = field_text(about, "description");
        if !desc.is_empty() {
            out.description = desc;
        }
        let joined = field_text(about, "joinedDateText");
        if !joined.is_empty() {
            out.joined_date = joined;
        }
        let views = field_text(about, "viewCountText");
        if !views.is_empty() {
            out.view_count = views;
        }
        let subs = field_text(about, "subscriberCountText");
        if !subs.is_empty() {
            out.subscribers = subs;
        }
        let title = field_text(about, "title");
        if out.name.is_empty() && !title.is_empty() {
            out.name = title;
        }
    }
    if let Some(full) = yfind(root, "channelAboutFullMetadataRenderer") {
        if out.name.is_empty() {
            out.name = field_text(full, "title");
        }
        if out.description.is_empty() {
            out.description = field_text(full, "description");
        }
        if out.joined_date.is_empty() {
            out.joined_date = field_text(full, "joinedDateText");
        }
        if out.view_count.is_empty() {
            out.view_count = field_text(full, "viewCountText");
        }
    }
}

fn contains_any(s: &str, words: &[&str]) -> bool {
    words.iter().any(|w| s.contains(w))
}

fn extract_autoplay_video_id(autoplay: &Value) -> String {
    if let Some(sets) = yobj(autoplay, "autoplay").and_then(|a| yarr(a, "sets")) {
        for st in sets {
            if ystr_opt(st, "mode") == "NORMAL" {
                let id = yobj(st, "autoplayVideoRenderer")
                    .and_then(|avr| yfind(avr, "watchEndpoint"))
                    .map_or_else(String::new, |we| ystr(we, "videoId"));
                if !id.is_empty() {
                    return id;
                }
                break;
            }
        }
    }
    yfind(autoplay, "watchEndpoint").map_or_else(String::new, |we| ystr(we, "videoId"))
}

impl YtClient {
    pub fn search(
        &self,
        query: &str,
        continuation: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<Feed, String> {
        let _prof = ProfScope::new(c"yt.search");
        let (visitor, web_ver) = ensure_visitor(cancel)?;
        let def = client_def("search", &visitor, &web_ver);
        let headers = client_headers(&def, &visitor);
        let body = if continuation.is_empty() {
            dump_body(&def, &[("query", query)])
        } else {
            dump_body(&def, &[("continuation", continuation)])
        };
        let res = fetch_blocking(
            "POST",
            "https://www.youtube.com/youtubei/v1/search?prettyPrint=false",
            &headers,
            &body,
            MAX_BODY_BYTES,
            cancel,
        );
        if !res_ok(&res) {
            return Err(http_error("search", &res));
        }
        self.record_response(&res.body);
        let Ok(root) = parse_yt_json(&res.body, false) else {
            return Err("search: invalid json".to_owned());
        };
        let mut out = Feed::default();
        collect(&root, &mut out, None);
        Ok(out)
    }

    pub fn playlist(
        &self,
        video_id: &str,
        playlist_id: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<(Feed, String), String> {
        const WINDOW: usize = 25;
        let (visitor, web_ver) = ensure_visitor(cancel)?;
        let def = client_def("search", &visitor, &web_ver);
        let headers = client_headers(&def, &visitor);
        let body = dump_body(&def, &[("videoId", video_id), ("playlistId", playlist_id)]);
        let res = fetch_blocking(
            "POST",
            "https://www.youtube.com/youtubei/v1/next?prettyPrint=false",
            &headers,
            &body,
            MAX_BODY_BYTES,
            cancel,
        );
        if !res_ok(&res) {
            return Err(http_error("playlist", &res));
        }
        let Ok(root) = parse_yt_json(&res.body, false) else {
            return Err("playlist: no playlist panel".to_owned());
        };
        let Some(mut panel) = yfind(&root, "playlist") else {
            return Err("playlist: no playlist panel".to_owned());
        };
        if let Some(inner) = yobj(panel, "playlist") {
            panel = inner;
        }
        let Some(contents) = yarr(panel, "contents") else {
            return Err("playlist: no playlist panel".to_owned());
        };
        let title = panel.get("title").map_or_else(String::new, |t| {
            t.as_str().map_or_else(|| ytext(Some(t)), str::to_owned)
        });
        let mut all = Vec::new();
        let mut after: usize = 0;
        for c in contents {
            let Some(v) = yobj(c, "playlistPanelVideoRenderer") else {
                continue;
            };
            let vid = ystr(v, "videoId");
            if vid.is_empty() {
                continue;
            }
            let selected = ybool(v, "selected", false) || vid == video_id;
            let mut item = FeedItem::new_video();
            item.title = ytext(yobj(v, "title"));
            item.channel = ytext(yobj(v, "shortBylineText"));
            item.duration = ytext(yobj(v, "lengthText"));
            item.thumbnail = format!("https://i.ytimg.com/vi/{vid}/mqdefault.jpg");
            playlist_id.clone_into(&mut item.playlist_id);
            item.video_id = vid;
            if selected {
                after = all.len() + 1;
            }
            all.push(item);
        }
        let first = after.min(all.len());
        let end = all.len().min(first + WINDOW);
        let out = Feed {
            items: all[first..end].to_vec(),
            ..Feed::default()
        };
        Ok((out, title))
    }

    pub fn playlist_page(
        &self,
        playlist_id: &str,
        continuation: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<(Feed, String), String> {
        let (visitor, web_ver) = ensure_visitor(cancel)?;
        let def = client_def("search", &visitor, &web_ver);
        let vl = format!("VL{playlist_id}");
        let headers = client_headers(&def, &visitor);
        let body = if continuation.is_empty() {
            dump_body(&def, &[("browseId", &vl)])
        } else {
            dump_body(&def, &[("continuation", continuation)])
        };
        let res = fetch_blocking(
            "POST",
            "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false",
            &headers,
            &body,
            MAX_BODY_BYTES,
            cancel,
        );
        if !res_ok(&res) {
            return Err(http_error("playlist", &res));
        }
        self.record_response(&res.body);
        let Ok(root) = parse_yt_json(&res.body, false) else {
            return Err("playlist: invalid json".to_owned());
        };
        let mut out = Feed::default();
        collect(&root, &mut out, None);
        for item in &mut out.items {
            playlist_id.clone_into(&mut item.playlist_id);
        }
        let title =
            yfind(&root, "playlistMetadataRenderer").map_or_else(String::new, |m| ystr(m, "title"));
        Ok((out, title))
    }

    fn related_tv(
        video_id: &str,
        continuation: &str,
        access_token: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<Option<Feed>, String> {
        let tv: Arc<FetchResponse> = if continuation.is_empty() {
            let key = format!("tv:{video_id}:{access_token}");
            fetch_watch_next_cached(&key, cancel, || async {
                post_as_account_async("next", &[("videoId", video_id)], access_token, None).await
            })
        } else {
            Arc::new(post_as_account(
                "next",
                &[("continuation", continuation)],
                access_token,
                cancel,
            ))
        };
        if res_ok(&tv)
            && let Ok(t) = parse_yt_json(&tv.body, false)
            && t.is_object()
        {
            seed_visitor_from_response(&t);
            let mut out = Feed::default();
            let sc = if continuation.is_empty() {
                yobj(&t, "contents").and_then(|c| yobj(c, "singleColumnWatchNextResults"))
            } else {
                None
            };
            if let Some(sc) = sc {
                if let Some(pivot) = sc.get("pivot") {
                    collect(pivot, &mut out, None);
                }
                if out.items.is_empty()
                    && let Some(results) = sc.get("results")
                {
                    collect(results, &mut out, None);
                }
                if let Some(autoplay) = sc.get("autoplay") {
                    let next_id = extract_autoplay_video_id(autoplay);
                    if !next_id.is_empty()
                        && let Some(pos) = out.items.iter().position(|i| i.video_id == next_id)
                        && pos > 0
                    {
                        out.items[..=pos].rotate_right(1);
                    }
                }
            } else {
                collect(&t, &mut out, None);
            }
            out.items.retain(|i| i.video_id != video_id);
            if !out.items.is_empty() || !continuation.is_empty() {
                return Ok(Some(out));
            }
            return Ok(None);
        }
        let err = http_error("tv next", &tv);
        log_msg(&format!("yt: related {video_id}: {err}"));
        if !continuation.is_empty() {
            return Err(err);
        }
        Ok(None)
    }

    pub fn related(
        &self,
        video_id: &str,
        continuation: &str,
        access_token: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<Feed, String> {
        let _prof = ProfScope::new(c"yt.related");
        if !access_token.is_empty()
            && let Some(feed) = Self::related_tv(video_id, continuation, access_token, cancel)?
        {
            return Ok(feed);
        }

        let (visitor, web_ver) = ensure_visitor(cancel)?;
        let def = client_def("search", &visitor, &web_ver);
        let headers = client_headers(&def, &visitor);
        let body = if continuation.is_empty() {
            dump_body(&def, &[("videoId", video_id)])
        } else {
            dump_body(&def, &[("continuation", continuation)])
        };
        let res = if continuation.is_empty() {
            let key = format!("web:{video_id}");
            fetch_watch_next_cached(&key, cancel, || async {
                fetch_async(
                    "POST",
                    "https://www.youtube.com/youtubei/v1/next?prettyPrint=false",
                    &headers,
                    &body,
                    MAX_BODY_BYTES,
                    None,
                )
                .await
            })
        } else {
            Arc::new(fetch_blocking(
                "POST",
                "https://www.youtube.com/youtubei/v1/next?prettyPrint=false",
                &headers,
                &body,
                MAX_BODY_BYTES,
                cancel,
            ))
        };
        if !res_ok(&res) {
            return Err(http_error("next", &res));
        }
        let Ok(root) = parse_yt_json(&res.body, false) else {
            return Err("next: invalid json".to_owned());
        };
        let mut out = Feed::default();
        let secondary = yobj(&root, "contents")
            .and_then(|c| yobj(c, "twoColumnWatchNextResults"))
            .and_then(|t| yobj(t, "secondaryResults"));
        collect(secondary.unwrap_or(&root), &mut out, None);
        out.items.retain(|i| i.video_id != video_id);
        Ok(out)
    }

    pub fn channel(
        &self,
        channel_id: &str,
        continuation: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<(Feed, ChannelInfo), String> {
        let _prof = ProfScope::new(c"yt.channel");
        let (visitor, web_ver) = ensure_visitor(cancel)?;
        let def = client_def("search", &visitor, &web_ver);
        let headers = client_headers(&def, &visitor);
        let body = if continuation.is_empty() {
            dump_body(
                &def,
                &[("browseId", channel_id), ("params", "EgZ2aWRlb3PyBgQKAjoA")],
            )
        } else {
            dump_body(&def, &[("continuation", continuation)])
        };
        let res = fetch_blocking(
            "POST",
            "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false",
            &headers,
            &body,
            MAX_BODY_BYTES,
            cancel,
        );
        if !res_ok(&res) {
            return Err(http_error("channel", &res));
        }
        self.record_response(&res.body);
        let Ok(root) = parse_yt_json(&res.body, false) else {
            return Err("channel: invalid json".to_owned());
        };
        let mut out = Feed::default();
        let mut header = ChannelInfo::default();
        collect(&root, &mut out, None);
        let mut about_desc = String::new();
        if let Some(meta) = yfind(&root, "channelMetadataRenderer") {
            header.title = ystr(meta, "title");
            let av = ythumb(yobj(meta, "avatar"));
            header.avatar = if av.is_empty() {
                av
            } else {
                normalize_avatar_url(av)
            };
            about_desc = field_text(meta, "description");
        }
        if let Some(page) = yfind(&root, "pageHeaderViewModel") {
            let mut parts = Vec::new();
            texts_under(page, "metadataParts", &mut parts);
            for p in parts {
                if contains_any(&p, &["abonn", "subscriber"]) {
                    header.subscribers = p;
                }
            }
            if let Some(sources) = yobj(page, "banner")
                .and_then(|b| yobj(b, "imageBannerViewModel"))
                .and_then(|ib| yobj(ib, "image"))
                .and_then(|img| yarr(img, "sources"))
                && let Some(last) = sources.last()
            {
                let bn = ystr(last, "url");
                header.banner = if bn.is_empty() {
                    bn
                } else {
                    normalize_avatar_url(bn)
                };
            }
        }
        if header.banner.is_empty()
            && let Some(c4) = yfind(&root, "c4TabbedHeaderRenderer")
        {
            let bn = ythumb(yobj(c4, "banner"));
            header.banner = if bn.is_empty() {
                bn
            } else {
                normalize_avatar_url(bn)
            };
        }
        if continuation.is_empty() {
            let about_tok = extract_about_token(&root);
            if !about_tok.is_empty() || !header.title.is_empty() || !about_desc.is_empty() {
                self.store_about_hint(channel_id, &about_tok, &header.title, &about_desc);
            }
        }
        for item in &mut out.items {
            if contains_any(&item.channel, &["vue", "view"]) {
                item.published = std::mem::take(&mut item.views);
                item.views = std::mem::take(&mut item.channel);
            }
            if item.channel.is_empty() {
                item.channel.clone_from(&header.title);
            }
        }
        Ok((out, header))
    }

    pub fn channel_about(
        &self,
        channel_id: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<ChannelAbout, String> {
        let _prof = ProfScope::new(c"yt.channel_about");
        let (visitor, web_ver) = ensure_visitor(cancel)?;
        let def = client_def("search", &visitor, &web_ver);
        let headers = client_headers(&def, &visitor);
        let (cached_tok, cached_title, cached_desc) = self.cached_about_hint(channel_id);
        let mut out = ChannelAbout {
            name: cached_title,
            description: cached_desc,
            ..ChannelAbout::default()
        };

        let fetch_browse = |fields: &[(&str, &str)]| -> Result<Value, String> {
            let body = dump_body(&def, fields);
            let res = fetch_blocking(
                "POST",
                "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false",
                &headers,
                &body,
                MAX_BODY_BYTES,
                cancel,
            );
            if !res_ok(&res) {
                return Err(http_error("channel_about", &res));
            }
            parse_yt_json(&res.body, false).map_err(|_| "channel_about: invalid json".to_owned())
        };

        if !cached_tok.is_empty()
            && let Ok(root) = fetch_browse(&[("continuation", &cached_tok)])
        {
            parse_channel_about(&root, &mut out);
        }

        if out.joined_date.is_empty() && out.view_count.is_empty() {
            let root = fetch_browse(&[("browseId", channel_id), ("params", "EgVhYm91dA==")])?;
            parse_channel_about(&root, &mut out);
            if out.joined_date.is_empty() && out.view_count.is_empty() {
                let tok = extract_about_token(&root);
                if !tok.is_empty()
                    && tok != cached_tok
                    && let Ok(about_root) = fetch_browse(&[("continuation", &tok)])
                {
                    parse_channel_about(&about_root, &mut out);
                }
            }
        }
        Ok(out)
    }

    pub fn browse(
        &self,
        browse_id: &str,
        continuation: &str,
        access_token: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<Feed, String> {
        let _prof = ProfScope::new(c"yt.browse");
        let def = client_def("browse", "", "");
        let mut headers = client_headers(&def, "");
        headers.push(("Authorization".to_owned(), format!("Bearer {access_token}")));
        let body = if continuation.is_empty() {
            dump_body(&def, &[("browseId", browse_id)])
        } else {
            dump_body(&def, &[("continuation", continuation)])
        };
        let res = fetch_blocking(
            "POST",
            "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false",
            &headers,
            &body,
            MAX_BODY_BYTES,
            cancel,
        );
        if !res_ok(&res) {
            return Err(http_error(&format!("browse {browse_id}"), &res));
        }
        self.record_response(&res.body);
        let _parse_prof = ProfScope::new(c"yt.browse.parse");
        let Ok(root) = parse_yt_json(&res.body, false) else {
            return Err("browse: invalid json".to_owned());
        };
        seed_visitor_from_response(&root);
        let mut out = Feed::default();
        if browse_id == "FEwhat_to_watch" {
            collect_shelves(&root, &mut out);
        } else if browse_id == "FEsubscriptions" && continuation.is_empty() {
            let mut picked = Feed::default();
            collect(&root, &mut out, Some(&mut picked));
            out.highlights = picked.items;
        } else {
            collect(&root, &mut out, None);
        }
        Ok(out)
    }
}

pub fn suggest(query: &str, cancel: Option<&CancelHandle>) -> Result<Vec<String>, String> {
    let mut q = String::with_capacity(query.len());
    for b in query.bytes() {
        if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.') {
            q.push(char::from(b));
        } else {
            let _ = write!(&mut q, "%{b:02X}");
        }
    }
    let url = format!(
        "https://suggestqueries.google.com/complete/search?client=firefox&ds=yt&ie=utf-8&oe=utf-8&hl={}&q={q}",
        remote_config::language()
    );
    let res = fetch_blocking("GET", &url, &[], &[], 1024 * 1024, cancel);
    if !res_ok(&res) {
        return Err(http_error("suggest", &res));
    }
    let mut out = Vec::new();
    if let Ok(Value::Array(root)) = serde_json::from_slice::<Value>(&res.body)
        && let Some(Value::Array(arr)) = root.get(1)
    {
        for s in arr {
            let text = ysv(s);
            if s.is_string() {
                out.push(text.to_owned());
            }
        }
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use serde_json::json;

    use super::*;

    #[test]
    fn collect_handles_video_tile_lockup_and_skips_shorts() {
        let doc = json!({
            "contents": [
                {
                    "shelfRenderer": {
                        "tvhtml5ShelfRendererType": "TVHTML5_SHELF_RENDERER_TYPE_SHORTS",
                        "content": { "videoRenderer": { "videoId": "shorts12345", "title": { "simpleText": "Skip" } } }
                    }
                },
                {
                    "videoRenderer": {
                        "videoId": "dQw4w9WgXcQ",
                        "title": { "simpleText": "Test Video" },
                        "ownerText": { "runs": [{ "text": "Channel A" }] },
                        "lengthText": { "simpleText": "3:33" },
                        "thumbnailOverlays": [{ "percentDurationWatched": 42 }]
                    }
                },
                {
                    "lockupViewModel": {
                        "contentType": "LOCKUP_CONTENT_TYPE_PLAYLIST",
                        "contentId": "RD12345",
                        "watchEndpoint": { "videoId": "abcdefghijk" },
                        "metadata": {
                            "lockupMetadataViewModel": {
                                "title": { "content": "My Mix" }
                            }
                        }
                    }
                },
                { "nextContinuationData": { "continuation": "TOK1" } }
            ]
        });
        let mut feed = Feed::default();
        collect(&doc, &mut feed, None);
        assert_eq!(feed.items.len(), 2);
        assert_eq!(feed.items[0].video_id, "dQw4w9WgXcQ");
        assert_eq!(feed.items[0].watched_percent, 42);
        assert_eq!(feed.items[1].kind, "mix");
        assert_eq!(feed.items[1].duration, "MIX");
        assert_eq!(feed.continuation, "TOK1");
    }

    #[test]
    fn collect_shelves_groups_rows_and_keeps_page_continuation() {
        let doc = json!({
            "items": [
                {
                    "shelfRenderer": {
                        "headerRenderer": { "title": { "simpleText": "Recommended" } },
                        "content": {
                            "videoRenderer": { "videoId": "aaaaaaaaaaa", "title": { "simpleText": "V1" } },
                            "nextContinuationData": { "continuation": "ROW_TOK" }
                        }
                    }
                },
                { "nextContinuationData": { "continuation": "PAGE_TOK" } }
            ]
        });
        let mut feed = Feed::default();
        collect_shelves(&doc, &mut feed);
        assert_eq!(feed.shelves.len(), 1);
        assert_eq!(feed.shelves[0].title, "Recommended");
        assert_eq!(feed.shelves[0].items.len(), 1);
        assert_eq!(feed.shelves[0].continuation, "ROW_TOK");
        assert_eq!(feed.continuation, "PAGE_TOK");
    }

    #[test]
    fn extract_about_token_and_parse_about_view_model() {
        let page = json!({
            "header": {
                "pageHeaderRenderer": {
                    "content": {
                        "pageHeaderViewModel": {
                            "description": {
                                "descriptionPreviewViewModel": {
                                    "rendererContext": {
                                        "commandContext": {
                                            "onTap": {
                                                "innertubeCommand": {
                                                    "showEngagementPanelEndpoint": {
                                                        "engagementPanel": {
                                                            "engagementPanelSectionListRenderer": {
                                                                "content": {
                                                                    "sectionListRenderer": {
                                                                        "contents": [{
                                                                            "itemSectionRenderer": {
                                                                                "contents": [{
                                                                                    "continuationItemRenderer": {
                                                                                        "continuationEndpoint": {
                                                                                            "continuationCommand": {
                                                                                                "token": "ABOUT_TOK_123"
                                                                                            }
                                                                                        }
                                                                                    }
                                                                                }]
                                                                            }
                                                                        }]
                                                                    }
                                                                }
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        });
        assert_eq!(extract_about_token(&page), "ABOUT_TOK_123");

        let about_resp = json!({
            "onResponseReceivedEndpoints": [{
                "appendContinuationItemsAction": {
                    "continuationItems": [{
                        "aboutChannelRenderer": {
                            "metadata": {
                                "aboutChannelViewModel": {
                                    "description": "Official channel description.",
                                    "joinedDateText": { "content": "Joined Mar 15, 2014" },
                                    "viewCountText": "1,234,567,890 views",
                                    "subscriberCountText": "10M subscribers"
                                }
                            }
                        }
                    }]
                }
            }]
        });
        let mut about = ChannelAbout {
            name: "Acme TV".to_owned(),
            ..ChannelAbout::default()
        };
        parse_channel_about(&about_resp, &mut about);
        assert_eq!(about.name, "Acme TV");
        assert_eq!(about.description, "Official channel description.");
        assert_eq!(about.joined_date, "Joined Mar 15, 2014");
        assert_eq!(about.view_count, "1,234,567,890 views");
        assert_eq!(about.subscribers, "10M subscribers");
    }

    #[test]
    fn parse_channel_about_supports_legacy_full_metadata() {
        let legacy = json!({
            "channelAboutFullMetadataRenderer": {
                "title": { "simpleText": "Classic Channel" },
                "description": { "simpleText": "Legacy bio text" },
                "joinedDateText": { "runs": [{ "text": "Joined " }, { "text": "Jan 2, 2010" }] },
                "viewCountText": { "simpleText": "500,000 views" }
            }
        });
        let mut about = ChannelAbout::default();
        parse_channel_about(&legacy, &mut about);
        assert_eq!(about.name, "Classic Channel");
        assert_eq!(about.description, "Legacy bio text");
        assert_eq!(about.joined_date, "Joined Jan 2, 2010");
        assert_eq!(about.view_count, "500,000 views");
    }

    #[test]
    fn parse_tile_extracts_split_date_accessibility_fallback_and_channel_avatar() {
        let tree = json!({
            "items": [
                {
                    "tileRenderer": {
                        "onSelectCommand": { "watchEndpoint": { "videoId": "tile1234567" } },
                        "metadata": {
                            "tileMetadataRenderer": {
                                "title": { "simpleText": "Home Tile A" },
                                "lines": [
                                    { "lineRenderer": { "items": [{ "lineItemRenderer": { "text": { "simpleText": "Channel A" } } }] } },
                                    { "lineRenderer": { "items": [{ "lineItemRenderer": { "text": { "simpleText": "1.2M views · 3 days ago" } } }] } }
                                ]
                            }
                        },
                        "header": {
                            "tileHeaderRenderer": {
                                "avatar": { "thumbnails": [{ "url": "//yt3.ggpht.com/a.jpg" }] }
                            }
                        }
                    }
                },
                {
                    "tileRenderer": {
                        "onSelectCommand": { "watchEndpoint": { "videoId": "tile7654321" } },
                        "accessibility": {
                            "accessibilityData": {
                                "label": "Home Tile B by Channel B 45K views 2 weeks ago 12 minutes"
                            }
                        },
                        "metadata": {
                            "tileMetadataRenderer": {
                                "title": { "simpleText": "Home Tile B" },
                                "lines": [
                                    { "lineRenderer": { "items": [{ "lineItemRenderer": { "text": { "simpleText": "Channel B" } } }] } },
                                    { "lineRenderer": { "items": [{ "lineItemRenderer": { "text": { "simpleText": "45K views" } } }] } }
                                ]
                            }
                        }
                    }
                }
            ]
        });
        let mut feed = Feed::default();
        collect(&tree, &mut feed, None);
        assert_eq!(feed.items.len(), 2);
        assert_eq!(feed.items[0].channel, "Channel A");
        assert_eq!(feed.items[0].views, "1.2M views");
        assert_eq!(feed.items[0].published, "3 days ago");
        assert_eq!(feed.items[0].channel_avatar, "https://yt3.ggpht.com/a.jpg");
        assert_eq!(feed.items[1].channel, "Channel B");
        assert_eq!(feed.items[1].views, "45K views");
        assert_eq!(feed.items[1].published, "2 weeks ago");
    }

    #[test]
    fn parse_lockup_keeps_channel_separator_and_autoplay_falls_back() {
        let lockup = json!({
            "contentType": "LOCKUP_CONTENT_TYPE_VIDEO",
            "contentId": "lock1234567",
            "metadata": {
                "lockupMetadataViewModel": {
                    "title": { "content": "Separator Test" },
                    "metadata": {
                        "contentMetadataViewModel": {
                            "metadataRows": [
                                { "metadataParts": [{ "text": { "content": "News · Live" } }] },
                                { "metadataParts": [{ "text": { "content": "10K views • 1 day ago" } }] }
                            ]
                        }
                    }
                }
            }
        });
        let mut feed = Feed::default();
        parse_lockup(&lockup, &mut feed);
        assert_eq!(feed.items.len(), 1);
        assert_eq!(feed.items[0].channel, "News · Live");
        assert_eq!(feed.items[0].views, "10K views");
        assert_eq!(feed.items[0].published, "1 day ago");

        let autoplay = json!({
            "autoplay": {
                "sets": [
                    { "mode": "NORMAL", "autoplayVideoRenderer": {} }
                ]
            },
            "fallback": { "watchEndpoint": { "videoId": "fb123456789" } }
        });
        assert_eq!(extract_autoplay_video_id(&autoplay), "fb123456789");
    }
}
