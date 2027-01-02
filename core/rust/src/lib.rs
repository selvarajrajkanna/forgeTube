//! Native Rust core (`omega_rust`) — Path A (`net` + `yt`).

pub mod auth;
pub mod fetch;
pub mod http_parse;
pub mod innertube;
pub mod media;
pub mod net_core;
pub mod remote_config;
pub mod sponsorblock;
pub mod stream;
pub mod thumbs;
pub mod tls;
pub mod watch;

use core::ffi::{CStr, c_char, c_void};
use core::slice;

use auth::{Account, DeviceCode};
use fetch::FetchResponse;
use http_parse::UrlView;
use net_core::{CancelHandle, LogCallback, ProfCountCallback, ProfUsCallback};
use remote_config::ClientConfig;
use stream::{LiveReader, RangeReader, RefreshedUrl, StreamHooks};
use watch::{TrackingUrls, WatchReporter};

#[repr(C)]
pub struct FfiHeader {
    pub name: *const c_char,
    pub name_len: usize,
    pub value: *const c_char,
    pub value_len: usize,
}

pub type RefreshSinkFn =
    unsafe extern "C" fn(*mut c_void, *const c_char, usize, *const FfiHeader, usize);

#[repr(C)]
pub struct FfiStreamHooks {
    pub ctx: *mut c_void,
    pub aborted: Option<unsafe extern "C" fn(*mut c_void) -> bool>,
    pub refresh_url: Option<unsafe extern "C" fn(*mut c_void, RefreshSinkFn, *mut c_void)>,
    pub on_recovering: Option<unsafe extern "C" fn(*mut c_void, bool)>,
    pub fast_fail_refusal: Option<unsafe extern "C" fn(*mut c_void) -> bool>,
    pub refusal_budget_ms: i32,
    pub startup_no_refresh_ms: i32,
    pub startup_ad_wait_ms: i32,
    pub track_kind: i32,
}

#[derive(Clone, Copy)]
pub(crate) struct SendPtr(pub(crate) *mut c_void);

impl SendPtr {
    #[inline]
    pub(crate) const fn as_ptr(self) -> *mut c_void {
        self.0
    }
}

// SAFETY: C++ caller guarantees hook context (`Player`/`Track` or stack-scoped struct)
// outlives the reader's active calls and is safe to invoke from the reader's thread.
unsafe impl Send for SendPtr {}
// SAFETY: Same as `Send`; callbacks are invoked sequentially from the reader's read thread.
unsafe impl Sync for SendPtr {}

#[inline]
unsafe fn bytes_from_raw<'a>(ptr: *const c_char, len: usize) -> Option<&'a [u8]> {
    if len == 0 {
        return Some(&[]);
    }
    if ptr.is_null() {
        return None;
    }
    // SAFETY: Caller guarantees `ptr` is valid for `len` bytes for the duration of the FFI call.
    Some(unsafe { slice::from_raw_parts(ptr.cast::<u8>(), len) })
}

#[inline]
pub(crate) unsafe fn str_from_raw(ptr: *const c_char, len: usize) -> String {
    // SAFETY: Caller guarantees `ptr` is valid for `len` bytes.
    let bytes = unsafe { bytes_from_raw(ptr, len) }.unwrap_or(&[]);
    String::from_utf8_lossy(bytes).into_owned()
}

unsafe fn headers_from_raw(headers: *const FfiHeader, count: usize) -> Vec<(String, String)> {
    if count == 0 || headers.is_null() {
        return Vec::new();
    }
    // SAFETY: Caller guarantees `headers` points to `count` valid `FfiHeader` structs.
    let slice = unsafe { slice::from_raw_parts(headers, count) };
    let mut out = Vec::with_capacity(count);
    for h in slice {
        // SAFETY: Each header's name/value pointers are valid for their lengths.
        let k = unsafe { str_from_raw(h.name, h.name_len) };
        // SAFETY: Each header's name/value pointers are valid for their lengths.
        let v = unsafe { str_from_raw(h.value, h.value_len) };
        if !k.is_empty() {
            out.push((k, v));
        }
    }
    out
}

unsafe extern "C" fn refresh_sink(
    sink_ctx: *mut c_void,
    url: *const c_char,
    url_len: usize,
    headers: *const FfiHeader,
    header_count: usize,
) {
    if sink_ctx.is_null() {
        return;
    }
    // SAFETY: `sink_ctx` points to a stack-allocated `RefreshedUrl` in the Rust caller.
    let out = unsafe { &mut *sink_ctx.cast::<RefreshedUrl>() };
    // SAFETY: C++ caller guarantees `url` and `headers` are valid for the callback duration.
    out.url = unsafe { str_from_raw(url, url_len) };
    // SAFETY: C++ caller guarantees `headers` is valid for `header_count` entries.
    out.headers = unsafe { headers_from_raw(headers, header_count) };
}

fn hooks_from_ffi(raw: &FfiStreamHooks) -> StreamHooks {
    let ctx = SendPtr(raw.ctx);
    StreamHooks {
        aborted: raw.aborted.map(|cb| {
            Box::new(move || {
                // SAFETY: Caller guarantees callback and context are valid while hooks are set.
                unsafe { cb(ctx.as_ptr()) }
            }) as Box<dyn Fn() -> bool + Send + Sync>
        }),
        refresh_url: raw.refresh_url.map(|cb| {
            Box::new(move || {
                let mut res = RefreshedUrl::default();
                let sink_ctx = (&raw mut res).cast::<c_void>();
                // SAFETY: `sink_ctx` points to `res` for the duration of the synchronous callback.
                unsafe { cb(ctx.as_ptr(), refresh_sink, sink_ctx) };
                res
            }) as Box<dyn Fn() -> RefreshedUrl + Send + Sync>
        }),
        on_recovering: raw.on_recovering.map(|cb| {
            Box::new(move |on| {
                // SAFETY: Caller guarantees callback and context are valid while hooks are set.
                unsafe { cb(ctx.as_ptr(), on) };
            }) as Box<dyn Fn(bool) + Send + Sync>
        }),
        fast_fail_refusal: raw.fast_fail_refusal.map(|cb| {
            Box::new(move || {
                // SAFETY: Caller guarantees callback and context are valid while hooks are set.
                unsafe { cb(ctx.as_ptr()) }
            }) as Box<dyn Fn() -> bool + Send + Sync>
        }),
        refusal_budget_ms: raw.refusal_budget_ms,
        startup_no_refresh_ms: raw.startup_no_refresh_ms,
        startup_ad_wait_ms: raw.startup_ad_wait_ms,
        track_kind: raw.track_kind,
    }
}

// -----------------------------------------------------------------------------
// Init, warmup, TLS info, SHA-256
// -----------------------------------------------------------------------------

/// # Safety
/// `cacert_pem` must be valid for `cacert_len` bytes (or null if `cacert_len == 0`).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_net_init(
    cacert_pem: *const c_char,
    cacert_len: usize,
    logger: Option<LogCallback>,
    prof_us: Option<ProfUsCallback>,
    prof_count: Option<ProfCountCallback>,
) {
    // SAFETY: Caller guarantees `cacert_pem` is valid for `cacert_len` bytes.
    if let Some(pem) = unsafe { bytes_from_raw(cacert_pem, cacert_len) }
        && !pem.is_empty()
    {
        tls::set_ca_pem(pem);
    }
    if let Some(cb) = logger {
        net_core::set_logger(cb);
    }
    if let (Some(u), Some(c)) = (prof_us, prof_count) {
        net_core::set_profiler(u, c);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn omega_rust_net_warmup() {
    fetch::warmup();
}

/// # Safety
/// `url` must point to `url_len` valid UTF-8 bytes when non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_net_prewarm_url(url: *const c_char, url_len: usize) {
    if url.is_null() || url_len == 0 {
        return;
    }
    // SAFETY: Caller guarantees `url` points to `url_len` readable bytes.
    let u = unsafe { str_from_raw(url, url_len) };
    net_core::prewarm_url(&u);
}

/// # Safety
/// `dst` must be writable for `dst_cap` bytes if non-null and `dst_cap > 0`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_net_tls_info(dst: *mut c_char, dst_cap: usize) -> usize {
    let info = tls::tls_info();
    let bytes = info.as_bytes();
    if !dst.is_null() && dst_cap > 0 {
        let copy_len = bytes.len().min(dst_cap - 1);
        // SAFETY: `dst` is writable for `dst_cap` bytes and `copy_len < dst_cap`.
        unsafe {
            core::ptr::copy_nonoverlapping(bytes.as_ptr(), dst.cast::<u8>(), copy_len);
            *dst.add(copy_len) = 0;
        }
        return copy_len;
    }
    bytes.len()
}

/// # Safety
/// `data` must be valid for `len` bytes (or `len == 0`), and `out32` must be writable for 32 bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_sha256(data: *const u8, len: usize, out32: *mut u8) {
    if out32.is_null() {
        return;
    }
    let slice = if len == 0 || data.is_null() {
        &[][..]
    } else {
        // SAFETY: Caller guarantees `data` is valid for `len` bytes.
        unsafe { slice::from_raw_parts(data, len) }
    };
    let digest = tls::sha256(slice);
    // SAFETY: Caller guarantees `out32` is writable for 32 bytes.
    unsafe {
        core::ptr::copy_nonoverlapping(digest.as_ptr(), out32, 32);
    }
}

// -----------------------------------------------------------------------------
// RFC 9112 parsing & URL parsing
// -----------------------------------------------------------------------------

/// # Safety
/// `value` must be valid for `value_len` bytes (or `value_len == 0`), and `token` valid for
/// `token_len` bytes (or `token_len == 0`).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_http_header_has_token_ci(
    value: *const c_char,
    value_len: usize,
    token: *const c_char,
    token_len: usize,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let v = unsafe { bytes_from_raw(value, value_len) };
    let Some(v) = v else {
        return false;
    };
    // SAFETY: Guaranteed by caller contract.
    let t = unsafe { bytes_from_raw(token, token_len) };
    let Some(t) = t else {
        return false;
    };
    http_parse::header_has_token_ci(v, t)
}

/// # Safety
/// `s` must be valid for `len` bytes (or `len == 0`), and `out` must be a valid non-null pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_http_parse_nonneg_i64(
    s: *const c_char,
    len: usize,
    out: *mut i64,
) -> bool {
    if out.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let bytes = unsafe { bytes_from_raw(s, len) };
    let Some(bytes) = bytes else {
        return false;
    };
    let Some(val) = http_parse::parse_nonneg_i64(bytes) else {
        return false;
    };
    // SAFETY: `out` was verified non-null and is caller-owned writable storage.
    unsafe {
        *out = val;
    }
    true
}

/// # Safety
/// `s` must be valid for `len` bytes (or `len == 0`), and `out` must be a valid non-null pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_http_parse_chunk_size_line(
    s: *const c_char,
    len: usize,
    out: *mut i64,
) -> bool {
    if out.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let bytes = unsafe { bytes_from_raw(s, len) };
    let Some(bytes) = bytes else {
        return false;
    };
    let Some(val) = http_parse::parse_chunk_size_line(bytes) else {
        return false;
    };
    // SAFETY: `out` was verified non-null and is caller-owned writable storage.
    unsafe {
        *out = val;
    }
    true
}

/// # Safety
/// `url` must be valid for `url_len` bytes (or `url_len == 0`), and `out` must be a valid non-null
/// pointer to `UrlView`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_http_parse_url(
    url: *const c_char,
    url_len: usize,
    out: *mut UrlView,
) -> bool {
    if out.is_null() {
        return false;
    }
    // SAFETY: Guaranteed by caller contract.
    let bytes = unsafe { bytes_from_raw(url, url_len) };
    let Some(bytes) = bytes else {
        return false;
    };
    let Some(parsed) = http_parse::parse_url(bytes) else {
        return false;
    };
    // SAFETY: `out` was verified non-null and is caller-owned writable storage.
    unsafe {
        *out = parsed;
    }
    true
}

// -----------------------------------------------------------------------------
// Cancel handles
// -----------------------------------------------------------------------------

#[unsafe(no_mangle)]
pub extern "C" fn omega_rust_cancel_new() -> *mut CancelHandle {
    Box::into_raw(Box::new(CancelHandle::new()))
}

/// # Safety
/// `cancel` must be null or a valid pointer returned by `omega_rust_cancel_new` /
/// `omega_rust_range_cancel` / `omega_rust_live_cancel`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cancel_abort(cancel: *const CancelHandle) {
    if !cancel.is_null() {
        // SAFETY: Caller guarantees `cancel` is valid and live.
        unsafe { (*cancel).abort() };
    }
}

/// # Safety
/// `cancel` must be null or a valid pointer returned by `omega_rust_cancel_new` /
/// `omega_rust_range_cancel` / `omega_rust_live_cancel`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cancel_is_aborted(cancel: *const CancelHandle) -> bool {
    if cancel.is_null() {
        return false;
    }
    // SAFETY: Caller guarantees `cancel` is valid and live.
    unsafe { (*cancel).is_aborted() }
}

/// # Safety
/// `cancel` must be null or an owned pointer returned by `omega_rust_cancel_new` /
/// `omega_rust_range_cancel` / `omega_rust_live_cancel`, freed at most once.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cancel_free(cancel: *mut CancelHandle) {
    if !cancel.is_null() {
        // SAFETY: Caller transfers ownership back to Rust for deallocation.
        drop(unsafe { Box::from_raw(cancel) });
    }
}

// -----------------------------------------------------------------------------
// One-shot fetch
// -----------------------------------------------------------------------------

/// # Safety
/// All pointer/length pairs must be valid for the call duration; `cancel` may be null.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_http_fetch(
    method: *const c_char,
    method_len: usize,
    url: *const c_char,
    url_len: usize,
    headers: *const FfiHeader,
    header_count: usize,
    body: *const u8,
    body_len: usize,
    max_body: usize,
    cancel: *const CancelHandle,
) -> *mut FetchResponse {
    // SAFETY: Guaranteed by caller contract.
    let m = unsafe { str_from_raw(method, method_len) };
    // SAFETY: Guaranteed by caller contract.
    let u = unsafe { str_from_raw(url, url_len) };
    // SAFETY: Guaranteed by caller contract.
    let hdrs = unsafe { headers_from_raw(headers, header_count) };
    let body_slice = if body_len == 0 || body.is_null() {
        &[][..]
    } else {
        // SAFETY: Caller guarantees `body` is valid for `body_len` bytes.
        unsafe { slice::from_raw_parts(body, body_len) }
    };
    let cancel_ref = if cancel.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees `cancel` is live for the duration of the fetch.
        Some(unsafe { &*cancel })
    };
    let resp = fetch::fetch_blocking(&m, &u, &hdrs, body_slice, max_body, cancel_ref);
    Box::into_raw(Box::new(resp))
}

/// # Safety
/// `res` must be null or a valid pointer returned by `omega_rust_http_fetch`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_fetch_status(res: *const FetchResponse) -> i32 {
    if res.is_null() {
        return 0;
    }
    // SAFETY: Valid pointer from `omega_rust_http_fetch`.
    unsafe { (*res).status }
}

/// # Safety
/// `res` must be null or valid; `out_len` must be valid if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_fetch_body(
    res: *const FetchResponse,
    out_len: *mut usize,
) -> *const u8 {
    if res.is_null() {
        if !out_len.is_null() {
            // SAFETY: Non-null caller storage.
            unsafe { *out_len = 0 };
        }
        return core::ptr::null();
    }
    // SAFETY: Valid pointer from `omega_rust_http_fetch`.
    let body = unsafe { &(*res).body };
    if !out_len.is_null() {
        // SAFETY: Non-null caller storage.
        unsafe { *out_len = body.len() };
    }
    body.as_ptr()
}

/// # Safety
/// `res` must be null or valid; `out_len` must be valid if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_fetch_error(
    res: *const FetchResponse,
    out_len: *mut usize,
) -> *const c_char {
    if res.is_null() {
        if !out_len.is_null() {
            // SAFETY: Non-null caller storage.
            unsafe { *out_len = 0 };
        }
        return core::ptr::null();
    }
    // SAFETY: Valid pointer from `omega_rust_http_fetch`.
    let err = unsafe { &(*res).error };
    if !out_len.is_null() {
        // SAFETY: Non-null caller storage.
        unsafe { *out_len = err.len() };
    }
    err.as_ptr().cast::<c_char>()
}

/// # Safety
/// `res` must be null or an owned pointer returned by `omega_rust_http_fetch`, freed once.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_fetch_result_free(res: *mut FetchResponse) {
    if !res.is_null() {
        // SAFETY: Caller transfers ownership back to Rust.
        drop(unsafe { Box::from_raw(res) });
    }
}

// -----------------------------------------------------------------------------
// RangeReader FFI
// -----------------------------------------------------------------------------

/// # Safety
/// `url` and `headers` must be valid for their given lengths.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_range_new(
    url: *const c_char,
    url_len: usize,
    headers: *const FfiHeader,
    header_count: usize,
    chunk_size: u64,
    start: u64,
    large_rcvbuf: bool,
    first_chunk_size: u64,
) -> *mut RangeReader {
    // SAFETY: Guaranteed by caller contract.
    let u = unsafe { str_from_raw(url, url_len) };
    // SAFETY: Guaranteed by caller contract.
    let hdrs = unsafe { headers_from_raw(headers, header_count) };
    Box::into_raw(Box::new(RangeReader::new(
        u,
        hdrs,
        chunk_size,
        start,
        large_rcvbuf,
        first_chunk_size,
    )))
}

/// # Safety
/// `reader` must be a valid pointer returned by `omega_rust_range_new`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_cancel(reader: *const RangeReader) -> *mut CancelHandle {
    if reader.is_null() {
        return core::ptr::null_mut();
    }
    // SAFETY: Valid reader pointer.
    Box::into_raw(Box::new(unsafe { (*reader).abort_handle() }))
}

/// # Safety
/// `reader` and `hooks` must be valid pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_set_hooks(
    reader: *mut RangeReader,
    hooks: *const FfiStreamHooks,
) {
    if reader.is_null() || hooks.is_null() {
        return;
    }
    // SAFETY: Exclusive reader access on owning thread, valid hooks struct.
    unsafe { (*reader).set_hooks(hooks_from_ffi(&*hooks)) };
}

/// # Safety
/// `reader` must be valid and `dst` writable for `n` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_read(
    reader: *mut RangeReader,
    dst: *mut u8,
    n: usize,
) -> usize {
    if reader.is_null() || dst.is_null() || n == 0 {
        return 0;
    }
    // SAFETY: `dst` is writable for `n` bytes.
    let buf = unsafe { slice::from_raw_parts_mut(dst, n) };
    // SAFETY: Exclusive reader access on owning thread.
    unsafe { (*reader).read(buf) }
}

/// # Safety
/// `reader` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_seek_to(reader: *mut RangeReader, offset: u64) {
    if !reader.is_null() {
        // SAFETY: Exclusive reader access on owning thread.
        unsafe { (*reader).seek_to(offset) };
    }
}

/// # Safety
/// `reader` must be valid; `url` must point to `url_len` valid UTF-8 bytes when non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_set_base_url(
    reader: *mut RangeReader,
    url: *const c_char,
    url_len: usize,
) {
    if reader.is_null() || url.is_null() || url_len == 0 {
        return;
    }
    // SAFETY: Caller guarantees `url` points to `url_len` readable bytes.
    let u = unsafe { str_from_raw(url, url_len) };
    // SAFETY: Exclusive reader access on owning thread.
    unsafe { (*reader).set_base_url(u) };
}

/// # Safety
/// `reader` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_position(reader: *const RangeReader) -> u64 {
    if reader.is_null() {
        return 0;
    }
    // SAFETY: Valid reader pointer.
    unsafe { (*reader).position() }
}

/// # Safety
/// `reader` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_total_size(reader: *const RangeReader) -> i64 {
    if reader.is_null() {
        return -1;
    }
    // SAFETY: Valid reader pointer.
    unsafe { (*reader).total_size() }
}

/// # Safety
/// `reader` must be valid; `out_len` must be valid if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_url(
    reader: *const RangeReader,
    out_len: *mut usize,
) -> *const c_char {
    if reader.is_null() {
        if !out_len.is_null() {
            // SAFETY: Non-null caller storage.
            unsafe { *out_len = 0 };
        }
        return core::ptr::null();
    }
    // SAFETY: Valid reader pointer.
    let s = unsafe { (*reader).url() };
    if !out_len.is_null() {
        // SAFETY: Non-null caller storage.
        unsafe { *out_len = s.len() };
    }
    s.as_ptr().cast::<c_char>()
}

/// # Safety
/// `reader` must be valid; `out_len` must be valid if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_error(
    reader: *const RangeReader,
    out_len: *mut usize,
) -> *const c_char {
    if reader.is_null() {
        if !out_len.is_null() {
            // SAFETY: Non-null caller storage.
            unsafe { *out_len = 0 };
        }
        return core::ptr::null();
    }
    // SAFETY: Valid reader pointer.
    let s = unsafe { (*reader).error() };
    if !out_len.is_null() {
        // SAFETY: Non-null caller storage.
        unsafe { *out_len = s.len() };
    }
    s.as_ptr().cast::<c_char>()
}

/// # Safety
/// `reader` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_refused(reader: *const RangeReader) -> bool {
    if reader.is_null() {
        return false;
    }
    // SAFETY: Valid reader pointer.
    unsafe { (*reader).refused() }
}

/// # Safety
/// `reader` must be null or an owned pointer returned by `omega_rust_range_new`, freed once.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_range_free(reader: *mut RangeReader) {
    if !reader.is_null() {
        // SAFETY: Caller transfers ownership back to Rust.
        drop(unsafe { Box::from_raw(reader) });
    }
}

// -----------------------------------------------------------------------------
// LiveReader FFI
// -----------------------------------------------------------------------------

/// # Safety
/// `url`, `headers`, `cancel` (if non-null), and `err_buf` (if non-null) must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_head_sequence(
    url: *const c_char,
    url_len: usize,
    headers: *const FfiHeader,
    header_count: usize,
    cancel: *const CancelHandle,
    err_buf: *mut c_char,
    err_cap: usize,
) -> i64 {
    // SAFETY: Guaranteed by caller contract.
    let u = unsafe { str_from_raw(url, url_len) };
    // SAFETY: Guaranteed by caller contract.
    let hdrs = unsafe { headers_from_raw(headers, header_count) };
    let cancel_ref = if cancel.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees `cancel` is live for this call.
        Some(unsafe { &*cancel })
    };
    match LiveReader::head_sequence(&u, &hdrs, cancel_ref) {
        Ok(seq) => seq,
        Err(e) => {
            if !err_buf.is_null() && err_cap > 0 {
                let bytes = e.as_bytes();
                let copy_len = bytes.len().min(err_cap - 1);
                // SAFETY: `err_buf` is writable for `err_cap` bytes.
                unsafe {
                    core::ptr::copy_nonoverlapping(bytes.as_ptr(), err_buf.cast::<u8>(), copy_len);
                    *err_buf.add(copy_len) = 0;
                }
            }
            -1
        }
    }
}

/// # Safety
/// `url` and `headers` must be valid for their given lengths.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_new(
    url: *const c_char,
    url_len: usize,
    headers: *const FfiHeader,
    header_count: usize,
    first_sequence: i64,
) -> *mut LiveReader {
    // SAFETY: Guaranteed by caller contract.
    let u = unsafe { str_from_raw(url, url_len) };
    // SAFETY: Guaranteed by caller contract.
    let hdrs = unsafe { headers_from_raw(headers, header_count) };
    Box::into_raw(Box::new(LiveReader::new(u, hdrs, first_sequence)))
}

/// # Safety
/// `reader` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_cancel(reader: *const LiveReader) -> *mut CancelHandle {
    if reader.is_null() {
        return core::ptr::null_mut();
    }
    // SAFETY: Valid reader pointer.
    Box::into_raw(Box::new(unsafe { (*reader).abort_handle() }))
}

/// # Safety
/// `reader` and `hooks` must be valid pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_set_hooks(
    reader: *mut LiveReader,
    hooks: *const FfiStreamHooks,
) {
    if reader.is_null() || hooks.is_null() {
        return;
    }
    // SAFETY: Exclusive reader access on owning thread.
    unsafe { (*reader).set_hooks(hooks_from_ffi(&*hooks)) };
}

/// # Safety
/// `reader` must be valid and `dst` writable for `n` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_read(
    reader: *mut LiveReader,
    dst: *mut u8,
    n: usize,
) -> usize {
    if reader.is_null() || dst.is_null() || n == 0 {
        return 0;
    }
    // SAFETY: `dst` is writable for `n` bytes.
    let buf = unsafe { slice::from_raw_parts_mut(dst, n) };
    // SAFETY: Exclusive reader access on owning thread.
    unsafe { (*reader).read(buf) }
}

/// # Safety
/// `reader` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_position(reader: *const LiveReader) -> u64 {
    if reader.is_null() {
        return 0;
    }
    // SAFETY: Valid reader pointer.
    unsafe { (*reader).position() }
}

/// # Safety
/// `reader` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_sequence(reader: *const LiveReader) -> i64 {
    if reader.is_null() {
        return 0;
    }
    // SAFETY: Valid reader pointer.
    unsafe { (*reader).sequence() }
}

/// # Safety
/// `reader` must be valid; `out_len` must be valid if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_url(
    reader: *const LiveReader,
    out_len: *mut usize,
) -> *const c_char {
    if reader.is_null() {
        if !out_len.is_null() {
            // SAFETY: Non-null caller storage.
            unsafe { *out_len = 0 };
        }
        return core::ptr::null();
    }
    // SAFETY: Valid reader pointer.
    let s = unsafe { (*reader).url() };
    if !out_len.is_null() {
        // SAFETY: Non-null caller storage.
        unsafe { *out_len = s.len() };
    }
    s.as_ptr().cast::<c_char>()
}

/// # Safety
/// `reader` must be valid; `out_len` must be valid if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_error(
    reader: *const LiveReader,
    out_len: *mut usize,
) -> *const c_char {
    if reader.is_null() {
        if !out_len.is_null() {
            // SAFETY: Non-null caller storage.
            unsafe { *out_len = 0 };
        }
        return core::ptr::null();
    }
    // SAFETY: Valid reader pointer.
    let s = unsafe { (*reader).error() };
    if !out_len.is_null() {
        // SAFETY: Non-null caller storage.
        unsafe { *out_len = s.len() };
    }
    s.as_ptr().cast::<c_char>()
}

/// # Safety
/// `reader` must be null or an owned pointer returned by `omega_rust_live_new`, freed once.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_free(reader: *mut LiveReader) {
    if !reader.is_null() {
        // SAFETY: Caller transfers ownership back to Rust.
        drop(unsafe { Box::from_raw(reader) });
    }
}

// -----------------------------------------------------------------------------
// Phase 3 FFI: remote_config, sponsorblock, auth, watch
// -----------------------------------------------------------------------------

pub type StrSinkFn = unsafe extern "C" fn(*mut c_void, *const c_char, usize);

#[inline]
pub(crate) unsafe fn emit_str(sink: Option<StrSinkFn>, ctx: *mut c_void, s: &str) {
    if let Some(cb) = sink {
        // SAFETY: Caller guarantees `cb` and `ctx` are valid for the duration of the FFI call.
        unsafe { cb(ctx, s.as_ptr().cast::<c_char>(), s.len()) };
    }
}

#[repr(C)]
#[allow(clippy::struct_excessive_bools)]
pub struct FfiClientConfig {
    pub id: *const c_char,
    pub id_len: usize,
    pub client_name: *const c_char,
    pub client_name_len: usize,
    pub client_version: *const c_char,
    pub client_version_len: usize,
    pub client_name_id: i32,
    pub user_agent: *const c_char,
    pub user_agent_len: usize,
    pub context_json: *const c_char,
    pub context_json_len: usize,
    pub auth: *const c_char,
    pub auth_len: usize,
    pub enabled: bool,
    pub decipher: bool,
    pub sts_v8: bool,
}

pub type ClientSinkFn = unsafe extern "C" fn(*mut c_void, *const FfiClientConfig);

unsafe fn emit_client(sink: Option<ClientSinkFn>, ctx: *mut c_void, c: &ClientConfig) {
    if let Some(cb) = sink {
        let ffi = FfiClientConfig {
            id: c.id.as_ptr().cast::<c_char>(),
            id_len: c.id.len(),
            client_name: c.client_name.as_ptr().cast::<c_char>(),
            client_name_len: c.client_name.len(),
            client_version: c.client_version.as_ptr().cast::<c_char>(),
            client_version_len: c.client_version.len(),
            client_name_id: c.client_name_id,
            user_agent: c.user_agent.as_ptr().cast::<c_char>(),
            user_agent_len: c.user_agent.len(),
            context_json: c.context_json.as_ptr().cast::<c_char>(),
            context_json_len: c.context_json.len(),
            auth: c.auth.as_ptr().cast::<c_char>(),
            auth_len: c.auth.len(),
            enabled: c.enabled,
            decipher: c.decipher,
            sts_v8: c.sts_v8,
        };
        // SAFETY: `ffi` borrows strings in `c` which stay live during the synchronous callback.
        unsafe { cb(ctx, &raw const ffi) };
    }
}

/// # Safety
/// `default_json` must be valid for `len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cfg_init(default_json: *const c_char, len: usize) {
    // SAFETY: Guaranteed by caller contract.
    let raw = unsafe { str_from_raw(default_json, len) };
    remote_config::init(&raw);
}

/// # Safety
/// `err_sink` and `err_ctx` must be valid if `err_sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cfg_refresh(
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    match remote_config::refresh() {
        Ok(()) => true,
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
            false
        }
    }
}

/// # Safety
/// `path` must point to `path_len` valid NUL-terminated C strings; `fallback` valid for `fallback_len`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cfg_str(
    path: *const *const c_char,
    path_len: usize,
    fallback: *const c_char,
    fallback_len: usize,
    out_sink: Option<StrSinkFn>,
    out_ctx: *mut c_void,
) {
    // SAFETY: Caller guarantees `fallback` is valid for `fallback_len` bytes.
    let fb = unsafe { str_from_raw(fallback, fallback_len) };
    let mut keys = Vec::new();
    if !path.is_null() && path_len > 0 {
        // SAFETY: Caller guarantees `path` has `path_len` entries.
        let ptrs = unsafe { slice::from_raw_parts(path, path_len) };
        keys.reserve(ptrs.len());
        for &p in ptrs {
            if p.is_null() {
                // SAFETY: Guaranteed by caller contract.
                unsafe { emit_str(out_sink, out_ctx, &fb) };
                return;
            }
            // SAFETY: Each entry is a NUL-terminated C string.
            let s = unsafe { CStr::from_ptr(p) }.to_str().unwrap_or("");
            keys.push(s);
        }
    }
    let val = remote_config::str_path(&keys, &fb);
    // SAFETY: Guaranteed by caller contract.
    unsafe { emit_str(out_sink, out_ctx, &val) };
}

/// # Safety
/// `role` must be valid for `role_len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cfg_client(
    role: *const c_char,
    role_len: usize,
    sink: Option<ClientSinkFn>,
    ctx: *mut c_void,
) {
    // SAFETY: Guaranteed by caller contract.
    let r = unsafe { str_from_raw(role, role_len) };
    let cfg = remote_config::client(&r);
    // SAFETY: Guaranteed by caller contract.
    unsafe { emit_client(sink, ctx, &cfg) };
}

/// # Safety
/// `sink` and `ctx` must be valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cfg_player_clients(
    include_disabled: bool,
    sink: Option<ClientSinkFn>,
    ctx: *mut c_void,
) {
    for cfg in &remote_config::player_clients(include_disabled) {
        // SAFETY: Guaranteed by caller contract.
        unsafe { emit_client(sink, ctx, cfg) };
    }
}

/// # Safety
/// `lang` and `region` must be valid for their given lengths.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cfg_set_locale(
    lang: *const c_char,
    lang_len: usize,
    region: *const c_char,
    region_len: usize,
) {
    // SAFETY: Guaranteed by caller contract.
    let l = unsafe { str_from_raw(lang, lang_len) };
    // SAFETY: Guaranteed by caller contract.
    let r = unsafe { str_from_raw(region, region_len) };
    remote_config::set_locale(&l, &r);
}

/// # Safety
/// `sink` and `ctx` must be valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cfg_language(sink: Option<StrSinkFn>, ctx: *mut c_void) {
    let val = remote_config::language();
    // SAFETY: Guaranteed by caller contract.
    unsafe { emit_str(sink, ctx, &val) };
}

/// # Safety
/// `sink` and `ctx` must be valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_cfg_region(sink: Option<StrSinkFn>, ctx: *mut c_void) {
    let val = remote_config::region();
    // SAFETY: Guaranteed by caller contract.
    unsafe { emit_str(sink, ctx, &val) };
}

pub type SkipSegmentSinkFn = unsafe extern "C" fn(*mut c_void, *const c_char, usize, f64, f64);

/// # Safety
/// `video_id` must be valid for `video_id_len` bytes; `cancel` may be null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_sponsorblock_fetch(
    video_id: *const c_char,
    video_id_len: usize,
    cancel: *const CancelHandle,
    seg_sink: Option<SkipSegmentSinkFn>,
    seg_ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    let cancel_ref = if cancel.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees `cancel` is live for this call.
        Some(unsafe { &*cancel })
    };
    match sponsorblock::fetch_segments(&vid, cancel_ref) {
        Ok(segs) => {
            if let Some(cb) = seg_sink {
                for s in segs {
                    // SAFETY: Guaranteed by caller contract.
                    unsafe {
                        cb(
                            seg_ctx,
                            s.category.as_ptr().cast::<c_char>(),
                            s.category.len(),
                            s.start_s,
                            s.end_s,
                        );
                    }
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

#[repr(C)]
pub struct FfiDeviceCode {
    pub device_code: *const c_char,
    pub device_code_len: usize,
    pub user_code: *const c_char,
    pub user_code_len: usize,
    pub verification_url: *const c_char,
    pub verification_url_len: usize,
    pub interval_s: i32,
    pub expires_in_s: i32,
}

pub type DeviceCodeSinkFn = unsafe extern "C" fn(*mut c_void, *const FfiDeviceCode);

#[repr(C)]
pub struct FfiAccount {
    pub id: *const c_char,
    pub id_len: usize,
    pub refresh_token: *const c_char,
    pub refresh_token_len: usize,
    pub client_id: *const c_char,
    pub client_id_len: usize,
    pub client_secret: *const c_char,
    pub client_secret_len: usize,
    pub name: *const c_char,
    pub name_len: usize,
    pub handle: *const c_char,
    pub handle_len: usize,
    pub photo: *const c_char,
    pub photo_len: usize,
    pub access_token: *const c_char,
    pub access_token_len: usize,
    pub access_expires_epoch: i64,
}

pub type AccountSinkFn = unsafe extern "C" fn(*mut c_void, *const FfiAccount);

unsafe fn emit_device_code(sink: Option<DeviceCodeSinkFn>, ctx: *mut c_void, c: &DeviceCode) {
    if let Some(cb) = sink {
        let ffi = FfiDeviceCode {
            device_code: c.device_code.as_ptr().cast::<c_char>(),
            device_code_len: c.device_code.len(),
            user_code: c.user_code.as_ptr().cast::<c_char>(),
            user_code_len: c.user_code.len(),
            verification_url: c.verification_url.as_ptr().cast::<c_char>(),
            verification_url_len: c.verification_url.len(),
            interval_s: c.interval_s,
            expires_in_s: c.expires_in_s,
        };
        // SAFETY: `ffi` borrows strings in `c` during the synchronous callback.
        unsafe { cb(ctx, &raw const ffi) };
    }
}

unsafe fn emit_account(sink: Option<AccountSinkFn>, ctx: *mut c_void, a: &Account) {
    if let Some(cb) = sink {
        let ffi = FfiAccount {
            id: a.id.as_ptr().cast::<c_char>(),
            id_len: a.id.len(),
            refresh_token: a.refresh_token.as_ptr().cast::<c_char>(),
            refresh_token_len: a.refresh_token.len(),
            client_id: a.client_id.as_ptr().cast::<c_char>(),
            client_id_len: a.client_id.len(),
            client_secret: a.client_secret.as_ptr().cast::<c_char>(),
            client_secret_len: a.client_secret.len(),
            name: a.name.as_ptr().cast::<c_char>(),
            name_len: a.name.len(),
            handle: a.handle.as_ptr().cast::<c_char>(),
            handle_len: a.handle.len(),
            photo: a.photo.as_ptr().cast::<c_char>(),
            photo_len: a.photo.len(),
            access_token: a.access_token.as_ptr().cast::<c_char>(),
            access_token_len: a.access_token.len(),
            access_expires_epoch: a.access_expires_epoch,
        };
        // SAFETY: `ffi` borrows strings in `a` during the synchronous callback.
        unsafe { cb(ctx, &raw const ffi) };
    }
}

/// # Safety
/// `store_path` must be valid for `len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_auth_init(store_path: *const c_char, len: usize) {
    // SAFETY: Guaranteed by caller contract.
    let p = unsafe { str_from_raw(store_path, len) };
    auth::init(&p);
}

/// # Safety
/// `cancel` may be null; sinks/ctxs must be valid if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_auth_begin(
    cancel: *const CancelHandle,
    sink: Option<DeviceCodeSinkFn>,
    ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> bool {
    let cancel_ref = if cancel.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees `cancel` is live for this call.
        Some(unsafe { &*cancel })
    };
    match auth::begin(cancel_ref) {
        Ok(dc) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_device_code(sink, ctx, &dc) };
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
/// `device_code` must be valid for `device_code_len` bytes; `cancel` may be null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_auth_poll(
    device_code: *const c_char,
    device_code_len: usize,
    cancel: *const CancelHandle,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) -> i32 {
    // SAFETY: Guaranteed by caller contract.
    let dc = unsafe { str_from_raw(device_code, device_code_len) };
    let cancel_ref = if cancel.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees `cancel` is live for this call.
        Some(unsafe { &*cancel })
    };
    let (res, err) = auth::poll(&dc, cancel_ref);
    if !err.is_empty() {
        // SAFETY: Guaranteed by caller contract.
        unsafe { emit_str(err_sink, err_ctx, &err) };
    }
    res as i32
}

/// # Safety
/// `cancel` may be null; sinks/ctxs must be valid if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_auth_access_token(
    cancel: *const CancelHandle,
    tok_sink: Option<StrSinkFn>,
    tok_ctx: *mut c_void,
    err_sink: Option<StrSinkFn>,
    err_ctx: *mut c_void,
) {
    let cancel_ref = if cancel.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees `cancel` is live for this call.
        Some(unsafe { &*cancel })
    };
    match auth::access_token(cancel_ref) {
        Ok(tok) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(tok_sink, tok_ctx, &tok) };
        }
        Err(e) => {
            // SAFETY: Guaranteed by caller contract.
            unsafe { emit_str(err_sink, err_ctx, &e) };
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn omega_rust_auth_signed_in() -> bool {
    auth::signed_in()
}

#[unsafe(no_mangle)]
pub extern "C" fn omega_rust_auth_sign_out() {
    auth::sign_out();
}

/// # Safety
/// `sink` and `ctx` must be valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_auth_accounts(sink: Option<AccountSinkFn>, ctx: *mut c_void) {
    for acc in &auth::accounts() {
        // SAFETY: Guaranteed by caller contract.
        unsafe { emit_account(sink, ctx, acc) };
    }
}

/// # Safety
/// `sink` and `ctx` must be valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_auth_active_id(sink: Option<StrSinkFn>, ctx: *mut c_void) {
    let id = auth::active_id();
    // SAFETY: Guaranteed by caller contract.
    unsafe { emit_str(sink, ctx, &id) };
}

/// # Safety
/// `id` must be valid for `id_len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_auth_switch_to(id: *const c_char, id_len: usize) -> bool {
    // SAFETY: Guaranteed by caller contract.
    let s = unsafe { str_from_raw(id, id_len) };
    auth::switch_to(&s)
}

/// # Safety
/// All string pointers must be valid for their given lengths.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn omega_rust_auth_cache_profile(
    id: *const c_char,
    id_len: usize,
    name: *const c_char,
    name_len: usize,
    handle: *const c_char,
    handle_len: usize,
    photo: *const c_char,
    photo_len: usize,
) {
    // SAFETY: Guaranteed by caller contract.
    let id_s = unsafe { str_from_raw(id, id_len) };
    // SAFETY: Guaranteed by caller contract.
    let name_s = unsafe { str_from_raw(name, name_len) };
    // SAFETY: Guaranteed by caller contract.
    let handle_s = unsafe { str_from_raw(handle, handle_len) };
    // SAFETY: Guaranteed by caller contract.
    let photo_s = unsafe { str_from_raw(photo, photo_len) };
    auth::cache_profile(&id_s, &name_s, &handle_s, &photo_s);
}

/// # Safety
/// `verification_url` and `user_code` must be valid for their lengths.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_auth_prefilled_url(
    verification_url: *const c_char,
    verification_url_len: usize,
    user_code: *const c_char,
    user_code_len: usize,
    sink: Option<StrSinkFn>,
    ctx: *mut c_void,
) {
    // SAFETY: Guaranteed by caller contract.
    let v = unsafe { str_from_raw(verification_url, verification_url_len) };
    // SAFETY: Guaranteed by caller contract.
    let u = unsafe { str_from_raw(user_code, user_code_len) };
    let out = auth::prefilled_verification_url(&v, &u);
    // SAFETY: Guaranteed by caller contract.
    unsafe { emit_str(sink, ctx, &out) };
}

#[repr(C)]
pub struct FfiTrackingUrls {
    pub playback: *const c_char,
    pub playback_len: usize,
    pub watchtime: *const c_char,
    pub watchtime_len: usize,
    pub client_name: *const c_char,
    pub client_name_len: usize,
    pub client_version: *const c_char,
    pub client_version_len: usize,
    pub user_agent: *const c_char,
    pub user_agent_len: usize,
}

/// # Safety
/// `video_id`, `initial` (if non-null), and callbacks/`cb_ctx` must remain valid until
/// `omega_rust_watch_free` returns.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_watch_start(
    video_id: *const c_char,
    video_id_len: usize,
    length_ms: i64,
    initial: *const FfiTrackingUrls,
    cb_ctx: *mut c_void,
    position_cb: Option<unsafe extern "C" fn(*mut c_void) -> i64>,
    sts_cb: Option<unsafe extern "C" fn(*mut c_void) -> i32>,
) -> *mut WatchReporter {
    // SAFETY: Guaranteed by caller contract.
    let vid = unsafe { str_from_raw(video_id, video_id_len) };
    let init = if initial.is_null() {
        TrackingUrls::default()
    } else {
        // SAFETY: Caller guarantees `initial` and its string fields are valid for this call.
        let r = unsafe { &*initial };
        TrackingUrls {
            // SAFETY: Valid pointer/length pair.
            playback: unsafe { str_from_raw(r.playback, r.playback_len) },
            // SAFETY: Valid pointer/length pair.
            watchtime: unsafe { str_from_raw(r.watchtime, r.watchtime_len) },
            // SAFETY: Valid pointer/length pair.
            client_name: unsafe { str_from_raw(r.client_name, r.client_name_len) },
            // SAFETY: Valid pointer/length pair.
            client_version: unsafe { str_from_raw(r.client_version, r.client_version_len) },
            // SAFETY: Valid pointer/length pair.
            user_agent: unsafe { str_from_raw(r.user_agent, r.user_agent_len) },
        }
    };
    let ctx = SendPtr(cb_ctx);
    let pos_fn: Box<dyn Fn() -> i64 + Send + Sync> = if let Some(cb) = position_cb {
        Box::new(move || {
            // SAFETY: Caller guarantees `cb` and `cb_ctx` remain valid until `omega_rust_watch_free`.
            unsafe { cb(ctx.as_ptr()) }
        })
    } else {
        Box::new(|| -1)
    };
    let s_fn: Box<dyn Fn() -> i32 + Send + Sync> = if let Some(cb) = sts_cb {
        Box::new(move || {
            // SAFETY: Caller guarantees `cb` and `cb_ctx` remain valid until `omega_rust_watch_free`.
            unsafe { cb(ctx.as_ptr()) }
        })
    } else {
        Box::new(|| 0)
    };
    Box::into_raw(Box::new(WatchReporter::start(
        vid, length_ms, pos_fn, s_fn, init,
    )))
}

/// # Safety
/// `reporter` must be null or an owned pointer from `omega_rust_watch_start`, freed once.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_watch_free(reporter: *mut WatchReporter) {
    if !reporter.is_null() {
        // SAFETY: Caller transfers ownership back to Rust; Drop stops and joins the worker thread.
        drop(unsafe { Box::from_raw(reporter) });
    }
}

// -----------------------------------------------------------------------------
// Thumbnail HTTP/2 fetcher + LRU cache
// -----------------------------------------------------------------------------

unsafe fn copy_str_to_out(s: &str, out_buf: *mut c_char, out_cap: i32) -> i32 {
    if out_buf.is_null() || out_cap <= 1 {
        return 0;
    }
    let bytes = s.as_bytes();
    let max_len = usize::try_from(out_cap - 1).unwrap_or(0);
    if bytes.len() > max_len {
        return 0;
    }
    // SAFETY: Caller guarantees `out_buf` is writable for `out_cap` bytes; `bytes.len() < out_cap`.
    unsafe {
        core::ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf.cast::<u8>(), bytes.len());
        *out_buf.add(bytes.len()) = 0;
    }
    i32::try_from(bytes.len()).unwrap_or(0)
}

/// # Safety
/// `cache_dir` must be valid for `cache_dir_len` bytes when non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_thumb_init(cache_dir: *const c_char, cache_dir_len: usize) {
    // SAFETY: Caller guarantees `cache_dir` is valid for `cache_dir_len` bytes.
    let dir = unsafe { str_from_raw(cache_dir, cache_dir_len) };
    thumbs::init(&dir);
}

/// # Safety
/// `url` must be valid for `url_len` bytes; `out_buf` must be writable for `out_cap` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_thumb_try_cached(
    url: *const c_char,
    url_len: usize,
    out_buf: *mut c_char,
    out_cap: i32,
) -> i32 {
    // SAFETY: Caller guarantees `url` is valid for `url_len` bytes.
    let Some(raw) = (unsafe { bytes_from_raw(url, url_len) }) else {
        return 0;
    };
    let Ok(url_str) = core::str::from_utf8(raw) else {
        return 0;
    };
    match thumbs::try_cached(url_str) {
        // SAFETY: Caller guarantees `out_buf` is writable for `out_cap` bytes.
        Some(path) => unsafe { copy_str_to_out(&path, out_buf, out_cap) },
        None => 0,
    }
}

/// # Safety
/// `url` must be valid for `url_len` bytes; `cancel` may be null; `out_buf` writable for `out_cap`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_thumb_fetch(
    url: *const c_char,
    url_len: usize,
    cancel: *const CancelHandle,
    out_buf: *mut c_char,
    out_cap: i32,
) -> i32 {
    // SAFETY: Caller guarantees `url` is valid for `url_len` bytes.
    let Some(raw) = (unsafe { bytes_from_raw(url, url_len) }) else {
        return 0;
    };
    let Ok(url_str) = core::str::from_utf8(raw) else {
        return 0;
    };
    // SAFETY: `cancel` is null or a valid `CancelHandle` for the duration of the call.
    let cancel_ref = unsafe { cancel.as_ref() };
    match thumbs::fetch_blocking(url_str, cancel_ref) {
        // SAFETY: Caller guarantees `out_buf` is writable for `out_cap` bytes.
        Some(path) => unsafe { copy_str_to_out(&path, out_buf, out_cap) },
        None => 0,
    }
}

/// # Safety
/// `url` must be valid for `url_len` bytes when non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_thumb_prefetch(url: *const c_char, url_len: usize) {
    // SAFETY: Caller guarantees `url` is valid for `url_len` bytes.
    let Some(raw) = (unsafe { bytes_from_raw(url, url_len) }) else {
        return;
    };
    if let Ok(url_str) = core::str::from_utf8(raw) {
        thumbs::prefetch(url_str);
    }
}
