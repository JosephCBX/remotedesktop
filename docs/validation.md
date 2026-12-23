# Validation and measured limits

Local validation used Clang 22.1.8, GStreamer 1.28.10 and OpenSSL 3.5 from the official Windows SDK. Hardware encoder/decoder factories were actually detected. No Mac or second LAN machine was available.

The measured host was an Intel Core i5-12400F with NVIDIA GeForce RTX 2070,
Windows-reported driver version 32.0.16.1714. Additional virtual display drivers
were installed. The portable package was also tested with SDK paths removed:
TLS, generated video/audio/input and real DXGI capture passed. Its selected
runtime is approximately 62 MiB uncompressed; the executable itself is under
0.5 MiB. The development SDK and compiler are not shipped in that folder.

## Executed checks

* Release Windows build and native Win32 settings-window inspection.
* Core protocol tests: validation, wire truncation, duplicate/reorder rejection, 10,000-step randomized loss, motion conservation, release watchdog, overflow rejection, percentile/FPS correctness.
* Real TLS 1.3 loopback pairing, 64 KiB framed signaling, and wrong-certificate-pin rejection, and loopback UDP discovery.
* Real NVENC H.264 and H.265, D3D11 decoding, Opus audio buffer delivery, and independent motion/key channels through encrypted WebRTC.
* Fresh-frame DXGI capture through the real desktop, with no input injected and no video saved.

## Hardware loopback matrix

Each case ran for 8 seconds with a moving GPU-generated pattern, H.264 NVENC p1, a 50 Mbps target, stereo Opus and a headless D3D11 decoder sink. The FPS columns are median observed two-second rolling rates after excluding the first three CSV snapshots. Quantiles cover the session instrumentation, including startup.

| Resolution / requested FPS | Encoded FPS | Decoded FPS | Encode p50 / p95 / p99 ms | Decode p95 ms |
|---|---:|---:|---:|---:|
| 1920x1080 / 60 | 59.57 | 59.80 | 4.227 / 14.052 / 17.810 | 0.208 |
| 1920x1080 / 120 | 119.75 | 119.91 | 3.146 / 7.277 / 10.949 | 0.201 |
| 1920x1080 / 240 | 239.68 | 239.75 | 1.813 / 4.475 / 6.151 | 0.189 |
| 2560x1440 / 60 | 59.75 | 59.68 | 5.154 / 10.540 / 13.800 | 0.205 |
| 2560x1440 / 120 | 119.68 | 119.79 | 3.111 / 6.036 / 9.296 | 0.180 |
| 2560x1440 / 240 | 239.72 | 239.86 | 2.360 / 4.819 / 7.047 | 0.189 |

These results demonstrate about 240 distinct generated frames/s through encoding, encrypted transport and decoding at both tested resolutions. They do **not** establish 240 Hz desktop capture, physical display presentation, competitive-game performance, or sub-20 ms input-to-photon latency. The benchmark encoder and decoder share the same machine/GPU, and the simple pattern is not a 50 Mbps throughput stress test. Other applications were running; this is not an isolated lab environment.

An earlier CPU-generated/uploaded pattern capped the same test near 150 FPS at 1080p and 86 FPS at 1440p. Replacing that benchmark source with GPU generation reached the requested rates. This is a source-path measurement, not a claim about CPU or GPU utilization. Gating the encoder until DTLS connected removed a measured startup queue that had inflated encoder tail samples into hundreds of milliseconds.

The paced real-desktop test produced only nine fresh frames over its short idle interval; nine were encoded and decoded. This is expected when the desktop is largely static: the application does not fill a 60/240 FPS counter with duplicate captures.

Sanitized aggregate measurements are in [measurements.json](measurements.json). Raw CSV and WebRTC transport stats remain under ignored `build/`. Raw WebRTC stats can contain LAN IP addresses and ICE credentials; inspect before sharing.

## Short preset comparison

The same GPU-generated 1080p120 source ran for four seconds per configuration.
These short runs compare encoder residency, not image quality, and are too short
to establish a universal optimum.

| Codec / preset | Encoded FPS | Decoded FPS | Encode p50 / p95 / p99 ms |
|---|---:|---:|---:|
| h264 / p1 | 119.86 | 119.94 | 2.031 / 5.341 / 7.202 |
| h264 / p4 | 119.87 | 119.54 | 3.240 / 6.175 / 9.672 |
| h265 / p1 | 120.22 | 119.52 | 1.899 / 5.905 / 13.760 |
| h265 / p4 | 119.90 | 119.57 | 4.123 / 7.235 / 9.408 |

## What each metric means

* Capture output: source buffers. Gaming DXGI mode emits only fresh desktop presentations; desktop mode can repeat an unchanged desktop according to its configured capture cadence. Generated patterns count generated frames.
* Encode latency: encoder sink-to-source residency, matching PTS after accounting for the constant timestamp translation introduced by GstVideoEncoder. B-frames are disabled.
* Decode latency: compressed decoder input to decoded output. GStreamer D3D11 output can be GPU-backed; this is not a measured display scanout or full GPU-fence completion time.
* Submission FPS: buffers arriving at the video sink or native drawable callbacks on macOS. Sink render counts are separate from physical display presentation.
* Input dispatch: host receive/reconcile/injection callback execution, not client-to-host network latency or input-to-photon latency. The benchmark replaces OS injection with a counter callback.
* Jitter/loss/RTT: WebRTC-reported values when available, otherwise n/a. Opus and video use distinct streams; raw reports preserve both.
* Quantiles use actual retained samples (up to 16,384), nearest-rank p50/p95/p99. No one-way network delay or total pipeline latency is inferred by adding unrelated measurements.

## macOS validation

On Apple Silicon with macOS 15.6.1, the extracted, ad hoc–signed app passed the
signaling and discovery self-test. Three-second 720p60 encrypted loopback runs
decoded video and audio and received input snapshots with H.264 and H.265
synthetic sources. A live H.264 ScreenCaptureKit run also decoded 117 frames and
1,088 audio buffers and received 2,536 input callbacks. These runs use a local
headless client and count callbacks in place of posting OS input.
The native VideoToolbox decoder also produced IOSurface frames from generated
H.264, H.265, and RTP AV1 samples on a Mac with hardware AV1 support.

## Incomplete requirements / next validation

* Validate AppKit/Metal physical display presentation at 240 Hz, GameController raw mouse fidelity, Quartz input in games, and A/V synchronization.
* Two-machine Ethernet/Wi-Fi latency, packet-loss, reconnection and congestion tests; sustained 500 Mbps throughput; monitor refresh and true input-to-display measurement with suitable external instrumentation.
* Host gaming impact, process/system CPU/GPU/RAM utilization, process crash recovery and long-duration profiling are not yet measured.
* Game controller forwarding, configurable FEC/deadline-aware RTX policy, full-range / 4:4:4 / HDR negotiation, persistent trusted-client management, multi-client hosting and complete telemetry are not implemented.
* AV1 requires compatible hardware and is untested on the Windows RTX-class encoder. AMD AMF and Intel QSV selection are implemented but untested. Mac hosts use H.264 or H.265.
* Custom resolutions and experimental auto bitrate are CLI settings. The Mac archive uses ad hoc signing. Developer ID signing and notarization remain release steps.
* Windows multi-monitor desktop absolute-coordinate mapping and uncommon keyboard keys/layouts need refinement. Standard relative gaming movement and common HID keys are implemented.
* Dedicated hardware render pacing and old-frame rejection across every internal WebRTC queue need further profiling. The prototype has explicit one-frame queues but is not a proven hard real-time system.
* Transport architecture comparison against a separately implemented SRTP/UDP stack has not been run. WebRTC is a measured functional baseline, not a demonstrated universal optimum.

## Reproduce / extend

Use `tools/benchmark.py` for the matrix. Repeat with `--codec h265` or with `--preset p4` on NVENC. Use `--live-capture` for real DXGI or ScreenCaptureKit frames. Run the host and native client on separate machines for gameplay tests, and record display refresh, codec, bitrate, actual stage rates, RTT/loss, driver versions and monitor mode with every report. Use a genuinely updating 240 Hz host scene and record a direct-play baseline before comparing game impact.
