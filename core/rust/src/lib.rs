//! Native Rust core (`omega_rust`) — Path A (`net` + `yt`).

pub mod http_parse;

use core::ffi::c_char;
use core::slice;

use http_parse::UrlView;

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
