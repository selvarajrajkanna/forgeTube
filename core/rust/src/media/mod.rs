pub mod ffi;
pub mod mp4;
pub mod webm;

use mp4::Fmp4Reader;
use webm::WebmReader;

pub const MAX_BOX_BYTES: u64 = 128 << 20;
pub const MAX_META_BYTES: u64 = 16 << 20;
pub const READ_EXACT_CHUNK: usize = 64 * 1024;
pub const STREAM_BATCH: usize = 12;
pub const STREAM_BATCH_AUDIO: usize = 16;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum Codec {
    #[default]
    Unknown = 0,
    H264 = 1,
    Aac = 2,
    Vp9 = 3,
    Av1 = 4,
    Opus = 5,
}

impl Codec {
    #[must_use]
    pub const fn from_i32(v: i32) -> Self {
        match v {
            1 => Self::H264,
            2 => Self::Aac,
            3 => Self::Vp9,
            4 => Self::Av1,
            5 => Self::Opus,
            _ => Self::Unknown,
        }
    }

    #[must_use]
    pub const fn is_video(self) -> bool {
        matches!(self, Self::H264 | Self::Vp9 | Self::Av1)
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum Container {
    #[default]
    Mp4 = 0,
    WebM = 1,
}

impl Container {
    #[must_use]
    pub const fn from_i32(v: i32) -> Self {
        match v {
            1 => Self::WebM,
            _ => Self::Mp4,
        }
    }
}

#[derive(Clone, Debug, Default)]
#[allow(clippy::struct_excessive_bools)]
pub struct TrackInfo {
    pub container: Container,
    pub codec: Codec,
    pub track_number: u64,
    pub timescale: u32,
    pub timecode_scale: u64,
    pub media_time: i64,
    pub codec_data: Vec<u8>,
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

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Segment {
    pub offset: u64,
    pub start_ms: i64,
    pub start_dts: u64,
}

pub fn update_hdr_flag(t: &mut TrackInfo) {
    t.has_hdr = t.transfer_characteristics == 16
        || t.transfer_characteristics == 18
        || t.has_mdcv
        || (t.has_clli && (t.max_cll > 0 || t.max_fall > 0));
}

const fn gcd_u64(mut a: u64, mut b: u64) -> u64 {
    while b != 0 {
        let r = a % b;
        a = b;
        b = r;
    }
    a
}

#[allow(
    clippy::cast_precision_loss,
    clippy::cast_possible_truncation,
    clippy::cast_sign_loss
)]
pub fn set_track_fps(t: &mut TrackInfo, mut num: u64, mut den: u64) {
    const STANDARD: [(u32, u32); 12] = [
        (24_000, 1001),
        (24, 1),
        (25_000, 1001),
        (25, 1),
        (30_000, 1001),
        (30, 1),
        (48_000, 1001),
        (48, 1),
        (50_000, 1001),
        (50, 1),
        (60_000, 1001),
        (60, 1),
    ];
    if num == 0 || den == 0 {
        return;
    }
    let g = gcd_u64(num, den);
    num /= g;
    den /= g;
    let fps = (num as f64) / (den as f64);
    if !(1.0..=240.0).contains(&fps) {
        return;
    }
    for (n, d) in STANDARD {
        let std_fps = f64::from(n) / f64::from(d);
        if (fps - std_fps).abs() < 0.005 {
            t.fps_num = n;
            t.fps_den = d;
            return;
        }
    }
    if let (Ok(n), Ok(d)) = (u32::try_from(num), u32::try_from(den)) {
        t.fps_num = n;
        t.fps_den = d;
    } else {
        t.fps_num = (fps + 0.5) as u32;
        t.fps_den = 1;
    }
}

#[must_use]
pub fn mul_div_u64(a: u64, b: u64, c: u64) -> u64 {
    if c == 0 || a == 0 || b == 0 {
        return 0;
    }
    if b == c {
        return a;
    }
    if a == c {
        return b;
    }
    if let Some(prod) = a.checked_mul(b) {
        if let (Ok(p32), Ok(c32)) = (u32::try_from(prod), u32::try_from(c)) {
            return u64::from(p32 / c32);
        }
        return prod / c;
    }
    let q = (u128::from(a) * u128::from(b)) / u128::from(c);
    u64::try_from(q).unwrap_or(u64::MAX)
}

#[must_use]
pub fn mul_div_i64(a: i64, b: u64, c: u64) -> i64 {
    if c == 0 || a == 0 || b == 0 {
        return 0;
    }
    if b == c {
        return a;
    }
    let neg = a < 0;
    let mag = a.unsigned_abs();
    let res = mul_div_u64(mag, b, c);
    let max_pos = i64::MAX.cast_unsigned();
    if neg {
        if res > max_pos {
            return i64::MIN;
        }
        return -(res.cast_signed());
    }
    if res >= max_pos {
        i64::MAX
    } else {
        res.cast_signed()
    }
}

#[allow(clippy::cast_possible_truncation, clippy::cast_sign_loss)]
#[must_use]
pub fn safe_float_to_u16(v: f64) -> u16 {
    if !v.is_finite() || v <= 0.0 {
        return 0;
    }
    if v >= f64::from(u16::MAX) {
        return u16::MAX;
    }
    v as u16
}

#[allow(clippy::cast_possible_truncation, clippy::cast_sign_loss)]
#[must_use]
pub fn safe_float_to_u32(v: f64) -> u32 {
    if !v.is_finite() || v <= 0.0 {
        return 0;
    }
    if v >= f64::from(u32::MAX) {
        return u32::MAX;
    }
    v as u32
}

// -----------------------------------------------------------------------------
// Bounds-checked big-endian slice reader
// -----------------------------------------------------------------------------

#[derive(Clone, Copy)]
pub struct ByteReader<'a> {
    data: &'a [u8],
    pos: usize,
}

impl<'a> ByteReader<'a> {
    #[must_use]
    pub const fn new(data: &'a [u8]) -> Self {
        Self { data, pos: 0 }
    }

    #[must_use]
    pub const fn left(&self) -> usize {
        self.data.len() - self.pos
    }

    #[must_use]
    pub const fn has(&self, n: usize) -> bool {
        self.left() >= n
    }

    #[must_use]
    pub fn remaining(&self) -> &'a [u8] {
        &self.data[self.pos..]
    }

    pub fn skip(&mut self, n: usize) -> bool {
        if n > self.left() {
            self.pos = self.data.len();
            return false;
        }
        self.pos += n;
        true
    }

    pub fn subslice(&mut self, n: usize) -> Option<&'a [u8]> {
        if n > self.left() {
            return None;
        }
        let s = &self.data[self.pos..self.pos + n];
        self.pos += n;
        Some(s)
    }

    pub fn read_u8(&mut self) -> Option<u8> {
        let &b = self.data.get(self.pos)?;
        self.pos += 1;
        Some(b)
    }

    pub fn read_u16(&mut self) -> Option<u16> {
        let s = self.subslice(2)?;
        Some(u16::from_be_bytes([s[0], s[1]]))
    }

    pub fn read_u32(&mut self) -> Option<u32> {
        let s = self.subslice(4)?;
        Some(u32::from_be_bytes([s[0], s[1], s[2], s[3]]))
    }

    pub fn read_u64(&mut self) -> Option<u64> {
        let s = self.subslice(8)?;
        Some(u64::from_be_bytes([
            s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7],
        ]))
    }

    pub fn u8_or_zero(&mut self) -> u8 {
        self.read_u8().unwrap_or(0)
    }

    pub fn u16_or_zero(&mut self) -> u16 {
        if let Some(v) = self.read_u16() {
            return v;
        }
        u16::from(self.u8_or_zero()) << 8
    }

    pub fn u32_or_zero(&mut self) -> u32 {
        if let Some(v) = self.read_u32() {
            return v;
        }
        let mut v = 0u32;
        while let Some(b) = self.read_u8() {
            v = (v << 8) | u32::from(b);
        }
        v
    }

    /// Reads an EBML VINT: IDs keep marker bits (max 4 bytes), sizes strip them (max 8 bytes).
    /// Returns `(value, is_unknown_size)`.
    pub fn read_ebml_vint(&mut self, keep_marker: bool) -> Option<(u64, bool)> {
        let &first = self.data.get(self.pos)?;
        if first == 0 {
            return None;
        }
        let len = (first.leading_zeros() as usize) + 1;
        if keep_marker && len > 4 {
            return None;
        }
        if !self.has(len) {
            return None;
        }
        let mut v = if keep_marker {
            u64::from(first)
        } else if len == 8 {
            0
        } else {
            u64::from(first & (0xFFu8 >> len))
        };
        for i in 1..len {
            v = (v << 8) | u64::from(self.data[self.pos + i]);
        }
        let unknown = !keep_marker && v == ((1u64 << (7 * len)) - 1);
        self.pos += len;
        Some((v, unknown))
    }
}

// -----------------------------------------------------------------------------
// Forward-only buffered byte source (512 B lookahead + zero-copy bypass >= 512 B)
// -----------------------------------------------------------------------------

pub trait ByteSource: Send {
    fn read_raw(&mut self, dst: &mut [u8]) -> usize;
}

#[repr(align(64))]
struct AlignedLookahead([u8; 512]);

pub struct BufferedSource {
    src: Box<dyn ByteSource>,
    offset: u64,
    lookahead: AlignedLookahead,
    la_pos: usize,
    la_len: usize,
}

impl BufferedSource {
    #[must_use]
    pub fn new(src: Box<dyn ByteSource>, offset: u64) -> Self {
        Self {
            src,
            offset,
            lookahead: AlignedLookahead([0u8; 512]),
            la_pos: 0,
            la_len: 0,
        }
    }

    #[must_use]
    pub const fn offset(&self) -> u64 {
        self.offset
    }

    /// Pre-loads peeked bytes (e.g. 4-byte container sniff) into the lookahead buffer at offset 0.
    pub fn preload(&mut self, bytes: &[u8]) {
        let n = bytes.len().min(self.lookahead.0.len());
        self.lookahead.0[..n].copy_from_slice(&bytes[..n]);
        self.la_pos = 0;
        self.la_len = n;
    }

    pub fn read_bytes(&mut self, dst: &mut [u8]) -> usize {
        let n = dst.len();
        if n == 0 {
            return 0;
        }
        let avail = self.la_len - self.la_pos;
        if n <= avail {
            dst.copy_from_slice(&self.lookahead.0[self.la_pos..self.la_pos + n]);
            self.la_pos += n;
            self.offset += n as u64;
            return n;
        }
        if avail > 0 {
            dst[..avail].copy_from_slice(&self.lookahead.0[self.la_pos..self.la_len]);
            self.la_pos = 0;
            self.la_len = 0;
            self.offset += avail as u64;
        }
        let rem = n - avail;
        if rem >= self.lookahead.0.len() {
            let got = self.src.read_raw(&mut dst[avail..]);
            self.offset += got as u64;
            return avail + got;
        }
        self.la_len = self.src.read_raw(&mut self.lookahead.0);
        let take = rem.min(self.la_len);
        if take > 0 {
            dst[avail..avail + take].copy_from_slice(&self.lookahead.0[..take]);
        }
        self.la_pos = take;
        self.offset += take as u64;
        avail + take
    }

    pub fn skip_bytes(&mut self, mut n: u64) -> bool {
        const DISCARD_LEN: usize = 8192;
        let avail = (self.la_len - self.la_pos) as u64;
        if n <= avail {
            #[allow(clippy::cast_possible_truncation)]
            {
                self.la_pos += n as usize;
            }
            self.offset += n;
            return true;
        }
        n -= avail;
        self.offset += avail;
        self.la_pos = 0;
        self.la_len = 0;
        if n <= self.lookahead.0.len() as u64 {
            #[allow(clippy::cast_possible_truncation)]
            let want = n as usize;
            let got = self.src.read_raw(&mut self.lookahead.0[..want]);
            self.offset += got as u64;
            return got == want;
        }
        let mut discard = [0u8; DISCARD_LEN];
        while n > 0 {
            #[allow(clippy::cast_possible_truncation)]
            let want = n.min(DISCARD_LEN as u64) as usize;
            let got = self.src.read_raw(&mut discard[..want]);
            self.offset += got as u64;
            if got != want {
                return false;
            }
            n -= got as u64;
        }
        true
    }

    /// Reads `n` bytes into `buf` with incremental capacity growth so corrupt huge headers never OOM.
    pub fn read_exact_growing(
        &mut self,
        buf: &mut Vec<u8>,
        n: u64,
        max_bytes: u64,
    ) -> Result<(), &'static str> {
        if n > max_bytes {
            return Err("too large");
        }
        let Ok(target) = usize::try_from(n) else {
            return Err("too large");
        };
        if target == 0 {
            buf.clear();
            return Ok(());
        }
        let mut got_total = 0usize;
        buf.resize(target.min(READ_EXACT_CHUNK), 0);
        while got_total < target {
            if got_total == buf.len() {
                let next = buf.len().saturating_mul(2).min(target);
                buf.resize(next, 0);
            }
            let want = buf.len() - got_total;
            let got = self.read_bytes(&mut buf[got_total..got_total + want]);
            got_total += got;
            if got != want {
                buf.clear();
                return Err("truncated");
            }
        }
        Ok(())
    }
}

// -----------------------------------------------------------------------------
// Zero-copy SampleSink (streams directly into C++ SamplePool slabs or Vec in tests)
// -----------------------------------------------------------------------------

pub trait SampleSink {
    fn has_batch_cb(&self) -> bool;
    /// Allocates a writable sample buffer of `len` bytes directly in the target slab pool and runs `fill`.
    /// Returns `false` if `fill` fails (e.g., truncated read).
    fn emit_sample_with(
        &mut self,
        len: usize,
        pts_ms: i64,
        duration_ms: i64,
        key: bool,
        fill: &mut dyn FnMut(&mut [u8]) -> bool,
    ) -> bool;
    /// Updates `duration_ms` on sample `rel_idx` relative to the current batch start.
    fn set_duration(&mut self, rel_idx: usize, duration_ms: i64);
    /// Flushes the oldest `count` samples from the current batch to `batch_cb`. Returns `false` if aborted.
    fn flush_batch(&mut self, count: usize) -> bool;
    /// Rolls back all unflushed samples emitted during this `read_fragment()` call.
    fn rollback(&mut self);
}

// -----------------------------------------------------------------------------
// Unified RustDemuxer wrapper
// -----------------------------------------------------------------------------

enum DemuxerInner {
    Mp4(Fmp4Reader),
    Webm(WebmReader),
}

pub struct RustDemuxer {
    inner: DemuxerInner,
}

impl RustDemuxer {
    /// Sniffs the container (EBML magic `1A 45 DF A3` vs MP4) from the first 4 bytes and constructs the reader.
    #[must_use]
    pub fn open_sniffed(mut src: Box<dyn ByteSource>) -> Self {
        let mut head = [0u8; 4];
        let mut got = 0usize;
        while got < head.len() {
            let n = src.read_raw(&mut head[got..]);
            if n == 0 {
                break;
            }
            got += n;
        }
        let is_webm = got == 4 && head == [0x1A, 0x45, 0xDF, 0xA3];
        let mut buffered = BufferedSource::new(src, 0);
        buffered.preload(&head[..got]);
        if is_webm {
            Self {
                inner: DemuxerInner::Webm(WebmReader::new(buffered)),
            }
        } else {
            Self {
                inner: DemuxerInner::Mp4(Fmp4Reader::new(buffered)),
            }
        }
    }

    #[must_use]
    pub fn resume(src: Box<dyn ByteSource>, track: TrackInfo, segment: Segment) -> Self {
        let buffered = BufferedSource::new(src, segment.offset);
        if track.container == Container::WebM {
            Self {
                inner: DemuxerInner::Webm(WebmReader::resume(buffered, track)),
            }
        } else {
            Self {
                inner: DemuxerInner::Mp4(Fmp4Reader::resume(buffered, track, segment)),
            }
        }
    }

    pub fn read_header(&mut self) -> bool {
        match &mut self.inner {
            DemuxerInner::Mp4(r) => r.read_header(),
            DemuxerInner::Webm(r) => r.read_header(),
        }
    }

    pub fn read_fragment(&mut self, sink: &mut dyn SampleSink) -> bool {
        match &mut self.inner {
            DemuxerInner::Mp4(r) => r.read_fragment(sink),
            DemuxerInner::Webm(r) => r.read_fragment(sink),
        }
    }

    #[must_use]
    pub fn track(&self) -> &TrackInfo {
        match &self.inner {
            DemuxerInner::Mp4(r) => &r.track,
            DemuxerInner::Webm(r) => &r.track,
        }
    }

    #[must_use]
    pub fn segments(&self) -> &[Segment] {
        match &self.inner {
            DemuxerInner::Mp4(r) => &r.segments,
            DemuxerInner::Webm(r) => &r.segments,
        }
    }

    #[must_use]
    pub fn error(&self) -> &str {
        match &self.inner {
            DemuxerInner::Mp4(r) => &r.error,
            DemuxerInner::Webm(r) => &r.error,
        }
    }
}

#[cfg(test)]
pub(crate) mod test_util {
    use super::{ByteSource, SampleSink};

    pub struct SliceSource {
        data: Vec<u8>,
        pos: usize,
    }

    impl SliceSource {
        pub fn new(data: Vec<u8>) -> Self {
            Self { data, pos: 0 }
        }
    }

    impl ByteSource for SliceSource {
        fn read_raw(&mut self, dst: &mut [u8]) -> usize {
            let avail = self.data.len().saturating_sub(self.pos);
            let n = avail.min(dst.len());
            dst[..n].copy_from_slice(&self.data[self.pos..self.pos + n]);
            self.pos += n;
            n
        }
    }

    #[derive(Debug, Clone)]
    pub struct TestSample {
        pub data: Vec<u8>,
        pub pts_ms: i64,
        pub duration_ms: i64,
        pub key: bool,
    }

    #[derive(Default)]
    pub struct VecSink {
        pub samples: Vec<TestSample>,
        pub batch_base: usize,
    }

    impl SampleSink for VecSink {
        fn has_batch_cb(&self) -> bool {
            false
        }

        fn emit_sample_with(
            &mut self,
            len: usize,
            pts_ms: i64,
            duration_ms: i64,
            key: bool,
            fill: &mut dyn FnMut(&mut [u8]) -> bool,
        ) -> bool {
            let mut data = vec![0u8; len];
            if !fill(&mut data) {
                return false;
            }
            self.samples.push(TestSample {
                data,
                pts_ms,
                duration_ms,
                key,
            });
            true
        }

        fn set_duration(&mut self, rel_idx: usize, duration_ms: i64) {
            if let Some(s) = self.samples.get_mut(self.batch_base + rel_idx) {
                s.duration_ms = duration_ms;
            }
        }

        fn flush_batch(&mut self, _count: usize) -> bool {
            true
        }

        fn rollback(&mut self) {
            self.samples.truncate(self.batch_base);
        }
    }

    #[test]
    fn mul_div_u64_fast_paths_match_u128() {
        use super::mul_div_u64;
        // 32-bit hardware UDIV fast path
        assert_eq!(mul_div_u64(90_000, 1000, 90_000), 1000);
        assert_eq!(mul_div_u64(48_000, 1000, 44_100), 1088);
        // 64-bit checked_mul fast path (exceeds u32::MAX)
        assert_eq!(mul_div_u64(10_000_000, 1000, 90_000), 111_111);
        // 128-bit overflow fallback
        assert_eq!(
            mul_div_u64(u64::MAX / 2, 1000, 500),
            (u64::MAX / 2).saturating_mul(2)
        );
        assert_eq!(mul_div_u64(u64::MAX, u64::MAX, 2), u64::MAX);
    }

    #[test]
    fn buffered_source_skip_reuses_lookahead_past_4k() {
        use super::BufferedSource;
        let mut payload = vec![0u8; 10_000];
        for (i, b) in payload.iter_mut().enumerate() {
            #[allow(clippy::cast_possible_truncation)]
            {
                *b = (i & 0xFF) as u8;
            }
        }
        let mut src = BufferedSource::new(Box::new(SliceSource::new(payload)), 0);
        let mut head = [0u8; 4];
        assert_eq!(src.read_bytes(&mut head), 4);
        assert_eq!(head, [0, 1, 2, 3]);
        assert!(src.skip_bytes(9_000));
        assert_eq!(src.offset(), 9_004);
        let mut tail = [0u8; 4];
        assert_eq!(src.read_bytes(&mut tail), 4);
        assert_eq!(tail, [0x2C, 0x2D, 0x2E, 0x2F]);
    }

    fn xorshift64(state: &mut u64) -> u64 {
        let mut x = *state;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        *state = x;
        x
    }

    #[test]
    fn mul_div_u64_and_i64_match_reference_over_edge_and_prng_inputs() {
        use super::{mul_div_i64, mul_div_u64};

        let u_edges = [
            0u64,
            1,
            2,
            3,
            1000,
            90_000,
            u64::from(u32::MAX),
            u64::from(u32::MAX) + 1,
            i64::MAX.cast_unsigned(),
            u64::MAX / 2,
            u64::MAX - 1,
            u64::MAX,
        ];
        for &a in &u_edges {
            for &b in &u_edges {
                for &c in &u_edges {
                    let expected = if c == 0 {
                        0
                    } else {
                        u64::try_from((u128::from(a) * u128::from(b)) / u128::from(c))
                            .unwrap_or(u64::MAX)
                    };
                    assert_eq!(mul_div_u64(a, b, c), expected, "a={a} b={b} c={c}");
                }
            }
        }

        let i_edges = [
            i64::MIN,
            i64::MIN + 1,
            -90_000,
            -1,
            0,
            1,
            90_000,
            i64::MAX - 1,
            i64::MAX,
        ];
        for &a in &i_edges {
            for &b in &u_edges {
                for &c in &u_edges {
                    let got = mul_div_i64(a, b, c);
                    if c == 0 || a == 0 || b == 0 {
                        assert_eq!(got, 0);
                    } else if b == c {
                        assert_eq!(got, a);
                    } else {
                        let mag = mul_div_u64(a.unsigned_abs(), b, c);
                        let max_pos = i64::MAX.cast_unsigned();
                        let expected = if a < 0 {
                            if mag > max_pos {
                                i64::MIN
                            } else {
                                -(mag.cast_signed())
                            }
                        } else if mag >= max_pos {
                            i64::MAX
                        } else {
                            mag.cast_signed()
                        };
                        assert_eq!(got, expected, "a={a} b={b} c={c}");
                    }
                }
            }
        }

        let mut rng = 0xDEAD_BEEF_CAFE_BABEu64;
        for _ in 0..2000 {
            let a = xorshift64(&mut rng);
            let b = xorshift64(&mut rng);
            let c = xorshift64(&mut rng) | 1;
            let expected =
                u64::try_from((u128::from(a) * u128::from(b)) / u128::from(c)).unwrap_or(u64::MAX);
            assert_eq!(mul_div_u64(a, b, c), expected);
            let ai = a.cast_signed();
            let got_i = mul_div_i64(ai, b, c);
            if ai < 0 {
                assert!(got_i <= 0);
            } else {
                assert!(got_i >= 0);
            }
        }
    }

    #[test]
    fn ebml_vint_fuzz_invariants() {
        use super::ByteReader;

        // Exhaustive check over every leading byte and buffer length 0..=9.
        for first in 0u8..=255 {
            for len in 0usize..=9 {
                let mut buf = vec![0xFFu8; len];
                if len > 0 {
                    buf[0] = first;
                }
                for keep_marker in [true, false] {
                    let mut r = ByteReader::new(&buf);
                    let before = r.left();
                    if let Some((val, unknown)) = r.read_ebml_vint(keep_marker) {
                        let consumed = before - r.left();
                        assert!((1..=8).contains(&consumed));
                        if keep_marker {
                            assert!(consumed <= 4);
                            assert!(!unknown);
                            assert!(val != 0);
                        } else {
                            let all_ones_first = first == (0xFFu8 >> (consumed - 1));
                            assert_eq!(unknown, all_ones_first, "first={first:#04x} len={len}");
                        }
                    } else {
                        assert_eq!(r.left(), before);
                    }
                }
            }
        }

        let mut rng = 0x1234_5678_9ABC_DEF0u64;
        for _ in 0..2000 {
            let len = usize::try_from(xorshift64(&mut rng) % 10).unwrap_or(0);
            let mut buf = vec![0u8; len];
            for b in &mut buf {
                #[allow(clippy::cast_possible_truncation)]
                {
                    *b = xorshift64(&mut rng) as u8;
                }
            }
            for keep_marker in [true, false] {
                let mut r = ByteReader::new(&buf);
                let mut prev = r.left();
                while let Some((_v, _unk)) = r.read_ebml_vint(keep_marker) {
                    assert!(r.left() < prev);
                    prev = r.left();
                }
            }
        }
    }
}

#[cfg(kani)]
mod kani_proofs {
    use super::{ByteReader, mul_div_i64, mul_div_u64};

    #[kani::proof]
    fn proof_mul_div_u64_no_panic_and_matches_u128() {
        let a: u64 = kani::any();
        let b: u64 = kani::any();
        let c: u64 = kani::any();
        let got = mul_div_u64(a, b, c);
        let expected = if c == 0 {
            0
        } else {
            u64::try_from((u128::from(a) * u128::from(b)) / u128::from(c)).unwrap_or(u64::MAX)
        };
        assert_eq!(got, expected);
    }

    #[kani::proof]
    fn proof_mul_div_i64_no_panic_and_bounds() {
        let a: i64 = kani::any();
        let b: u64 = kani::any();
        let c: u64 = kani::any();
        let got = mul_div_i64(a, b, c);
        if c == 0 || a == 0 || b == 0 {
            assert_eq!(got, 0);
        } else if a < 0 {
            assert!(got <= 0);
        } else {
            assert!(got >= 0);
        }
    }

    #[kani::proof]
    fn proof_ebml_vint_bounds() {
        let bytes: [u8; 9] = kani::any();
        let len: usize = kani::any();
        kani::assume(len <= bytes.len());
        let keep_marker: bool = kani::any();
        let mut r = ByteReader::new(&bytes[..len]);
        let before = r.left();
        if let Some((_v, unknown)) = r.read_ebml_vint(keep_marker) {
            let consumed = before - r.left();
            assert!(consumed >= 1 && consumed <= 8);
            assert!(consumed <= before);
            if keep_marker {
                assert!(consumed <= 4);
                assert!(!unknown);
            }
        } else {
            assert_eq!(r.left(), before);
        }
    }
}
