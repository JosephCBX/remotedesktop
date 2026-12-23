# Lantern

A native C++20 LAN game streaming prototype. Windows host and client; macOS
AppKit client with VideoToolbox decoding and Metal presentation. No browser
engine, accounts, relay, external signaling service, or internet connection is
needed at runtime.

**Status:** Windows builds and passes real encrypted loopback video/audio/input
tests. The macOS implementation is included but has not been compiled or tested
on a Mac in this workspace. This is a working prototype, not a completed or
performance-certified Moonlight replacement. See [validation](docs/validation.md)
for measured results and remaining requirements.

## Run the current Windows build

From this checkout:

```powershell
.\tools\run-windows.ps1
```

1. On the host, choose a monitor and click **Start hosting**.
2. Copy the generated pairing code privately to the client. It contains a host
   certificate fingerprint and a random authorization token. Anyone with it can
   control that hosting session. Restart hosting to revoke it.
3. On the client, use **Discover** or enter the host's IPv4 address, paste the
   code, choose stream settings, and click **Connect**. One client is supported.
4. Click the stream to capture gaming input. **F8** releases it; select F9 or
   F10 to change this. **Ctrl+Alt+Shift+Q** also releases it. **F11** toggles
   fullscreen. Focus loss and disconnect release all injected keys/buttons.

Allow the application through the OS firewall on your private LAN if needed.
Default signaling is TCP 47990; discovery is UDP 47989. WebRTC uses dynamically
selected direct UDP ports. There is no UPnP, STUN, TURN, or port forwarding.
Discovery is untrusted; the pairing code authenticates the connection.

The development runtime is in ignored `.tools`. A distributable Windows folder
can be created with `python tools/package_windows.py`, then launched with its
`lantern-ui.exe` (no console window), or `Launch.cmd` for CLI diagnostics.
Do not copy the entire development SDK into a release.

## Build on Windows

Install a C++20 compiler (Visual Studio 2022 Desktop C++ or LLVM-MinGW), CMake
3.24+, and Ninja if using LLVM. Install the official GStreamer 1.28 runtime and
development SDK matching your architecture, plus OpenSSL 3 development files
(included in the SDK used here). See the
[official SDK instructions](https://gstreamer.freedesktop.org/download/).

```powershell
.\tools\build-windows.ps1 -GStreamerRoot C:\path\to\gstreamer
```

The script also detects this checkout's portable `.tools` compiler, CMake and
SDK. With Visual Studio, use a Developer PowerShell and the MSVC GStreamer SDK.
For a manual build, put the SDK's `bin` on PATH and set `PKG_CONFIG_PATH` to
`lib/pkgconfig`, then:

```powershell
cmake -S . -B build -DOPENSSL_ROOT_DIR=C:/path/to/gstreamer
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

The TLS test requires permission to use localhost sockets. No admin rights,
drivers, or background service are needed to run Lantern. `SendInput` respects
Windows integrity levels and applications may reject injected input. Lantern
does not bypass anti-cheat or OS protections.

## Package the macOS client

The macOS build job in `.github/workflows/build.yml` runs on Apple Silicon and
produces `Lantern-macOS-arm64.zip`. The archive contains `Lantern.app` with its
media dependencies. Extract it and open `Lantern.app` on macOS 15 or later.
The build uses an ad hoc signature. A downloaded copy may require approval in
System Settings before its first launch. Developer ID signing and notarization
are separate from this build.

## Build the macOS client from source

Use Xcode command-line tools and a consistent arm64 installation of GStreamer
1.26+ and OpenSSL 3. Homebrew can provide the build dependencies:

```sh
brew install cmake pkgconf gstreamer libnice openssl@3
cmake -S . -B build -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
cmake --build build -j
ctest --test-dir build --output-on-failure
open build/lantern.app
```

AppKit supplies settings, GameController supplies mouse/keyboard events,
VideoToolbox requires hardware decoding, and CVMetalTextureCache shares decoded
IOSurface planes with Metal. H.264 and H.265 are exposed by the macOS interface.
macOS hosting is not implemented. The packaging workflow requires an Apple
Silicon runner. It has not been executed in this Windows workspace.

## Pipeline and settings

* Gaming capture: DXGI `AcquireNextFrame`, fresh desktop presentations only,
  pooled D3D11 textures, one GPU copy to release the duplication surface promptly.
* Desktop capture: GStreamer's DXGI source, including cursor composition.
* D3D11 GPU scaling/color conversion to NV12, hardware H.264/H.265/AV1 encoding
  when the driver actually exposes the requested codec. No software fallback.
* NVENC uses no B-frames/lookahead, an ultra-low-latency tune and small VBV.
  AMD/Intel hardware selection is implemented but untested here.
* RTP packetization, DTLS-SRTP media, separate high-priority SCTP data channels
  for unordered non-retransmitted motion and reliable ordered key/button states.
* WASAPI loopback, stereo 48 kHz Opus in 2.5 ms packets, native audio playback.
* Bounded leaky frame queues, startup media gating, configurable 0–30 ms network
  jitter buffer, automatic reconnect with a finite retry limit.

Resolution presets include 720p/1080p/1440p/4K/native. The CLI accepts custom even
dimensions. Rates: 30, 60 (default), 90, 120, 144, 165, 180, 240. Bitrate accepts
5–500 Mbps subject to driver limits. A requested rate is never represented as an
achieved rate. Gaming capture does not manufacture frames when the desktop does
not present them. Rotated gaming monitors require desktop capture mode.

```powershell
.\tools\run-windows.ps1 --capabilities
.\tools\run-windows.ps1 --host --monitor 0
.\tools\run-windows.ps1 --connect 192.168.1.10 --pair-file pairing.txt --fps 120 --bitrate 100000
.\tools\run-windows.ps1 --help
```

CLI clients are headless diagnostic receivers; use the native interface for
interactive gameplay. `--auto-bitrate` enables an experimental RTT-driven
controller, starting at up to 50 Mbps and bounded by the chosen bitrate. It has
not been validated under congested Wi-Fi. `--preset p1|p4` selects NVENC speed/
quality tradeoffs. Settings changes take effect on reconnect.

## Tests and benchmarks

```powershell
.\tools\run-windows.ps1 --self-test
.\tools\run-windows.ps1 --benchmark --seconds 10 --output build/loopback
python tools/benchmark.py --seconds 10 --output build/benchmarks
```

Run `benchmark.py` with the same SDK/compiler runtime directories on PATH as
`run-windows.ps1`. It exercises all six requested 1080p/1440p 60/120/240 cases,
writes actual CSV measurements and preserves failures. `--codec h265` and
`--preset p4` provide configuration comparisons. The default source is a moving
test pattern; `--live-capture` uses the real desktop but saves no video and
injects no input into it. These are same-machine, headless loopback tests, not
LAN, physical display, or input-to-photon measurements.

Statistics distinguish capture/encode/decode/submission counts. Encode/decode
quantiles are instrumented stage residency; input latency is host dispatch cost.
Unavailable values are `n/a`/empty CSV fields. Raw WebRTC stats accompany CSVs.
See [architecture](docs/architecture.md), [measurement details](docs/validation.md)
and [third-party licenses](THIRD_PARTY.md).
