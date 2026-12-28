use super::{
    BufferedSource, ByteReader, Codec, Container, MAX_BOX_BYTES, MAX_META_BYTES, STREAM_BATCH,
    STREAM_BATCH_AUDIO, SampleSink, Segment, TrackInfo, mul_div_i64, mul_div_u64, set_track_fps,
    update_hdr_flag,
};

const MAX_MOOF_SAMPLES: u32 = 65_536;

const fn fourcc(s: [u8; 4]) -> u32 {
    u32::from_be_bytes(s)
}

fn trun_sample_cap(left: usize, entry_bytes: usize, count: u32, budget: u32) -> u32 {
    let max_count = left.checked_div(entry_bytes).map_or_else(
        || count.min(budget),
        |n| u32::try_from(n).unwrap_or(u32::MAX).min(budget),
    );
    count.min(max_count)
}

fn for_each_box<'a>(mut c: ByteReader<'a>, mut f: impl FnMut(u32, ByteReader<'a>)) {
    while c.has(8) {
        let box_left = c.left();
        let (Some(sz32), Some(box_type)) = (c.read_u32(), c.read_u32()) else {
            return;
        };
        let mut size = u64::from(sz32);
        let mut header = 8u64;
        if size == 1 {
            let Some(sz64) = c.read_u64() else {
                return;
            };
            size = sz64;
            header = 16;
        } else if size == 0 {
            size = box_left as u64;
        }
        if size < header || size > box_left as u64 {
            return;
        }
        let Ok(payload_len) = usize::try_from(size - header) else {
            return;
        };
        let Some(payload) = c.subslice(payload_len) else {
            return;
        };
        f(box_type, ByteReader::new(payload));
    }
}

fn descriptor_len(c: &mut ByteReader<'_>) -> u32 {
    let mut len = 0u32;
    for _ in 0..4 {
        let Some(b) = c.read_u8() else {
            break;
        };
        len = (len << 7) | u32::from(b & 0x7F);
        if (b & 0x80) == 0 {
            break;
        }
    }
    len
}

fn parse_esds_asc(mut c: ByteReader<'_>) -> Vec<u8> {
    if !c.skip(4) {
        return Vec::new();
    }
    while c.has(2) {
        let tag = c.u8_or_zero();
        let len = descriptor_len(&mut c) as usize;
        match tag {
            0x03 => {
                if !c.skip(2) {
                    break;
                }
                let Some(flags) = c.read_u8() else {
                    break;
                };
                if (flags & 0x80) != 0 {
                    c.skip(2);
                }
                if (flags & 0x40) != 0 {
                    let Some(url_len) = c.read_u8() else {
                        break;
                    };
                    c.skip(usize::from(url_len));
                }
                if (flags & 0x20) != 0 {
                    c.skip(2);
                }
            }
            0x04 => {
                c.skip(13);
            }
            0x05 => {
                let take = len.min(c.left());
                return c.subslice(take).map(<[u8]>::to_vec).unwrap_or_default();
            }
            _ => {
                c.skip(len);
            }
        }
    }
    Vec::new()
}

fn peek_moof_timing(moof: &[u8], default_dur: u32) -> (u64, u64) {
    let mut out_samples = 0u64;
    let mut out_duration = 0u64;
    for_each_box(ByteReader::new(moof), |box_type, traf| {
        if box_type != fourcc(*b"traf") {
            return;
        }
        let mut def_duration = default_dur;
        for_each_box(traf, |t, mut c| {
            if t == fourcc(*b"tfhd") {
                let (Some(vf), Some(_track_id)) = (c.read_u32(), c.read_u32()) else {
                    return;
                };
                let flags = vf & 0x00FF_FFFF;
                if (flags & 0x1) != 0 && !c.skip(8) {
                    return;
                }
                if (flags & 0x2) != 0 && !c.skip(4) {
                    return;
                }
                if (flags & 0x8) != 0
                    && let Some(d) = c.read_u32()
                {
                    def_duration = d;
                }
            } else if t == fourcc(*b"trun") {
                let (Some(vf), Some(mut count)) = (c.read_u32(), c.read_u32()) else {
                    return;
                };
                let flags = vf & 0x00FF_FFFF;
                if (flags & 0x1) != 0 && !c.skip(4) {
                    return;
                }
                if (flags & 0x4) != 0 && !c.skip(4) {
                    return;
                }
                let entry_bytes = usize::from((flags & 0x100) != 0) * 4
                    + usize::from((flags & 0x200) != 0) * 4
                    + usize::from((flags & 0x400) != 0) * 4
                    + usize::from((flags & 0x800) != 0) * 4;
                #[allow(clippy::cast_possible_truncation)]
                let budget = u64::from(MAX_MOOF_SAMPLES).saturating_sub(out_samples) as u32;
                count = trun_sample_cap(c.left(), entry_bytes, count, budget);
                for _ in 0..count {
                    let d = if (flags & 0x100) != 0 {
                        c.u32_or_zero()
                    } else {
                        def_duration
                    };
                    if (flags & 0x200) != 0 {
                        c.skip(4);
                    }
                    if (flags & 0x400) != 0 {
                        c.skip(4);
                    }
                    if (flags & 0x800) != 0 {
                        c.skip(4);
                    }
                    if d > 0 {
                        let Some(next_dur) = out_duration.checked_add(u64::from(d)) else {
                            return;
                        };
                        out_samples += 1;
                        out_duration = next_dur;
                    }
                }
            }
        });
    });
    (out_samples, out_duration)
}

#[inline]
fn scale_ticks_to_ms(ticks: i64, timescale: u32) -> i64 {
    if ticks <= 0 || timescale == 0 {
        return 0;
    }
    if timescale == 1000 {
        return ticks;
    }
    let u = ticks.cast_unsigned();
    let half = timescale >> 1;
    if u <= u64::from((u32::MAX - half) / 1000) {
        #[allow(clippy::cast_possible_truncation)]
        return i64::from(((u as u32) * 1000 + half) / timescale);
    }
    let half64 = u64::from(half);
    let ts64 = u64::from(timescale);
    if u <= (u64::MAX - half64) / 1000 {
        let ms = (u * 1000 + half64) / ts64;
        return ms.min(i64::MAX.cast_unsigned()).cast_signed();
    }
    let ms = mul_div_u64(u, 1000, ts64);
    ms.min(i64::MAX.cast_unsigned()).cast_signed()
}

#[inline]
fn compute_sample_pts(dts: u64, cto: i32, media_time: i64) -> i64 {
    let dts_i64 = dts.min(i64::MAX.cast_unsigned()).cast_signed();
    dts_i64
        .saturating_add(i64::from(cto))
        .saturating_sub(media_time)
}

#[derive(Clone, Copy)]
struct RunSample {
    duration: u32,
    size: u32,
    flags: u32,
    cto: i32,
}

#[derive(Default)]
struct Run {
    data_start: u64,
    samples: Vec<RunSample>,
}

pub struct Fmp4Reader {
    src: BufferedSource,
    pub track: TrackInfo,
    pub segments: Vec<Segment>,
    pub error: String,
    next_dts: u64,
    runs: Vec<Run>,
    active_runs: usize,
    first_sample_flushed: bool,
    has_pending: bool,
    pending_type: u32,
    pending_start: u64,
    pending_payload_start: u64,
    pending: Vec<u8>,
    frag_buf: Vec<u8>,
}

impl Fmp4Reader {
    #[must_use]
    pub fn new(src: BufferedSource) -> Self {
        Self {
            src,
            track: TrackInfo {
                container: Container::Mp4,
                ..TrackInfo::default()
            },
            segments: Vec::new(),
            error: String::new(),
            next_dts: 0,
            runs: Vec::new(),
            active_runs: 0,
            first_sample_flushed: false,
            has_pending: false,
            pending_type: 0,
            pending_start: 0,
            pending_payload_start: 0,
            pending: Vec::new(),
            frag_buf: Vec::new(),
        }
    }

    #[must_use]
    pub fn resume(src: BufferedSource, track: TrackInfo, segment: Segment) -> Self {
        let mut r = Self::new(src);
        r.track = track;
        r.next_dts = segment.start_dts;
        r
    }

    fn read_box_header(&mut self) -> Option<(u32, u64)> {
        let mut h = [0u8; 16];
        if self.src.read_bytes(&mut h[..8]) != 8 {
            return None;
        }
        let mut size = u64::from(u32::from_be_bytes([h[0], h[1], h[2], h[3]]));
        let box_type = u32::from_be_bytes([h[4], h[5], h[6], h[7]]);
        let mut header = 8u64;
        if size == 1 {
            if self.src.read_bytes(&mut h[8..16]) != 8 {
                return None;
            }
            size = u64::from_be_bytes([h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]]);
            header = 16;
        }
        if size < header {
            "bad box size".clone_into(&mut self.error);
            return None;
        }
        Some((box_type, size - header))
    }

    fn read_exact_box(&mut self, buf: &mut Vec<u8>, payload: u64, max_bytes: u64) -> bool {
        match self.src.read_exact_growing(buf, payload, max_bytes) {
            Ok(()) => true,
            Err("too large") => {
                "box too large".clone_into(&mut self.error);
                false
            }
            Err(_) => false,
        }
    }

    pub fn read_header(&mut self) -> bool {
        let mut buf = Vec::new();
        loop {
            let Some((box_type, payload)) = self.read_box_header() else {
                if self.error.is_empty() {
                    "eof before moov".clone_into(&mut self.error);
                }
                return false;
            };
            if box_type == fourcc(*b"moov") {
                if payload > MAX_META_BYTES
                    || !self.read_exact_box(&mut buf, payload, MAX_META_BYTES)
                {
                    let msg = if payload > MAX_META_BYTES {
                        "box too large"
                    } else {
                        "truncated box"
                    };
                    msg.clone_into(&mut self.error);
                    return false;
                }
                if !self.parse_moov(&buf) {
                    return false;
                }
                break;
            }
            if !self.src.skip_bytes(payload) {
                "truncated box".clone_into(&mut self.error);
                return false;
            }
        }

        let is_video = self.track.codec.is_video();
        if is_video && self.track.default_duration > 0 {
            let (ts, dd) = (
                u64::from(self.track.timescale),
                u64::from(self.track.default_duration),
            );
            set_track_fps(&mut self.track, ts, dd);
        }

        let start = self.src.offset();
        let Some((box_type, payload)) = self.read_box_header() else {
            return true;
        };
        let payload_start = self.src.offset();
        if payload > MAX_META_BYTES || !self.read_exact_box(&mut buf, payload, MAX_META_BYTES) {
            return true;
        }
        if box_type == fourcc(*b"sidx") {
            let sidx_end = self.src.offset();
            self.parse_sidx(&buf, sidx_end);
            if is_video && self.track.fps_num == 0 {
                let next_start = self.src.offset();
                if let Some((next_type, next_payload)) = self.read_box_header() {
                    let next_payload_start = self.src.offset();
                    if next_payload <= MAX_META_BYTES
                        && self.read_exact_box(&mut buf, next_payload, MAX_META_BYTES)
                    {
                        self.has_pending = true;
                        self.pending_type = next_type;
                        self.pending_start = next_start;
                        self.pending_payload_start = next_payload_start;
                        std::mem::swap(&mut self.pending, &mut buf);
                    }
                }
            }
        } else {
            self.has_pending = true;
            self.pending_type = box_type;
            self.pending_start = start;
            self.pending_payload_start = payload_start;
            std::mem::swap(&mut self.pending, &mut buf);
        }

        if is_video
            && self.track.fps_num == 0
            && self.has_pending
            && self.pending_type == fourcc(*b"moof")
        {
            let (samples, total_dur) = peek_moof_timing(&self.pending, self.track.default_duration);
            if samples > 0
                && total_dur > 0
                && let Some(num) = u64::from(self.track.timescale).checked_mul(samples)
            {
                set_track_fps(&mut self.track, num, total_dur);
            }
        }
        true
    }

    fn parse_sidx(&mut self, sidx: &[u8], sidx_end: u64) {
        let mut c = ByteReader::new(sidx);
        let Some(version) = c.read_u8() else {
            return;
        };
        if !c.skip(3 + 4) {
            return;
        }
        let Some(timescale) = c.read_u32() else {
            return;
        };
        if timescale == 0 {
            return;
        }
        let (earliest, first_offset) = if version == 0 {
            let (Some(e32), Some(f32)) = (c.read_u32(), c.read_u32()) else {
                return;
            };
            (u64::from(e32), u64::from(f32))
        } else {
            let (Some(e64), Some(f64)) = (c.read_u64(), c.read_u64()) else {
                return;
            };
            (e64, f64)
        };
        if !c.skip(2) {
            return;
        }
        let Some(count) = c.read_u16() else {
            return;
        };
        let n = usize::from(count).min(c.left() / 12);
        if n == 0 {
            return;
        }
        self.segments.reserve(n);
        let Some(mut offset) = sidx_end.checked_add(first_offset) else {
            return;
        };
        let mut time = earliest;
        let max_i64 = i64::MAX.cast_unsigned();
        let media_shift = mul_div_i64(
            self.track.media_time,
            u64::from(timescale),
            u64::from(self.track.timescale),
        );
        for _ in 0..n {
            let (Some(r), Some(duration)) = (c.read_u32(), c.read_u32()) else {
                break;
            };
            if !c.skip(4) {
                break;
            }
            let size = u64::from(r & 0x7FFF_FFFF);
            let time_i64 = time.min(max_i64).cast_signed();
            let start_ticks = time_i64.saturating_sub(media_shift);
            let dts = mul_div_u64(time, u64::from(self.track.timescale), u64::from(timescale));
            let start_ms_u = mul_div_u64(
                start_ticks.max(0).cast_unsigned(),
                1000,
                u64::from(timescale),
            );
            let start_ms = start_ms_u.min(max_i64).cast_signed();
            self.segments.push(Segment {
                offset,
                start_ms,
                start_dts: dts,
            });
            let (Some(next_off), Some(next_time)) = (
                offset.checked_add(size),
                time.checked_add(u64::from(duration)),
            ) else {
                break;
            };
            offset = next_off;
            time = next_time;
        }
    }

    fn parse_video_sample_entry(track: &mut TrackInfo, mut se: ByteReader<'_>, config: u32) {
        if !se.skip(24) {
            return;
        }
        let (Some(w), Some(h)) = (se.read_u16(), se.read_u16()) else {
            return;
        };
        if !se.skip(50) {
            return;
        }
        track.width = u32::from(w);
        track.height = u32::from(h);
        for_each_box(se, |ct, mut cc| {
            if ct == config {
                if config == fourcc(*b"av1C") {
                    let rem = cc.remaining();
                    if rem.len() >= 4 {
                        let flags = rem[2];
                        track.bits_per_channel = if (flags & 0x20) != 0 {
                            12
                        } else if (flags & 0x40) != 0 {
                            10
                        } else {
                            8
                        };
                        match flags & 0x03 {
                            1 => {
                                track.chroma_siting_horz = 1;
                                track.chroma_siting_vert = 2;
                            }
                            2 => {
                                track.chroma_siting_horz = 1;
                                track.chroma_siting_vert = 1;
                            }
                            _ => {}
                        }
                        cc.skip(4);
                    }
                    track.codec_data = cc.remaining().to_vec();
                } else if config == fourcc(*b"vpcC") {
                    let rem = cc.remaining();
                    if rem.len() >= 12 && rem[0] == 1 {
                        let depth = rem[6] >> 4;
                        if matches!(depth, 8 | 10 | 12) {
                            track.bits_per_channel = u32::from(depth);
                        }
                        match (rem[6] >> 1) & 0x07 {
                            0 => {
                                track.chroma_siting_horz = 1;
                                track.chroma_siting_vert = 2;
                            }
                            1 => {
                                track.chroma_siting_horz = 1;
                                track.chroma_siting_vert = 1;
                            }
                            _ => {}
                        }
                        if !track.has_color {
                            let (prim, tc, mat) = (rem[7], rem[8], rem[9]);
                            if prim != 2 || tc != 2 {
                                track.has_color = true;
                                track.color_primaries = u16::from(prim);
                                track.transfer_characteristics = u16::from(tc);
                                track.matrix_coefficients = u16::from(mat);
                                track.color_range = if (rem[6] & 0x01) != 0 { 2 } else { 1 };
                            }
                        }
                    }
                } else {
                    track.codec_data = cc.remaining().to_vec();
                }
            } else if ct == fourcc(*b"colr") {
                if cc.has(11) && cc.u32_or_zero() == fourcc(*b"nclx") {
                    track.has_color = true;
                    track.color_primaries = cc.u16_or_zero();
                    track.transfer_characteristics = cc.u16_or_zero();
                    track.matrix_coefficients = cc.u16_or_zero();
                    track.color_range = if (cc.u8_or_zero() >> 7) != 0 { 2 } else { 1 };
                }
            } else if ct == fourcc(*b"mdcv") {
                if cc.has(24) {
                    track.has_mdcv = true;
                    for i in 0..3 {
                        track.display_primaries_x[i] = cc.u16_or_zero();
                        track.display_primaries_y[i] = cc.u16_or_zero();
                    }
                    track.white_point_x = cc.u16_or_zero();
                    track.white_point_y = cc.u16_or_zero();
                    track.max_luminance = cc.u32_or_zero();
                    track.min_luminance = cc.u32_or_zero();
                }
            } else if ct == fourcc(*b"clli") && cc.has(4) {
                track.has_clli = true;
                track.max_cll = cc.u16_or_zero();
                track.max_fall = cc.u16_or_zero();
            }
        });
        update_hdr_flag(track);
    }

    fn parse_stsd(track: &mut TrackInfo, mut stbl: ByteReader<'_>) {
        if !stbl.skip(8) {
            return;
        }
        for_each_box(stbl, |entry, mut se| {
            let config = if entry == fourcc(*b"avc1") || entry == fourcc(*b"avc3") {
                track.codec = Codec::H264;
                fourcc(*b"avcC")
            } else if entry == fourcc(*b"av01") {
                track.codec = Codec::Av1;
                fourcc(*b"av1C")
            } else if entry == fourcc(*b"vp09") {
                track.codec = Codec::Vp9;
                fourcc(*b"vpcC")
            } else {
                0
            };
            if config != 0 {
                Self::parse_video_sample_entry(track, se, config);
            } else if entry == fourcc(*b"mp4a") {
                if !se.skip(16) {
                    return;
                }
                let Some(ch) = se.read_u16() else {
                    return;
                };
                if !se.skip(6) {
                    return;
                }
                let Some(sr) = se.read_u32() else {
                    return;
                };
                track.codec = Codec::Aac;
                track.channels = u32::from(ch);
                track.sample_rate = sr >> 16;
                for_each_box(se, |ct, cc| {
                    if ct == fourcc(*b"esds") {
                        track.codec_data = parse_esds_asc(cc);
                    }
                });
            }
        });
    }

    fn parse_elst(track: &mut TrackInfo, mut e: ByteReader<'_>) {
        let Some(version) = e.read_u8() else {
            return;
        };
        if !e.skip(3) {
            return;
        }
        let Some(count) = e.read_u32() else {
            return;
        };
        let entry_size = if version == 1 { 20usize } else { 12usize };
        let n = (count as usize).min(e.left() / entry_size);
        for _ in 0..n {
            let media_time = if version == 1 {
                if !e.skip(8) {
                    break;
                }
                let Some(mt) = e.read_u64() else {
                    break;
                };
                mt.cast_signed()
            } else {
                if !e.skip(4) {
                    break;
                }
                let Some(mt) = e.read_u32() else {
                    break;
                };
                i64::from(mt.cast_signed())
            };
            if !e.skip(4) {
                break;
            }
            if media_time >= 0 {
                track.media_time = media_time;
                break;
            }
        }
    }

    fn parse_moov(&mut self, moov: &[u8]) -> bool {
        let track = &mut self.track;
        for_each_box(ByteReader::new(moov), |box_type, c| {
            if box_type == fourcc(*b"mvex") {
                for_each_box(c, |t, mut e| {
                    if t != fourcc(*b"trex") || !e.skip(12) {
                        return;
                    }
                    if let Some(d) = e.read_u32() {
                        track.default_duration = d;
                    }
                    if let Some(s) = e.read_u32() {
                        track.default_size = s;
                    }
                    if let Some(fl) = e.read_u32() {
                        track.default_flags = fl;
                    }
                });
            } else if box_type == fourcc(*b"trak") {
                for_each_box(c, |t, trak| {
                    if t == fourcc(*b"edts") {
                        for_each_box(trak, |et, e| {
                            if et == fourcc(*b"elst") {
                                Self::parse_elst(track, e);
                            }
                        });
                    } else if t == fourcc(*b"mdia") {
                        for_each_box(trak, |mt, mut mdia| {
                            if mt == fourcc(*b"mdhd") {
                                let Some(version) = mdia.read_u8() else {
                                    return;
                                };
                                if !mdia.skip(3 + if version == 1 { 16 } else { 8 }) {
                                    return;
                                }
                                if let Some(ts) = mdia.read_u32() {
                                    track.timescale = ts;
                                }
                            } else if mt == fourcc(*b"minf") {
                                for_each_box(mdia, |it, minf| {
                                    if it != fourcc(*b"stbl") {
                                        return;
                                    }
                                    for_each_box(minf, |st, stbl| {
                                        if st == fourcc(*b"stsd") {
                                            Self::parse_stsd(track, stbl);
                                        }
                                    });
                                });
                            }
                        });
                    }
                });
            }
        });
        if self.track.codec == Codec::Unknown
            || self.track.timescale == 0
            || (self.track.codec_data.is_empty()
                && !matches!(self.track.codec, Codec::Vp9 | Codec::Av1))
        {
            "unsupported or incomplete moov".clone_into(&mut self.error);
            return false;
        }
        true
    }

    fn parse_trun(
        &mut self,
        mut c: ByteReader<'_>,
        base: u64,
        next_data_pos: &mut u64,
        has_prev_run: &mut bool,
        defaults: (u32, u32, u32),
        total_samples: &mut u32,
    ) {
        if *total_samples >= MAX_MOOF_SAMPLES {
            return;
        }
        let (Some(vf), Some(mut count)) = (c.read_u32(), c.read_u32()) else {
            return;
        };
        let version = (vf >> 24) as u8;
        let flags = vf & 0x00FF_FFFF;
        let mut data_start = if *has_prev_run { *next_data_pos } else { base };
        if (flags & 0x1) != 0 {
            let Some(off_raw) = c.read_u32() else {
                return;
            };
            let data_offset = i64::from(off_raw.cast_signed());
            if data_offset < 0 {
                let neg = data_offset.unsigned_abs();
                let Some(sub) = base.checked_sub(neg) else {
                    return;
                };
                data_start = sub;
            } else {
                let Some(add) = base.checked_add(data_offset.cast_unsigned()) else {
                    return;
                };
                data_start = add;
            }
        }
        let (def_duration, def_size, def_flags) = defaults;
        let mut first_flags = def_flags;
        if (flags & 0x4) != 0 {
            let Some(ff) = c.read_u32() else {
                return;
            };
            first_flags = ff;
        }
        let entry_bytes = usize::from((flags & 0x100) != 0) * 4
            + usize::from((flags & 0x200) != 0) * 4
            + usize::from((flags & 0x400) != 0) * 4
            + usize::from((flags & 0x800) != 0) * 4;
        let budget = MAX_MOOF_SAMPLES - *total_samples;
        count = trun_sample_cap(c.left(), entry_bytes, count, budget);
        if self.active_runs == self.runs.len() {
            self.runs.push(Run::default());
        }
        let run = &mut self.runs[self.active_runs];
        self.active_runs += 1;
        run.data_start = data_start;
        run.samples.clear();
        run.samples.reserve(count as usize);
        let mut run_bytes = 0u64;
        for i in 0..count {
            let duration = if (flags & 0x100) != 0 {
                c.u32_or_zero()
            } else {
                def_duration
            };
            let size = if (flags & 0x200) != 0 {
                c.u32_or_zero()
            } else {
                def_size
            };
            let Some(nb) = run_bytes.checked_add(u64::from(size)) else {
                break;
            };
            run_bytes = nb;
            let sample_flags = if (flags & 0x400) != 0 {
                c.u32_or_zero()
            } else if i == 0 && (flags & 0x4) != 0 {
                first_flags
            } else {
                def_flags
            };
            let cto_raw = if (flags & 0x800) != 0 {
                c.u32_or_zero()
            } else {
                0
            };
            let cto = if version == 0 {
                cto_raw.min(i32::MAX.cast_unsigned()).cast_signed()
            } else {
                cto_raw.cast_signed()
            };
            run.samples.push(RunSample {
                duration,
                size,
                flags: sample_flags,
                cto,
            });
        }
        #[allow(clippy::cast_possible_truncation)]
        {
            *total_samples += run.samples.len() as u32;
        }
        *next_data_pos = run.data_start.saturating_add(run_bytes);
        *has_prev_run = true;
    }

    fn parse_moof(&mut self, moof: &[u8], moof_start: u64) -> bool {
        self.active_runs = 0;
        let mut total_samples = 0u32;
        for_each_box(ByteReader::new(moof), |box_type, traf| {
            if box_type != fourcc(*b"traf") {
                return;
            }
            let mut base = moof_start;
            let mut next_data_pos = moof_start;
            let mut has_prev_run = false;
            let mut def_duration = self.track.default_duration;
            let mut def_size = self.track.default_size;
            let mut def_flags = self.track.default_flags;
            for_each_box(traf, |t, mut c| {
                if t == fourcc(*b"tfhd") {
                    let (Some(vf), Some(_track_id)) = (c.read_u32(), c.read_u32()) else {
                        return;
                    };
                    let flags = vf & 0x00FF_FFFF;
                    if (flags & 0x1) != 0 {
                        let Some(b) = c.read_u64() else {
                            return;
                        };
                        base = b;
                        next_data_pos = b;
                    }
                    if (flags & 0x2) != 0 && !c.skip(4) {
                        return;
                    }
                    if (flags & 0x8) != 0 {
                        let Some(d) = c.read_u32() else {
                            return;
                        };
                        def_duration = d;
                    }
                    if (flags & 0x10) != 0 {
                        let Some(s) = c.read_u32() else {
                            return;
                        };
                        def_size = s;
                    }
                    if (flags & 0x20) != 0
                        && let Some(fl) = c.read_u32()
                    {
                        def_flags = fl;
                    }
                } else if t == fourcc(*b"tfdt") {
                    let Some(version) = c.read_u8() else {
                        return;
                    };
                    if !c.skip(3) {
                        return;
                    }
                    if version == 1 {
                        if let Some(dts) = c.read_u64() {
                            self.next_dts = dts;
                        }
                    } else if let Some(dts) = c.read_u32() {
                        self.next_dts = u64::from(dts);
                    }
                } else if t == fourcc(*b"trun") {
                    self.parse_trun(
                        c,
                        base,
                        &mut next_data_pos,
                        &mut has_prev_run,
                        (def_duration, def_size, def_flags),
                        &mut total_samples,
                    );
                }
            });
        });
        self.active_runs > 0
    }

    fn can_stream_runs(&self, payload_start: u64, mdat_end: u64) -> bool {
        let mut cursor = payload_start;
        for run in &self.runs[..self.active_runs] {
            let mut at = run.data_start;
            if at < cursor || at > mdat_end {
                return false;
            }
            for rs in &run.samples {
                let sz = u64::from(rs.size);
                if sz > mdat_end - at {
                    return false;
                }
                at += sz;
            }
            cursor = at;
        }
        true
    }

    fn stream_mdat(&mut self, mdat_end: u64, initial_dts: u64, sink: &mut dyn SampleSink) -> bool {
        let mut streamed_any = false;
        let mut batch_count = 0usize;
        let has_batch = sink.has_batch_cb();
        let steady_limit = if self.track.codec.is_video() {
            STREAM_BATCH
        } else {
            STREAM_BATCH_AUDIO
        };
        let first_limit = if self.track.codec.is_video() { 1 } else { 2 };
        for run_idx in 0..self.active_runs {
            let data_start = self.runs[run_idx].data_start;
            if data_start > self.src.offset()
                && !self.src.skip_bytes(data_start - self.src.offset())
            {
                if !streamed_any {
                    sink.rollback();
                    self.next_dts = initial_dts;
                }
                self.active_runs = 0;
                "truncated box".clone_into(&mut self.error);
                return false;
            }
            let sample_count = self.runs[run_idx].samples.len();
            for s_idx in 0..sample_count {
                let rs = self.runs[run_idx].samples[s_idx];
                let pts = compute_sample_pts(self.next_dts, rs.cto, self.track.media_time);
                let pts_ms = scale_ticks_to_ms(pts, self.track.timescale);
                let duration_ms = scale_ticks_to_ms(i64::from(rs.duration), self.track.timescale);
                let key = (rs.flags & 0x0001_0000) == 0;
                let ok = sink.emit_sample_with(
                    rs.size as usize,
                    pts_ms,
                    duration_ms,
                    key,
                    &mut |dst: &mut [u8]| self.src.read_bytes(dst) == dst.len(),
                );
                if !ok {
                    if !streamed_any {
                        sink.rollback();
                        self.next_dts = initial_dts;
                    }
                    self.active_runs = 0;
                    "truncated box".clone_into(&mut self.error);
                    return false;
                }
                self.next_dts = self.next_dts.wrapping_add(u64::from(rs.duration));
                batch_count += 1;
                let batch_limit = if self.first_sample_flushed {
                    steady_limit
                } else {
                    first_limit
                };
                if has_batch && batch_count >= batch_limit {
                    self.first_sample_flushed = true;
                    streamed_any = true;
                    if !sink.flush_batch(batch_count) {
                        self.active_runs = 0;
                        return false;
                    }
                    batch_count = 0;
                }
            }
        }
        if mdat_end > self.src.offset() && !self.src.skip_bytes(mdat_end - self.src.offset()) {
            if !streamed_any {
                sink.rollback();
                self.next_dts = initial_dts;
            }
            self.active_runs = 0;
            "truncated box".clone_into(&mut self.error);
            return false;
        }
        if batch_count > 0 {
            self.first_sample_flushed = true;
        }
        self.active_runs = 0;
        true
    }

    fn emit_buffered_mdat(
        &mut self,
        payload_start: u64,
        initial_dts: u64,
        sink: &mut dyn SampleSink,
    ) -> bool {
        let Some(buf_end) = payload_start.checked_add(self.frag_buf.len() as u64) else {
            self.active_runs = 0;
            "sample outside mdat".clone_into(&mut self.error);
            return false;
        };
        for run_idx in 0..self.active_runs {
            let mut at = self.runs[run_idx].data_start;
            let sample_count = self.runs[run_idx].samples.len();
            for s_idx in 0..sample_count {
                let rs = self.runs[run_idx].samples[s_idx];
                let sz = u64::from(rs.size);
                if at < payload_start || at > buf_end || sz > buf_end - at {
                    sink.rollback();
                    self.next_dts = initial_dts;
                    self.active_runs = 0;
                    "sample outside mdat".clone_into(&mut self.error);
                    return false;
                }
                #[allow(clippy::cast_possible_truncation)]
                let off = (at - payload_start) as usize;
                let end = off + rs.size as usize;
                let pts = compute_sample_pts(self.next_dts, rs.cto, self.track.media_time);
                let pts_ms = scale_ticks_to_ms(pts, self.track.timescale);
                let duration_ms = scale_ticks_to_ms(i64::from(rs.duration), self.track.timescale);
                let key = (rs.flags & 0x0001_0000) == 0;
                let src_slice = &self.frag_buf[off..end];
                if !sink.emit_sample_with(
                    src_slice.len(),
                    pts_ms,
                    duration_ms,
                    key,
                    &mut |dst: &mut [u8]| {
                        dst.copy_from_slice(src_slice);
                        true
                    },
                ) {
                    sink.rollback();
                    self.next_dts = initial_dts;
                    self.active_runs = 0;
                    "sample emit failed".clone_into(&mut self.error);
                    return false;
                }
                self.next_dts = self.next_dts.wrapping_add(u64::from(rs.duration));
                at += sz;
            }
        }
        self.first_sample_flushed = true;
        self.active_runs = 0;
        if self.frag_buf.capacity() > 256 * 1024 {
            self.frag_buf = Vec::new();
        }
        true
    }

    pub fn read_fragment(&mut self, sink: &mut dyn SampleSink) -> bool {
        loop {
            let (box_type, box_start, payload_start, payload, from_pending) = if self.has_pending {
                self.has_pending = false;
                std::mem::swap(&mut self.frag_buf, &mut self.pending);
                (
                    self.pending_type,
                    self.pending_start,
                    self.pending_payload_start,
                    self.frag_buf.len() as u64,
                    true,
                )
            } else {
                let start = self.src.offset();
                let Some((t, p)) = self.read_box_header() else {
                    return false;
                };
                (t, start, self.src.offset(), p, false)
            };

            if box_type == fourcc(*b"moof") {
                if !from_pending {
                    let mut tmp = std::mem::take(&mut self.frag_buf);
                    let ok = payload <= MAX_META_BYTES
                        && self.read_exact_box(&mut tmp, payload, MAX_META_BYTES);
                    self.frag_buf = tmp;
                    if !ok {
                        let msg = if payload > MAX_META_BYTES {
                            "box too large"
                        } else {
                            "truncated box"
                        };
                        msg.clone_into(&mut self.error);
                        return false;
                    }
                }
                let moof = std::mem::take(&mut self.frag_buf);
                let ok = self.parse_moof(&moof, box_start);
                self.frag_buf = moof;
                if !ok {
                    "moof without trun".clone_into(&mut self.error);
                    return false;
                }
            } else if box_type == fourcc(*b"mdat") && self.active_runs > 0 {
                let Some(mdat_end) = payload_start.checked_add(payload) else {
                    "box too large".clone_into(&mut self.error);
                    return false;
                };
                if payload > MAX_BOX_BYTES {
                    "box too large".clone_into(&mut self.error);
                    return false;
                }
                let initial_dts = self.next_dts;
                if !from_pending && self.can_stream_runs(payload_start, mdat_end) {
                    return self.stream_mdat(mdat_end, initial_dts, sink);
                }
                if !from_pending {
                    let mut tmp = std::mem::take(&mut self.frag_buf);
                    let ok = self.read_exact_box(&mut tmp, payload, MAX_BOX_BYTES);
                    self.frag_buf = tmp;
                    if !ok {
                        "truncated box".clone_into(&mut self.error);
                        return false;
                    }
                }
                return self.emit_buffered_mdat(payload_start, initial_dts, sink);
            } else if !from_pending && !self.src.skip_bytes(payload) {
                "truncated box".clone_into(&mut self.error);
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

    fn make_box(tag: [u8; 4], payload: &[u8]) -> Vec<u8> {
        let mut out = Vec::with_capacity(8 + payload.len());
        let total = u32::try_from(8 + payload.len()).expect("box fits u32");
        out.extend_from_slice(&total.to_be_bytes());
        out.extend_from_slice(&tag);
        out.extend_from_slice(payload);
        out
    }

    #[allow(clippy::similar_names)]
    fn synthetic_fmp4() -> Vec<u8> {
        let mut avcc = vec![0x01, 0x64, 0x00, 0x28];
        let mut colr = Vec::new();
        colr.extend_from_slice(b"nclx");
        colr.extend_from_slice(&9u16.to_be_bytes()); // BT.2020
        colr.extend_from_slice(&16u16.to_be_bytes()); // PQ
        colr.extend_from_slice(&9u16.to_be_bytes());
        colr.push(0x00); // limited range

        let mut avc1 = vec![0u8; 24];
        avc1.extend_from_slice(&1920u16.to_be_bytes());
        avc1.extend_from_slice(&1080u16.to_be_bytes());
        avc1.extend_from_slice(&[0u8; 50]);
        avc1.extend_from_slice(&make_box(*b"avcC", &avcc));
        avc1.extend_from_slice(&make_box(*b"colr", &colr));
        avcc.clear();

        let mut stsd = vec![0u8; 8];
        stsd.extend_from_slice(&make_box(*b"avc1", &avc1));
        let stbl = make_box(*b"stbl", &make_box(*b"stsd", &stsd));
        let minf = make_box(*b"minf", &stbl);
        let mut mdhd = vec![0u8; 12];
        mdhd.extend_from_slice(&90_000u32.to_be_bytes());
        let mut mdia = make_box(*b"mdhd", &mdhd);
        mdia.extend_from_slice(&minf);
        let trak = make_box(*b"trak", &make_box(*b"mdia", &mdia));

        let mut trex = vec![0u8; 12];
        trex.extend_from_slice(&3000u32.to_be_bytes()); // 30 fps @ 90 kHz
        trex.extend_from_slice(&0u32.to_be_bytes());
        trex.extend_from_slice(&0u32.to_be_bytes());
        let mvex = make_box(*b"mvex", &make_box(*b"trex", &trex));

        let mut moov_p = trak;
        moov_p.extend_from_slice(&mvex);
        let moov = make_box(*b"moov", &moov_p);

        // Build moof + mdat (2 samples of 4 and 6 bytes).
        let payload_bytes = b"ABCD012345";
        let mdat = make_box(*b"mdat", payload_bytes);
        let tfhd = make_box(*b"tfhd", &[0, 0, 0, 0, 0, 0, 0, 1]);
        // trun: flags = data_offset (0x1) | sample_size (0x200) | sample_flags (0x400)
        // We compute moof size first to set data_offset = moof_size + 8.
        let trun_payload_len = 4 + 4 + 4 + 2 * 8;
        let traf_len = 8 + tfhd.len() + (8 + trun_payload_len);
        let moof_len = 8 + traf_len;
        let data_offset = u32::try_from(moof_len + 8).expect("offset fits u32");

        let mut trun_p = Vec::new();
        trun_p.extend_from_slice(&0x0000_0601u32.to_be_bytes());
        trun_p.extend_from_slice(&2u32.to_be_bytes());
        trun_p.extend_from_slice(&data_offset.to_be_bytes());
        trun_p.extend_from_slice(&4u32.to_be_bytes());
        trun_p.extend_from_slice(&0u32.to_be_bytes()); // keyframe
        trun_p.extend_from_slice(&6u32.to_be_bytes());
        trun_p.extend_from_slice(&0x0001_0000u32.to_be_bytes()); // non-keyframe
        let mut traf_p = tfhd;
        traf_p.extend_from_slice(&make_box(*b"trun", &trun_p));
        let moof = make_box(*b"moof", &make_box(*b"traf", &traf_p));

        let mut file = make_box(*b"ftyp", b"isom");
        file.extend_from_slice(&moov);
        file.extend_from_slice(&moof);
        file.extend_from_slice(&mdat);
        file
    }

    #[test]
    fn fmp4_parses_header_hdr_and_streams_samples() {
        let data = synthetic_fmp4();
        let mut d = RustDemuxer::open_sniffed(Box::new(SliceSource::new(data)));
        assert!(d.read_header(), "err={}", d.error());
        let t = d.track();
        assert_eq!(t.codec, Codec::H264);
        assert_eq!(t.width, 1920);
        assert_eq!(t.height, 1080);
        assert_eq!(t.fps_num, 30);
        assert_eq!(t.fps_den, 1);
        assert!(t.has_color);
        assert!(t.has_hdr);
        assert_eq!(t.transfer_characteristics, 16);

        let mut sink = VecSink::default();
        assert!(d.read_fragment(&mut sink), "err={}", d.error());
        assert_eq!(sink.samples.len(), 2);
        assert_eq!(sink.samples[0].data, b"ABCD");
        assert_eq!(sink.samples[0].pts_ms, 0);
        assert_eq!(sink.samples[0].duration_ms, 33);
        assert!(sink.samples[0].key);
        assert_eq!(sink.samples[1].data, b"012345");
        assert_eq!(sink.samples[1].pts_ms, 33);
        assert!(!sink.samples[1].key);
        assert!(!d.read_fragment(&mut sink));
    }

    #[test]
    fn fmp4_rejects_corrupt_and_truncated_boxes() {
        let mut d = RustDemuxer::open_sniffed(Box::new(SliceSource::new(vec![
            0, 0, 0, 4, b'm', b'o', b'o', b'v',
        ])));
        assert!(!d.read_header());
        assert_eq!(d.error(), "bad box size");
    }

    #[test]
    fn fmp4_fuzz_mutations_and_random_inputs_never_panic() {
        let base = synthetic_fmp4();

        // Truncate at every byte boundary.
        for cut in 0..=base.len() {
            let mut d = RustDemuxer::open_sniffed(Box::new(SliceSource::new(base[..cut].to_vec())));
            if d.read_header() {
                let mut sink = VecSink::default();
                let _ = d.read_fragment(&mut sink);
            }
        }

        // Single-byte corruptions across header and fragment fields (sizes, counts, flags).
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

        // Deterministic PRNG fMP4-prefixed inputs.
        let mut rng = 0x9E37_79B9_7F4A_7C15u64;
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
            let mut buf = Vec::with_capacity(n + 16);
            buf.extend_from_slice(&[0, 0, 0, 12, b'f', b't', b'y', b'p', b'i', b's', b'o', b'm']);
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
    use super::Fmp4Reader;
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
    fn proof_fmp4_read_header_and_fragment_no_panic() {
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
        let mut reader = Fmp4Reader::new(src);
        if reader.read_header() {
            let mut sink = CountingSink { count: 0 };
            let _ = reader.read_fragment(&mut sink);
        }
    }
}
