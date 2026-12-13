//! Native Rust core (`omega_rust`) — Path A (`net` + `yt`).

pub mod fetch;
pub mod http_parse;
pub mod net_core;
pub mod stream;
pub mod tls;

use core::ffi::{c_char, c_void};
use core::slice;

use fetch::FetchResponse;
use http_parse::UrlView;
use net_core::{CancelHandle, LogCallback, ProfCountCallback, ProfUsCallback};
use stream::{LiveReader, RangeReader, RefreshedUrl, StreamHooks};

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
}

#[derive(Clone, Copy)]
struct SendPtr(*mut c_void);

impl SendPtr {
    #[inline]
    const fn as_ptr(self) -> *mut c_void {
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
unsafe fn str_from_raw(ptr: *const c_char, len: usize) -> String {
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
/// `url`, `headers`, and `err_buf` (if non-null) must be valid for their lengths.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_live_head_sequence(
    url: *const c_char,
    url_len: usize,
    headers: *const FfiHeader,
    header_count: usize,
    err_buf: *mut c_char,
    err_cap: usize,
) -> i64 {
    // SAFETY: Guaranteed by caller contract.
    let u = unsafe { str_from_raw(url, url_len) };
    // SAFETY: Guaranteed by caller contract.
    let hdrs = unsafe { headers_from_raw(headers, header_count) };
    match LiveReader::head_sequence(&u, &hdrs) {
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
