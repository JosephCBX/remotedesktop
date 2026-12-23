# Third-party components

Lantern's own implementation is MIT licensed. Libraries are dynamically linked.
No TailRemote, Moonlight, Sunshine, Apollo, or Parsec source is included.

| Component | Purpose | Upstream license |
|---|---|---|
| [GStreamer](https://gstreamer.freedesktop.org/) core, base/good/bad selected plugins | Media graph, D3D11, NVENC/AMF/QSV, RTP, WebRTC, WASAPI | LGPL-2.1-or-later for the selected components; verify individual plugin metadata |
| [GStreamer Rust RTP plugin](https://gstreamer.freedesktop.org/documentation/rsrtp/) | AV1 RTP payloading and depayloading | MPL-2.0 |
| [GLib](https://gitlab.gnome.org/GNOME/glib) and GObject | GStreamer runtime | LGPL-2.1-or-later |
| [OpenSSL](https://openssl-library.org/) | TLS 1.3 pairing and WebRTC DTLS dependencies | Apache-2.0 (3.x) |
| [libnice](https://libnice.freedesktop.org/) | Direct host ICE candidates | MPL-1.1 OR LGPL-2.1 |
| [libsrtp](https://github.com/cisco/libsrtp) | SRTP media protection | BSD-3-Clause |
| [usrsctp](https://github.com/sctplab/usrsctp) | WebRTC input data channels | BSD-3-Clause |
| [Opus](https://opus-codec.org/) | Audio codec | BSD-3-Clause |
| [ORC](https://gstreamer.freedesktop.org/projects/orc.html) | Media routines | BSD-2-Clause |
| [libffi](https://sourceware.org/libffi/) | GObject callbacks | MIT |
| [gettext runtime](https://www.gnu.org/software/gettext/) | GLib dependency | LGPL-2.1-or-later |
| [PCRE2](https://github.com/PCRE2Project/pcre2) | GLib dependency | BSD-3-Clause |
| [LLVM libc++/compiler-rt](https://llvm.org/) | Portable Windows compiler runtime, when using LLVM-MinGW | Apache-2.0 WITH LLVM-exception |
| Windows SDK, NVIDIA driver, Apple frameworks | OS and GPU interfaces | Platform/driver terms; not included as source |

The development SDK contains many unused libraries, including components with
other licenses. It is **not** the application distribution. `package_windows.py`
selects plugins and copies their actual DLL import closure. It also copies the
SDK's `share/licenses` notices; `manifest.json` records the shipped DLLs. Audit
that manifest and plugin metadata for each release. No GPL x264/x265/libav plugins
are selected. H.264/HEVC patent obligations, if applicable to distribution, are
separate from source licenses.

To preserve LGPL replacement rights, keep these libraries dynamically linked and
replaceable. Retain upstream notices and provide recipients the corresponding
source or an appropriate source offer for the precise library builds shipped.
GStreamer release source and build recipes are available through
[GStreamer sources](https://gstreamer.freedesktop.org/src/) and
[Cerbero](https://gitlab.freedesktop.org/gstreamer/cerbero).
An SDK's license directory is not a substitute for release compliance review.
