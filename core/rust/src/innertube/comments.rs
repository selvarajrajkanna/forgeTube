use std::collections::HashMap;

use serde_json::Value;

use crate::fetch::{FetchResponse, fetch_async, fetch_blocking};
use crate::net_core::{CancelHandle, log_msg, runtime};

use super::details::{continuation_token, find_comments_token};
use super::{
    AccountInfo, Comment, CommentPage, MAX_BODY_BYTES, ProfScope, YtClient, client_def,
    client_headers, dump_body, ensure_visitor, fetch_watch_next_cached, http_error,
    is_ignored_branch, log_err_preview, parse_yt_json, post_as_account, post_as_account_async,
    post_as_account_fn, res_ok, trimmed, yarr, ybool, yfind, yint, yobj, ypath_str, ystr, ystr_opt,
    ytext, ythumb,
};

fn comment_from_entity(p: &Value) -> Comment {
    let props = yobj(p, "properties");
    let author = yobj(p, "author");
    let toolbar = yobj(p, "toolbar");
    let mut avatar = author.map_or_else(String::new, |a| ystr(a, "avatarThumbnailUrl"));
    if avatar.is_empty()
        && let Some(last) = yobj(p, "avatar")
            .and_then(|av| yfind(av, "sources"))
            .and_then(Value::as_array)
            .and_then(|arr| arr.last())
    {
        avatar = ystr(last, "url");
    }
    let mut likes = toolbar.map_or_else(String::new, |t| trimmed(&ystr(t, "likeCountNotliked")));
    if likes == "0" {
        likes.clear();
    }
    let mut replies = toolbar.map_or_else(String::new, |t| trimmed(&ystr(t, "replyCount")));
    if replies == "0" {
        replies.clear();
    }
    Comment {
        id: props.map_or_else(String::new, |pr| ystr(pr, "commentId")),
        text: props.map_or_else(String::new, |pr| ypath_str(pr, &["content", "content"])),
        published: props.map_or_else(String::new, |pr| ystr(pr, "publishedTime")),
        author: author.map_or_else(String::new, |a| ystr(a, "displayName")),
        avatar,
        creator: author.is_some_and(|a| ybool(a, "isCreator", false)),
        likes,
        replies,
        ..Comment::default()
    }
}

fn comment_from_renderer(r: &Value) -> Comment {
    let mut replies = if r.as_object().and_then(|o| o.get("replyCount")).is_some() {
        yint(r, "replyCount").to_string()
    } else {
        String::new()
    };
    if replies == "0" {
        replies.clear();
    }
    Comment {
        id: ystr(r, "commentId"),
        author: ytext(yobj(r, "authorText")),
        avatar: ythumb(yobj(r, "authorThumbnail")),
        text: ytext(yobj(r, "contentText")),
        published: ytext(yobj(r, "publishedTimeText")),
        likes: trimmed(&ytext(yobj(r, "voteCount"))),
        replies,
        creator: ybool(r, "authorIsChannelOwner", false),
        pinned: r
            .as_object()
            .and_then(|o| o.get("pinnedCommentBadge"))
            .is_some(),
        ..Comment::default()
    }
}

fn comment_from_view_model(vm: &Value, entities: &HashMap<&str, &Value>) -> Option<Comment> {
    let model = yobj(vm, "commentViewModel").unwrap_or(vm);
    let key = ystr_opt(model, "commentKey");
    let ent = entities.get(key)?;
    let mut c = comment_from_entity(ent);
    c.pinned = model
        .as_object()
        .and_then(|o| o.get("pinnedText"))
        .is_some();
    Some(c)
}

fn push_comment(out: &mut CommentPage, mut c: Comment) {
    if c.avatar.starts_with("//") {
        c.avatar.insert_str(0, "https:");
    }
    if !c.text.is_empty() || !c.author.is_empty() {
        out.items.push(c);
    }
}

fn walk_comments(node: &Value, entities: &HashMap<&str, &Value>, out: &mut CommentPage) {
    match node {
        Value::Array(arr) => {
            for e in arr {
                walk_comments(e, entities, out);
            }
        }
        Value::Object(map) => {
            for (k, v) in map {
                if is_ignored_branch(k) || k == "frameworkUpdates" {
                    continue;
                }
                match k.as_str() {
                    "commentsHeaderRenderer" if v.is_object() => {
                        out.count = ytext(yobj(v, "countText"));
                        if out.count.is_empty() {
                            out.count = ytext(yobj(v, "commentsCount"));
                        }
                        if let Some(items) = yfind(v, "subMenuItems").and_then(Value::as_array) {
                            if let Some(i0) = items.first() {
                                out.sort_top = continuation_token(i0);
                            }
                            if let Some(i1) = items.get(1) {
                                out.sort_newest = continuation_token(i1);
                            }
                        }
                        if let Some(params) =
                            yfind(v, "createCommentParams").and_then(Value::as_str)
                        {
                            params.clone_into(&mut out.create_params);
                        }
                    }
                    "commentThreadRenderer" if v.is_object() => {
                        let mut comment = if let Some(vm) = yfind(v, "commentViewModel") {
                            let Some(c) = comment_from_view_model(vm, entities) else {
                                continue;
                            };
                            c
                        } else if let Some(cr) = yfind(v, "commentRenderer") {
                            comment_from_renderer(cr)
                        } else {
                            continue;
                        };
                        if let Some(rep) = v.get("replies") {
                            comment.reply_token = continuation_token(rep);
                        }
                        push_comment(out, comment);
                    }
                    "commentViewModel" if v.is_object() => {
                        if let Some(c) = comment_from_view_model(v, entities) {
                            push_comment(out, c);
                        }
                    }
                    "commentRenderer" if v.is_object() => {
                        push_comment(out, comment_from_renderer(v));
                    }
                    "continuationItemRenderer" if v.is_object() => {
                        let tok = continuation_token(v);
                        if !tok.is_empty() {
                            out.continuation = tok;
                        }
                    }
                    _ => walk_comments(v, entities, out),
                }
            }
        }
        _ => {}
    }
}

pub(crate) fn parse_comments(root: &Value, out: &mut CommentPage) {
    let mut entities: HashMap<&str, &Value> = HashMap::new();
    if let Some(mutations) = yobj(root, "frameworkUpdates")
        .and_then(|fu| yobj(fu, "entityBatchUpdate"))
        .and_then(|ebu| yarr(ebu, "mutations"))
    {
        for m in mutations {
            let Some(e) = yobj(m, "payload").and_then(|p| yobj(p, "commentEntityPayload")) else {
                continue;
            };
            let ek = ystr_opt(m, "entityKey");
            if !ek.is_empty() {
                entities.insert(ek, e);
            }
            let k = ystr_opt(e, "key");
            if !k.is_empty() {
                entities.insert(k, e);
            }
        }
    }
    walk_comments(root, &entities, out);
}

fn pb_varint(out: &mut Vec<u8>, mut v: u64) {
    while v >= 0x80 {
        out.push(((v & 0x7F) as u8) | 0x80);
        v >>= 7;
    }
    out.push(u8::try_from(v).unwrap_or(0));
}

fn pb_int(out: &mut Vec<u8>, field: u64, v: u64) {
    pb_varint(out, field << 3);
    pb_varint(out, v);
}

fn pb_string(out: &mut Vec<u8>, field: u64, v: &str) {
    pb_varint(out, (field << 3) | 2);
    pb_varint(out, v.len() as u64);
    out.extend_from_slice(v.as_bytes());
}

fn params_token(pb: &[u8]) -> String {
    const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(pb.len().div_ceil(3) * 4 + 4);
    for chunk in pb.chunks(3) {
        let mut n = u32::from(chunk[0]) << 16;
        if chunk.len() > 1 {
            n |= u32::from(chunk[1]) << 8;
        }
        if chunk.len() > 2 {
            n |= u32::from(chunk[2]);
        }
        out.push(char::from(ALPHABET[((n >> 18) & 63) as usize]));
        out.push(char::from(ALPHABET[((n >> 12) & 63) as usize]));
        if chunk.len() > 1 {
            out.push(char::from(ALPHABET[((n >> 6) & 63) as usize]));
        } else {
            out.push_str("%3D");
        }
        if chunk.len() > 2 {
            out.push(char::from(ALPHABET[(n & 63) as usize]));
        } else {
            out.push_str("%3D");
        }
    }
    out
}

pub(crate) fn create_params(video_id: &str, comment_id: &str) -> String {
    if video_id.is_empty() {
        return String::new();
    }
    let mut pb = Vec::new();
    pb_string(&mut pb, 2, video_id);
    if !comment_id.is_empty() {
        pb_string(&mut pb, 4, comment_id);
    }
    let mut inner = Vec::new();
    pb_int(&mut inner, 1, 0);
    pb_varint(&mut pb, (5 << 3) | 2);
    pb_varint(&mut pb, inner.len() as u64);
    pb.extend_from_slice(&inner);
    pb_int(&mut pb, 10, 7);
    params_token(&pb)
}

pub(crate) fn comment_action_params(
    action: u64,
    undo: bool,
    video_id: &str,
    comment_id: &str,
) -> String {
    let mut pb = Vec::new();
    pb_int(&mut pb, 1, action);
    pb_int(&mut pb, 2, 2);
    pb_string(&mut pb, 3, comment_id);
    pb_string(&mut pb, 5, video_id);
    pb_int(&mut pb, 6, 0);
    pb_int(&mut pb, 7, u64::from(undo));
    pb_string(&mut pb, 23, " ");
    params_token(&pb)
}

fn collect_votes<'a>(node: &'a Value, votes: &mut HashMap<&'a str, &'a str>) {
    match node {
        Value::Array(arr) => {
            for e in arr {
                collect_votes(e, votes);
            }
        }
        Value::Object(map) => {
            for (k, v) in map {
                if is_ignored_branch(k) {
                    continue;
                }
                if k == "commentRenderer" && v.is_object() {
                    let cid = ystr_opt(v, "commentId");
                    if !cid.is_empty() {
                        let st = if ybool(v, "isLiked", false) {
                            "LIKE"
                        } else {
                            ystr_opt(v, "voteStatus")
                        };
                        votes.insert(cid, st);
                    }
                } else {
                    collect_votes(v, votes);
                }
            }
        }
        _ => {}
    }
}

fn apply_votes(res: &FetchResponse, page: &mut CommentPage) {
    if !res_ok(res) {
        log_msg(&format!("yt: comment votes: http {}", res.status));
        return;
    }
    let Ok(root) = parse_yt_json(&res.body, false) else {
        return;
    };
    let mut votes = HashMap::new();
    collect_votes(&root, &mut votes);
    for c in &mut page.items {
        if let Some(&st) = votes.get(c.id.as_str()) {
            c.liked = st == "LIKE";
            c.disliked = st == "DISLIKE";
        }
    }
}

impl YtClient {
    fn fetch_comments_pair(
        &self,
        def: &super::ClientDef,
        visitor: &str,
        token: &str,
        access_token: &str,
        cancel: Option<&CancelHandle>,
    ) -> (Result<Value, String>, Option<FetchResponse>) {
        let headers = client_headers(def, visitor);
        let body = dump_body(def, &[("continuation", token)]);
        let (res, votes) = runtime().block_on(async {
            let web_fut = fetch_async(
                "POST",
                "https://www.youtube.com/youtubei/v1/next?prettyPrint=false",
                &headers,
                &body,
                MAX_BODY_BYTES,
                cancel,
            );
            if access_token.is_empty() {
                (web_fut.await, None)
            } else {
                let fields = [("continuation", token)];
                let votes_fut = post_as_account_async("next", &fields, access_token, cancel);
                let (w, v) = tokio::join!(web_fut, votes_fut);
                (w, Some(v))
            }
        });
        let web_doc = if res_ok(&res) {
            self.record_response(&res.body);
            parse_yt_json(&res.body, false).map_err(|_| "comments: invalid json".to_owned())
        } else {
            Err(http_error("comments", &res))
        };
        (web_doc, votes)
    }

    pub fn comments(
        &self,
        video_id: &str,
        continuation: &str,
        access_token: &str,
        cancel: Option<&CancelHandle>,
    ) -> Result<CommentPage, String> {
        let _prof = ProfScope::new(c"yt.comments");
        let (visitor, web_ver) = ensure_visitor(cancel)?;
        let def = client_def("search", &visitor, &web_ver);
        let mut out = CommentPage::default();
        let mut token = continuation.to_owned();
        let mut from_cache = false;

        if token.is_empty() {
            if let Some(cached) = self.cached_comments_token(video_id) {
                token = cached;
                from_cache = true;
            } else {
                let headers = client_headers(&def, &visitor);
                let wbody = dump_body(&def, &[("videoId", video_id)]);
                let key = format!("web:{video_id}");
                let wres = fetch_watch_next_cached(&key, cancel, || async {
                    fetch_async(
                        "POST",
                        "https://www.youtube.com/youtubei/v1/next?prettyPrint=false",
                        &headers,
                        &wbody,
                        MAX_BODY_BYTES,
                        None,
                    )
                    .await
                });
                if !res_ok(&wres) {
                    return Err(http_error("comments", &wres));
                }
                self.record_response(&wres.body);
                let Ok(watch) = parse_yt_json(&wres.body, false) else {
                    return Err("comments: invalid json".to_owned());
                };
                token = find_comments_token(&watch);
                if token.is_empty() {
                    out.disabled = true;
                    return Ok(out);
                }
                self.store_comments_token(video_id, &token);
            }
        }

        let (mut doc_res, mut votes_res) =
            self.fetch_comments_pair(&def, &visitor, &token, access_token, cancel);

        if doc_res.is_err() && from_cache && !cancel.is_some_and(CancelHandle::is_aborted) {
            let headers = client_headers(&def, &visitor);
            let wbody = dump_body(&def, &[("videoId", video_id)]);
            let wres = fetch_blocking(
                "POST",
                "https://www.youtube.com/youtubei/v1/next?prettyPrint=false",
                &headers,
                &wbody,
                MAX_BODY_BYTES,
                cancel,
            );
            if !res_ok(&wres) {
                return Err(http_error("comments", &wres));
            }
            self.record_response(&wres.body);
            let Ok(watch) = parse_yt_json(&wres.body, false) else {
                return Err("comments: invalid json".to_owned());
            };
            token = find_comments_token(&watch);
            if token.is_empty() {
                out.disabled = true;
                return Ok(out);
            }
            self.store_comments_token(video_id, &token);
            let (d2, v2) = self.fetch_comments_pair(&def, &visitor, &token, access_token, cancel);
            doc_res = d2;
            votes_res = v2;
        }

        let doc = doc_res?;
        parse_comments(&doc, &mut out);
        drop(doc);
        if out.create_params.is_empty() {
            out.create_params = create_params(video_id, "");
        }
        if !access_token.is_empty()
            && !out.items.is_empty()
            && let Some(vr) = votes_res.as_ref()
        {
            apply_votes(vr, &mut out);
        }
        Ok(out)
    }
}

pub fn set_subscribed(
    channel_id: &str,
    subscribe: bool,
    access_token: &str,
    cancel: Option<&CancelHandle>,
) -> Result<(), String> {
    if channel_id.is_empty() {
        return Err("subscription: missing channelId".to_owned());
    }
    let endpoint = if subscribe {
        "subscription/subscribe"
    } else {
        "subscription/unsubscribe"
    };
    let res = post_as_account_fn(endpoint, access_token, cancel, |body| {
        body.insert(
            "channelIds".to_owned(),
            Value::Array(vec![Value::String(channel_id.to_owned())]),
        );
    });
    if !res_ok(&res) {
        let err = http_error(endpoint, &res);
        log_err_preview(&err, &res.body, 300);
        return Err(err);
    }
    if let Ok(root) = parse_yt_json(&res.body, false) {
        if let Some(err_obj) = yobj(&root, "error") {
            let msg = ystr(err_obj, "message");
            let err = if msg.is_empty() {
                format!("{endpoint}: api error")
            } else {
                format!("{endpoint}: {msg}")
            };
            log_err_preview(&err, &res.body, 300);
            return Err(err);
        }
        if let Some(ar) = yobj(&root, "actionResult")
            && ystr_opt(ar, "status") == "STATUS_FAILED"
        {
            let err = format!("{endpoint}: STATUS_FAILED");
            log_err_preview(&err, &res.body, 300);
            return Err(err);
        }
    }
    super::invalidate_watch_next_tv();
    Ok(())
}

fn create_comment_request(
    endpoint: &str,
    fields: &[(&str, &str)],
    access_token: &str,
    cancel: Option<&CancelHandle>,
) -> Result<Comment, String> {
    let res = post_as_account(endpoint, fields, access_token, cancel);
    if !res_ok(&res) {
        let err = http_error(endpoint, &res);
        log_err_preview(&err, &res.body, 300);
        return Err(err);
    }
    let mut page = CommentPage::default();
    let mut status = String::new();
    if let Ok(root) = parse_yt_json(&res.body, false)
        && root.is_object()
    {
        parse_comments(&root, &mut page);
        status = yobj(&root, "actionResult").map_or_else(String::new, |ar| ystr(ar, "status"));
    }
    if page.items.is_empty() && status != "STATUS_SUCCEEDED" {
        let err = if status.is_empty() {
            format!("{endpoint}: refused")
        } else {
            format!("{endpoint}: refused ({status})")
        };
        log_err_preview(&err, &res.body, 600);
        return Err(err);
    }
    Ok(page.items.into_iter().next().unwrap_or_default())
}

pub fn post_comment(
    create_params_str: &str,
    text: &str,
    access_token: &str,
    cancel: Option<&CancelHandle>,
) -> Result<Comment, String> {
    create_comment_request(
        "comment/create_comment",
        &[
            ("createCommentParams", create_params_str),
            ("commentText", text),
        ],
        access_token,
        cancel,
    )
}

pub fn post_reply(
    video_id: &str,
    comment_id: &str,
    text: &str,
    access_token: &str,
    cancel: Option<&CancelHandle>,
) -> Result<Comment, String> {
    let params = create_params(video_id, comment_id);
    create_comment_request(
        "comment/create_comment_reply",
        &[("createReplyParams", &params), ("commentText", text)],
        access_token,
        cancel,
    )
}

pub fn comment_action(
    video_id: &str,
    comment_id: &str,
    action: &str,
    access_token: &str,
    cancel: Option<&CancelHandle>,
) -> Result<(), String> {
    let (action_type, undo) = match action {
        "like" => (5u64, false),
        "unlike" => (5u64, true),
        "dislike" => (4u64, false),
        "undislike" => (4u64, true),
        _ => (0u64, false),
    };
    if action_type == 0 || video_id.is_empty() || comment_id.is_empty() {
        return Err(format!("comment action '{action}' not supported"));
    }
    let act = comment_action_params(action_type, undo, video_id, comment_id);
    let res = post_as_account_fn(
        "comment/perform_comment_action",
        access_token,
        cancel,
        |body| {
            body.insert("actions".to_owned(), Value::Array(vec![Value::String(act)]));
        },
    );
    if !res_ok(&res) {
        let err = http_error("comment action", &res);
        log_err_preview(&err, &res.body, 300);
        return Err(err);
    }
    let done = serde_json::from_slice::<Value>(&res.body)
        .ok()
        .and_then(|r| {
            yarr(&r, "actionResults").map(|arr| {
                arr.iter()
                    .any(|a| ystr_opt(a, "status") == "STATUS_SUCCEEDED")
            })
        })
        .unwrap_or(false);
    if !done {
        let err = "comment action: refused".to_owned();
        log_err_preview(&err, &res.body, 600);
        return Err(err);
    }
    Ok(())
}

fn collect_account_items<'a>(node: &'a Value, out: &mut Vec<&'a Value>) {
    match node {
        Value::Object(map) => {
            for (k, v) in map {
                if (k == "accountItem" || k == "accountItemRenderer") && v.is_object() {
                    out.push(v);
                } else {
                    collect_account_items(v, out);
                }
            }
        }
        Value::Array(arr) => {
            for e in arr {
                collect_account_items(e, out);
            }
        }
        _ => {}
    }
}

pub fn account_info(
    access_token: &str,
    cancel: Option<&CancelHandle>,
) -> Result<AccountInfo, String> {
    let def = client_def("browse", "", "");
    let mut headers = client_headers(&def, "");
    headers.push(("Authorization".to_owned(), format!("Bearer {access_token}")));
    let body = dump_body(&def, &[]);
    let res = fetch_blocking(
        "POST",
        "https://www.youtube.com/youtubei/v1/account/accounts_list?prettyPrint=false",
        &headers,
        &body,
        MAX_BODY_BYTES,
        cancel,
    );
    if !res_ok(&res) {
        return Err(http_error("accounts_list", &res));
    }
    let root = serde_json::from_slice::<Value>(&res.body).unwrap_or(Value::Null);
    let mut items = Vec::new();
    collect_account_items(&root, &mut items);
    let mut chosen: Option<&Value> = None;
    for item in items {
        if chosen.is_none() || ybool(item, "isSelected", false) {
            chosen = Some(item);
        }
    }
    let Some(item) = chosen else {
        return Err("accounts_list: no account".to_owned());
    };
    let mut photo = ythumb(yobj(item, "accountPhoto"));
    if photo.starts_with("//") {
        photo.insert_str(0, "https:");
    }
    Ok(AccountInfo {
        name: ytext(yobj(item, "accountName")),
        handle: ytext(yobj(item, "channelHandle")),
        photo,
    })
}

#[cfg(test)]
mod tests {
    use serde_json::json;

    use super::*;

    #[test]
    fn protobuf_params_encode_deterministically() {
        let cp = create_params("dQw4w9WgXcQ", "");
        assert_ne!(cp, "");
        assert!(!cp.contains('='));
        let ap = comment_action_params(5, false, "dQw4w9WgXcQ", "Ugx123");
        assert_ne!(ap, "");
        assert!(!ap.contains('='));
    }

    #[test]
    fn parse_comments_handles_entity_and_renderer() {
        let doc = json!({
            "frameworkUpdates": {
                "entityBatchUpdate": {
                    "mutations": [{
                        "entityKey": "EK1",
                        "payload": {
                            "commentEntityPayload": {
                                "properties": {
                                    "commentId": "c1",
                                    "content": { "content": "Nice video!" },
                                    "publishedTime": "2 hours ago"
                                },
                                "author": {
                                    "displayName": "@alice",
                                    "avatarThumbnailUrl": "//img/a.jpg",
                                    "isCreator": true
                                },
                                "toolbar": {
                                    "likeCountNotliked": " 12 ",
                                    "replyCount": "0"
                                }
                            }
                        }
                    }]
                }
            },
            "endpoints": [
                {
                    "commentsHeaderRenderer": {
                        "countText": { "simpleText": "5 comments" }
                    }
                },
                {
                    "commentThreadRenderer": {
                        "commentViewModel": { "commentKey": "EK1", "pinnedText": "Pinned" },
                        "replies": { "continuationCommand": { "token": "REP_TOK" } }
                    }
                }
            ]
        });
        let mut page = CommentPage::default();
        parse_comments(&doc, &mut page);
        assert_eq!(page.count, "5 comments");
        assert_eq!(page.items.len(), 1);
        assert_eq!(page.items[0].id, "c1");
        assert_eq!(page.items[0].author, "@alice");
        assert_eq!(page.items[0].avatar, "https://img/a.jpg");
        assert!(page.items[0].pinned);
        assert!(page.items[0].creator);
        assert_eq!(page.items[0].likes, "12");
        assert_eq!(page.items[0].replies, "");
        assert_eq!(page.items[0].reply_token, "REP_TOK");
    }
}
