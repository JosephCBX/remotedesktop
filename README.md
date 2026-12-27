# Lantern

A native C++20 LAN game streaming prototype with hosting and playback on Windows
and Apple Silicon Macs. No browser engine, accounts, relay, external signaling
service, or internet connection is needed for streaming.

Windows and macOS pass encrypted loopback video, audio, and input-message tests.
See [validation](docs/validation.md) for the measured results and remaining
end-to-end tests.

## Install on Windows

Run `Lantern-Windows-x64-Setup.exe`, then open **Lantern** from the Start menu.
Setup installs for the current Windows user. To uninstall it, use **Settings →
Apps → Installed apps**. Saved PCs and stream settings carry over from the
portable build under the same Windows account.

Closing the main window keeps Lantern running in the Windows notification area.
Open it again from the Lantern tray icon or the Start menu. Right-click the
tray icon and choose **Quit Lantern** to stop hosting and exit. Closing only
the stream window disconnects the viewer.

Lantern checks for an update when it opens and daily while it stays open.
**Check for updates** checks on demand. If a newer release is available,
Lantern asks before opening its official installer download. Run the downloaded
installer to update the existing installation.

From this checkout:

```powershell
.\tools\run-windows.ps1
```

1. On the gaming PC, open the **Host** tab, choose a monitor, and click **Start hosting**.
2. On the host, click **New 4-digit code**. On the client, select the PC under
   **Nearby hosts**, enter the code, then click **Connect**. Check that the same
   match code appears on both PCs, then click **Allow** on the host. The
   four-digit code expires after two minutes and is used once.
3. After the first connection, select the PC in **Saved devices** and click
   **Connect** with the pairing field empty. **Forget device** removes the
   selected PC from this viewer. **Reset pairing** on the host revokes its
   existing invites and saved connections. If discovery is unavailable, use
   **Copy invite** on the host and **Paste invite** on the viewer. One client can
   stream from a host at a time.
4. Click the stream to capture gaming input. **F8** releases it; select F9 or
   F10 to change this. **Ctrl+Alt+Shift+Q** also releases it. **F11** toggles
   fullscreen. Focus loss and disconnect release all injected keys/buttons.

The Windows **Host at Windows sign-in** checkbox starts Lantern and hosts with
the saved monitor, audio, FPS limit and bitrate limit when you sign in. Keep the
extracted application at the same path. The PC must be awake, signed in and on
the same LAN as the client. Windows Credential Manager and macOS Keychain store
pairing information. Saved hosts can be rediscovered by certificate fingerprint
if their device address or port changes and LAN discovery is available.

Connection settings are independent of host settings. On Windows, set
resolution, frame rate, codec, bitrate, and network buffer under **Stream
settings**. The initial settings are **Match this display**, 60 FPS, H.264, and
a 12 ms buffer, with a bitrate cap of 24 Mbps at 1080p or 36 Mbps at 1440p.
**Native (host)** streams at the source
monitor's resolution. For a 1080p viewer and a 1440p host, **Match this display**
lets the host GPU downscale before encoding. Balanced and Smooth Wi-Fi use
timed frame presentation on Windows. Smooth Wi-Fi uses a 24 ms network buffer.
If the connection still stutters, try
720p60 at 8 Mbps to reduce traffic and GPU work. With **Adaptive** enabled,
Lantern uses measured video packet loss and input-channel round trips to trim
the bitrate on an uneven link. The bitrate entry is the maximum. Reconnect
after changing negotiated stream settings. Windows saves the stream settings
as you change them and restores them the next time you open Lantern.

**Statistics** starts off by default. With it checked, the top-left corner of the connected Windows stream
shows viewer statistics. The scrollable panel at the bottom of the launcher
shows the full report. It updates about once per second. **Input channel RTT
p95** is the round-trip time that 95% of input probes met or beat. Decode time
is measured separately. Display, game and input processing also contribute to
the time between a mouse movement and an onscreen response.
**Virtual cursor only** is on by default and shows Lantern's local pointer
during desktop capture. **Gaming input** uses relative mouse movement. With
updated Windows builds on both PCs, it shows the host cursor's position while
Windows reports it visible, including on the desktop and in menus. The
cursor disappears when the host game hides it. Games that draw a cursor into
their own video still show it in the stream. Checking either mouse mode clears
the other. Leave both unchecked to use the viewer's Windows pointer.

Allow the application through the OS firewall on your private LAN if needed.
If discovery shows no hosts, try the invite first. If Lantern reports it cannot
reach the host, check that hosting is running, that the address shown on the host
is on the same LAN as the client, and that neither device is on isolated guest
Wi-Fi. On macOS, allow Lantern under **Privacy & Security → Local Network** if
macOS asks for local network access or Lantern appears there with access disabled.
Default signaling is TCP 47990, with TCP 48190 as a fallback when the default
port is occupied. An invite and discovery both carry the actual port. For manual
entry, copy the address including its port from the host's status. Discovery
uses UDP 47989. WebRTC uses dynamically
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

### Package a Windows release

Set the version in `CMakeLists.txt`, build Lantern, then package with Inno Setup.

```powershell
python tools/package_windows.py --output out/Lantern-Windows-Payload
.\tools\package_windows_installer.ps1 -Payload out/Lantern-Windows-Payload
```

The packaging script accepts `-Compiler` for a custom `ISCC.exe` location.
Publish `Lantern-Windows-x64-Setup.exe` and `lantern-windows-version.txt` together
on a public GitHub Release tagged with `v` and the exact build version, such as
`v0.2.0`. Mark that release as latest. For a private source repository, set
`-DLANTERN_WINDOWS_RELEASE_REPO=OWNER/REPO` in CMake to use a separate public
repository for the release assets. The update check does not require GitHub
credentials.

## Run the macOS app

Extract `Lantern-macOS-arm64.zip` and open `Lantern.app` on Apple Silicon with
macOS 15 or later. The archive contains the app and its media dependencies. It
uses an ad hoc signature and may require first-launch approval in System Settings.

1. To host, choose a monitor and click **Start hosting**. macOS requires
   **Screen & System Audio Recording** and **Accessibility** permissions for
   screen capture and remote control. Reopen Lantern after granting access if
   prompted.
2. To connect from the Mac, click **Paste invite** and then **Connect**. For an
   older host that only shows a pairing code, enter its IPv4 address and paste
   the pairing code. **Refresh hosts** is optional.
3. Click the stream to capture input. **F8** releases it by default, and
   **F11** toggles fullscreen. **Ctrl+Alt+Shift+Q** also releases input.

Mac hosting uses ScreenCaptureKit for display and system audio capture and
VideoToolbox for hardware H.264 and H.265 encoding. The Mac client uses
VideoToolbox and Metal and offers AV1 on Macs with hardware AV1 decoding.
To connect to a Mac host, request H.264 or H.265.

## Build and package for macOS

Use Xcode command-line tools and a consistent arm64 installation of GStreamer
1.26+ and OpenSSL 3. Homebrew can provide the build dependencies:

```sh
brew install cmake pkgconf gstreamer libnice-gstreamer openssl@3
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
cmake --build build -j
ctest --test-dir build --output-on-failure
open build/lantern.app
```

The Apple Silicon job in `.github/workflows/build.yml` also builds the ZIP.
To create it locally from the repository root, use a fresh output directory:

```sh
mkdir -p out/macos-release
python3 tools/package_macos.py build/lantern.app out/macos-release/Lantern.app
ditto -c -k --keepParent out/macos-release/Lantern.app out/macos-release/Lantern-macOS-arm64.zip
```

## Pipeline and settings

* Gaming capture: DXGI `AcquireNextFrame`, fresh desktop presentations only,
  pooled D3D11 textures, one GPU copy to release the duplication surface promptly.
* Desktop capture: GStreamer's DXGI source with cursor composition disabled.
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
