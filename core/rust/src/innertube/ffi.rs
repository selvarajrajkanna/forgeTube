use std::ffi::{c_char, c_void};

use crate::net_core::CancelHandle;
use crate::{StrSinkFn, emit_str, str_from_raw};

use super::player::DecipherOps;
use super::{
    AccountInfo, CaptionCue, CaptionTrack, ChannelAbout, ChannelBadge, ChannelInfo, Chapter,
    Comment, CommentPage, Feed, FeedItem, Format, VideoDetails, VideoInfo, YtClient, comments,
    details, feeds,
};

#[inline]
unsafe fn opt_cancel<'a>(cancel: *const CancelHandle) -> Option<&'a CancelHandle> {
    if cancel.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees `cancel` is valid for the duration of the FFI call.
        Some(unsafe { &*cancel })
    }
}

pub type DecipherStreamUrlFn = unsafe extern "C" fn(
    bool,
    *const c_char,
    usize,
    *const c_char,
    usize,
    Option<StrSinkFn>,
    *mut c_void,
    Option<StrSinkFn>,
    *mut c_void,
) -> bool;

#[repr(C)]
pub struct FfiDecipherOps {
    pub ensure: Option<unsafe extern "C" fn(bool, Option<StrSinkFn>, *mut c_void) -> bool>,
    pub signature_timestamp: Option<unsafe extern "C" fn(bool) -> i32>,
    pub stream_url: Option<DecipherStreamUrlFn>,
}

unsafe extern "C" fn rust_string_sink(ctx: *mut c_void, data: *const c_char, len: usize) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&mut String` passed synchronously by our FfiDecipherBridge.
    let dst = unsafe { &mut *ctx.cast::<String>() };
    // SAFETY: Caller passes valid UTF-8/bytes for `len`.
    *dst = unsafe { str_from_raw(data, len) };
}

struct FfiDecipherBridge<'a>(&'a FfiDecipherOps);

impl DecipherOps for FfiDecipherBridge<'_> {
    fn ensure(&self, sts_v8: bool) -> Result<(), String> {
        let Some(cb) = self.0.ensure else {
            return Err("decipher callback unavailable".to_owned());
        };
        let mut err = String::new();
        // SAFETY: `err` lives across the synchronous FFI callback.
        let ok = unsafe { cb(sts_v8, Some(rust_string_sink), (&raw mut err).cast()) };
        if ok { Ok(()) } else { Err(err) }
    }

    fn signature_timestamp(&self, sts_v8: bool) -> i32 {
        let Some(cb) = self.0.signature_timestamp else {
            return 0;
        };
        // SAFETY: Synchronous C callback.
        unsafe { cb(sts_v8) }
    }

    fn stream_url(
        &self,
        sts_v8: bool,
        url: &str,
        signature_cipher: &str,
    ) -> Result<String, String> {
        let Some(cb) = self.0.stream_url else {
            return Err("decipher callback unavailable".to_owned());
        };
        let mut out = String::new();
        let mut err = String::new();
        // SAFETY: `url`, `signature_cipher`, `out`, and `err` live across the synchronous call.
        let ok = unsafe {
            cb(
                sts_v8,
                url.as_ptr().cast::<c_char>(),
                url.len(),
                signature_cipher.as_ptr().cast::<c_char>(),
                signature_cipher.len(),
                Some(rust_string_sink),
                (&raw mut out).cast(),
                Some(rust_string_sink),
                (&raw mut err).cast(),
            )
        };
        if ok { Ok(out) } else { Err(err) }
    }
}

#[repr(C)]
#[allow(clippy::struct_excessive_bools)]
pub struct FfiFormat {
    pub itag: i32,
    pub url: *const c_char,
    pub url_len: usize,
    pub mime: *const c_char,
    pub mime_len: usize,
    pub codecs: *const c_char,
    pub codecs_len: usize,
    pub width: i32,
    pub height: i32,
    pub fps: i32,
    pub bitrate: i64,
    pub content_length: i64,
    pub audio_sample_rate: i32,
    pub audio_channels: i32,
    pub audio_track_id: *const c_char,
    pub audio_track_id_len: usize,
    pub audio_track_name: *const c_char,
    pub audio_track_name_len: usize,
    pub audio_default: bool,
    pub audio_original: bool,
    pub audio_auto_dubbed: bool,
    pub audio_descriptive: bool,
    pub codec: i32,
    pub hdr_mode: i32,
}

#[repr(C)]
pub struct FfiCaptionTrack {
    pub url: *const c_char,
    pub url_len: usize,
    pub lang: *const c_char,
    pub lang_len: usize,
    pub name: *const c_char,
    pub name_len: usize,
    pub automatic: bool,
    pub translatable: bool,
}

#[repr(C)]
#[allow(clippy::struct_excessive_bools)]
pub struct FfiVideoInfoMeta {
    pub id: *const c_char,
    pub id_len: usize,
    pub title: *const c_char,
    pub title_len: usize,
    pub author: *const c_char,
    pub author_len: usize,
    pub description: *const c_char,
    pub description_len: usize,
    pub views: *const c_char,
    pub views_len: usize,
    pub channel_id: *const c_char,
    pub channel_id_len: usize,
    pub length_s: i64,
    pub is_live: bool,
    pub has_audio_loudness: bool,
    pub audio_loudness_db: f64,
    pub user_agent: *const c_char,
    pub user_agent_len: usize,
    pub client: *const c_char,
    pub client_len: usize,
    pub client_id: *const c_char,
    pub client_id_len: usize,
    pub client_version: *const c_char,
    pub client_version_len: usize,
    pub used_auth: bool,
    pub deciphered: bool,
    pub ad_wait_ms: i32,
    pub tracking_playback: *const c_char,
    pub tracking_playback_len: usize,
    pub tracking_watchtime: *const c_char,
    pub tracking_watchtime_len: usize,
    pub storyboard_spec: *const c_char,
    pub storyboard_spec_len: usize,
}

#[repr(C)]
pub struct FfiVideoInfoSinks {
    pub ctx: *mut c_void,
    pub on_meta: Option<unsafe extern "C" fn(*mut c_void, *const FfiVideoInfoMeta)>,
    pub on_format: Option<unsafe extern "C" fn(*mut c_void, *const FfiFormat)>,
    pub on_caption: Option<unsafe extern "C" fn(*mut c_void, *const FfiCaptionTrack)>,
    pub on_translation:
        Option<unsafe extern "C" fn(*mut c_void, *const c_char, usize, *const c_char, usize)>,
}

#[repr(C)]
pub struct FfiFeedItem {
    pub video_id: *const c_char,
    pub video_id_len: usize,
    pub title: *const c_char,
    pub title_len: usize,
    pub channel: *const c_char,
    pub channel_len: usize,
    pub channel_avatar: *const c_char,
    pub channel_avatar_len: usize,
    pub duration: *const c_char,
    pub duration_len: usize,
    pub views: *const c_char,
    pub views_len: usize,
    pub published: *const c_char,
    pub published_len: usize,
    pub thumbnail: *const c_char,
    pub thumbnail_len: usize,
    pub playlist_id: *const c_char,
    pub playlist_id_len: usize,
    pub kind: *const c_char,
    pub kind_len: usize,
    pub is_live: bool,
    pub watched_percent: i32,
}

#[repr(C)]
pub struct FfiFeedSinks {
    pub ctx: *mut c_void,
    pub on_item: Option<unsafe extern "C" fn(*mut c_void, *const FfiFeedItem)>,
    pub on_highlight: Option<unsafe extern "C" fn(*mut c_void, *const FfiFeedItem)>,
    pub on_shelf_begin:
        Option<unsafe extern "C" fn(*mut c_void, *const c_char, usize, *const c_char, usize)>,
    pub on_shelf_item: Option<unsafe extern "C" fn(*mut c_void, *const FfiFeedItem)>,
    pub on_continuation: Option<StrSinkFn>,
}

#[repr(C)]
pub struct FfiVideoDetailsMeta {
    pub channel_id: *const c_char,
    pub channel_id_len: usize,
    pub channel: *const c_char,
    pub channel_len: usize,
    pub channel_avatar: *const c_char,
    pub channel_avatar_len: usize,
    pub subscribers: *const c_char,
    pub subscribers_len: usize,
    pub date: *const c_char,
    pub date_len: usize,
    pub like_count: *const c_char,
    pub like_count_len: usize,
    pub subscribed: i32,
}

#[repr(C)]
pub struct FfiChapter {
    pub start_ms: i64,
    pub title: *const c_char,
    pub title_len: usize,
}

#[repr(C)]
pub struct FfiChannelBadge {
    pub id: *const c_char,
    pub id_len: usize,
    pub name: *const c_char,
    pub name_len: usize,
    pub avatar: *const c_char,
    pub avatar_len: usize,
    pub subscribers: *const c_char,
    pub subscribers_len: usize,
}

#[repr(C)]
pub struct FfiChannelInfo {
    pub title: *const c_char,
    pub title_len: usize,
    pub avatar: *const c_char,
    pub avatar_len: usize,
    pub subscribers: *const c_char,
    pub subscribers_len: usize,
    pub banner: *const c_char,
    pub banner_len: usize,
}

#[repr(C)]
pub struct FfiChannelAbout {
    pub name: *const c_char,
    pub name_len: usize,
    pub description: *const c_char,
    pub description_len: usize,
    pub joined_date: *const c_char,
    pub joined_date_len: usize,
    pub view_count: *const c_char,
    pub view_count_len: usize,
    pub subscribers: *const c_char,
    pub subscribers_len: usize,
}

#[repr(C)]
#[allow(clippy::struct_excessive_bools)]
pub struct FfiComment {
    pub id: *const c_char,
    pub id_len: usize,
    pub author: *const c_char,
    pub author_len: usize,
    pub avatar: *const c_char,
    pub avatar_len: usize,
    pub text: *const c_char,
    pub text_len: usize,
    pub published: *const c_char,
    pub published_len: usize,
    pub likes: *const c_char,
    pub likes_len: usize,
    pub replies: *const c_char,
    pub replies_len: usize,
    pub pinned: bool,
    pub creator: bool,
    pub reply_token: *const c_char,
    pub reply_token_len: usize,
    pub liked: bool,
    pub disliked: bool,
}

#[repr(C)]
pub struct FfiCommentPageMeta {
    pub continuation: *const c_char,
    pub continuation_len: usize,
    pub count: *const c_char,
    pub count_len: usize,
    pub sort_top: *const c_char,
    pub sort_top_len: usize,
    pub sort_newest: *const c_char,
    pub sort_newest_len: usize,
    pub create_params: *const c_char,
    pub create_params_len: usize,
    pub disabled: bool,
}

#[repr(C)]
pub struct FfiCaptionCue {
    pub start_ms: i64,
    pub end_ms: i64,
    pub text: *const c_char,
    pub text_len: usize,
}

#[repr(C)]
pub struct FfiAccountInfo {
    pub name: *const c_char,
    pub name_len: usize,
    pub handle: *const c_char,
    pub handle_len: usize,
    pub photo: *const c_char,
    pub photo_len: usize,
}

fn to_ffi_feed_item(i: &FeedItem) -> FfiFeedItem {
    FfiFeedItem {
        video_id: i.video_id.as_ptr().cast(),
        video_id_len: i.video_id.len(),
        title: i.title.as_ptr().cast(),
        title_len: i.title.len(),
        channel: i.channel.as_ptr().cast(),
        channel_len: i.channel.len(),
        channel_avatar: i.channel_avatar.as_ptr().cast(),
        channel_avatar_len: i.channel_avatar.len(),
        duration: i.duration.as_ptr().cast(),
        duration_len: i.duration.len(),
        views: i.views.as_ptr().cast(),
        views_len: i.views.len(),
        published: i.published.as_ptr().cast(),
        published_len: i.published.len(),
        thumbnail: i.thumbnail.as_ptr().cast(),
        thumbnail_len: i.thumbnail.len(),
        playlist_id: i.playlist_id.as_ptr().cast(),
        playlist_id_len: i.playlist_id.len(),
        kind: i.kind.as_ptr().cast(),
        kind_len: i.kind.len(),
        is_live: i.is_live,
        watched_percent: i.watched_percent,
    }
}

fn to_ffi_format(f: &Format) -> FfiFormat {
    FfiFormat {
        itag: f.itag,
        url: f.url.as_ptr().cast(),
        url_len: f.url.len(),
        mime: f.mime.as_ptr().cast(),
        mime_len: f.mime.len(),
        codecs: f.codecs.as_ptr().cast(),
        codecs_len: f.codecs.len(),
        width: f.width,
        height: f.height,
        fps: f.fps,
        bitrate: f.bitrate,
        content_length: f.content_length,
        audio_sample_rate: f.audio_sample_rate,
        audio_channels: f.audio_channels,
        audio_track_id: f.audio_track_id.as_ptr().cast(),
        audio_track_id_len: f.audio_track_id.len(),
        audio_track_name: f.audio_track_name.as_ptr().cast(),
        audio_track_name_len: f.audio_track_name.len(),
        audio_default: f.audio_default,
        audio_original: f.audio_original,
        audio_auto_dubbed: f.audio_auto_dubbed,
        audio_descriptive: f.audio_descriptive,
        codec: f.codec as i32,
        hdr_mode: f.hdr_mode as i32,
    }
}

fn to_ffi_caption_track(t: &CaptionTrack) -> FfiCaptionTrack {
    FfiCaptionTrack {
        url: t.url.as_ptr().cast(),
        url_len: t.url.len(),
        lang: t.lang.as_ptr().cast(),
        lang_len: t.lang.len(),
        name: t.name.as_ptr().cast(),
        name_len: t.name.len(),
        automatic: t.automatic,
        translatable: t.translatable,
    }
}

fn to_ffi_comment(c: &Comment) -> FfiComment {
    FfiComment {
        id: c.id.as_ptr().cast(),
        id_len: c.id.len(),
        author: c.author.as_ptr().cast(),
        author_len: c.author.len(),
        avatar: c.avatar.as_ptr().cast(),
        avatar_len: c.avatar.len(),
        text: c.text.as_ptr().cast(),
        text_len: c.text.len(),
        published: c.published.as_ptr().cast(),
        published_len: c.published.len(),
        likes: c.likes.as_ptr().cast(),
        likes_len: c.likes.len(),
        replies: c.replies.as_ptr().cast(),
        replies_len: c.replies.len(),
        pinned: c.pinned,
        creator: c.creator,
        reply_token: c.reply_token.as_ptr().cast(),
        reply_token_len: c.reply_token.len(),
        liked: c.liked,
        disliked: c.disliked,
    }
}

unsafe fn emit_video_info(sinks: *const FfiVideoInfoSinks, info: &VideoInfo) {
    if sinks.is_null() {
        return;
    }
    // SAFETY: Caller guarantees `sinks` is valid.
    let s = unsafe { &*sinks };
    if let Some(cb) = s.on_meta {
        let meta = FfiVideoInfoMeta {
            id: info.id.as_ptr().cast(),
            id_len: info.id.len(),
            title: info.title.as_ptr().cast(),
            title_len: info.title.len(),
            author: info.author.as_ptr().cast(),
            author_len: info.author.len(),
            description: info.description.as_ptr().cast(),
            description_len: info.description.len(),
            views: info.views.as_ptr().cast(),
            views_len: info.views.len(),
            channel_id: info.channel_id.as_ptr().cast(),
            channel_id_len: info.channel_id.len(),
            length_s: info.length_s,
            is_live: info.is_live,
            has_audio_loudness: info.has_audio_loudness,
            audio_loudness_db: info.audio_loudness_db,
            user_agent: info.user_agent.as_ptr().cast(),
            user_agent_len: info.user_agent.len(),
            client: info.client.as_ptr().cast(),
            client_len: info.client.len(),
            client_id: info.client_id.as_ptr().cast(),
            client_id_len: info.client_id.len(),
            client_version: info.client_version.as_ptr().cast(),
            client_version_len: info.client_version.len(),
            used_auth: info.used_auth,
            deciphered: info.deciphered,
            ad_wait_ms: info.ad_wait_ms,
            tracking_playback: info.tracking_playback.as_ptr().cast(),
            tracking_playback_len: info.tracking_playback.len(),
            tracking_watchtime: info.tracking_watchtime.as_ptr().cast(),
            tracking_watchtime_len: info.tracking_watchtime.len(),
            storyboard_spec: info.storyboard_spec.as_ptr().cast(),
            storyboard_spec_len: info.storyboard_spec.len(),
        };
        // SAFETY: Synchronous callback with live borrowed pointers.
        unsafe { cb(s.ctx, &raw const meta) };
    }
    if let Some(cb) = s.on_format {
        for f in &info.formats {
            let ff = to_ffi_format(f);
            // SAFETY: Synchronous callback.
            unsafe { cb(s.ctx, &raw const ff) };
        }
    }
    if let Some(cb) = s.on_caption {
        for c in &info.captions {
            let fc = to_ffi_caption_track(c);
            // SAFETY: Synchronous callback.
            unsafe { cb(s.ctx, &raw const fc) };
        }
    }
    if let Some(cb) = s.on_translation {
        for (code, name) in &info.translations {
            // SAFETY: Synchronous callback.
            unsafe {
                cb(
                    s.ctx,
                    code.as_ptr().cast(),
                    code.len(),
                    name.as_ptr().cast(),
                    name.len(),
                );
            }
        }
    }
}

unsafe fn emit_feed(sinks: *const FfiFeedSinks, feed: &Feed) {
    if sinks.is_null() {
        return;
    }
    // SAFETY: Caller guarantees `sinks` is valid.
    let s = unsafe { &*sinks };
    if let Some(cb) = s.on_item {
        for item in &feed.items {
            let fi = to_ffi_feed_item(item);
            // SAFETY: Synchronous callback.
            unsafe { cb(s.ctx, &raw const fi) };
        }
    }
    if let Some(cb) = s.on_highlight {
        for item in &feed.highlights {
            let fi = to_ffi_feed_item(item);
            // SAFETY: Synchronous callback.
            unsafe { cb(s.ctx, &raw const fi) };
        }
    }
    for shelf in &feed.shelves {
        if let Some(cb) = s.on_shelf_begin {
            // SAFETY: Synchronous callback.
            unsafe {
                cb(
                    s.ctx,
                    shelf.title.as_ptr().cast(),
                    shelf.title.len(),
                    shelf.continuation.as_ptr().cast(),
                    shelf.continuation.len(),
                );
            }
        }
        if let Some(cb) = s.on_shelf_item {
            for item in &shelf.items {
                let fi = to_ffi_feed_item(item);
                // SAFETY: Synchronous callback.
                unsafe { cb(s.ctx, &raw const fi) };
            }
        }
    }
    // SAFETY: Synchronous callback.
    unsafe { emit_str(s.on_continuation, s.ctx, &feed.continuation) };
}

unsafe fn emit_details(
    meta_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiVideoDetailsMeta)>,
    chapter_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiChapter)>,
    channel_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiChannelBadge)>,
    ctx: *mut c_void,
    d: &VideoDetails,
) {
    if let Some(cb) = meta_sink {
        let meta = FfiVideoDetailsMeta {
            channel_id: d.channel_id.as_ptr().cast(),
            channel_id_len: d.channel_id.len(),
            channel: d.channel.as_ptr().cast(),
            channel_len: d.channel.len(),
            channel_avatar: d.channel_avatar.as_ptr().cast(),
            channel_avatar_len: d.channel_avatar.len(),
            subscribers: d.subscribers.as_ptr().cast(),
            subscribers_len: d.subscribers.len(),
            date: d.date.as_ptr().cast(),
            date_len: d.date.len(),
            like_count: d.like_count.as_ptr().cast(),
            like_count_len: d.like_count.len(),
            subscribed: d.subscribed,
        };
        // SAFETY: Synchronous callback.
        unsafe { cb(ctx, &raw const meta) };
    }
    if let Some(cb) = chapter_sink {
        for Chapter { start_ms, title } in &d.chapters {
            let fc = FfiChapter {
                start_ms: *start_ms,
                title: title.as_ptr().cast(),
                title_len: title.len(),
            };
            // SAFETY: Synchronous callback.
            unsafe { cb(ctx, &raw const fc) };
        }
    }
    if let Some(cb) = channel_sink {
        for ChannelBadge {
            id,
            name,
            avatar,
            subscribers,
        } in &d.channels
        {
            let fb = FfiChannelBadge {
                id: id.as_ptr().cast(),
                id_len: id.len(),
                name: name.as_ptr().cast(),
                name_len: name.len(),
                avatar: avatar.as_ptr().cast(),
                avatar_len: avatar.len(),
                subscribers: subscribers.as_ptr().cast(),
                subscribers_len: subscribers.len(),
            };
            // SAFETY: Synchronous callback.
            unsafe { cb(ctx, &raw const fb) };
        }
    }
}

unsafe fn emit_channel_info(
    sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiChannelInfo)>,
    ctx: *mut c_void,
    info: &ChannelInfo,
) {
    if let Some(cb) = sink {
        let fi = FfiChannelInfo {
            title: info.title.as_ptr().cast(),
            title_len: info.title.len(),
            avatar: info.avatar.as_ptr().cast(),
            avatar_len: info.avatar.len(),
            subscribers: info.subscribers.as_ptr().cast(),
            subscribers_len: info.subscribers.len(),
            banner: info.banner.as_ptr().cast(),
            banner_len: info.banner.len(),
        };
        // SAFETY: Synchronous callback.
        unsafe { cb(ctx, &raw const fi) };
    }
}

unsafe fn emit_channel_about(
    sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiChannelAbout)>,
    ctx: *mut c_void,
    about: &ChannelAbout,
) {
    if let Some(cb) = sink {
        let fa = FfiChannelAbout {
            name: about.name.as_ptr().cast(),
            name_len: about.name.len(),
            description: about.description.as_ptr().cast(),
            description_len: about.description.len(),
            joined_date: about.joined_date.as_ptr().cast(),
            joined_date_len: about.joined_date.len(),
            view_count: about.view_count.as_ptr().cast(),
            view_count_len: about.view_count.len(),
            subscribers: about.subscribers.as_ptr().cast(),
            subscribers_len: about.subscribers.len(),
        };
        // SAFETY: Synchronous callback.
        unsafe { cb(ctx, &raw const fa) };
    }
}

unsafe fn emit_comment_page(
    meta_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiCommentPageMeta)>,
    item_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiComment)>,
    ctx: *mut c_void,
    page: &CommentPage,
) {
    if let Some(cb) = meta_sink {
        let meta = FfiCommentPageMeta {
            continuation: page.continuation.as_ptr().cast(),
            continuation_len: page.continuation.len(),
            count: page.count.as_ptr().cast(),
            count_len: page.count.len(),
            sort_top: page.sort_top.as_ptr().cast(),
            sort_top_len: page.sort_top.len(),
            sort_newest: page.sort_newest.as_ptr().cast(),
            sort_newest_len: page.sort_newest.len(),
            create_params: page.create_params.as_ptr().cast(),
            create_params_len: page.create_params.len(),
            disabled: page.disabled,
        };
        // SAFETY: Synchronous callback.
        unsafe { cb(ctx, &raw const meta) };
    }
    if let Some(cb) = item_sink {
        for c in &page.items {
            let fc = to_ffi_comment(c);
            // SAFETY: Synchronous callback.
            unsafe { cb(ctx, &raw const fc) };
        }
    }
}

// -----------------------------------------------------------------------------
// Client lifecycle & state FFI
// -----------------------------------------------------------------------------

#[unsafe(no_mangle)]
pub extern "C" fn omega_rust_yt_client_new() -> *mut YtClient {
    Box::into_raw(Box::new(YtClient::new()))
}

/// # Safety
/// `client` must be null or an owned pointer returned by `omega_rust_yt_client_new`, freed once.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_client_free(client: *mut YtClient) {
    if !client.is_null() {
        // SAFETY: Caller transfers ownership back to Rust.
        drop(unsafe { Box::from_raw(client) });
    }
}

/// # Safety
/// `client` must be valid; `name` valid for `name_len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_client_skip(
    client: *const YtClient,
    name: *const c_char,
    name_len: usize,
) {
    if client.is_null() {
        return;
    }
    // SAFETY: Guaranteed by caller contract.
    let n = unsafe { str_from_raw(name, name_len) };
    // SAFETY: Valid client pointer.
    unsafe { (*client).skip_client(&n) };
}

/// # Safety
/// `client` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_client_clear_skipped(client: *const YtClient) {
    if !client.is_null() {
        // SAFETY: Valid client pointer.
        unsafe { (*client).set_skipped_clients(Vec::new()) };
    }
}

/// # Safety
/// `client` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_client_set_capture(client: *const YtClient, v: bool) {
    if !client.is_null() {
        // SAFETY: Valid client pointer.
        unsafe { (*client).set_capture_response(v) };
    }
}

/// # Safety
/// `client` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_client_set_quiet(client: *const YtClient, v: bool) {
    if !client.is_null() {
        // SAFETY: Valid client pointer.
        unsafe { (*client).set_quiet(v) };
    }
}

/// # Safety
/// `client` must be valid; `sink`/`ctx` valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_client_last_response(
    client: *const YtClient,
    sink: Option<StrSinkFn>,
    ctx: *mut c_void,
) {
    if client.is_null() {
        return;
    }
    // SAFETY: Valid client pointer.
    let s = unsafe { (*client).last_response() };
    // SAFETY: Guaranteed by caller contract.
    unsafe { emit_str(sink, ctx, &s) };
}

/// # Safety
/// `client` must be valid; sinks/ctxs valid if sinks are non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_client_refusal(
    client: *const YtClient,
    status_sink: Option<StrSinkFn>,
    status_ctx: *mut c_void,
    reason_sink: Option<StrSinkFn>,
    reason_ctx: *mut c_void,
) {
    if client.is_null() {
        return;
    }
    // SAFETY: Valid client pointer.
    let r = unsafe { (*client).refusal() };
    // SAFETY: Guaranteed by caller contract.
    unsafe {
        emit_str(status_sink, status_ctx, &r.status);
        emit_str(reason_sink, reason_ctx, &r.reason);
    }
}

/// # Safety
/// `client` must be valid; `cancel` may be null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_client_warm_visitor(
    client: *const YtClient,
    cancel: *const CancelHandle,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Valid client & cancel pointers.
    let res = unsafe { (*client).warm_visitor(opt_cancel(cancel)) };
    match res {
        Ok(()) => true,
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

// -----------------------------------------------------------------------------
// Player, feeds, details, comments, actions FFI
// -----------------------------------------------------------------------------

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_player(
    client: *const YtClient,
    video_id: *const c_char,
    video_id_len: usize,
    only_client: *const c_char,
    only_client_len: usize,
    prefer_auth: bool,
    decipher_ops: *const FfiDecipherOps,
    cancel: *const CancelHandle,
    sinks: *const FfiVideoInfoSinks,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() || decipher_ops.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let only = unsafe { str_from_raw(only_client, only_client_len) };
    // SAFETY: Non-null `decipher_ops`.
    let bridge = FfiDecipherBridge(unsafe { &*decipher_ops });
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).player(&vid, &only, prefer_auth, &bridge, opt_cancel(cancel)) } {
        Ok(info) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_video_info(sinks, &info) };
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_search(
    client: *const YtClient,
    query: *const c_char,
    query_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    cancel: *const CancelHandle,
    sinks: *const FfiFeedSinks,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let q = unsafe { str_from_raw(query, query_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).search(&q, &cont, opt_cancel(cancel)) } {
        Ok(feed) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_feed(sinks, &feed) };
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_playlist(
    client: *const YtClient,
    video_id: *const c_char,
    video_id_len: usize,
    playlist_id: *const c_char,
    playlist_id_len: usize,
    cancel: *const CancelHandle,
    sinks: *const FfiFeedSinks,
    title_sink: Option<StrSinkFn>,
    title_ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let pid = unsafe { str_from_raw(playlist_id, playlist_id_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).playlist(&vid, &pid, opt_cancel(cancel)) } {
        Ok((feed, title)) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe {
                emit_feed(sinks, &feed);
                emit_str(title_sink, title_ctx, &title);
            }
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_playlist_page(
    client: *const YtClient,
    playlist_id: *const c_char,
    playlist_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    cancel: *const CancelHandle,
    sinks: *const FfiFeedSinks,
    title_sink: Option<StrSinkFn>,
    title_ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let pid = unsafe { str_from_raw(playlist_id, playlist_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).playlist_page(&pid, &cont, opt_cancel(cancel)) } {
        Ok((feed, title)) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe {
                emit_feed(sinks, &feed);
                emit_str(title_sink, title_ctx, &title);
            }
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_related(
    client: *const YtClient,
    video_id: *const c_char,
    video_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    sinks: *const FfiFeedSinks,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).related(&vid, &cont, &tok, opt_cancel(cancel)) } {
        Ok(feed) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_feed(sinks, &feed) };
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_channel(
    client: *const YtClient,
    channel_id: *const c_char,
    channel_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    cancel: *const CancelHandle,
    sinks: *const FfiFeedSinks,
    header_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiChannelInfo)>,
    header_ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let cid = unsafe { str_from_raw(channel_id, channel_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).channel(&cid, &cont, opt_cancel(cancel)) } {
        Ok((feed, header)) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe {
                emit_feed(sinks, &feed);
                emit_channel_info(header_sink, header_ctx, &header);
            }
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_channel_about(
    client: *const YtClient,
    channel_id: *const c_char,
    channel_id_len: usize,
    cancel: *const CancelHandle,
    about_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiChannelAbout)>,
    about_ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let cid = unsafe { str_from_raw(channel_id, channel_id_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).channel_about(&cid, opt_cancel(cancel)) } {
        Ok(about) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_channel_about(about_sink, about_ctx, &about) };
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_browse(
    client: *const YtClient,
    browse_id: *const c_char,
    browse_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    sinks: *const FfiFeedSinks,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let bid = unsafe { str_from_raw(browse_id, browse_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).browse(&bid, &cont, &tok, opt_cancel(cancel)) } {
        Ok(feed) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_feed(sinks, &feed) };
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_details(
    client: *const YtClient,
    video_id: *const c_char,
    video_id_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    meta_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiVideoDetailsMeta)>,
    chapter_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiChapter)>,
    channel_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiChannelBadge)>,
    ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).details(&vid, &tok, opt_cancel(cancel)) } {
        Ok(d) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_details(meta_sink, chapter_sink, channel_sink, ctx, &d) };
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_comments(
    client: *const YtClient,
    video_id: *const c_char,
    video_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    meta_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiCommentPageMeta)>,
    item_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiComment)>,
    ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    if client.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).comments(&vid, &cont, &tok, opt_cancel(cancel)) } {
        Ok(page) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_comment_page(meta_sink, item_sink, ctx, &page) };
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_fetch_captions(
    url: *const c_char,
    url_len: usize,
    translate_to: *const c_char,
    translate_to_len: usize,
    cancel: *const CancelHandle,
    cue_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiCaptionCue)>,
    ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let u = unsafe { str_from_raw(url, url_len) };
    // SAFETY: Guaranteed by caller contract.
    let tr = unsafe { str_from_raw(translate_to, translate_to_len) };
    // SAFETY: Valid cancel pointer if non-null.
    match details::fetch_captions(&u, &tr, unsafe { opt_cancel(cancel) }) {
        Ok(cues) => {
            if let Some(cb) = cue_sink {
                for CaptionCue {
                    start_ms,
                    end_ms,
                    text,
                } in cues
                {
                    let fc = FfiCaptionCue {
                        start_ms,
                        end_ms,
                        text: text.as_ptr().cast(),
                        text_len: text.len(),
                    };
                    // SAFETY: Synchronous callback.
                    unsafe { cb(ctx, &raw const fc) };
                }
            }
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_set_subscribed(
    channel_id: *const c_char,
    channel_id_len: usize,
    subscribe: bool,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let cid = unsafe { str_from_raw(channel_id, channel_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid cancel pointer if non-null.
    match comments::set_subscribed(&cid, subscribe, &tok, unsafe { opt_cancel(cancel) }) {
        Ok(()) => true,
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_post_comment(
    create_params: *const c_char,
    create_params_len: usize,
    text: *const c_char,
    text_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    comment_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiComment)>,
    ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let cp = unsafe { str_from_raw(create_params, create_params_len) };
    // SAFETY: Guaranteed by caller contract.
    let body_text = unsafe { str_from_raw(text, text_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid cancel pointer if non-null.
    match comments::post_comment(&cp, &body_text, &tok, unsafe { opt_cancel(cancel) }) {
        Ok(c) => {
            if let Some(cb) = comment_sink {
                let fc = to_ffi_comment(&c);
                // SAFETY: Synchronous callback.
                unsafe { cb(ctx, &raw const fc) };
            }
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_post_reply(
    video_id: *const c_char,
    video_id_len: usize,
    comment_id: *const c_char,
    comment_id_len: usize,
    text: *const c_char,
    text_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    comment_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiComment)>,
    ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cid = unsafe { str_from_raw(comment_id, comment_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let body_text = unsafe { str_from_raw(text, text_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid cancel pointer if non-null.
    match comments::post_reply(&vid, &cid, &body_text, &tok, unsafe { opt_cancel(cancel) }) {
        Ok(c) => {
            if let Some(cb) = comment_sink {
                let fc = to_ffi_comment(&c);
                // SAFETY: Synchronous callback.
                unsafe { cb(ctx, &raw const fc) };
            }
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_comment_action(
    video_id: *const c_char,
    video_id_len: usize,
    comment_id: *const c_char,
    comment_id_len: usize,
    action: *const c_char,
    action_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cid = unsafe { str_from_raw(comment_id, comment_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let act = unsafe { str_from_raw(action, action_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid cancel pointer if non-null.
    match comments::comment_action(&vid, &cid, &act, &tok, unsafe { opt_cancel(cancel) }) {
        Ok(()) => true,
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_account_info(
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    info_sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiAccountInfo)>,
    ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid cancel pointer if non-null.
    match comments::account_info(&tok, unsafe { opt_cancel(cancel) }) {
        Ok(AccountInfo {
            name,
            handle,
            photo,
        }) => {
            if let Some(cb) = info_sink {
                let fi = FfiAccountInfo {
                    name: name.as_ptr().cast(),
                    name_len: name.len(),
                    handle: handle.as_ptr().cast(),
                    handle_len: handle.len(),
                    photo: photo.as_ptr().cast(),
                    photo_len: photo.len(),
                };
                // SAFETY: Synchronous callback.
                unsafe { cb(ctx, &raw const fi) };
            }
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_suggest(
    query: *const c_char,
    query_len: usize,
    cancel: *const CancelHandle,
    str_sink: Option<StrSinkFn>,
    ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let q = unsafe { str_from_raw(query, query_len) };
    // SAFETY: Valid cancel pointer if non-null.
    match feeds::suggest(&q, unsafe { opt_cancel(cancel) }) {
        Ok(list) => {
            for s in list {
                // SAFETY: Synchronous callback.
                unsafe { emit_str(str_sink, ctx, &s) };
            }
            true
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

// -----------------------------------------------------------------------------
// Direct binary serialization (Rust -> malloc buffer -> C# Parse*Bin)
// Eliminates intermediate C++ Feed / CommentPage / CaptionCue allocations.
// -----------------------------------------------------------------------------

struct MallocBinWriter {
    ptr: *mut u8,
    cap: usize,
    pos: usize,
}

impl MallocBinWriter {
    fn with_exact_capacity(cap: usize) -> Option<Self> {
        if cap == 0 || u32::try_from(cap).is_err() {
            return None;
        }
        // SAFETY: `cap > 0`; caller takes ownership via `finish` and frees with `free()`.
        let ptr = unsafe { libc::malloc(cap).cast::<u8>() };
        if ptr.is_null() {
            return None;
        }
        Some(Self { ptr, cap, pos: 0 })
    }

    #[inline]
    fn write_bytes(&mut self, bytes: &[u8]) {
        debug_assert!(self.pos + bytes.len() <= self.cap);
        if !bytes.is_empty() {
            // SAFETY: Caller pre-computed exact capacity; `ptr` is valid for `cap` bytes.
            unsafe {
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), self.ptr.add(self.pos), bytes.len());
            }
            self.pos += bytes.len();
        }
    }

    #[inline]
    fn u8(&mut self, v: u8) {
        self.write_bytes(&[v]);
    }

    #[inline]
    fn u32(&mut self, v: u32) {
        self.write_bytes(&v.to_le_bytes());
    }

    #[inline]
    fn i32(&mut self, v: i32) {
        self.write_bytes(&v.to_le_bytes());
    }

    #[inline]
    fn i64(&mut self, v: i64) {
        self.write_bytes(&v.to_le_bytes());
    }

    #[inline]
    fn str(&mut self, s: &str) {
        let len = u32::try_from(s.len()).unwrap_or(u32::MAX);
        self.u32(len);
        self.write_bytes(&s.as_bytes()[..len as usize]);
    }

    fn finish(mut self, out_len: *mut u32) -> *mut u8 {
        debug_assert_eq!(self.pos, self.cap);
        let ptr = self.ptr;
        let len = u32::try_from(self.pos).unwrap_or(0);
        self.ptr = std::ptr::null_mut();
        if !out_len.is_null() {
            // SAFETY: Caller guarantees `out_len` is valid when non-null.
            unsafe { *out_len = len };
        }
        ptr
    }
}

impl Drop for MallocBinWriter {
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            // SAFETY: `ptr` was allocated with `libc::malloc`.
            unsafe { libc::free(self.ptr.cast()) };
        }
    }
}

#[inline]
const fn bin_str_size(s: &str) -> usize {
    4 + s.len()
}

fn feed_items_bin_size(list: &[FeedItem]) -> usize {
    let mut n = 4usize;
    for it in list {
        n += bin_str_size(&it.video_id)
            + bin_str_size(&it.title)
            + bin_str_size(&it.channel)
            + bin_str_size(&it.channel_avatar)
            + bin_str_size(&it.duration)
            + bin_str_size(&it.views)
            + bin_str_size(&it.published)
            + bin_str_size(&it.thumbnail)
            + bin_str_size(&it.playlist_id)
            + bin_str_size(&it.kind)
            + 1
            + 4;
    }
    n
}

fn write_feed_items_bin(w: &mut MallocBinWriter, list: &[FeedItem]) {
    w.u32(u32::try_from(list.len()).unwrap_or(u32::MAX));
    for it in list {
        w.str(&it.video_id);
        w.str(&it.title);
        w.str(&it.channel);
        w.str(&it.channel_avatar);
        w.str(&it.duration);
        w.str(&it.views);
        w.str(&it.published);
        w.str(&it.thumbnail);
        w.str(&it.playlist_id);
        w.str(&it.kind);
        w.u8(u8::from(it.is_live));
        w.i32(it.watched_percent);
    }
}

fn encode_error_bin(msg: &str, out_len: *mut u32) -> *mut u8 {
    if !out_len.is_null() {
        // SAFETY: Caller guarantees `out_len` is valid when non-null.
        unsafe { *out_len = 0 };
    }
    let Some(mut w) = MallocBinWriter::with_exact_capacity(1 + bin_str_size(msg)) else {
        return std::ptr::null_mut();
    };
    w.u8(0);
    w.str(msg);
    w.finish(out_len)
}

fn encode_feed_bin(
    feed: &Feed,
    title: &str,
    avatar: &str,
    subscribers: &str,
    banner: &str,
    out_len: *mut u32,
) -> *mut u8 {
    if !out_len.is_null() {
        // SAFETY: Caller guarantees `out_len` is valid when non-null.
        unsafe { *out_len = 0 };
    }
    let mut cap = 1
        + bin_str_size(&feed.continuation)
        + bin_str_size(title)
        + bin_str_size(avatar)
        + bin_str_size(subscribers)
        + bin_str_size(banner)
        + feed_items_bin_size(&feed.items)
        + feed_items_bin_size(&feed.highlights)
        + 4;
    for s in &feed.shelves {
        cap +=
            bin_str_size(&s.title) + bin_str_size(&s.continuation) + feed_items_bin_size(&s.items);
    }
    let Some(mut w) = MallocBinWriter::with_exact_capacity(cap) else {
        return std::ptr::null_mut();
    };
    w.u8(1);
    w.str(&feed.continuation);
    w.str(title);
    w.str(avatar);
    w.str(subscribers);
    w.str(banner);
    write_feed_items_bin(&mut w, &feed.items);
    write_feed_items_bin(&mut w, &feed.highlights);
    w.u32(u32::try_from(feed.shelves.len()).unwrap_or(u32::MAX));
    for s in &feed.shelves {
        w.str(&s.title);
        w.str(&s.continuation);
        write_feed_items_bin(&mut w, &s.items);
    }
    w.finish(out_len)
}

fn encode_comments_bin(page: &CommentPage, out_len: *mut u32) -> *mut u8 {
    if !out_len.is_null() {
        // SAFETY: Caller guarantees `out_len` is valid when non-null.
        unsafe { *out_len = 0 };
    }
    let mut cap = 1
        + bin_str_size(&page.continuation)
        + bin_str_size(&page.count)
        + bin_str_size(&page.sort_top)
        + bin_str_size(&page.sort_newest)
        + bin_str_size(&page.create_params)
        + 1
        + 4;
    for c in &page.items {
        cap += bin_str_size(&c.id)
            + bin_str_size(&c.author)
            + bin_str_size(&c.avatar)
            + bin_str_size(&c.text)
            + bin_str_size(&c.published)
            + bin_str_size(&c.likes)
            + bin_str_size(&c.replies)
            + bin_str_size(&c.reply_token)
            + 1;
    }
    let Some(mut w) = MallocBinWriter::with_exact_capacity(cap) else {
        return std::ptr::null_mut();
    };
    w.u8(1);
    w.str(&page.continuation);
    w.str(&page.count);
    w.str(&page.sort_top);
    w.str(&page.sort_newest);
    w.str(&page.create_params);
    w.u8(u8::from(page.disabled));
    w.u32(u32::try_from(page.items.len()).unwrap_or(u32::MAX));
    for c in &page.items {
        w.str(&c.id);
        w.str(&c.author);
        w.str(&c.avatar);
        w.str(&c.text);
        w.str(&c.published);
        w.str(&c.likes);
        w.str(&c.replies);
        w.str(&c.reply_token);
        let flags = u8::from(c.pinned)
            | (u8::from(c.creator) << 1)
            | (u8::from(c.liked) << 2)
            | (u8::from(c.disliked) << 3);
        w.u8(flags);
    }
    w.finish(out_len)
}

fn encode_captions_bin(cues: &[CaptionCue], out_len: *mut u32) -> *mut u8 {
    if !out_len.is_null() {
        // SAFETY: Caller guarantees `out_len` is valid when non-null.
        unsafe { *out_len = 0 };
    }
    let mut cap = 1 + 4;
    for c in cues {
        cap += 8 + 8 + bin_str_size(&c.text);
    }
    let Some(mut w) = MallocBinWriter::with_exact_capacity(cap) else {
        return std::ptr::null_mut();
    };
    w.u8(1);
    w.u32(u32::try_from(cues.len()).unwrap_or(u32::MAX));
    for c in cues {
        w.i64(c.start_ms);
        w.i64(c.end_ms);
        w.str(&c.text);
    }
    w.finish(out_len)
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_search_bin(
    client: *const YtClient,
    query: *const c_char,
    query_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    cancel: *const CancelHandle,
    out_len: *mut u32,
) -> *mut u8 {
    if client.is_null() {
        return encode_error_bin("null client", out_len);
    }
    // SAFETY: Guaranteed by caller contract.
    let q = unsafe { str_from_raw(query, query_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).search(&q, &cont, opt_cancel(cancel)) } {
        Ok(feed) => encode_feed_bin(&feed, "", "", "", "", out_len),
        Err(e) => encode_error_bin(&e, out_len),
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_browse_bin(
    client: *const YtClient,
    browse_id: *const c_char,
    browse_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    out_len: *mut u32,
) -> *mut u8 {
    if client.is_null() {
        return encode_error_bin("null client", out_len);
    }
    // SAFETY: Guaranteed by caller contract.
    let bid = unsafe { str_from_raw(browse_id, browse_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).browse(&bid, &cont, &tok, opt_cancel(cancel)) } {
        Ok(feed) => encode_feed_bin(&feed, "", "", "", "", out_len),
        Err(e) => encode_error_bin(&e, out_len),
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_playlist_bin(
    client: *const YtClient,
    video_id: *const c_char,
    video_id_len: usize,
    playlist_id: *const c_char,
    playlist_id_len: usize,
    cancel: *const CancelHandle,
    out_len: *mut u32,
) -> *mut u8 {
    if client.is_null() {
        return encode_error_bin("null client", out_len);
    }
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let pid = unsafe { str_from_raw(playlist_id, playlist_id_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).playlist(&vid, &pid, opt_cancel(cancel)) } {
        Ok((feed, title)) => encode_feed_bin(&feed, &title, "", "", "", out_len),
        Err(e) => encode_error_bin(&e, out_len),
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_playlist_page_bin(
    client: *const YtClient,
    playlist_id: *const c_char,
    playlist_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    cancel: *const CancelHandle,
    out_len: *mut u32,
) -> *mut u8 {
    if client.is_null() {
        return encode_error_bin("null client", out_len);
    }
    // SAFETY: Guaranteed by caller contract.
    let pid = unsafe { str_from_raw(playlist_id, playlist_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).playlist_page(&pid, &cont, opt_cancel(cancel)) } {
        Ok((feed, title)) => encode_feed_bin(&feed, &title, "", "", "", out_len),
        Err(e) => encode_error_bin(&e, out_len),
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_related_bin(
    client: *const YtClient,
    video_id: *const c_char,
    video_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    out_len: *mut u32,
) -> *mut u8 {
    if client.is_null() {
        return encode_error_bin("null client", out_len);
    }
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).related(&vid, &cont, &tok, opt_cancel(cancel)) } {
        Ok(feed) => encode_feed_bin(&feed, "", "", "", "", out_len),
        Err(e) => encode_error_bin(&e, out_len),
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_channel_bin(
    client: *const YtClient,
    channel_id: *const c_char,
    channel_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    cancel: *const CancelHandle,
    out_len: *mut u32,
) -> *mut u8 {
    if client.is_null() {
        return encode_error_bin("null client", out_len);
    }
    // SAFETY: Guaranteed by caller contract.
    let cid = unsafe { str_from_raw(channel_id, channel_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).channel(&cid, &cont, opt_cancel(cancel)) } {
        Ok((feed, header)) => encode_feed_bin(
            &feed,
            &header.title,
            &header.avatar,
            &header.subscribers,
            &header.banner,
            out_len,
        ),
        Err(e) => encode_error_bin(&e, out_len),
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_yt_comments_bin(
    client: *const YtClient,
    video_id: *const c_char,
    video_id_len: usize,
    continuation: *const c_char,
    continuation_len: usize,
    access_token: *const c_char,
    access_token_len: usize,
    cancel: *const CancelHandle,
    out_len: *mut u32,
) -> *mut u8 {
    if client.is_null() {
        return encode_error_bin("null client", out_len);
    }
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    // SAFETY: Guaranteed by caller contract.
    let cont = unsafe { str_from_raw(continuation, continuation_len) };
    // SAFETY: Guaranteed by caller contract.
    let tok = unsafe { str_from_raw(access_token, access_token_len) };
    // SAFETY: Valid client and cancel pointers.
    match unsafe { (*client).comments(&vid, &cont, &tok, opt_cancel(cancel)) } {
        Ok(page) => encode_comments_bin(&page, out_len),
        Err(e) => encode_error_bin(&e, out_len),
    }
}

/// # Safety
/// All non-null pointers must be valid for the duration of the FFI call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_yt_fetch_captions_bin(
    url: *const c_char,
    url_len: usize,
    translate_to: *const c_char,
    translate_to_len: usize,
    cancel: *const CancelHandle,
    out_len: *mut u32,
) -> *mut u8 {
    // SAFETY: Guaranteed by caller contract.
    let u = unsafe { str_from_raw(url, url_len) };
    // SAFETY: Guaranteed by caller contract.
    let tr = unsafe { str_from_raw(translate_to, translate_to_len) };
    // SAFETY: Valid cancel pointer if non-null.
    match details::fetch_captions(&u, &tr, unsafe { opt_cancel(cancel) }) {
        Ok(cues) => encode_captions_bin(&cues, out_len),
        Err(e) => encode_error_bin(&e, out_len),
    }
}

#[cfg(test)]
mod bin_tests {
    use super::*;
    use crate::innertube::Shelf;

    fn read_u8(b: &[u8], off: &mut usize) -> u8 {
        let v = b[*off];
        *off += 1;
        v
    }

    fn read_u32(b: &[u8], off: &mut usize) -> u32 {
        let v = u32::from_le_bytes(b[*off..*off + 4].try_into().unwrap());
        *off += 4;
        v
    }

    fn read_i32(b: &[u8], off: &mut usize) -> i32 {
        let v = i32::from_le_bytes(b[*off..*off + 4].try_into().unwrap());
        *off += 4;
        v
    }

    fn read_i64(b: &[u8], off: &mut usize) -> i64 {
        let v = i64::from_le_bytes(b[*off..*off + 8].try_into().unwrap());
        *off += 8;
        v
    }

    fn read_str<'a>(b: &'a [u8], off: &mut usize) -> &'a str {
        let n = read_u32(b, off) as usize;
        let s = std::str::from_utf8(&b[*off..*off + n]).unwrap();
        *off += n;
        s
    }

    fn take_malloc_vec(ptr: *mut u8, len: u32) -> Vec<u8> {
        assert!(!ptr.is_null());
        // SAFETY: `ptr` was returned by `encode_*_bin` with length `len`.
        let v = unsafe { std::slice::from_raw_parts(ptr, len as usize).to_vec() };
        // SAFETY: `ptr` was allocated with `libc::malloc`.
        unsafe { libc::free(ptr.cast()) };
        v
    }

    #[test]
    fn error_bin_layout() {
        let mut len = 0u32;
        let ptr = encode_error_bin("network down", &raw mut len);
        let buf = take_malloc_vec(ptr, len);
        let mut off = 0;
        assert_eq!(read_u8(&buf, &mut off), 0);
        assert_eq!(read_str(&buf, &mut off), "network down");
        assert_eq!(off, buf.len());
    }

    #[test]
    fn feed_bin_layout() {
        let item = FeedItem {
            video_id: "vid1".to_owned(),
            title: "Title".to_owned(),
            channel: "Chan".to_owned(),
            channel_avatar: "av".to_owned(),
            duration: "10:00".to_owned(),
            views: "1K".to_owned(),
            published: "1d".to_owned(),
            thumbnail: "th".to_owned(),
            playlist_id: "pl".to_owned(),
            kind: "video".to_owned(),
            is_live: true,
            watched_percent: 42,
        };
        let feed = Feed {
            items: vec![item.clone()],
            highlights: vec![],
            shelves: vec![Shelf {
                title: "Home".to_owned(),
                items: vec![item],
                continuation: "sc".to_owned(),
            }],
            continuation: "fc".to_owned(),
        };
        let mut len = 0u32;
        let ptr = encode_feed_bin(&feed, "T", "A", "S", "B", &raw mut len);
        let buf = take_malloc_vec(ptr, len);
        let mut off = 0;
        assert_eq!(read_u8(&buf, &mut off), 1);
        assert_eq!(read_str(&buf, &mut off), "fc");
        assert_eq!(read_str(&buf, &mut off), "T");
        assert_eq!(read_str(&buf, &mut off), "A");
        assert_eq!(read_str(&buf, &mut off), "S");
        assert_eq!(read_str(&buf, &mut off), "B");
        assert_eq!(read_u32(&buf, &mut off), 1);
        assert_eq!(read_str(&buf, &mut off), "vid1");
        assert_eq!(read_str(&buf, &mut off), "Title");
        assert_eq!(read_str(&buf, &mut off), "Chan");
        assert_eq!(read_str(&buf, &mut off), "av");
        assert_eq!(read_str(&buf, &mut off), "10:00");
        assert_eq!(read_str(&buf, &mut off), "1K");
        assert_eq!(read_str(&buf, &mut off), "1d");
        assert_eq!(read_str(&buf, &mut off), "th");
        assert_eq!(read_str(&buf, &mut off), "pl");
        assert_eq!(read_str(&buf, &mut off), "video");
        assert_eq!(read_u8(&buf, &mut off), 1);
        assert_eq!(read_i32(&buf, &mut off), 42);
        assert_eq!(read_u32(&buf, &mut off), 0); // highlights
        assert_eq!(read_u32(&buf, &mut off), 1); // shelves
        assert_eq!(read_str(&buf, &mut off), "Home");
        assert_eq!(read_str(&buf, &mut off), "sc");
        assert_eq!(read_u32(&buf, &mut off), 1);
        // skip shelf item fields and verify exact length
        for _ in 0..10 {
            let _ = read_str(&buf, &mut off);
        }
        assert_eq!(read_u8(&buf, &mut off), 1);
        assert_eq!(read_i32(&buf, &mut off), 42);
        assert_eq!(off, buf.len());
    }

    #[test]
    fn comments_and_captions_bin_layout() {
        let page = CommentPage {
            items: vec![Comment {
                id: "c1".to_owned(),
                author: "@u".to_owned(),
                avatar: "a".to_owned(),
                text: "hi".to_owned(),
                published: "now".to_owned(),
                likes: "5".to_owned(),
                replies: "1".to_owned(),
                pinned: true,
                creator: false,
                reply_token: "rt".to_owned(),
                liked: true,
                disliked: false,
            }],
            continuation: "cc".to_owned(),
            count: "10".to_owned(),
            sort_top: "st".to_owned(),
            sort_newest: "sn".to_owned(),
            create_params: "cp".to_owned(),
            disabled: false,
        };
        let mut len = 0u32;
        let ptr = encode_comments_bin(&page, &raw mut len);
        let buf = take_malloc_vec(ptr, len);
        let mut off = 0;
        assert_eq!(read_u8(&buf, &mut off), 1);
        assert_eq!(read_str(&buf, &mut off), "cc");
        assert_eq!(read_str(&buf, &mut off), "10");
        assert_eq!(read_str(&buf, &mut off), "st");
        assert_eq!(read_str(&buf, &mut off), "sn");
        assert_eq!(read_str(&buf, &mut off), "cp");
        assert_eq!(read_u8(&buf, &mut off), 0);
        assert_eq!(read_u32(&buf, &mut off), 1);
        for _ in 0..8 {
            let _ = read_str(&buf, &mut off);
        }
        assert_eq!(read_u8(&buf, &mut off), 0b0101); // pinned + liked
        assert_eq!(off, buf.len());

        let cues = vec![CaptionCue {
            start_ms: 1000,
            end_ms: 2500,
            text: "hello".to_owned(),
        }];
        let ptr2 = encode_captions_bin(&cues, &raw mut len);
        let buf2 = take_malloc_vec(ptr2, len);
        let mut off2 = 0;
        assert_eq!(read_u8(&buf2, &mut off2), 1);
        assert_eq!(read_u32(&buf2, &mut off2), 1);
        assert_eq!(read_i64(&buf2, &mut off2), 1000);
        assert_eq!(read_i64(&buf2, &mut off2), 2500);
        assert_eq!(read_str(&buf2, &mut off2), "hello");
        assert_eq!(off2, buf2.len());
    }
}
