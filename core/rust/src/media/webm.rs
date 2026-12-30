use super::{
    BufferedSource, ByteReader, Codec, Container, MAX_BOX_BYTES, MAX_META_BYTES, STREAM_BATCH,
    STREAM_BATCH_AUDIO, SampleSink, Segment, TrackInfo, mul_div_u64, safe_float_to_u16,
    safe_float_to_u32, set_track_fps, update_hdr_flag,
};

// Matroska element IDs (marker bits kept, as written in the file).
const ID_EBML: u32 = 0x1A45_DFA3;
const ID_SEGMENT: u32 = 0x1853_8067;
const ID_INFO: u32 = 0x1549_A966;
const ID_TIMECODE_SCALE: u32 = 0x002A_D7B1;
const ID_TRACKS: u32 = 0x1654_AE6B;
const ID_TRACK_ENTRY: u32 = 0xAE;
const ID_TRACK_NUMBER: u32 = 0xD7;
const ID_TRACK_TYPE: u32 = 0x83;
const ID_CODEC_ID: u32 = 0x86;
const ID_CODEC_PRIVATE: u32 = 0x63A2;
const ID_DEFAULT_DURATION: u32 = 0x0023_E383;
const ID_VIDEO: u32 = 0xE0;
const ID_PIXEL_WIDTH: u32 = 0xB0;
const ID_PIXEL_HEIGHT: u32 = 0xBA;
const ID_COLOUR: u32 = 0x55B0;
const ID_MATRIX_COEFFICIENTS: u32 = 0x55B1;
const ID_BITS_PER_CHANNEL: u32 = 0x55B2;
const ID_CHROMA_SITING_HORZ: u32 = 0x55B7;
const ID_CHROMA_SITING_VERT: u32 = 0x55B8;
const ID_RANGE: u32 = 0x55B9;
const ID_TRANSFER_CHARACTERISTICS: u32 = 0x55BA;
const ID_PRIMARIES: u32 = 0x55BB;
const ID_MAX_CLL: u32 = 0x55BC;
const ID_MAX_FALL: u32 = 0x55BD;
const ID_MASTERING_METADATA: u32 = 0x55D0;
const ID_PRIMARY_R_X: u32 = 0x55D1;
const ID_PRIMARY_R_Y: u32 = 0x55D2;
const ID_PRIMARY_G_X: u32 = 0x55D3;
const ID_PRIMARY_G_Y: u32 = 0x55D4;
const ID_PRIMARY_B_X: u32 = 0x55D5;
const ID_PRIMARY_B_Y: u32 = 0x55D6;
const ID_WHITE_POINT_X: u32 = 0x55D7;
const ID_WHITE_POINT_Y: u32 = 0x55D8;
const ID_LUMINANCE_MAX: u32 = 0x55D9;
const ID_LUMINANCE_MIN: u32 = 0x55DA;
const ID_AUDIO: u32 = 0xE1;
const ID_SAMPLING_FREQUENCY: u32 = 0xB5;
const ID_CHANNELS: u32 = 0x9F;
const ID_CUES: u32 = 0x1C53_BB6B;
const ID_CUE_POINT: u32 = 0xBB;
const ID_CUE_TIME: u32 = 0xB3;
const ID_CUE_TRACK_POSITIONS: u32 = 0xB7;
const ID_CUE_TRACK: u32 = 0xF7;
const ID_CUE_CLUSTER_POSITION: u32 = 0xF1;
const ID_CLUSTER: u32 = 0x1F43_B675;
const ID_TIMECODE: u32 = 0xE7;
const ID_SIMPLE_BLOCK: u32 = 0xA3;
const ID_BLOCK_GROUP: u32 = 0xA0;
const ID_BLOCK: u32 = 0xA1;
const ID_REFERENCE_BLOCK: u32 = 0xFB;

fn to_uint(c: ByteReader<'_>) -> u64 {
    let rem = c.remaining();
    let mut v = 0u64;
    for &b in rem.iter().take(8) {
        v = (v << 8) | u64::from(b);
    }
    v
}

#[allow(clippy::cast_possible_truncation)]
fn to_float(c: ByteReader<'_>) -> f64 {
    match c.left() {
        4 => f64::from(f32::from_bits(to_uint(c) as u32)),
        8 => f64::from_bits(to_uint(c)),
        _ => 0.0,
    }
}

fn for_each_element<'a>(mut c: ByteReader<'a>, mut f: impl FnMut(u32, ByteReader<'a>)) {
    while c.has(2) {
        let Some((id, _)) = c.read_ebml_vint(true) else {
            return;
        };
        let Some((size, unknown)) = c.read_ebml_vint(false) else {
            return;
        };
        if unknown || size > c.left() as u64 {
            return;
        }
        let Ok(n) = usize::try_from(size) else {
            return;
        };
        let Some(payload) = c.subslice(n) else {
            return;
        };
        #[allow(clippy::cast_possible_truncation)]
        f(id as u32, ByteReader::new(payload));
    }
}

#[inline]
fn ticks_to_ms(ticks: i64, scale: u64) -> i64 {
    if ticks <= 0 || scale == 0 {
        return 0;
    }
    if scale == 1_000_000 {
        return ticks;
    }
    let u = ticks.cast_unsigned();
    let max_i64 = i64::MAX.cast_unsigned();
    if u <= (u64::MAX - 500_000) / scale {
        let ms = (u * scale + 500_000) / 1_000_000;
        return ms.min(max_i64).cast_signed();
    }
    let ms = mul_div_u64(u, scale, 1_000_000);
    ms.min(max_i64).cast_signed()
}

pub struct WebmReader {
    src: BufferedSource,
    pub track: TrackInfo,
    pub segments: Vec<Segment>,
    pub error: String,
    segment_data: u64,
    timecode_scale: u64,
    cluster_time: i64,
    last_delta_ms: i64,
    first_sample_flushed: bool,
    has_pending: bool,
    pending_id: u32,
    frag_buf: Vec<u8>,
    pending_pts: Vec<i64>,
}

impl WebmReader {
    #[must_use]
    pub fn new(src: BufferedSource) -> Self {
        Self {
            src,
            track: TrackInfo {
                container: Container::WebM,
                ..TrackInfo::default()
            },
            segments: Vec::new(),
            error: String::new(),
            segment_data: 0,
            timecode_scale: 1_000_000,
            cluster_time: 0,
            last_delta_ms: 20,
            first_sample_flushed: false,
            has_pending: false,
            pending_id: 0,
            frag_buf: Vec::new(),
            pending_pts: Vec::new(),
        }
    }

    #[must_use]
    pub fn resume(src: BufferedSource, track: TrackInfo) -> Self {
        let scale = if track.timecode_scale > 0 {
            track.timecode_scale
        } else if track.timescale > 0 {
            1_000_000_000u64 / u64::from(track.timescale)
        } else {
            1_000_000
        };
        let mut r = Self::new(src);
        r.track = track;
        r.timecode_scale = scale;
        r
    }

    fn read_vint(&mut self, keep_marker: bool) -> Option<(u64, bool)> {
        let mut b = [0u8; 8];
        if self.src.read_bytes(&mut b[..1]) != 1 {
            return None;
        }
        if b[0] == 0 {
            "bad EBML vint".clone_into(&mut self.error);
            return None;
        }
        let len = (b[0].leading_zeros() as usize) + 1;
        if keep_marker && len > 4 {
            "bad EBML id".clone_into(&mut self.error);
            return None;
        }
        if len > 1 && self.src.read_bytes(&mut b[1..len]) != len - 1 {
            return None;
        }
        let mut c = ByteReader::new(&b[..len]);
        c.read_ebml_vint(keep_marker)
    }

    fn read_element_header(&mut self) -> Option<(u32, u64, bool)> {
        let (raw_id, _) = self.read_vint(true)?;
        let (size, unknown) = self.read_vint(false)?;
        #[allow(clippy::cast_possible_truncation)]
        Some((raw_id as u32, size, unknown))
    }

    fn read_exact_elem(&mut self, buf: &mut Vec<u8>, size: u64, max_bytes: u64) -> bool {
        match self.src.read_exact_growing(buf, size, max_bytes) {
            Ok(()) => true,
            Err("too large") => {
                "element too large".clone_into(&mut self.error);
                false
            }
            Err(_) => false,
        }
    }

    pub fn read_header(&mut self) -> bool {
        self.track.container = Container::WebM;
        let mut buf = Vec::new();
        let Some((id, size, unknown)) = self.read_element_header() else {
            if self.error.is_empty() {
                "not an EBML file".clone_into(&mut self.error);
            }
            return false;
        };
        if id != ID_EBML || unknown || !self.src.skip_bytes(size) {
            if self.error.is_empty() {
                "not an EBML file".clone_into(&mut self.error);
            }
            return false;
        }
        let Some((seg_id, _, _)) = self.read_element_header() else {
            if self.error.is_empty() {
                "no Segment".clone_into(&mut self.error);
            }
            return false;
        };
        if seg_id != ID_SEGMENT {
            if self.error.is_empty() {
                "no Segment".clone_into(&mut self.error);
            }
            return false;
        }
        self.segment_data = self.src.offset();
        let mut have_tracks = false;
        loop {
            let Some((eid, esize, eunk)) = self.read_element_header() else {
                if !have_tracks && self.error.is_empty() {
                    "eof before Tracks".clone_into(&mut self.error);
                }
                return have_tracks;
            };
            if eid == ID_CLUSTER {
                self.has_pending = true;
                self.pending_id = eid;
                break;
            }
            if eunk {
                "unknown-size element in Segment header".clone_into(&mut self.error);
                return false;
            }
            if matches!(eid, ID_INFO | ID_TRACKS | ID_CUES) {
                if esize > MAX_META_BYTES || !self.read_exact_elem(&mut buf, esize, MAX_META_BYTES)
                {
                    let msg = if esize > MAX_META_BYTES {
                        "element too large"
                    } else {
                        "truncated element"
                    };
                    msg.clone_into(&mut self.error);
                    return false;
                }
                if eid == ID_INFO && !self.parse_info(&buf) {
                    return false;
                }
                if eid == ID_TRACKS {
                    if !self.parse_tracks(&buf) {
                        return false;
                    }
                    have_tracks = true;
                }
                if eid == ID_CUES {
                    self.parse_cues(&buf);
                }
            } else if !self.src.skip_bytes(esize) {
                "truncated element".clone_into(&mut self.error);
                return false;
            }
        }
        if !have_tracks {
            "Cluster before Tracks".clone_into(&mut self.error);
            return false;
        }
        true
    }

    fn parse_info(&mut self, info: &[u8]) -> bool {
        for_each_element(ByteReader::new(info), |id, c| {
            if id == ID_TIMECODE_SCALE {
                self.timecode_scale = to_uint(c);
            }
        });
        if self.timecode_scale == 0 {
            "bad TimecodeScale".clone_into(&mut self.error);
            return false;
        }
        self.track.timecode_scale = self.timecode_scale;
        #[allow(clippy::cast_possible_truncation)]
        {
            self.track.timescale = (1_000_000_000u64 / self.timecode_scale).max(1) as u32;
        }
        true
    }

    #[allow(clippy::cast_possible_truncation)]
    fn parse_colour(t: &mut TrackInfo, v: ByteReader<'_>) {
        t.has_color = true;
        for_each_element(v, |cid, col| match cid {
            ID_MATRIX_COEFFICIENTS => t.matrix_coefficients = to_uint(col) as u16,
            ID_BITS_PER_CHANNEL => t.bits_per_channel = to_uint(col) as u32,
            ID_CHROMA_SITING_HORZ => t.chroma_siting_horz = to_uint(col) as u8,
            ID_CHROMA_SITING_VERT => t.chroma_siting_vert = to_uint(col) as u8,
            ID_RANGE => t.color_range = to_uint(col) as u8,
            ID_TRANSFER_CHARACTERISTICS => t.transfer_characteristics = to_uint(col) as u16,
            ID_PRIMARIES => t.color_primaries = to_uint(col) as u16,
            ID_MAX_CLL => {
                t.has_clli = true;
                t.max_cll = to_uint(col) as u16;
            }
            ID_MAX_FALL => {
                t.has_clli = true;
                t.max_fall = to_uint(col) as u16;
            }
            ID_MASTERING_METADATA => {
                t.has_mdcv = true;
                for_each_element(col, |mid, m| match mid {
                    ID_PRIMARY_R_X => {
                        t.display_primaries_x[2] = safe_float_to_u16(to_float(m) * 50_000.0 + 0.5);
                    }
                    ID_PRIMARY_R_Y => {
                        t.display_primaries_y[2] = safe_float_to_u16(to_float(m) * 50_000.0 + 0.5);
                    }
                    ID_PRIMARY_G_X => {
                        t.display_primaries_x[0] = safe_float_to_u16(to_float(m) * 50_000.0 + 0.5);
                    }
                    ID_PRIMARY_G_Y => {
                        t.display_primaries_y[0] = safe_float_to_u16(to_float(m) * 50_000.0 + 0.5);
                    }
                    ID_PRIMARY_B_X => {
                        t.display_primaries_x[1] = safe_float_to_u16(to_float(m) * 50_000.0 + 0.5);
                    }
                    ID_PRIMARY_B_Y => {
                        t.display_primaries_y[1] = safe_float_to_u16(to_float(m) * 50_000.0 + 0.5);
                    }
                    ID_WHITE_POINT_X => {
                        t.white_point_x = safe_float_to_u16(to_float(m) * 50_000.0 + 0.5);
                    }
                    ID_WHITE_POINT_Y => {
                        t.white_point_y = safe_float_to_u16(to_float(m) * 50_000.0 + 0.5);
                    }
                    ID_LUMINANCE_MAX => {
                        t.max_luminance = safe_float_to_u32(to_float(m) * 10_000.0 + 0.5);
                    }
                    ID_LUMINANCE_MIN => {
                        t.min_luminance = safe_float_to_u32(to_float(m) * 10_000.0 + 0.5);
                    }
                    _ => {}
                });
            }
            _ => {}
        });
        update_hdr_flag(t);
    }

    #[allow(clippy::cast_possible_truncation)]
    fn parse_tracks(&mut self, tracks: &[u8]) -> bool {
        for_each_element(ByteReader::new(tracks), |id, entry| {
            if id != ID_TRACK_ENTRY || self.track.track_number != 0 {
                return;
            }
            let mut number = 0u64;
            let mut track_type = 0u64;
            let mut default_duration_ns = 0u64;
            let mut codec_id = String::new();
            let mut t = self.track.clone();
            for_each_element(entry, |eid, c| match eid {
                ID_TRACK_NUMBER => number = to_uint(c),
                ID_TRACK_TYPE => track_type = to_uint(c),
                ID_CODEC_ID => {
                    codec_id = String::from_utf8_lossy(c.remaining()).into_owned();
                }
                ID_CODEC_PRIVATE => {
                    t.codec_data = c.remaining().to_vec();
                }
                ID_DEFAULT_DURATION => default_duration_ns = to_uint(c),
                ID_VIDEO => {
                    for_each_element(c, |vid, v| match vid {
                        ID_PIXEL_WIDTH => t.width = to_uint(v) as u32,
                        ID_PIXEL_HEIGHT => t.height = to_uint(v) as u32,
                        ID_COLOUR => Self::parse_colour(&mut t, v),
                        _ => {}
                    });
                }
                ID_AUDIO => {
                    for_each_element(c, |aid, a| match aid {
                        ID_SAMPLING_FREQUENCY => t.sample_rate = safe_float_to_u32(to_float(a)),
                        ID_CHANNELS => t.channels = to_uint(a) as u32,
                        _ => {}
                    });
                }
                _ => {}
            });
            if track_type != 1 && track_type != 2 {
                return;
            }
            while codec_id.ends_with('\0') {
                codec_id.pop();
            }
            t.codec = match codec_id.as_str() {
                "V_VP9" => Codec::Vp9,
                "V_AV1" => Codec::Av1,
                "V_MPEG4/ISO/AVC" => Codec::H264,
                "A_AAC" => Codec::Aac,
                "A_OPUS" => Codec::Opus,
                _ => Codec::Unknown,
            };
            let def_ms = if default_duration_ns <= u64::MAX - 500_000 {
                (default_duration_ns + 500_000) / 1_000_000
            } else {
                default_duration_ns / 1_000_000
            };
            t.default_duration = def_ms.min(u64::from(u32::MAX)) as u32;
            if track_type == 1 && default_duration_ns > 0 {
                set_track_fps(&mut t, 1_000_000_000, default_duration_ns);
            }
            if t.codec == Codec::Av1 && t.codec_data.len() >= 4 {
                let flags = t.codec_data[2];
                if t.bits_per_channel <= 8 {
                    t.bits_per_channel = if (flags & 0x20) != 0 {
                        12
                    } else if (flags & 0x40) != 0 {
                        10
                    } else {
                        8
                    };
                }
                if t.chroma_siting_horz == 0 && t.chroma_siting_vert == 0 {
                    match flags & 0x03 {
                        1 => {
                            t.chroma_siting_horz = 1;
                            t.chroma_siting_vert = 2;
                        }
                        2 => {
                            t.chroma_siting_horz = 1;
                            t.chroma_siting_vert = 1;
                        }
                        _ => {}
                    }
                }
                t.codec_data.drain(..4);
            }
            t.track_number = number;
            self.track = t;
            if self.track.codec == Codec::Unknown {
                self.error = format!("unsupported codec {codec_id}");
            }
        });
        if self.track.track_number == 0 {
            "no video/audio track".clone_into(&mut self.error);
            return false;
        }
        self.track.codec != Codec::Unknown
    }

    fn parse_cues(&mut self, cues: &[u8]) {
        self.segments.clear();
        for_each_element(ByteReader::new(cues), |id, point| {
            if id != ID_CUE_POINT {
                return;
            }
            let mut time = 0u64;
            let mut position = 0u64;
            let mut have_position = false;
            for_each_element(point, |pid, c| {
                if pid == ID_CUE_TIME {
                    time = to_uint(c);
                } else if pid == ID_CUE_TRACK_POSITIONS && !have_position {
                    let mut tnum = 0u64;
                    let mut pos = 0u64;
                    let mut got_pos = false;
                    for_each_element(c, |tid, t| {
                        if tid == ID_CUE_TRACK {
                            tnum = to_uint(t);
                        } else if tid == ID_CUE_CLUSTER_POSITION {
                            pos = to_uint(t);
                            got_pos = true;
                        }
                    });
                    if got_pos
                        && (tnum == 0
                            || self.track.track_number == 0
                            || tnum == self.track.track_number)
                    {
                        position = pos;
                        have_position = true;
                    }
                }
            });
            if !have_position {
                return;
            }
            let Some(seg_offset) = self.segment_data.checked_add(position) else {
                return;
            };
            let time_i64 = time.min(i64::MAX.cast_unsigned()).cast_signed();
            let ms = ticks_to_ms(time_i64, self.timecode_scale);
            self.segments.push(Segment {
                offset: seg_offset,
                start_ms: ms,
                start_dts: 0,
            });
        });
    }

    fn default_or_last_dur(&self) -> i64 {
        if self.track.default_duration > 0 {
            i64::from(self.track.default_duration)
        } else {
            self.last_delta_ms
        }
    }

    fn finish_cluster(&mut self, pending_pts: &[i64], sink: &mut dyn SampleSink) {
        if !pending_pts.is_empty() {
            self.first_sample_flushed = true;
        }
        for i in 0..pending_pts.len() {
            let dur = if i + 1 < pending_pts.len() && pending_pts[i + 1] > pending_pts[i] {
                let d = pending_pts[i + 1] - pending_pts[i];
                self.last_delta_ms = d;
                d
            } else {
                self.default_or_last_dur()
            };
            sink.set_duration(i, dur);
        }
    }

    fn flush_ready_batch(
        &mut self,
        pending_pts: &mut Vec<i64>,
        streamed_any: &mut bool,
        sink: &mut dyn SampleSink,
    ) -> bool {
        let is_video = self.track.codec.is_video();
        let batch_limit = if self.first_sample_flushed {
            if is_video {
                STREAM_BATCH
            } else {
                STREAM_BATCH_AUDIO
            }
        } else if is_video {
            1
        } else {
            2
        };
        if !sink.has_batch_cb() || pending_pts.len() <= batch_limit {
            return true;
        }
        self.first_sample_flushed = true;
        let ready = pending_pts.len() - 1;
        for i in 0..ready {
            let dur = if pending_pts[i + 1] > pending_pts[i] {
                let d = pending_pts[i + 1] - pending_pts[i];
                self.last_delta_ms = d;
                d
            } else {
                self.default_or_last_dur()
            };
            sink.set_duration(i, dur);
        }
        *streamed_any = true;
        let tail = *pending_pts.last().unwrap_or(&0);
        pending_pts.clear();
        pending_pts.push(tail);
        sink.flush_batch(ready)
    }

    fn parse_block_group(
        &mut self,
        buf: &[u8],
        pending_pts: &mut Vec<i64>,
        sink: &mut dyn SampleSink,
    ) -> Result<bool, ()> {
        let mut block: Option<&[u8]> = None;
        let mut has_reference = false;
        for_each_element(ByteReader::new(buf), |gid, c| {
            if gid == ID_BLOCK {
                block = Some(c.remaining());
            } else if gid == ID_REFERENCE_BLOCK {
                has_reference = true;
            }
        });
        let Some(blk) = block else {
            return Ok(false);
        };
        let mut c = ByteReader::new(blk);
        let Some((track, _)) = c.read_ebml_vint(false) else {
            "bad block header".clone_into(&mut self.error);
            return Err(());
        };
        if !c.has(3) {
            "bad block header".clone_into(&mut self.error);
            return Err(());
        }
        if track != self.track.track_number {
            return Ok(false);
        }
        let (Some(rel_u), Some(flags)) = (c.read_u16(), c.read_u8()) else {
            "bad block header".clone_into(&mut self.error);
            return Err(());
        };
        let rel = rel_u.cast_signed();
        if (flags & 0x06) != 0 {
            "laced blocks are not supported".clone_into(&mut self.error);
            return Err(());
        }
        let payload = c.remaining();
        let pts_ms = ticks_to_ms(
            self.cluster_time.saturating_add(i64::from(rel)),
            self.timecode_scale,
        );
        if !sink.emit_sample_with(
            payload.len(),
            pts_ms,
            0,
            !has_reference,
            &mut |dst: &mut [u8]| {
                dst.copy_from_slice(payload);
                true
            },
        ) {
            "sample emit failed".clone_into(&mut self.error);
            return Err(());
        }
        pending_pts.push(pts_ms);
        Ok(true)
    }

    fn read_simple_block(
        &mut self,
        size: u64,
        pending_pts: &mut Vec<i64>,
        sink: &mut dyn SampleSink,
    ) -> Result<bool, ()> {
        let Some(elem_end) = self.src.offset().checked_add(size) else {
            "element too large".clone_into(&mut self.error);
            return Err(());
        };
        if size > MAX_BOX_BYTES {
            "element too large".clone_into(&mut self.error);
            return Err(());
        }
        let Some((track, _)) = self.read_vint(false) else {
            if self.error.is_empty() {
                "bad block header".clone_into(&mut self.error);
            }
            return Err(());
        };
        if self.src.offset() > elem_end || elem_end - self.src.offset() < 3 {
            if self.error.is_empty() {
                "bad block header".clone_into(&mut self.error);
            }
            return Err(());
        }
        let mut hdr = [0u8; 3];
        if self.src.read_bytes(&mut hdr) != 3 {
            "truncated element".clone_into(&mut self.error);
            return Err(());
        }
        let payload_len = elem_end - self.src.offset();
        if track != self.track.track_number {
            if !self.src.skip_bytes(payload_len) {
                "truncated element".clone_into(&mut self.error);
                return Err(());
            }
            return Ok(false);
        }
        let rel = i16::from_be_bytes([hdr[0], hdr[1]]);
        let flags = hdr[2];
        if (flags & 0x06) != 0 {
            "laced blocks are not supported".clone_into(&mut self.error);
            return Err(());
        }
        let Ok(len_usize) = usize::try_from(payload_len) else {
            "element too large".clone_into(&mut self.error);
            return Err(());
        };
        let pts_ms = ticks_to_ms(
            self.cluster_time.saturating_add(i64::from(rel)),
            self.timecode_scale,
        );
        let key = (flags & 0x80) != 0;
        let ok = sink.emit_sample_with(len_usize, pts_ms, 0, key, &mut |dst: &mut [u8]| {
            self.src.read_bytes(dst) == dst.len()
        });
        if !ok {
            "truncated element".clone_into(&mut self.error);
            return Err(());
        }
        pending_pts.push(pts_ms);
        Ok(true)
    }

    pub fn read_fragment(&mut self, sink: &mut dyn SampleSink) -> bool {
        let mut pending_pts = std::mem::take(&mut self.pending_pts);
        pending_pts.clear();
        let res = self.read_fragment_inner(&mut pending_pts, sink);
        pending_pts.clear();
        self.pending_pts = pending_pts;
        res
    }

    fn read_fragment_inner(
        &mut self,
        pending_pts: &mut Vec<i64>,
        sink: &mut dyn SampleSink,
    ) -> bool {
        let mut in_cluster = false;
        let mut streamed_any = false;
        let rollback = |streamed: bool, s: &mut dyn SampleSink| {
            if !streamed {
                s.rollback();
            }
        };

        loop {
            let (id, size, unknown) = if self.has_pending {
                self.has_pending = false;
                (self.pending_id, 0u64, false)
            } else if let Some(hdr) = self.read_element_header() {
                hdr
            } else {
                if !pending_pts.is_empty() || streamed_any {
                    self.finish_cluster(pending_pts, sink);
                    return true;
                }
                return false;
            };

            if id == ID_CLUSTER {
                if in_cluster {
                    self.has_pending = true;
                    self.pending_id = id;
                    self.finish_cluster(pending_pts, sink);
                    return true;
                }
                in_cluster = true;
                self.cluster_time = 0;
                continue;
            }
            if unknown {
                rollback(streamed_any, sink);
                "unknown-size element".clone_into(&mut self.error);
                return false;
            }
            if id == ID_SIMPLE_BLOCK {
                match self.read_simple_block(size, pending_pts, sink) {
                    Ok(true) => {
                        if !self.flush_ready_batch(pending_pts, &mut streamed_any, sink) {
                            return false;
                        }
                    }
                    Ok(false) => {}
                    Err(()) => {
                        rollback(streamed_any, sink);
                        return false;
                    }
                }
            } else if id == ID_TIMECODE || id == ID_BLOCK_GROUP {
                let mut tmp = std::mem::take(&mut self.frag_buf);
                let ok =
                    size <= MAX_META_BYTES && self.read_exact_elem(&mut tmp, size, MAX_META_BYTES);
                self.frag_buf = tmp;
                if !ok {
                    rollback(streamed_any, sink);
                    let msg = if size > MAX_META_BYTES {
                        "element too large"
                    } else {
                        "truncated element"
                    };
                    msg.clone_into(&mut self.error);
                    return false;
                }
                if id == ID_TIMECODE {
                    let raw_tc = to_uint(ByteReader::new(&self.frag_buf));
                    self.cluster_time = raw_tc.min(i64::MAX.cast_unsigned()).cast_signed();
                } else {
                    let bg = std::mem::take(&mut self.frag_buf);
                    let parsed = self.parse_block_group(&bg, pending_pts, sink);
                    self.frag_buf = bg;
                    match parsed {
                        Ok(true) => {
                            if !self.flush_ready_batch(pending_pts, &mut streamed_any, sink) {
                                return false;
                            }
                        }
                        Ok(false) => {}
                        Err(()) => {
                            rollback(streamed_any, sink);
                            return false;
                        }
                    }
                }
            } else if !self.src.skip_bytes(size) {
                rollback(streamed_any, sink);
                "truncated element".clone_into(&mut self.error);
                return false;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::media::RustDemuxer;
    use crate::media::test_util::{SliceSource, VecSink};

    #[allow(clippy::cast_possible_truncation)]
    fn ebml_id_bytes(id: u32) -> Vec<u8> {
        if id <= 0xFF {
            vec![id as u8]
        } else if id <= 0xFFFF {
            (id as u16).to_be_bytes().to_vec()
        } else if id <= 0x00FF_FFFF {
            vec![
                ((id >> 16) & 0xFF) as u8,
                ((id >> 8) & 0xFF) as u8,
                (id & 0xFF) as u8,
            ]
        } else {
            id.to_be_bytes().to_vec()
        }
    }

    #[allow(clippy::cast_possible_truncation)]
    fn ebml_size(len: usize) -> Vec<u8> {
        assert!(len < 0x3FFF);
        if len < 0x7F {
            vec![(len as u8) | 0x80]
        } else {
            let v = (len as u16) | 0x4000;
            v.to_be_bytes().to_vec()
        }
    }

    fn elem(id: u32, payload: &[u8]) -> Vec<u8> {
        let mut out = ebml_id_bytes(id);
        out.extend_from_slice(&ebml_size(payload.len()));
        out.extend_from_slice(payload);
        out
    }

    fn synthetic_webm() -> Vec<u8> {
        let ebml = elem(ID_EBML, &[0x42, 0x86, 0x81, 0x01]);
        let info = elem(
            ID_INFO,
            &elem(ID_TIMECODE_SCALE, &1_000_000u32.to_be_bytes()),
        );

        let mut colour_p = elem(ID_PRIMARIES, &[9]);
        colour_p.extend_from_slice(&elem(ID_TRANSFER_CHARACTERISTICS, &[16]));
        colour_p.extend_from_slice(&elem(ID_MATRIX_COEFFICIENTS, &[9]));
        colour_p.extend_from_slice(&elem(ID_BITS_PER_CHANNEL, &[10]));
        let mut video_p = elem(ID_PIXEL_WIDTH, &3840u16.to_be_bytes());
        video_p.extend_from_slice(&elem(ID_PIXEL_HEIGHT, &2160u16.to_be_bytes()));
        video_p.extend_from_slice(&elem(ID_COLOUR, &colour_p));

        let mut te = elem(ID_TRACK_NUMBER, &[1]);
        te.extend_from_slice(&elem(ID_TRACK_TYPE, &[1]));
        te.extend_from_slice(&elem(ID_CODEC_ID, b"V_VP9"));
        te.extend_from_slice(&elem(ID_DEFAULT_DURATION, &16_666_667u32.to_be_bytes()));
        te.extend_from_slice(&elem(ID_VIDEO, &video_p));
        let tracks = elem(ID_TRACKS, &elem(ID_TRACK_ENTRY, &te));

        let mut sb1 = vec![0x81, 0x00, 0x00, 0x80]; // track 1, rel 0, keyframe
        sb1.extend_from_slice(b"FRAME1");
        let mut sb2 = vec![0x81, 0x00, 0x11, 0x00]; // track 1, rel 17, non-keyframe
        sb2.extend_from_slice(b"FRAME2");
        let mut cluster_p = elem(ID_TIMECODE, &100u16.to_be_bytes());
        cluster_p.extend_from_slice(&elem(ID_SIMPLE_BLOCK, &sb1));
        cluster_p.extend_from_slice(&elem(ID_SIMPLE_BLOCK, &sb2));
        let cluster = elem(ID_CLUSTER, &cluster_p);

        // Segment payload: info + tracks + cues + cluster
        let cluster_rel = u32::try_from(info.len() + tracks.len()).expect("fits u32");
        let mut seg_body = info;
        seg_body.extend_from_slice(&tracks);
        // Add Cues pointing to cluster (adjusted for cues length)
        let make_cues = |pos: u32| {
            let mut tp = elem(ID_CUE_TRACK, &[1]);
            tp.extend_from_slice(&elem(ID_CUE_CLUSTER_POSITION, &pos.to_be_bytes()));
            let mut cp = elem(ID_CUE_TIME, &100u16.to_be_bytes());
            cp.extend_from_slice(&elem(ID_CUE_TRACK_POSITIONS, &tp));
            elem(ID_CUES, &elem(ID_CUE_POINT, &cp))
        };
        let cues_len = u32::try_from(make_cues(0).len()).expect("fits u32");
        let cues = make_cues(cluster_rel + cues_len);
        seg_body.extend_from_slice(&cues);
        seg_body.extend_from_slice(&cluster);

        let mut file = ebml;
        file.extend_from_slice(&elem(ID_SEGMENT, &seg_body));
        file
    }

    #[test]
    fn webm_parses_header_hdr_cues_and_streams_cluster() {
        let data = synthetic_webm();
        let mut d = RustDemuxer::open_sniffed(Box::new(SliceSource::new(data)));
        assert!(d.read_header(), "err={}", d.error());
        let t = d.track();
        assert_eq!(t.container, Container::WebM);
        assert_eq!(t.codec, Codec::Vp9);
        assert_eq!(t.width, 3840);
        assert_eq!(t.height, 2160);
        assert_eq!(t.fps_num, 60);
        assert_eq!(t.fps_den, 1);
        assert!(t.has_hdr);
        assert_eq!(t.bits_per_channel, 10);
        assert_eq!(d.segments().len(), 1);
        assert_eq!(d.segments()[0].start_ms, 100);

        let mut sink = VecSink::default();
        assert!(d.read_fragment(&mut sink), "err={}", d.error());
        assert_eq!(sink.samples.len(), 2);
        assert_eq!(sink.samples[0].data, b"FRAME1");
        assert_eq!(sink.samples[0].pts_ms, 100);
        assert_eq!(sink.samples[0].duration_ms, 17);
        assert!(sink.samples[0].key);
        assert_eq!(sink.samples[1].data, b"FRAME2");
        assert_eq!(sink.samples[1].pts_ms, 117);
        assert_eq!(sink.samples[1].duration_ms, 17);
        assert!(!sink.samples[1].key);
        assert!(!d.read_fragment(&mut sink));
    }

    #[test]
    fn webm_rejects_laced_blocks() {
        let mut bad = synthetic_webm();
        // Flip lacing bit on first SimpleBlock (0x81 0x00 0x00 0x80 -> 0x82)
        if let Some(pos) = bad.windows(4).position(|w| w == [0x81, 0x00, 0x00, 0x80]) {
            bad[pos + 3] = 0x82;
        }
        let mut d = RustDemuxer::open_sniffed(Box::new(SliceSource::new(bad)));
        assert!(d.read_header());
        let mut sink = VecSink::default();
        assert!(!d.read_fragment(&mut sink));
        assert_eq!(d.error(), "laced blocks are not supported");
        assert_eq!(sink.samples.len(), 0);
    }

    #[test]
    fn webm_resume_preserves_non_divisor_timecode_scale() {
        let ebml = elem(ID_EBML, &[0x42, 0x86, 0x81, 0x01]);
        // 333,333 ns per tick does not divide 1_000_000_000 evenly; 3000 ticks == 999.999 ms -> 999 ms.
        // Round-tripping through integer `1e9 / timescale` would truncate 333,333 -> 333,222.
        let scale_ns = 2_000_000_000u64; // 2 s per tick (> 1 s, where 1e9 / scale == 0 -> clamped to 1)
        let info = elem(ID_INFO, &elem(ID_TIMECODE_SCALE, &scale_ns.to_be_bytes()));
        let mut te = elem(ID_TRACK_NUMBER, &[1]);
        te.extend_from_slice(&elem(ID_TRACK_TYPE, &[2]));
        te.extend_from_slice(&elem(ID_CODEC_ID, b"A_OPUS"));
        let tracks = elem(ID_TRACKS, &elem(ID_TRACK_ENTRY, &te));

        let mut sb = vec![0x81, 0x00, 0x03, 0x80]; // track 1, rel +3 ticks (= +6000 ms)
        sb.extend_from_slice(b"OPUS");
        let mut cluster_p = elem(ID_TIMECODE, &5u16.to_be_bytes()); // 5 ticks (= 10_000 ms)
        cluster_p.extend_from_slice(&elem(ID_SIMPLE_BLOCK, &sb));
        let cluster = elem(ID_CLUSTER, &cluster_p);

        let mut seg_body = info;
        seg_body.extend_from_slice(&tracks);
        let cluster_rel = seg_body.len();
        seg_body.extend_from_slice(&cluster);

        let mut file = ebml;
        let seg_elem = elem(ID_SEGMENT, &seg_body);
        let cluster_file_offset =
            (file.len() + (seg_elem.len() - seg_body.len()) + cluster_rel) as u64;
        file.extend_from_slice(&seg_elem);

        let mut initial = RustDemuxer::open_sniffed(Box::new(SliceSource::new(file.clone())));
        assert!(initial.read_header(), "err={}", initial.error());
        let track = initial.track().clone();
        assert_eq!(track.timecode_scale, scale_ns);

        let seg = crate::media::Segment {
            offset: cluster_file_offset,
            start_ms: 10_000,
            start_dts: 0,
        };
        #[allow(clippy::cast_possible_truncation)]
        let cluster_slice = file[cluster_file_offset as usize..].to_vec();
        let mut resumed =
            RustDemuxer::resume(Box::new(SliceSource::new(cluster_slice)), track, seg);
        let mut sink = VecSink::default();
        assert!(resumed.read_fragment(&mut sink), "err={}", resumed.error());
        assert_eq!(sink.samples.len(), 1);
        assert_eq!(sink.samples[0].pts_ms, 16_000);
    }

    #[test]
    fn webm_fuzz_mutations_and_random_inputs_never_panic() {
        let base = synthetic_webm();

        // Truncate at every byte boundary.
        for cut in 0..=base.len() {
            let mut d = RustDemuxer::open_sniffed(Box::new(SliceSource::new(base[..cut].to_vec())));
            if d.read_header() {
                let mut sink = VecSink::default();
                let _ = d.read_fragment(&mut sink);
            }
        }

        // Single-byte corruptions (including unknown-size 0xFF and zero VINT markers).
        for idx in 0..base.len() {
            for val in [0x00u8, 0x01, 0x7F, 0x80, 0xFF] {
                let mut mutated = base.clone();
                mutated[idx] = val;
                let mut d = RustDemuxer::open_sniffed(Box::new(SliceSource::new(mutated)));
                if d.read_header() {
                    let mut sink = VecSink::default();
                    for _ in 0..4 {
                        if !d.read_fragment(&mut sink) {
                            break;
                        }
                    }
                }
            }
        }

        // Deterministic PRNG EBML-prefixed inputs.
        let mut rng = 0xC6BC_2796_92B5_C323u64;
        let next = |s: &mut u64| {
            let mut x = *s;
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            *s = x;
            x
        };
        for _ in 0..1000 {
            let n = usize::try_from(next(&mut rng) % 160).unwrap_or(0);
            let mut buf = Vec::with_capacity(n + 8);
            buf.extend_from_slice(&[0x1A, 0x45, 0xDF, 0xA3]);
            for _ in 0..n {
                #[allow(clippy::cast_possible_truncation)]
                buf.push(next(&mut rng) as u8);
            }
            let mut d = RustDemuxer::open_sniffed(Box::new(SliceSource::new(buf)));
            if d.read_header() {
                let mut sink = VecSink::default();
                for _ in 0..3 {
                    if !d.read_fragment(&mut sink) {
                        break;
                    }
                }
            }
        }
    }
}

#[cfg(kani)]
mod kani_proofs {
    use super::WebmReader;
    use crate::media::{BufferedSource, ByteSource, SampleSink};

    struct SymbolicSource<'a> {
        data: &'a [u8],
        pos: usize,
    }

    impl ByteSource for SymbolicSource<'_> {
        fn read_raw(&mut self, dst: &mut [u8]) -> usize {
            let avail = self.data.len().saturating_sub(self.pos);
            let n = avail.min(dst.len());
            dst[..n].copy_from_slice(&self.data[self.pos..self.pos + n]);
            self.pos += n;
            n
        }
    }

    struct CountingSink {
        count: usize,
    }

    impl SampleSink for CountingSink {
        fn has_batch_cb(&self) -> bool {
            false
        }

        fn emit_sample_with(
            &mut self,
            len: usize,
            _pts_ms: i64,
            _duration_ms: i64,
            _key: bool,
            fill: &mut dyn FnMut(&mut [u8]) -> bool,
        ) -> bool {
            if len > 128 || self.count >= 8 {
                return false;
            }
            let mut buf = [0u8; 128];
            let ok = fill(&mut buf[..len]);
            if ok {
                self.count += 1;
            }
            ok
        }

        fn set_duration(&mut self, _rel_idx: usize, _duration_ms: i64) {}
        fn flush_batch(&mut self, _count: usize) -> bool {
            true
        }
        fn rollback(&mut self) {}
    }

    #[kani::proof]
    #[kani::unwind(12)]
    fn proof_webm_read_header_and_fragment_no_panic() {
        let data: [u8; 96] = kani::any();
        let len: usize = kani::any();
        kani::assume(len <= data.len());
        let src = BufferedSource::new(
            Box::new(SymbolicSource {
                data: &data[..len],
                pos: 0,
            }),
            0,
        );
        let mut reader = WebmReader::new(src);
        if reader.read_header() {
            let mut sink = CountingSink { count: 0 };
            let _ = reader.read_fragment(&mut sink);
        }
    }
}
