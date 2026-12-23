# Architecture and current constraints

## Native components

`lantern_core` contains protocol validation, input reconciliation, clocking,
bounded percentile samples and measured frame rates. It has no media dependency.
`Media` owns the GStreamer graph and WebRTC connection. `Engine` owns one session
worker; GStreamer schedules the asynchronous media stages. `net.cpp` owns local
signaling and discovery. Win32/AppKit own their UI loops and input callbacks.

Windows gaming capture obtains real DXGI desktop updates, ignores pointer-only
events, uses a pooled GPU texture and one GPU-to-GPU copy before releasing the
duplication frame. A shared GStreamer D3D11 device/context lets conversion and
NVENC consume these textures. No raw video is mapped into CPU memory. Display
mode changes fail the session and reconnect; there is no hidden software capture
fallback. Desktop mode uses the established DXGI cursor-compositing source.

On macOS, ScreenCaptureKit delivers completed display frames in NV12 at the
configured output size. The app holds each pixel buffer only while GStreamer
uses its planes. The host feeds a realtime, hardware-only VideoToolbox encoder.
Desktop mode includes the cursor. Gaming mode excludes it and forwards relative
mouse deltas. macOS applies remote input through Quartz events after the user
grants Accessibility permission.

Video queues retain at most one pending frame. The encoder is gated until DTLS
connects so negotiation cannot accumulate seconds of obsolete media. Native
renderers submit the newest available frame without waiting for a default
playback latency. Frame submission and physical scanout are separate events.
Fullscreen high-refresh scanout and macOS display pacing need physical-device
validation; `sync=false` does not prove consistently paced display output.

## Pairing and transport

Every hosting run generates an ephemeral P-256 self-signed TLS certificate and
256-bit random client token through OpenSSL. The pairing code is
`SHA256(certificate):token`, both hex. The client completes TLS 1.3, checks the
certificate pin in constant time **before sending the token or settings**, then
authorizes with the token. No public CA, account, internet lookup, or homemade
cryptographic primitive is used. The host accepts one authorized session at a
time. Restarting the host revokes the code; there is no persistent trust store.

SDP (including DTLS fingerprints) and ICE candidates traverse that pinned TLS
channel. WebRTC then protects media with DTLS-SRTP and data channels with DTLS.
STUN/TURN servers are never configured; ICE TCP is disabled where exposed by the
backend. The prototype relies on OS firewall policy for LAN exposure. Discovery
is unauthenticated and never grants authorization. Pairing codes are not logged
to CSVs, but CLI hosting prints them to its local console. Treat them as secrets.

Signaling is bounded to 256 KiB messages, an outgoing queue of 256 messages,
limited ICE candidates, heartbeat timeouts and a short socket handshake timeout.
Untrusted config fields are parsed and allowlisted before building graphs.
Callbacks enqueue signaling; a single worker owns all SSL read/write operations.
Pre-authorization connections can occupy that worker for the short handshake/
authorization timeout. Stronger denial-of-service handling remains release work.

WebRTC was selected provisionally for established security, RTP packetization,
loss reporting, codec negotiation, keyframe feedback and maintenance. It was
measured in local hardware loopback. A custom UDP/SRTP implementation and a
separate SCTP association have **not** been measured against it. There is no
claim that WebRTC is the minimum possible latency or smallest possible runtime.
Input channels share its bundled UDP transport with media; their high priority
does not guarantee OS/network scheduling isolation or QoS on every router.

## Input correctness

Motion is sent immediately from native callbacks, independent of video timing.
The 79-byte, versioned input wire format uses network byte order, cumulative
64-bit relative X/Y and scroll counters, a 256-bit USB HID keyboard state and
five mouse buttons. Unordered motion snapshots recover missed movement on the
next packet. Sequence checks suppress duplicates and old reordered snapshots.
Each new connection establishes a fresh cumulative baseline, preventing movement
from the disconnected interval being replayed.

Keyboard/button transitions use a separate reliable ordered data channel, with
50 ms state heartbeats. This preserves short down/up transitions and chords.
Motion packets cannot supersede those reliable transitions. A 250 ms host state
watchdog, focus loss, release shortcut, explicit disconnect and session teardown
release held keys/buttons. Excessive channel buffering fails the session rather
than queuing unbounded stale input. If a process crashes, the remote heartbeat
timeout still releases input while the host remains alive.

Windows uses Raw Input and scan-code `SendInput`, with no relative acceleration,
smoothing or absolute positioning in gaming mode. macOS uses GameController
mouse/keyboard callbacks, preserves fractional mouse deltas and separates cursor
position from physical movement while captured. Input mappings assume a standard
USB HID keyboard; exotic layouts, Pause/PrintScreen and IME behavior need tests.
Desktop coordinate mapping currently spans the Windows virtual desktop, so a
selected secondary-monitor session may need mapping refinement. Controller
virtual-device forwarding is not implemented.

## Audio and loss recovery

WASAPI loopback on Windows and ScreenCaptureKit on macOS feed stereo Opus
restricted-low-delay packets. WebRTC carries
audio/video timing and receiver jitter handling; the sink uses the native audio
device. Opus packet loss concealment is enabled. RTP depayloaders request a new
keyframe and wait for an intact reference frame after loss. GOPs are bounded.
Deadline-aware video RTX/FEC policy and validated audiovisual sync under packet
loss are unfinished. No arbitrary FEC percentage is presented as tuned.

Experimental auto bitrate uses measured WebRTC RTT when available, reduces the
target after elevated RTT, and grows slowly under healthy observations. It is
bounded by 5 Mbps and the requested maximum. It is not a production congestion
controller and does not establish available network capacity.
