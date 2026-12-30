use std::ffi::c_void;
use std::slice;

use crate::{SendPtr, StrSinkFn, emit_str};

use super::{ByteSource, Codec, Container, RustDemuxer, SampleSink, Segment, TrackInfo};

pub type ReadRawFn = unsafe extern "C" fn(*mut c_void, *mut u8, usize) -> usize;

struct FfiByteSource {
    ctx: SendPtr,
    read_fn: ReadRawFn,
}

impl ByteSource for FfiByteSource {
    fn read_raw(&mut self, dst: &mut [u8]) -> usize {
        if dst.is_empty() {
            return 0;
        }
        // SAFETY: Caller guarantees `ctx` and `read_fn` remain valid while the demuxer is alive.
        unsafe { (self.read_fn)(self.ctx.as_ptr(), dst.as_mut_ptr(), dst.len()) }.min(dst.len())
    }
}

#[repr(C)]
#[allow(clippy::struct_excessive_bools)]
pub struct FfiTrackInfo {
    pub container: i32,
    pub codec: i32,
    pub track_number: u64,
    pub timescale: u32,
    pub timecode_scale: u64,
    pub media_time: i64,
    pub codec_data: *const u8,
    pub codec_data_len: usize,
    pub width: u32,
    pub height: u32,
    pub channels: u32,
    pub sample_rate: u32,
    pub default_duration: u32,
    pub default_size: u32,
    pub default_flags: u32,
    pub fps_num: u32,
    pub fps_den: u32,
    pub has_color: bool,
    pub has_hdr: bool,
    pub color_primaries: u16,
    pub transfer_characteristics: u16,
    pub matrix_coefficients: u16,
    pub color_range: u8,
    pub bits_per_channel: u32,
    pub chroma_siting_horz: u8,
    pub chroma_siting_vert: u8,
    pub has_mdcv: bool,
    pub display_primaries_x: [u16; 3],
    pub display_primaries_y: [u16; 3],
    pub white_point_x: u16,
    pub white_point_y: u16,
    pub max_luminance: u32,
    pub min_luminance: u32,
    pub has_clli: bool,
    pub max_cll: u16,
    pub max_fall: u16,
}

#[repr(C)]
pub struct FfiSegment {
    pub offset: u64,
    pub start_ms: i64,
    pub start_dts: u64,
}

#[repr(C)]
pub struct FfiSampleSink {
    pub ctx: *mut c_void,
    pub has_batch_cb: Option<unsafe extern "C" fn(*mut c_void) -> bool>,
    pub alloc_sample: Option<unsafe extern "C" fn(*mut c_void, usize) -> *mut u8>,
    pub commit_sample: Option<unsafe extern "C" fn(*mut c_void, i64, i64, bool)>,
    pub set_duration: Option<unsafe extern "C" fn(*mut c_void, usize, i64)>,
    pub flush_batch: Option<unsafe extern "C" fn(*mut c_void, usize) -> bool>,
    pub rollback: Option<unsafe extern "C" fn(*mut c_void)>,
}

struct FfiSampleSinkBridge<'a>(&'a FfiSampleSink);

impl SampleSink for FfiSampleSinkBridge<'_> {
    fn has_batch_cb(&self) -> bool {
        self.0.has_batch_cb.is_some_and(|cb| {
            // SAFETY: Synchronous callback with caller-owned `ctx`.
            unsafe { cb(self.0.ctx) }
        })
    }

    fn emit_sample_with(
        &mut self,
        len: usize,
        pts_ms: i64,
        duration_ms: i64,
        key: bool,
        fill: &mut dyn FnMut(&mut [u8]) -> bool,
    ) -> bool {
        let Some(alloc_cb) = self.0.alloc_sample else {
            return false;
        };
        // SAFETY: Synchronous callback returning a writable buffer of at least `len` bytes when `len > 0`.
        let ptr = unsafe { alloc_cb(self.0.ctx, len) };
        if len > 0 {
            if ptr.is_null() {
                return false;
            }
            // SAFETY: `alloc_cb` returned a valid writable buffer of `len` bytes.
            let buf = unsafe { slice::from_raw_parts_mut(ptr, len) };
            if !fill(buf) {
                return false;
            }
        } else if !fill(&mut []) {
            return false;
        }
        if let Some(commit_cb) = self.0.commit_sample {
            // SAFETY: Synchronous callback committing the staged sample.
            unsafe { commit_cb(self.0.ctx, pts_ms, duration_ms, key) };
        }
        true
    }

    fn set_duration(&mut self, rel_idx: usize, duration_ms: i64) {
        if let Some(cb) = self.0.set_duration {
            // SAFETY: Synchronous callback.
            unsafe { cb(self.0.ctx, rel_idx, duration_ms) };
        }
    }

    fn flush_batch(&mut self, count: usize) -> bool {
        self.0.flush_batch.is_none_or(|cb| {
            // SAFETY: Synchronous callback.
            unsafe { cb(self.0.ctx, count) }
        })
    }

    fn rollback(&mut self) {
        if let Some(cb) = self.0.rollback {
            // SAFETY: Synchronous callback.
            unsafe { cb(self.0.ctx) };
        }
    }
}

fn to_ffi_track(t: &TrackInfo) -> FfiTrackInfo {
    FfiTrackInfo {
        container: t.container as i32,
        codec: t.codec as i32,
        track_number: t.track_number,
        timescale: t.timescale,
        timecode_scale: t.timecode_scale,
        media_time: t.media_time,
        codec_data: if t.codec_data.is_empty() {
            core::ptr::null()
        } else {
            t.codec_data.as_ptr()
        },
        codec_data_len: t.codec_data.len(),
        width: t.width,
        height: t.height,
        channels: t.channels,
        sample_rate: t.sample_rate,
        default_duration: t.default_duration,
        default_size: t.default_size,
        default_flags: t.default_flags,
        fps_num: t.fps_num,
        fps_den: t.fps_den,
        has_color: t.has_color,
        has_hdr: t.has_hdr,
        color_primaries: t.color_primaries,
        transfer_characteristics: t.transfer_characteristics,
        matrix_coefficients: t.matrix_coefficients,
        color_range: t.color_range,
        bits_per_channel: t.bits_per_channel,
        chroma_siting_horz: t.chroma_siting_horz,
        chroma_siting_vert: t.chroma_siting_vert,
        has_mdcv: t.has_mdcv,
        display_primaries_x: t.display_primaries_x,
        display_primaries_y: t.display_primaries_y,
        white_point_x: t.white_point_x,
        white_point_y: t.white_point_y,
        max_luminance: t.max_luminance,
        min_luminance: t.min_luminance,
        has_clli: t.has_clli,
        max_cll: t.max_cll,
        max_fall: t.max_fall,
    }
}

unsafe fn from_ffi_track(t: &FfiTrackInfo) -> TrackInfo {
    let codec_data = if !t.codec_data.is_null() && t.codec_data_len > 0 {
        // SAFETY: Caller guarantees `codec_data` is valid for `codec_data_len` bytes.
        unsafe { slice::from_raw_parts(t.codec_data, t.codec_data_len) }.to_vec()
    } else {
        Vec::new()
    };
    TrackInfo {
        container: Container::from_i32(t.container),
        codec: Codec::from_i32(t.codec),
        track_number: t.track_number,
        timescale: t.timescale,
        timecode_scale: t.timecode_scale,
        media_time: t.media_time,
        codec_data,
        width: t.width,
        height: t.height,
        channels: t.channels,
        sample_rate: t.sample_rate,
        default_duration: t.default_duration,
        default_size: t.default_size,
        default_flags: t.default_flags,
        fps_num: t.fps_num,
        fps_den: t.fps_den,
        has_color: t.has_color,
        has_hdr: t.has_hdr,
        color_primaries: t.color_primaries,
        transfer_characteristics: t.transfer_characteristics,
        matrix_coefficients: t.matrix_coefficients,
        color_range: t.color_range,
        bits_per_channel: t.bits_per_channel,
        chroma_siting_horz: t.chroma_siting_horz,
        chroma_siting_vert: t.chroma_siting_vert,
        has_mdcv: t.has_mdcv,
        display_primaries_x: t.display_primaries_x,
        display_primaries_y: t.display_primaries_y,
        white_point_x: t.white_point_x,
        white_point_y: t.white_point_y,
        max_luminance: t.max_luminance,
        min_luminance: t.min_luminance,
        has_clli: t.has_clli,
        max_cll: t.max_cll,
        max_fall: t.max_fall,
    }
}

/// # Safety
/// `read_fn` must be non-null and `read_ctx` must remain valid until `omega_rust_demuxer_free`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_demuxer_open(
    read_ctx: *mut c_void,
    read_fn: Option<ReadRawFn>,
) -> *mut RustDemuxer {
    let Some(rf) = read_fn else {
        return core::ptr::null_mut();
    };
    let src = Box::new(FfiByteSource {
        ctx: SendPtr(read_ctx),
        read_fn: rf,
    });
    Box::into_raw(Box::new(RustDemuxer::open_sniffed(src)))
}

/// # Safety
/// `read_fn`, `track`, and `segment` must be valid; `read_ctx` must outlive the demuxer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_demuxer_resume(
    read_ctx: *mut c_void,
    read_fn: Option<ReadRawFn>,
    track: *const FfiTrackInfo,
    segment: *const FfiSegment,
) -> *mut RustDemuxer {
    let (Some(rf), false, false) = (read_fn, track.is_null(), segment.is_null()) else {
        return core::ptr::null_mut();
    };
    let src = Box::new(FfiByteSource {
        ctx: SendPtr(read_ctx),
        read_fn: rf,
    });
    // SAFETY: Non-null caller-provided pointers.
    let tr = unsafe { from_ffi_track(&*track) };
    // SAFETY: Non-null caller-provided pointer.
    let seg_ffi = unsafe { &*segment };
    let seg = Segment {
        offset: seg_ffi.offset,
        start_ms: seg_ffi.start_ms,
        start_dts: seg_ffi.start_dts,
    };
    Box::into_raw(Box::new(RustDemuxer::resume(src, tr, seg)))
}

/// # Safety
/// `demuxer` must be valid for exclusive access.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_demuxer_read_header(demuxer: *mut RustDemuxer) -> bool {
    if demuxer.is_null() {
        return false;
    }
    // SAFETY: Exclusive access guaranteed by owning thread.
    unsafe { (*demuxer).read_header() }
}

/// # Safety
/// `demuxer` and `sink` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_demuxer_read_fragment(
    demuxer: *mut RustDemuxer,
    sink: *const FfiSampleSink,
) -> bool {
    if demuxer.is_null() || sink.is_null() {
        return false;
    }
    // SAFETY: Non-null caller-provided `sink`.
    let mut bridge = FfiSampleSinkBridge(unsafe { &*sink });
    // SAFETY: Exclusive access guaranteed by owning thread.
    unsafe { (*demuxer).read_fragment(&mut bridge) }
}

/// # Safety
/// `demuxer` must be valid; `sink` and `ctx` valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_demuxer_track(
    demuxer: *const RustDemuxer,
    sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiTrackInfo)>,
    ctx: *mut c_void,
) {
    if demuxer.is_null() {
        return;
    }
    if let Some(cb) = sink {
        // SAFETY: Valid demuxer pointer.
        let ffi = to_ffi_track(unsafe { (*demuxer).track() });
        // SAFETY: Synchronous callback borrowing `TrackInfo::codec_data`.
        unsafe { cb(ctx, &raw const ffi) };
    }
}

/// # Safety
/// `demuxer` must be valid; `sink` and `ctx` valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_demuxer_segments(
    demuxer: *const RustDemuxer,
    sink: Option<unsafe extern "C" fn(*mut c_void, *const FfiSegment)>,
    ctx: *mut c_void,
) {
    if demuxer.is_null() {
        return;
    }
    if let Some(cb) = sink {
        // SAFETY: Valid demuxer pointer.
        for seg in unsafe { (*demuxer).segments() } {
            let ffi = FfiSegment {
                offset: seg.offset,
                start_ms: seg.start_ms,
                start_dts: seg.start_dts,
            };
            // SAFETY: Synchronous callback.
            unsafe { cb(ctx, &raw const ffi) };
        }
    }
}

/// # Safety
/// `demuxer` must be valid; `sink` and `ctx` valid if `sink` is non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_demuxer_error(
    demuxer: *const RustDemuxer,
    sink: Option<StrSinkFn>,
    ctx: *mut c_void,
) {
    if demuxer.is_null() {
        return;
    }
    // SAFETY: Valid demuxer pointer.
    let err = unsafe { (*demuxer).error() };
    // SAFETY: Synchronous callback.
    unsafe { emit_str(sink, ctx, err) };
}

/// # Safety
/// `demuxer` must be null or an owned pointer returned by open/resume, freed once.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn omega_rust_demuxer_free(demuxer: *mut RustDemuxer) {
    if !demuxer.is_null() {
        // SAFETY: Caller transfers ownership back to Rust.
        drop(unsafe { Box::from_raw(demuxer) });
    }
}
