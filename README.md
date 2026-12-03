<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="branding/forgetube-mark-dark.png">
    <img src="branding/forgetube-mark-light.png" width="128" alt="forgetube logo">
  </picture>
</p>

<h1 align="center">forgetube</h1>

<p align="center">
  <b>A rebuilt, zero-bloat native YouTube client for Samsung Smart TVs (Tizen 10+)</b><br>
  Engineered for reference video clarity, studio-clean 48 kHz audio, instant responsiveness, and an uninterrupted couch experience.<br>
  <sub>Forked from <a href="https://github.com/IIyn/omegatube">IIyn/omegatube</a> — kept the spirit, replaced almost everything else. Independent project, not affiliated with Google, YouTube, or Samsung.</sub>
</p>

---

## Contents

- [Why forgetube Exists](#why-forgetube-exists)
- [forgetube vs Original OmegaTube](#forgetube-vs-original-omegatube)
- [Built for Watching Videos](#built-for-watching-videos)
  - [Picture and Hardware Decoding](#picture-and-hardware-decoding)
  - [Audiophile C++ Float Audio Pipeline and Bluetooth Sync](#audiophile-c-float-audio-pipeline-and-bluetooth-sync)
  - [Player UX Made for the Big Screen](#player-ux-made-for-the-big-screen)
  - [Ad-Free, Sponsor-Free, and Personal](#ad-free-sponsor-free-and-personal)
- [Speed and Architecture Under the Hood](#speed-and-architecture-under-the-hood)
- [Install on Your TV](#install-on-your-tv)
- [Install with Apps2Samsung](#install-with-apps2samsung)
- [Troubleshooting](#troubleshooting)
- [Reporting a Bug](#reporting-a-bug)
- [Contributing](#contributing)
- [Credits and License](#credits-and-license)

---

## Why forgetube Exists

**forgetube** started as a fork of [IIyn/omegatube](https://github.com/IIyn/omegatube) with a simple rule: treat your TV like modern 2026 hardware, not a Tizen 5.5 museum exhibit.

Instead of wrapping YouTube's sluggish web player in a TV browser—or carrying legacy workarounds for decade-old firmware—**forgetube** pairs a native GPU-accelerated **Tizen 10 NUI** interface with a **C++20 / ARMv8 NEON** media core that decodes, cleans, and feeds streams directly into Samsung's hardware pipelines.

You press play, the video starts cleanly, the picture looks crisp, the sound stays uncolored and dead-on synced, and the interface gets out of your way.

---

## forgetube vs Original OmegaTube

Much love to [IIyn/omegatube](https://github.com/IIyn/omegatube) for proving a native YouTube app on Samsung TVs could exist without a browser. That said, living on the original fork felt like driving a sports car with the handbrake on:

| Experience | Original `IIyn/omegatube` | `forgetube` |
| --- | --- | --- |
| **Target Platform** | Stretched across Tizen 5.5–9.0 with runtime ELF-loader hacks, glibc shims, and legacy API 6 fallbacks | Laser-focused on **Tizen 10+ (`.NET 8`, ARMv8-A Cortex-A72 / NQ4 AI Gen2, tuned for Samsung S85H)** — zero legacy shims, zero dead fallback baggage |
| **Home and Chrome** | Heavy carousel/preview scaffolding, bitmap `round_mask.png` alpha masks, disk feed caches, and blocking startup checks | Stripped **~2,100+ lines** of heavy preview/theme bloat (`Hero`, `PreviewRing`, `Backdrop`); native **GPU `CornerRadius`** + crisp **skeleton loading placeholders** |
| **Audio** | Hands compressed YouTube audio straight to the TV and hopes for the best; Bluetooth headphones drift out of sync | Full **C++ floating-point DSP pipeline** (Opus 1.6.1 w/ HF phase preservation + FAAD2, 160-tap sinc resampling, `loudnessDb` + **gated ITU-R BS.1770-5 parabolic `4×` true-peak auto-headroom**, **ADAA2** soft-peak guard, harmonic-plus-diffuse HF restoration, **64B Write-Streaming `S32LE`** / `S24LE` / **48 kHz ISO 226:2023 3-tap `S16LE`**) + **automatic Original track selection** and **BlueZ A2DP & HDMI/ARC lip-sync** |
| **Video and HDR** | Missed progressive-scan flags, rounded framerates to integers, sized 1080p decoders at 1080p tiers, skipped VP9-in-MP4, and suffered `ESMatroskaColor` / SDR false-HDR bugs | **Efficiency-weighted AV1 vs VP9** ranking (`averageBitrate`, H.264 fallback-only), **exact rational FPS (`23.976`/`29.97`/`59.94`)**, **SDR & HDR10/HLG colorimetry + chroma siting**, **VP9-in-MP4 & WebM AV1**, **4K UHD decoder tier for 1080p**, **`VIDEO_SCAN_PROGRESSIVE`** unlocking Samsung's AI upscaler (`DVDE0`), and dimmed OSD during HDR |
| **Comments and Browse While Watching** | Pushed comments inline *below* the player so reading replies meant scrolling off the video | **100% full-screen video** with a **70 / 30 side-by-side** scrollable comments, description, and selectable video chapters overlay |
| **Seeking and Controls** | Fixed step jumps, jumpy seekbar playhead snap-back, and extra skip buttons cluttering the bar | **Reverse-logarithmic acceleration** (up to `10x` over 10s), **non-snapping seekbar**, **seekbar chapter markers + opt-in blue chapter-jump mode**, atomic seek spinner on frame, and compact Material-inspired controls |
| **Startup and Requests** | Repeated `youtube.com` `visitorData` fetches per video, sequential metadata/track requests, and startup GitHub release polling | **Shared `visitorData` cache**, **60s DNS + TLS resumption + HTTP Keep-Alive + ARMv8 CRC32/NEON-accelerated gzip**, **self-validated QuickJS bytecode caching**, **scoped instant cancellation**, off-UI splash init, and **parallel** track/details/SponsorBlock fetching |

In short: the original got YouTube on the TV; **forgetube** makes you actually want to stay on it for four hours straight.

---

## Built for Watching Videos

### Picture and Hardware Decoding

- **Efficiency-Weighted AV1 vs VP9 Ranking:** Defaults to **AV1** (`av01, vp9, avc1`), prioritizing **60fps** and **1080p Premium** high-bitrate streams. Uses YouTube's true 2-pass `averageBitrate` to weigh AV1 against VP9 so a bitrate-starved encode automatically upgrades to the cleaner stream while keeping **H.264** strictly fallback-only unless explicitly selected as priority in Settings.
- **Exact Rational Framerates (`num/den`):** Extracts true container frame rates (`23.976`, `29.97`, `59.94`, `24`, `30`, `60`) directly from MP4 `mdhd`/`trun` and WebM `DefaultDuration` and passes exact rational timing to `ESPlayer`—eliminating integer-rounded pull-down judder on `1000/1001` cinema and broadcast content.
- **Unlocks Your Panel's Upscaler & Tier:** Marks streams with `VIDEO_SCAN_PROGRESSIVE` (`esplusplayer_set_video_scan_type`) to engage Samsung's progressive **DVDE0 AI decoder**, and provisions at least a **4K UHD (`3840x2160`)** decoder/scaler tier even for 1080p video so upscaled HD content doesn't get downgraded to a lower scaler path.
- **Bit-Exact SDR & HDR10/HLG Colorimetry + Chroma Siting:** Preserves original color grading untouched while forwarding exact MP4 (`colr`, `vpcC`) and WebM (`Colour`, `av1C`) primaries, matrix, transfer, bit depth, and **4:2:0 chroma siting** to `ESPlayer` for both **SDR** (accurate **BT.709 / BT.601**, zero false HDR) and **HDR10 / HLG** (authentic **MDCV / CLLI** metadata with a clean 1,000-nit / BT.2020 fallback when omitted).
- **Container & Format Flexibility:** Supports **VP9-in-MP4** and **WebM AV1 (`av1C` parsed/stripped)** alongside WebM VP9, MP4 AV1, and H.264 MP4, with a hardware-filtered quality selector capped at **2160p (4K)** (never offering unplayable 8K variants) showing resolution, fps, codec, and HDR badges.
- **HDR-Considerate OSD:** Automatically dims NUI overlay brightness and opacity during HDR playback (detected from both InnerTube and container metadata) so pausing in a dark room never blasts your eyes with peak-white menus.

### Audiophile C++ Float Audio Pipeline and Bluetooth Sync

Instead of letting a compressed stream hit unknown TV post-processing or dynamic volume pumping (`DRC` off, zero TV DSP suites, zero EQ coloration), `forgetube` decodes and refines audio in a zero-UI **64-bit/32-bit C++ DSP pipeline** inside `libomegacore.so`, falling back automatically to TV hardware passthrough if a model ever rejects raw PCM:

- **Pure Software Decode (`Opus 1.6.1` + `FAAD2 2.11.4`):** Native **48 kHz Opus** and **AAC** floating-point decode compiled with inlined ARMv8 NEON intrinsics (`OPUS_PRESUME_NEON`), hardware FMA (`-ffp-contract=fast`), FAAD2 FPU register retention (`-fno-float-store`), RFC 7845 `OpusHead` pre-skip/gain handling, **`OPUS_SET_PHASE_INVERSION_DISABLED(1)`** to keep stereo high frequencies phase-consistent for mono/center/ARC upmixers, and DRC disabled so dynamics remain untouched.
- **Zero-Coloration Linear Normalization & True-Peak Auto-Headroom:** Uses YouTube's embedded `audioConfig.loudnessDb` metadata for linear attenuation (`>= 1.0 dB` base pad) paired with **signal-gated ITU-R BS.1770-5 `4×` polyphase true-peak auto-headroom** with **3-point parabolic sub-sample peak refinement** (`-0.50 dBTP` ceiling, `10 s` hold + `+0.10 dB/s` release, zero dynamic pumping) and a **centered 2nd-order Antiderivative-Antialiased (`ADAA2`) cubic soft-knee peak guard** on emergency `> 0.995` spikes (keeping linear samples `<= 0.995` bit-exact). A two-level $\ell_1$-norm pre-gate writes **0 scratch L1D cache lines** on normal frames, while a `6`-sample chunk-boundary lookahead and dual-accumulator NEON FIR catch hot inter-sample overs before they reach DAC or Bluetooth stages.
- **Mastering-Grade Sample Rate Conversion:** `44.1 -> 48 kHz` runs through a **160-tap double-precision Kaiser polyphase sinc resampler** (`beta = 12.6`, exact `160:147` stepping) with a **planar NEON 2-sample fused `vextq_f32` loop** tailored for Cortex-A72's Load pipe, while native `48 kHz` streams run a clean `1:1` bypass.
- **Signal-Gated HF Spectral Band Extension (SBR/DSEE Style):**
  - Strictly additive (`dry + HF residual`) in a tight **256-pt (`5.33 ms` window, `4.0 ms` latency) 75%-overlap Hann WOLA** engine backed by a **mirrored planar ring buffer**, **4-wide planar NEON FFT & stereo unpack**, and branchless `fast_log2f` envelope math—everything below cutoff stays **100% dry and bit-faithful**.
  - Completely **inactive** on native **HE-AAC SBR** (`SBR_UPSAMPLED` / `SBR_DOWNSAMPLED`) and full-band **48 kHz Opus**—with a **zero-work idle bypass** (`46.875 Hz` steady-state probe, zero OLA copies/adds) verified by slope analysis before touching a single sample.
  - Activates only on genuine codec brickwalls (`16 kHz` AAC / AAC-transcoded Opus) or `12 kHz` Opus Superwideband (`OPUS_BANDWIDTH_SUPERWIDEBAND`), using **stereo-linked 4-subband envelope extrapolation** with downward curvature tracking and **power-complementary existing-HF capping** so stereo panning stays locked and surviving real HF is never double-stacked.
  - Synthesizes missing highs via **orthogonal Harmonic-plus-Diffuse blending** driven by **Spectral Flatness (`SFM`)**: tonal material gets **phase-locked `2×` octave transposition** (true integer harmonics instead of inharmonic shifts), while air/cymbals blend smoothly into **stationary per-bin all-pass phase dispersion** (eliminating WOLA hop cancellation), alongside **HF transient flux weighting** and a **6–10 kHz Speech Sibilance Guard** that fast-ducks harsh `"S"` and `"T"` fricatives in 12 ms.
- **Precision PCM Output & Packet-Aware Fallback:** Probes `S32LE` (**branchless 16-wide `64B` full-cache-line NEON Write-Streaming** with NEON gain ramps into **`64B`-aligned uninitialized `PcmBuffer` slabs** and **ARM FPSCR Flush-to-Zero**) `-> S24LE` (TPDF dithered) `-> S16LE` (**Lipshitz TPDF + `48 kHz`-calibrated ISO 226:2023 3-tap psychoacoustic noise shaping**) in pooled `20 ms` (`960`-frame) ESPlayer packets with a read-cursor output FIFO, uses demux-aware prepare timeouts (`1.2–2.5 s` PCM probe) so slow network starts never drop the DSP, caches the winning format per session, and latches HW compressed passthrough only on genuine hardware refusal.
- **Automatic Bluetooth & HDMI/ARC Soundbar Lip-Sync:** Declares `SOUND_STREAM_TYPE_MEDIA` for proper TV audio routing, checks live **BlueZ `MediaTransport1.Delay`** only for actively streaming Bluetooth transports (ignoring idle pairings so TV/HDMI never gets a false +180 ms shift), applies sync offsets from **packet 0**, and supports configurable **HDMI / ARC Soundbar Delay** in Settings.

### Player UX Made for the Big Screen

- **Video First, Always:** Compact bottom controls fade out automatically, leaving zero chrome during playback.
- **70 / 30 Split Comments, Description & Chapters:** Open descriptions, comments and replies, or **selectable video chapters** (extracted from YouTube's structured and auto-generated chapter markers with creator description timestamp fallback) in a crisp **30% right-hand panel** while the video stays **100% visible** on the left.
- **Smart Seeking That Feels Instant:**
  - **Reverse-logarithmic seek acceleration** ramps smoothly up to **`10x`** as you hold Left/Right over 10 seconds, keeping micro-skips precise and long scrubs fast.
  - Seekbar playhead appears cleanly when focused and **never snaps back** to the old timestamp mid-seek.
  - Shows a crisp loading spinner directly over the video frame while priming a seek (`120 ms` pre-seek DSP & MDCT warm-up for click-free resumes).
  - **Seekbar Chapters & Opt-In Blue Chapter Mode:** Displays chapter dividers on the progress bar when available while keeping normal Left/Right seeking unaffected; press **OK** on the seekbar to switch it to **Blue Chapter Mode** with a floating chapter info pill above the active segment, use Left/Right to step between chapters, **OK** to jump, or **Back** to return to the regular seekbar.
- **Thoughtful Quick Controls:** Auto-hidden native **Chapters** timestamp button beside Description, per-video **Autoplay toggle** right beside captions (without overwriting your global setting), **Audio Track** selector right beside Quality that defaults automatically to the **Original** audio track (avoiding unintended auto-dubbed tracks) with clear language/original labels, clean **read-only like-count badge** beside Channel/Subscribe, loop mode, variable playback speed, and playlist **"Play Next"** countdown.
- **TV Keyboard & Voice Dictation:** Native Tizen `TextField` integration gives you full TV on-screen keyboard (`IME Done`) and remote mic voice search out of the box.
- **Live Stats for Nerds:** Clean 4-line telemetry overlay showing resolution, exact rational fps (`23.976`, `59.94`), video codec with **live 1-second rolling + average stream bitrate (`live / avg kb/s`)**, audio codec & DSP output format (`PCM32+HF16` / `HW`), container & SDR/HDR colorimetry (`SDR BT.709 8b tv`, `HDR PQ BT.2020 10b`), InnerTube client, app version, **live negotiated TLS cipher & HW crypto status (`TLS1.3 AES-128-GCM (HW)`)**, video/audio buffer lead, dropped frames/stalls/errors, **detected ARM core & crypto tag (`4xA72+aes`)**, app & system CPU % with live clock speed, and system/app/GC RAM.

### Ad-Free, Sponsor-Free, and Personal

- **Uninterrupted Streams:** Direct DASH/MP4/WebM streaming with automatic expiring URL refresh (`403`/`410`) means zero pre-roll, mid-roll, or overlay ad breaks.
- **Built-In SponsorBlock:** Auto-skip or one-click skip sponsors, self-promotions, intros, outros, previews, fillers, and interaction reminders—with colored segments right on the seekbar.
- **Google Account Sync + Multi-Account Switching:** Sign in via QR code to access Home, **personalized TV Watch Next** shelves & organic autoplay suggestions, Subscriptions, History, Likes, synced watch progress, Playlists, and Channels—with one-click switching between profiles.

---

## Speed and Architecture Under the Hood

| Layer | Technology | What It Owns |
| --- | --- | --- |
| **UI Shell** (`app/ForgeTube`) | C# / .NET 8 (`net8.0-tizen10.0`, API 10.0, `TieredPGO=false`, non-concurrent GC) | Native `Tizen.NUI` screens, GPU shaders, remote focus, BlueZ / IME bindings, binary FFI / `delegate* unmanaged` P/Invoke, settings, and `.tpk` packaging. |
| **Media & DSP Core** (`core`) | C++20 (`libomegacore.so`, Cortex-A72 `-march=armv8-a+crc -mthumb -O3` + LTO + ARMv8 Crypto/CRC32/NEON) | InnerTube client (`yyjson` arena parser), Mbed TLS 4.1.2 HW AES-GCM + self-validated QuickJS-ng EJS solver, zero-copy MP4/WebM demuxers, planar NEON Opus/FAAD2 DSP pipeline, SponsorBlock, and `libesplusplayer.so` integration. |

Key engineering optimizations baked across both layers:

- **Instant Splash Handoff:** `AppConfig`, `libomegacore.so` loading, `LocalStore` history, and Mozilla CA (`cacert.pem`) parsing all warm up off the UI thread while the splash screen displays cleanly (`250 ms` min hold). Zero GitHub release polling on launch, and `remote-config.json` refreshes strictly *after* Home finishes loading.
- **Hardware TLS 1.3, Shared `visitorData` & Adaptive Range Streaming:** Prefers hardware-accelerated **`TLS1.3 AES-128-GCM-SHA256`** (`AES-CE` + `PMULL` + `SHA-256`) compiled with hidden visibility and `-O3`, reuses warm TLS sockets across resume/range fetches, caches `visitorData` and comments continuation tokens across calls while **omitting anonymous `visitorData` on signed-in OAuth `/player` calls**, and pairs a **60s in-memory DNS cache**, **Mbed TLS session resumption**, **persistent HTTP Keep-Alive pooling**, **ARMv8 CRC32 + NEON PMULL hardware-accelerated `zlib`** (`crc32` / `adler32`) for `gzip`, **refresh-latency-excluded `403`/`410` stream recovery (`1.5 s` direct / `5 s` deciphered `TVHTML5` budget)** with `VISIONOS -> ANDROID_VR -> TVHTML5` fallback, **scoped cooperative cancellation** (`CancelToken` / `AsyncScope` aborting in-flight sockets immediately on navigation without poisoning the Keep-Alive pool or cancelling shared single-flight fetches), **adaptive 4 MB → 8 MB `RangeReader` chunk scaling**, and **1-second-left Watch Next preloading (`omega_yt_preload`)** with in-flight CV deduplication.
- **True Parallelism Everywhere:** Video and audio tracks open, TLS-handshake, and parse `moov`/EBML headers concurrently; `Client::details()` fetches WEB metadata and signed-in TV subscription state in parallel; `PlayerScreen` launches stream prepare, video details, suggestions, and SponsorBlock concurrently.
- **Cortex-A72 Cache, Lock-Free Pacing & LTO:** Built with `-march=armv8-a+crc -mtune=cortex-a72 -mthumb -fno-semantic-interposition` and **Link-Time Optimization (IPO/LTO)** across `omegacore`, `opus`, `faad`, `omega_zlib`, and `omega_yyjson`; demuxed frames stream zero-copy into **64-byte cache-line-aligned uninitialized `SamplePool` slabs** (eliminating cross-core L1D false sharing and startup zero-fill); **self-validating QuickJS-ng `.bc` bytecode caching** with GC threshold tuning eliminates repeated 2.5 MB player-JS single-core parse bursts; `Player::control_loop()` gates wakeups via Dekker `waiting_clock` and exposes **lock-free `Player::stats()`**; InnerTube parses directly with **`yyjson`** and transfers feeds/comments/captions over **zero-copy binary FFI**; and the audio DSP uses planar NEON FIR/FFT/`64B` Write-Streaming `PcmBuffer` loops with **ARM FPSCR Flush-to-Zero** and hardware FMA (`-ffp-contract=fast -fno-math-errno`).
- **Lean, Non-Blocking NUI Rendering:** Disables `.NET` `TieredPGO` and background GC threads to avoid competing with 4×A72 playback cores; hardens lifecycle/ref-counted cancellation (`AsyncScope`) to prevent stale updates and orphaned background audio on exit/switch; reuses focus `Shadow`/`Animation`/`Vector3` objects; recycles `Card` nodes and caps thumbnail decode size; runs an **`O(1)` cursor scan** in `UpdateCaption()` strictly when subtitles are enabled; offloads periodic Bluetooth delay polls and playback position writes off the UI thread; disposes 1080p loading backdrops after frame 1; and shows native skeleton placeholders instead of stale feed disk caches.
- **Compact Shared UI:** Pure-C# QR generator (`Util.Qr.Encode`) shared across sign-in and bug reports (dropping the C++ `qrcodegen` dependency), shared `OnScreenKeyboard`, and frame-budgeted UI scrolling (`UiWork` + `SetShown` culling).

---

## Install on Your TV

> **Supported TVs:** Samsung Smart TVs running **Tizen 10.0 or newer**. For older Tizen 6.0–9.0 TVs, see [IIyn/omegatube](https://github.com/IIyn/omegatube).

You need a computer (Windows 10/11, macOS, or Linux) on the **same local network** as your TV and a free **Samsung account** (used to sign the `.tpk` for your TV).

### 1. Run the Installer on Your Computer

- **Windows (PowerShell):**
  ```powershell
  irm https://raw.githubusercontent.com/selvarajrajkanna/forgeTube/main/scripts/install-tv.ps1 | iex
  ```
- **macOS / Linux (Terminal):**
  ```sh
  curl -fsSL https://github.com/selvarajrajkanna/forgeTube/releases/latest/download/install.sh | bash
  ```

### 2. Follow the On-Screen Prompts

1. The installer downloads the required Samsung TV SDK tools (first time only).
2. Enable **Developer Mode** on your TV:
   - Open the **Apps** screen on your TV.
   - Press **1 2 3 4 5** on your remote.
   - Turn **Developer Mode** **On**, enter the computer IP shown by the installer, and confirm.
   - **Restart your TV** by holding the power button until the Samsung logo appears.
3. Enter your TV's IP address (**Settings → General → Network → Network Status → IP Settings**).
4. Sign in to your Samsung account in the browser window that opens to generate your TV's signing certificate (first time only).
5. The installer downloads, signs, and launches **forgetube** on your TV.

To **update** later, run the same command again—your certificate, settings, and YouTube account are preserved.

---

## Install with Apps2Samsung

Prefer a graphical installer? **forgetube** can also be installed using [Apps2Samsung](https://github.com/Apps2Samsung/Apps2Samsung) (available for Windows, macOS, and Linux):

1. Download and open **Apps2Samsung** from its [releases page](https://github.com/Apps2Samsung/Apps2Samsung/releases).
2. Enable **Developer Mode** on your TV using your computer's IP address and restart the TV.
3. Select your TV in Apps2Samsung, pick **forgetube**, and install.

*(Stick to one installer method for updates so your signing certificate stays the same.)*

---

## Troubleshooting

| Problem | Solution |
| --- | --- |
| *"The TV did not answer"* | Confirm Developer Mode is **On** with your computer's IP, the TV was **restarted**, both devices are on the same network, and no VPN is blocking the connection. |
| Windows firewall prompt for *sdb* or *Java* | Allow access on private networks so the installer can connect to your TV and receive the Samsung sign-in callback. |
| Signature or certificate error on install | Uninstall any previous version signed with a different certificate on the TV (**Apps → forgetube → long-press OK → Delete**) and run the installer again. |
| Video won't play after a YouTube change | [Report the issue](#reporting-a-bug) with the video link. Many client fixes roll out automatically via `remote-config.json` without needing an app update. |

---

## Reporting a Bug

1. On your TV, open **Settings → About → Report a problem** (or scan the QR code shown automatically if an error occurs).
2. Scan the QR code with your phone to open a pre-filled [GitHub issue](https://github.com/selvarajrajkanna/forgeTube/issues/new?template=bug.yml) containing your app version, TV model, Tizen version, and error details.
3. Add a brief note on what happened and submit.

You can optionally attach the session log from the same screen; sensitive items (account tokens, emails, IP addresses, stream URLs, and titles) are stripped automatically before upload.

---

## Contributing

Pull requests and feature ideas are welcome! Please read [CONTRIBUTING.md](CONTRIBUTING.md) before submitting code, and open a [feature request](https://github.com/selvarajrajkanna/forgeTube/issues/new?template=feature.yml) for new ideas.

For local development, run `scripts/fetch-deps.sh` once, then build the C++20 core natively on Linux (`core/tools` for PC diagnostics via `-DOMEGA_HOST_TOOLS=ON`) or cross-compile + package the `.tpk` via Docker + .NET SDK (`scripts/build-app.sh`).

---

## Credits and License

**forgetube** is free software licensed under the [GNU GPL v3](LICENSE).

- Originally forked from [IIyn/omegatube](https://github.com/IIyn/omegatube).
- Built on the work of [SmartTube](https://github.com/yuliskov/SmartTube), [ytps5-sponsorblock](https://github.com/animatian112/ytps5-sponsorblock), [SponsorBlock](https://sponsor.ajay.app), [Opus](https://opus-codec.org/), [FAAD2](https://github.com/FreewareAdvancedAudio/faad2), [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [yyjson](https://github.com/ibireme/yyjson), [zlib](https://zlib.net/), [QuickJS-ng](https://github.com/quickjs-ng/quickjs), and [yt-dlp EJS](https://github.com/yt-dlp/ejs). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for full notices and licenses.

YouTube is a trademark of Google LLC. **forgetube** is an independent project and is not affiliated with Google, YouTube, or Samsung.
