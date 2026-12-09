# Standalone Cast Sender

`cast_sender` is a standalone reference application demonstrating how to stream
media files (e.g., MP4, WebM, MKV) to a Cast receiver device using the Cast
Streaming protocol.

[TOC]

## Building and Running

### Build

Build the `cast_sender` binary with `autoninja`:

```bash
autoninja -C out/Default cast_sender
```

### Usage Modes

`cast_sender` can be invoked in two modes:

1. **Discovery & Interactive Mode:**
   Scans the local network for Cast Receivers using mDNS and presents an
   interactive selection menu on the console.

   ```bash
   ./out/Default/cast_sender <options> <network_interface> <media_file>
   ```

2. **Direct Connection Mode:**
   Connects directly to a specific receiver IP and port without running mDNS
   discovery:

   ```bash
   ./out/Default/cast_sender <options> <receiver_ip>[:port] <media_file>
   ```

### Key Options

- `-c, --codec=vp8|vp9|av1|h264|hevc`: Selects the video codec for streaming.
- `-m, --max-bitrate=N`: Sets the maximum media bitrate in bits per second.
- `-d, --developer-certificate=path`: Path to a self-signed root CA certificate
  for connecting to developer receivers.
- `-n, --no-looping`: Stops after playing the input file once.
- `-r, --remoting`: Uses Cast Remoting instead of mirroring.
- `-i, --enable-input-events`: Enables receiving input events from the receiver.
- `-D, --enable-data-channels`: Offers WebTransport-backed DataChannels.
- `-O, --performance-overlay`: Renders a real-time diagnostic performance HUD
  onto outgoing video frames.
- `--overlay-font=path`: Optional path to a TrueType/OpenType font file for the
  performance overlay (defaults to probing system monospace fonts with a
  built-in 5x7 ASCII bitmap fallback).
- `-t, --tracing` / `-P, --perfetto`: Enables text or Perfetto trace logging.
- `-v, --verbose`: Enables verbose logging.

---

## Performance Metrics Visual Overlay

When launched with `-O` or `--performance-overlay`, `cast_sender` renders an
in-band diagnostic heads-up display (HUD) into the top-left corner of each video
frame before encoding.

### Purpose & Motivation

During Cast Streaming development, field testing, and lab evaluation, external
overlay windows or console loggers can disrupt playback or fail to correlate
accurately with receiver-side frame capture.

Drawing telemetry directly into the video planes lets you:
- Inspect live stream diagnostics on the receiving display.
- Capture end-to-end video recordings where encoder health, frame counters, and
  network buffer metrics stay synchronized frame-by-frame with playback.
- Diagnose CPU bottlenecks, network congestion, downscaling, and scene
  complexity in real time.

### Visual HUD Layout

```
+-------------------------------------------------------------+
|  VP8  1920x1080  60fps  #1042                               |
|  Audio: Opus 192k  Time: 01:23.4  Drops: 0                  |
|  Bitrate: 3500k (BW 4800k)  Q: 14  RTT: 18ms                |
|  Buffer: 66/360ms (400ms)  In-flight: 4                     |
|  Latency: Queue 4.2ms  Net 12.5ms  NACK 0.2%                |
|  E2E: V 412ms  A 398ms  Late: 0                             |
|                                                             |
|  Encode Time: 45% (7.5ms)                                   |
|  [==================--------------------------------------] |
|  Frame Size: 75% (12.4KB)                                   |
|  [==============================--------------------------] |
|  Complexity: 58%                                            |
|  [=======================---------------------------------] |
|  A/V Sync: Audio leads 14ms                                 |
|  [--------------------------==|---------------------------] |
+-------------------------------------------------------------+
```

### Metrics & Properties Breakdown

The overlay displays six diagnostic header lines, three encoder utilization
bars, and an A/V sync meter on a semi-transparent (~80% opaque) dark backdrop
with dimmed labels and bright values:

1. **Stream & Transport Headers**:
   - **Video Codec, Resolution, FPS & Frame ID**: Active video codec, encoded
     resolution (or `src->dst` when downscaled to the negotiated resolution),
     actual sent frame rate over a 1-second sliding window, Cast frame ID, and
     `REMOTING` when in remoting mode.
   - **Audio, Timecode & Drops**: Active audio codec and bitrate, playback
     timecode (`MM:SS.t`), and cumulative encoder-dropped frame count.
   - **Bitrate, Estimated Bandwidth, Quantizer & RTT**: Target video bitrate in
     kbps, estimated network bandwidth (`BW`) when available, encoder quantizer
     (`0..63`), and RTCP round-trip time.
   - **Buffer & In-Flight Frames**: In-flight media duration relative to the
     dynamic max in-flight limit (with static target playout delay in
     parentheses when they differ), plus unacknowledged in-flight frame count.
   - **Latency Breakdown & Retransmits (`Latency`)**: Recent 2-second average
     sender queueing delay (`Queue`, `kRecentQueueingLatencyMs`), recent
     2-second average sender-to-receiver network transit delay (`Net`,
     `kRecentNetworkLatencyMs`), and windowed packet retransmission percentage
     (`NACK`) over the last 2 seconds.
   - **End-to-End Latency & Late Frames (`E2E`)**: Recent average
     capture-to-playout latency for video (`V`) and audio (`A`) over frames
     played out in the last 2 seconds (`kRecentEndToEndLatencyMs`, shown as
     `--` until playouts arrive), plus cumulative late video frame count
     (`kNumLateFrames`).

2. **Utilization Feedback Bars**:
   - **`Encode Time`** (`encode_wall_time / frame_duration`, plus wall time in
     ms): CPU encoding load relative to the frame deadline. Values above `100%`
     highlight in white.
   - **`Frame Size`** (`encoded_frame_bytes / target_size`, plus size in KB):
     Encoded frame size relative to the per-frame bit budget.
   - **`Complexity`** (`perfect_quantizer / 63.0`): Estimated scene complexity
     relative to the bitrate budget.

3. **A/V Sync Meter**:
   - **`A/V Sync`**: Difference between recent video and audio end-to-end
     latencies (`video - audio`). Positive values mean audio is played out
     ahead of video (audio leads); negative values mean audio lags behind
     video.
   - Centered on zero skew and spanning ±200 ms, filling left when audio leads
     and right when it lags. Highlights in white when skew exceeds the
     ITU-R BT.1359-1 detectability thresholds (audio leading by >45 ms or
     lagging by >125 ms).
   - Caveats:
     - Receiver playout timestamps reflect when the receiver schedules a frame
       for rendering, not physical display or speaker output latency, so audio
       latency in particular may read lower than what users hear.
     - Accuracy depends on the sender/receiver clock offset estimate.
     - Statistics update every 500 ms and the overlay itself is delayed by
       end-to-end latency, so displayed values lag reality by roughly a second.

### Technical Implementation

- **Direct Planar Drawing**: Renders into `YUV420P` (or luma-only) frames
  (`YuvPlanes`) using C++20 `std::span<uint8_t>` and `std::ranges::fill`,
  keeping box boundaries on even 2x2 chroma boundaries.
- **Rust `skrifa` Text Renderer**: Uses `//third_party/rust/skrifa` via CXX FFI
  (`overlay_font.rs`) to load a runtime system monospace TrueType/OpenType font
  (or `--overlay-font`), compute hinted outlines, rasterize smooth 8-bit luma
  anti-aliased glyphs into a per-size cache, and fall back automatically to a
  built-in 5x7 ASCII bitmap font if no system font is available.
- **Encoded Resolution**: Drawn after cropping and downscaling to the negotiated
  resolution so text is sized cleanly for the encoded stream.
- **Smoothing & Refresh Cadence**: High-frequency per-frame telemetry (FPS,
  quantizer, RTT, in-flight buffer, encode time, frame size, and utilization
  ratios) is averaged over a 1-second sliding window and refreshed on screen
  every 500 ms (aligned with `SenderStats`) so numbers and bars stay readable
  during live playback.
- **Bounds Safety**: Validates plane strides and sizes and clips all drawing to
  the frame and HUD interior.
