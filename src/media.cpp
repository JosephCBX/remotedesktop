#include "lantern/media.hpp"
#if defined(_WIN32) || defined(__APPLE__)
#include "lantern/capture.hpp"
#else
namespace lantern {
class FreshCapture {};
} // namespace lantern
#endif
#include <algorithm>
#include <cmath>
#include <gst/app/gstappsink.h>
#include <gst/video/videooverlay.h>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace lantern {
static bool exists(const std::string& name) {
    auto* f = gst_element_factory_find(name.c_str());
    if (!f)
        return false;
    gst_object_unref(f);
    return true;
}
static void setting(GstElement* e, const char* key, const std::string& v) {
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(e), key))
        gst_util_set_object_arg(G_OBJECT(e), key, v.c_str());
}
static std::string queue(const std::string& name) {
    return "queue name=" + name +
           " leaky=downstream max-size-buffers=1 max-size-bytes=0 max-size-time=0";
}
static std::string select_encoder(const Config& c) {
#ifdef __APPLE__
    if (c.encoder != "auto" || c.codec == "av1")
        throw std::runtime_error(
            "Mac hosting supports H.264 and H.265 with the automatic hardware encoder");
    auto name = "vtenc_" + c.codec + "_hw";
    if (exists(name))
        return name;
    throw std::runtime_error("Missing VideoToolbox hardware encoder: " + name);
#else
    for (auto vendor : {"nv", "amf", "qsv"}) {
        if (c.encoder != "auto" && c.encoder != vendor)
            continue;
        std::string n = (std::string(vendor) == "nv" ? "nvd3d11" : vendor) + c.codec + "enc";
        if (exists(n))
            return n;
    }
    throw std::runtime_error("No compatible hardware " + c.codec +
                             " encoder found. Install GPU drivers and GStreamer "
                             "nvcodec/amfcodec/qsv plugins. No software fallback is used.");
#endif
}
static GstElement* parse(const std::string& text, bool bin = false) {
    GError* e = nullptr;
    GstElement* p = bin ? gst_parse_bin_from_description(text.c_str(), TRUE, &e)
                        : gst_parse_launch(text.c_str(), &e);
    if (e) {
        std::string msg = e->message;
        g_error_free(e);
        if (p)
            gst_object_unref(p);
        throw std::runtime_error(msg);
    }
    if (!p)
        throw std::runtime_error("Pipeline creation failed");
    return p;
}
Media::Media(Config c, bool host, Hooks hooks, std::function<void(char, const std::string&)> signal)
    : config_(c), host_(host), hooks_(std::move(hooks)), signal_(std::move(signal)) {
    c.validate();
    active_bitrate_ = c.automatic ? std::min(c.bitrate, 50000) : c.bitrate;
    try {
        std::string text =
            "webrtcbin name=peer bundle-policy=max-bundle latency=" + std::to_string(c.jitter_ms);
        if (host) {
            encoder_name_ = select_encoder(c);
#ifdef __APPLE__
            if (c.test) {
                text += " videotestsrc is-live=true pattern=ball ! video/x-raw,format=NV12"
                        ",framerate=" +
                        std::to_string(c.fps) +
                        "/1,width=" + std::to_string(c.width ? c.width : 1920) +
                        ",height=" + std::to_string(c.height ? c.height : 1080);
            } else {
                text += " appsrc name=fresh_capture is-live=true format=time block=false "
                        "max-buffers=1 max-bytes=0 leaky-type=downstream";
            }
            text += " ! identity name=capture_out";
#else
            std::string source =
                c.test     ? "d3d11testsrc is-live=true pattern=ball"
                : c.gaming ? "appsrc name=fresh_capture is-live=true format=time block=false "
                             "max-buffers=1 leaky-type=downstream"
                           : "d3d11screencapturesrc name=capture monitor-index=" +
                                 std::to_string(c.monitor) + " show-cursor=false";
            text += " " + source +
                    " ! video/x-raw(memory:D3D11Memory),framerate=" + std::to_string(c.fps) + "/1";
            if (c.test && c.width)
                text += ",width=" + std::to_string(c.width) + ",height=" + std::to_string(c.height);
            text += " ! identity name=capture_out ! d3d11convert ! "
                    "video/x-raw(memory:D3D11Memory),format=NV12";
            if (c.width)
                text += ",width=" + std::to_string(c.width) + ",height=" + std::to_string(c.height);
#endif
            text += " ! " + queue("capture_queue") +
                    " ! valve name=video_gate drop=true drop-mode=forward-sticky-events ! " +
                    encoder_name_ + " name=encoder ! " + c.codec + "parse name=parser";
            if (c.codec == "h264" || c.codec == "h265")
                text += " config-interval=-1";
            text += " ! rtp" + c.codec + "pay name=pay pt=96 mtu=1200";
            if (c.codec == "h264")
                text += " aggregate-mode=zero-latency config-interval=1";
            text += " ! application/x-rtp,media=video,encoding-name=" +
                    std::string(c.codec == "h264"   ? "H264"
                                : c.codec == "h265" ? "H265"
                                                    : "AV1") +
                    ",payload=96 ! peer.";
            if (c.audio) {
                text += c.test ? " audiotestsrc is-live=true volume=0.03" :
#ifdef __APPLE__
                               " appsrc name=system_audio is-live=true format=time block=false "
                               "max-buffers=4 max-bytes=0 leaky-type=downstream";
#else
                               " wasapi2src loopback=true low-latency=true";
#endif
                text +=
                    " ! valve name=audio_gate drop=true drop-mode=forward-sticky-events ! "
                    "audioconvert ! audioresample ! audio/x-raw,rate=48000,channels=2 ! opusenc "
                    "audio-type=restricted-lowdelay frame-size=2.5 bitrate=128000 ! rtpopuspay "
                    "pt=97 ! application/x-rtp,media=audio,encoding-name=OPUS,payload=97 ! peer.";
            }
        }
        if (host) {
            pipeline_ = parse(text);
            peer_ = gst_bin_get_by_name(GST_BIN(pipeline_), "peer");
        } else {
            pipeline_ = gst_pipeline_new("client");
            auto* peer = gst_element_factory_make("webrtcbin", "peer");
            if (!peer)
                throw std::runtime_error("Missing webrtcbin plugin");
            g_object_set(peer, "bundle-policy", GST_WEBRTC_BUNDLE_POLICY_MAX_BUNDLE, "latency",
                         guint(c.jitter_ms), nullptr);
            gst_bin_add(GST_BIN(pipeline_), peer);
            peer_ = GST_ELEMENT(gst_object_ref(peer));
        }
        GstWebRTCICE* ice = nullptr;
        g_object_get(peer_, "ice-agent", &ice, nullptr);
        if (ice) {
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(ice), "ice-tcp"))
                g_object_set(ice, "ice-tcp", FALSE, nullptr);
            g_object_unref(ice);
        }
        if (auto* rtp = gst_bin_get_by_name(GST_BIN(peer_), "rtpbin")) {
            g_object_set(rtp, "do-lost", TRUE, "drop-on-latency", TRUE, nullptr);
            gst_object_unref(rtp);
        }
        g_signal_connect(peer_, "on-ice-candidate",
                         G_CALLBACK(+[](GstElement*, guint line, gchar* candidate, gpointer u) {
                             auto* m = static_cast<Media*>(u);
                             try {
                                 m->signal_('I', std::to_string(line) + " " + candidate);
                             } catch (const std::exception& e) {
                                 m->fail(e.what());
                             }
                         }),
                         this);
        g_signal_connect(peer_, "on-data-channel",
                         G_CALLBACK(+[](GstElement*, GstWebRTCDataChannel* ch, gpointer u) {
                             static_cast<Media*>(u)->attach_channel(ch);
                         }),
                         this);
        g_signal_connect(peer_, "pad-added", G_CALLBACK(+[](GstElement*, GstPad* pad, gpointer u) {
                             auto* m = static_cast<Media*>(u);
                             try {
                                 m->incoming_pad(pad);
                             } catch (const std::exception& e) {
                                 m->fail(e.what());
                             }
                         }),
                         this);
        if (host) {
#ifdef _WIN32
            if (!c.test && c.gaming)
                fresh_capture_ = std::make_unique<FreshCapture>(
                    c, pipeline_, [this](const std::string& e) { fail(e); });
#elif defined(__APPLE__)
            if (!c.test)
                fresh_capture_ = std::make_unique<FreshCapture>(
                    c, pipeline_, [this](const std::string& e) { fail(e); });
#endif
            encoder_ = gst_bin_get_by_name(GST_BIN(pipeline_), "encoder");
            setting(encoder_, "bitrate", std::to_string(active_bitrate_));
            setting(encoder_, "gop-size", std::to_string(std::max(1, c.fps / 2)));
            setting(encoder_, "bframes", "0");
            setting(encoder_, "b-frames", "0");
            setting(encoder_, "rc-lookahead", "0");
            setting(encoder_, "lookahead-depth", "0");
            if (encoder_name_.starts_with("nv")) {
                setting(encoder_, "preset", c.preset);
                setting(encoder_, "tune", "ultra-low-latency");
                setting(encoder_, "rc-mode", "cbr");
                setting(encoder_, "zerolatency", "true");
                setting(encoder_, "repeat-sequence-header", "true");
                setting(encoder_, "vbv-buffer-size",
                        std::to_string(std::max(1, c.bitrate / c.fps)));
            } else if (encoder_name_.starts_with("amf")) {
                setting(encoder_, "usage", "ultra-low-latency");
                setting(encoder_, "rate-control", "cbr");
                setting(encoder_, "pre-analysis", "false");
            } else if (encoder_name_.starts_with("vtenc_")) {
                setting(encoder_, "realtime", "true");
                setting(encoder_, "allow-frame-reordering", "false");
                setting(encoder_, "max-keyframe-interval", std::to_string(c.fps));
            } else {
                setting(encoder_, "rate-control", "cbr");
                setting(encoder_, "low-latency", "true");
                setting(encoder_, "target-usage", "7");
            }
            probe(
                "capture_out", "src", +[](GstPad*, GstPadProbeInfo* i, gpointer u) {
                    if (GST_PAD_PROBE_INFO_BUFFER(i))
                        static_cast<Media*>(u)->captured.mark();
                    return GST_PAD_PROBE_OK;
                });
            probe(
                "encoder", "sink", +[](GstPad*, GstPadProbeInfo* i, gpointer u) {
                    if (auto* b = GST_PAD_PROBE_INFO_BUFFER(i))
                        static_cast<Media*>(u)->timing(true, true, b);
                    return GST_PAD_PROBE_OK;
                });
            probe(
                "encoder", "src", +[](GstPad*, GstPadProbeInfo* i, gpointer u) {
                    if (auto* b = GST_PAD_PROBE_INFO_BUFFER(i)) {
                        auto* m = static_cast<Media*>(u);
                        m->encoded.mark();
                        m->encoded_bytes_ += gst_buffer_get_size(b);
                        m->timing(true, false, b);
                    }
                    return GST_PAD_PROBE_OK;
                });
        }
        if (gst_element_set_state(pipeline_, GST_STATE_READY) == GST_STATE_CHANGE_FAILURE)
            throw std::runtime_error("Pipeline failed to prepare");
        if (host) {
            for (const char* label : {"motion", "keys"}) {
                bool motion = std::string(label) == "motion";
                auto* options = gst_structure_new(
                    "application/data-channel", "ordered", G_TYPE_BOOLEAN, !motion, "priority",
                    GST_TYPE_WEBRTC_PRIORITY_TYPE, GST_WEBRTC_PRIORITY_TYPE_HIGH, nullptr);
                if (motion)
                    gst_structure_set(options, "max-retransmits", G_TYPE_INT, 0, nullptr);
                GstWebRTCDataChannel* ch = nullptr;
                g_signal_emit_by_name(peer_, "create-data-channel", label, options, &ch);
                gst_structure_free(options);
                if (!ch)
                    throw std::runtime_error("Could not create input channel");
                attach_channel(ch);
                g_object_unref(ch);
            }
        }
        if (gst_element_set_state(pipeline_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
            throw std::runtime_error("Pipeline failed to start");
    } catch (...) {
        fresh_capture_.reset();
        if (pipeline_)
            gst_element_set_state(pipeline_, GST_STATE_NULL);
        if (encoder_)
            gst_object_unref(encoder_);
        if (peer_)
            gst_object_unref(peer_);
        if (pipeline_)
            gst_object_unref(pipeline_);
        pipeline_ = peer_ = encoder_ = nullptr;
        throw;
    }
}
void Media::fail(const std::string& e) {
    std::lock_guard lock(error_mutex_);
    if (error_.empty())
        error_ = e;
}
Media::~Media() {
    fresh_capture_.reset();
    if (peer_)
        g_signal_handlers_disconnect_by_data(peer_, this);
    {
        std::lock_guard lock(channel_mutex_);
        for (auto* ch : {motion_, keys_})
            if (ch)
                g_signal_handlers_disconnect_by_data(ch, this);
    }
    if (pipeline_)
        gst_element_set_state(pipeline_, GST_STATE_NULL);
    {
        std::lock_guard lock(input_mutex_);
        if (hooks_.inject) {
            hooks_.inject(key_receiver_.release());
            hooks_.inject(motion_receiver_.release());
        }
    }
    if (motion_)
        g_object_unref(motion_);
    if (keys_)
        g_object_unref(keys_);
    if (video_sink_)
        gst_object_unref(video_sink_);
    if (encoder_)
        gst_object_unref(encoder_);
    if (peer_)
        gst_object_unref(peer_);
    if (pipeline_)
        gst_object_unref(pipeline_);
}
void Media::probe(const char* element, const char* pad, GstPadProbeCallback callback) {
    auto* e = gst_bin_get_by_name(GST_BIN(pipeline_), element);
    if (!e)
        return;
    auto* p = gst_element_get_static_pad(e, pad);
    gst_pad_add_probe(p, GST_PAD_PROBE_TYPE_BUFFER, callback, this, nullptr);
    gst_object_unref(p);
    gst_object_unref(e);
}
void Media::timing(bool encode, bool entering, GstBuffer* b) {
    auto pts = GST_BUFFER_PTS(b);
    if (pts == GST_CLOCK_TIME_NONE)
        return;
    uint64_t t = now_us();
    std::lock_guard lock(timing_mutex_);
    auto& map = encode ? encode_times_ : decode_times_;
    if (entering) {
        map[pts] = t;
        while (map.size() > 128)
            map.erase(map.begin());
    } else {
        // GstVideoEncoder may translate timestamps by a constant offset to leave DTS
        // headroom. With B-frames disabled the first output matches the first input.
        if (encode) {
            if (!encode_pts_offset_ && !map.empty() && pts >= map.begin()->first)
                encode_pts_offset_ = pts - map.begin()->first;
            if (encode_pts_offset_) {
                if (pts < *encode_pts_offset_)
                    return;
                pts -= *encode_pts_offset_;
            }
        }
        auto it = map.find(pts);
        if (it != map.end()) {
            (encode ? encode_latency : decode_latency).add(double(t - it->second) / 1000.);
            map.erase(it);
        }
    }
}
void Media::attach_channel(GstWebRTCDataChannel* ch) {
    gchar* label = nullptr;
    g_object_get(ch, "label", &label, nullptr);
    std::string name = label ? label : "";
    g_free(label);
    if (name != "motion" && name != "keys")
        return;
    {
        std::lock_guard lock(channel_mutex_);
        auto*& slot = name == "motion" ? motion_ : keys_;
        if (slot)
            return;
        slot = GST_WEBRTC_DATA_CHANNEL(g_object_ref(ch));
    }
    g_signal_connect(ch, "on-message-data",
                     G_CALLBACK(+[](GstWebRTCDataChannel* ch, GBytes* data, gpointer u) {
                         auto* m = static_cast<Media*>(u);
                         try {
                             m->receive_input(ch, data);
                         } catch (const std::exception& e) {
                             m->fail(e.what());
                         }
                     }),
                     this);
}
void Media::receive_input(GstWebRTCDataChannel* ch, GBytes* bytes) {
    gsize n = 0;
    auto* data = static_cast<const uint8_t*>(g_bytes_get_data(bytes, &n));
#ifdef _WIN32
    if (ch == motion_ && n == 1 && data[0] == 'V') {
        if (host_ && config_.gaming)
            cursor_requested_ = true;
        return;
    }
    if (!host_ && hooks_.cursor && ch == motion_ && n == 14 && data[0] == 'C') {
        const auto update = CursorUpdate::decode({data, n});
        std::lock_guard lock(input_mutex_);
        if (update && update->sequence > received_cursor_) {
            received_cursor_ = update->sequence;
            hooks_.cursor(update->position);
        }
        return;
    }
#endif
    if (n == 9 && data[0] == 'P' && ch == motion_) {
        uint64_t stamp = 0;
        for (unsigned i = 1; i < n; ++i)
            stamp = (stamp << 8) | data[i];
        if (host_) {
            auto previous = input_probe_.load();
            auto t = now_us();
            if (t - previous > 100000 && input_probe_.compare_exchange_strong(previous, t))
                gst_webrtc_data_channel_send_data_full(ch, bytes, nullptr);
        } else if (stamp && input_probe_.compare_exchange_strong(stamp, 0)) {
            const auto ms = double(now_us() - stamp) / 1000.;
            latest_input_rtt_ = ms;
            input_round_trip.add(ms);
        }
        return;
    }
    if (!host_)
        return;
    auto s = InputState::decode({data, n});
    if (!s)
        return;
    const auto start = now_us();
    std::lock_guard lock(input_mutex_);
    bool motion = ch == motion_;
    auto d = (motion ? motion_receiver_ : key_receiver_).accept(*s, start);
    if (!d)
        return;
    if (motion) {
        d->pressed.fill(0);
        d->released.fill(0);
        d->buttons_down = d->buttons_up = 0;
    } else {
        d->x = d->y = d->wheel = d->horizontal_wheel = 0;
        d->move_absolute = false;
    }
    if (hooks_.inject)
        hooks_.inject(*d);
    ++input_packets;
    input_latency.add(double(now_us() - start) / 1000.);
}
#ifdef _WIN32
bool Media::send_cursor_packet(std::span<const uint8_t> packet) {
    std::lock_guard lock(channel_mutex_);
    if (!motion_)
        return false;
    GstWebRTCDataChannelState state;
    guint64 buffered = 0;
    g_object_get(motion_, "ready-state", &state, "buffered-amount", &buffered, nullptr);
    if (state != GST_WEBRTC_DATA_CHANNEL_STATE_OPEN || buffered > 4096)
        return false;
    auto* bytes = g_bytes_new(packet.data(), packet.size());
    const bool sent = gst_webrtc_data_channel_send_data_full(motion_, bytes, nullptr);
    g_bytes_unref(bytes);
    return sent;
}
void Media::update_cursor(uint64_t now) {
    if (!config_.gaming || now < next_cursor_check_)
        return;
    if (!host_) {
        if (hooks_.cursor && !received_cursor_) {
            next_cursor_check_ = now + 250000;
            constexpr std::array<uint8_t, 1> request{'V'};
            send_cursor_packet(request);
        }
        return;
    }
    if (!fresh_capture_ || !cursor_requested_)
        return;
    next_cursor_check_ = now + 16667;
    const auto position = fresh_capture_->cursor_position();
    if (last_cursor_ == position && now - last_cursor_send_ < 250000)
        return;
    if (send_cursor_packet(CursorUpdate{++cursor_sequence_, position}.encode())) {
        last_cursor_ = position;
        last_cursor_send_ = now;
    }
}
#endif
void Media::probe_input() {
    if (host_)
        return;
    std::lock_guard lock(channel_mutex_);
    if (!motion_)
        return;
    GstWebRTCDataChannelState state;
    guint64 buffered = 0;
    g_object_get(motion_, "ready-state", &state, "buffered-amount", &buffered, nullptr);
    if (state != GST_WEBRTC_DATA_CHANNEL_STATE_OPEN || buffered > 4096)
        return;
    const auto stamp = now_us();
    std::array<uint8_t, 9> packet{'P'};
    for (unsigned i = 1; i < packet.size(); ++i)
        packet[i] = uint8_t(stamp >> (8 * (8 - i)));
    input_probe_ = stamp;
    auto* bytes = g_bytes_new(packet.data(), packet.size());
    gst_webrtc_data_channel_send_data_full(motion_, bytes, nullptr);
    g_bytes_unref(bytes);
}
void Media::send_input(const InputState& state, bool reliable) {
    if (host_)
        return;
    std::lock_guard lock(channel_mutex_);
    auto* ch = reliable ? keys_ : motion_;
    if (!ch)
        return;
    GstWebRTCDataChannelState ready;
    guint64 buffered = 0;
    g_object_get(ch, "ready-state", &ready, "buffered-amount", &buffered, nullptr);
    if (ready != GST_WEBRTC_DATA_CHANNEL_STATE_OPEN)
        return;
    if (buffered > 4096) {
        if (reliable)
            fail("Input channel congested; disconnected to release host keys");
        return;
    }
    if (!input_baseline_)
        input_baseline_ = state;
    InputState normalized = state;
    normalized.x -= input_baseline_->x;
    normalized.y -= input_baseline_->y;
    normalized.wheel -= input_baseline_->wheel;
    normalized.horizontal_wheel -= input_baseline_->horizontal_wheel;
    auto b = normalized.encode();
    auto* bytes = g_bytes_new(b.data(), b.size());
    GError* e = nullptr;
    if (!gst_webrtc_data_channel_send_data_full(ch, bytes, &e) && e) {
        fail(e->message);
        g_error_free(e);
    }
    g_bytes_unref(bytes);
}
void Media::description(bool offer) {
    auto* promise = gst_promise_new();
    g_signal_emit_by_name(peer_, offer ? "create-offer" : "create-answer", nullptr, promise);
    if (gst_promise_wait(promise) != GST_PROMISE_RESULT_REPLIED) {
        gst_promise_unref(promise);
        throw std::runtime_error("SDP creation failed");
    }
    GstWebRTCSessionDescription* d = nullptr;
    const auto* reply = gst_promise_get_reply(promise);
    if (reply)
        gst_structure_get(reply, offer ? "offer" : "answer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION,
                          &d, nullptr);
    gst_promise_unref(promise);
    if (!d)
        throw std::runtime_error("No SDP from WebRTC");
    promise = gst_promise_new();
    g_signal_emit_by_name(peer_, "set-local-description", d, promise);
    auto result = gst_promise_wait(promise);
    gst_promise_unref(promise);
    if (result != GST_PROMISE_RESULT_REPLIED) {
        gst_webrtc_session_description_free(d);
        throw std::runtime_error("Local SDP rejected");
    }
    gchar* s = gst_sdp_message_as_text(d->sdp);
    signal_(offer ? 'O' : 'A', s);
    g_free(s);
    gst_webrtc_session_description_free(d);
}
void Media::offer() {
    description(true);
}
void Media::signal(char type, const std::string& body) {
    if (type == 'I') {
        auto p = body.find(' ');
        if (p == std::string::npos || p > 2)
            throw std::runtime_error("Invalid ICE candidate");
        unsigned line = unsigned(std::stoul(body.substr(0, p)));
        if (line > 4 || body.size() > 4096)
            throw std::runtime_error("ICE candidate exceeds limits");
        if (!remote_description_) {
            if (pending_ice_.size() >= 64)
                throw std::runtime_error("Too many ICE candidates");
            pending_ice_.emplace_back(line, body.substr(p + 1));
        } else
            g_signal_emit_by_name(peer_, "add-ice-candidate", line, body.c_str() + p + 1);
        return;
    }
    if (type != 'O' && type != 'A')
        return;
    if ((type == 'O') == host_)
        throw std::runtime_error("Unexpected SDP role");
    GstSDPMessage* sdp = nullptr;
    gst_sdp_message_new(&sdp);
    if (gst_sdp_message_parse_buffer(reinterpret_cast<const guint8*>(body.data()),
                                     guint(body.size()), sdp) != GST_SDP_OK) {
        gst_sdp_message_free(sdp);
        throw std::runtime_error("Malformed SDP");
    }
    auto* d = gst_webrtc_session_description_new(
        type == 'O' ? GST_WEBRTC_SDP_TYPE_OFFER : GST_WEBRTC_SDP_TYPE_ANSWER, sdp);
    auto* p = gst_promise_new();
    g_signal_emit_by_name(peer_, "set-remote-description", d, p);
    auto r = gst_promise_wait(p);
    const auto* reply = gst_promise_get_reply(p);
    bool failed = reply && gst_structure_has_field(reply, "error");
    gst_promise_unref(p);
    gst_webrtc_session_description_free(d);
    if (r != GST_PROMISE_RESULT_REPLIED || failed)
        throw std::runtime_error("Remote SDP rejected");
    remote_description_ = true;
    for (const auto& [line, ice] : pending_ice_)
        g_signal_emit_by_name(peer_, "add-ice-candidate", line, ice.c_str());
    pending_ice_.clear();
    if (type == 'O')
        description(false);
}
void Media::incoming_pad(GstPad* pad) {
    if (host_ || GST_PAD_DIRECTION(pad) != GST_PAD_SRC)
        return;
    GstCaps* caps = gst_pad_get_current_caps(pad);
    if (!caps)
        caps = gst_pad_query_caps(pad, nullptr);
    if (!caps || gst_caps_is_empty(caps)) {
        if (caps)
            gst_caps_unref(caps);
        throw std::runtime_error("Missing incoming RTP caps");
    }
    const auto* s = gst_caps_get_structure(caps, 0);
    const char* medium = gst_structure_get_string(s, "media");
    bool audio = medium && std::string(medium) == "audio";
    gst_caps_unref(caps);
    std::string branch;
    if (audio) {
#ifdef _WIN32
        const char* sink = "wasapi2sink low-latency=true";
#else
        const char* sink = "osxaudiosink buffer-time=10000 latency-time=2500";
#endif
        branch = "rtpopusdepay ! opusdec plc=true ! identity name=audio_decoded ! audioconvert ! "
                 "audioresample ! " +
                 std::string(hooks_.headless ? "fakesink sync=false" : sink);
    } else {
        branch = "rtp" + config_.codec + "depay name=depay";
        if (config_.codec != "av1")
            branch += " request-keyframe=true wait-for-keyframe=true";
        branch += " ! " + config_.codec + "parse ! ";
#ifdef _WIN32
        branch += "d3d11" + config_.codec + "dec name=decoder ! " + queue("render_queue") + " ! " +
                  std::string(hooks_.headless ? "fakesink name=video_sink sync=false"
                                              : "d3d11videosink name=video_sink qos=true "
                                                "enable-navigation-events=false ");
        if (!hooks_.headless) {
            if (config_.jitter_ms >= 12)
                branch += "sync=true processing-deadline=0 max-lateness=" +
                          std::to_string(GST_SECOND / config_.fps);
            else
                branch += "sync=false";
        }
#elif defined(__APPLE__)
        if (hooks_.headless)
            branch += "vtdec_hw name=decoder ! " + queue("render_queue") +
                      " ! fakesink name=video_sink sync=false";
        else
            branch +=
                std::string(
                    config_.codec == "av1"    ? "video/x-av1,alignment=tu,stream-format=obu-stream"
                    : config_.codec == "h264" ? "video/x-h264,alignment=au,stream-format=avc"
                                              : "video/x-h265,alignment=au,stream-format=hvc1") +
                " ! appsink name=video_sink sync=false max-buffers=1 drop=true emit-signals=true";
#else
        branch += "decodebin name=decoder ! fakesink name=video_sink sync=false";
#endif
    }
    GstElement* bin = parse(branch, true);
    gst_bin_add(GST_BIN(pipeline_), bin);
    if (audio) {
        auto* e = gst_bin_get_by_name(GST_BIN(bin), "audio_decoded");
        auto* p = gst_element_get_static_pad(e, "src");
        gst_pad_add_probe(
            p, GST_PAD_PROBE_TYPE_BUFFER,
            +[](GstPad*, GstPadProbeInfo*, gpointer u) {
                static_cast<Media*>(u)->decoded_audio.mark();
                return GST_PAD_PROBE_OK;
            },
            this, nullptr);
        gst_object_unref(p);
        gst_object_unref(e);
    }
    if (!audio) {
        video_sink_ = gst_bin_get_by_name(GST_BIN(bin), "video_sink");
#ifdef _WIN32
        if (hooks_.video_handle && GST_IS_VIDEO_OVERLAY(video_sink_))
            gst_video_overlay_set_window_handle(GST_VIDEO_OVERLAY(video_sink_),
                                                hooks_.video_handle);
        if (!hooks_.headless && config_.jitter_ms >= 12)
            setting(video_sink_, "sampling-method", "anisotropic");
        if (hooks_.video_size) {
            auto* sink_pad = gst_element_get_static_pad(video_sink_, "sink");
            gst_pad_add_probe(
                sink_pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                +[](GstPad*, GstPadProbeInfo* info, gpointer user) {
                    auto* event = GST_PAD_PROBE_INFO_EVENT(info);
                    if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
                        GstCaps* caps = nullptr;
                        gst_event_parse_caps(event, &caps);
                        const auto* format = gst_caps_get_structure(caps, 0);
                        int width, height, par_n = 1, par_d = 1;
                        if (gst_structure_get_int(format, "width", &width) &&
                            gst_structure_get_int(format, "height", &height)) {
                            gst_structure_get_fraction(format, "pixel-aspect-ratio", &par_n,
                                                       &par_d);
                            guint display_n, display_d;
                            if (gst_video_calculate_display_ratio(&display_n, &display_d, width,
                                                                 height, par_n, par_d, 1, 1))
                                static_cast<Media*>(user)->hooks_.video_size(display_n, display_d);
                        }
                    }
                    return GST_PAD_PROBE_OK;
                },
                this, nullptr);
            gst_object_unref(sink_pad);
        }
#elif defined(__APPLE__)
        if (!hooks_.headless)
            g_signal_connect(video_sink_, "new-sample",
                             G_CALLBACK(+[](GstAppSink* sink, gpointer u) -> GstFlowReturn {
                                 auto* m = static_cast<Media*>(u);
                                 auto* sample = gst_app_sink_pull_sample(sink);
                                 if (!sample)
                                     return GST_FLOW_EOS;
                                 if (m->hooks_.video)
                                     m->hooks_.video(sample);
                                 gst_sample_unref(sample);
                                 return GST_FLOW_OK;
                             }),
                             this);
#endif
        auto* decoder = gst_bin_get_by_name(GST_BIN(bin), "decoder");
        if (decoder) {
            for (auto entering : {true, false}) {
                auto* p = gst_element_get_static_pad(decoder, entering ? "sink" : "src");
                if (p) {
                    gst_pad_add_probe(p,GST_PAD_PROBE_TYPE_BUFFER,entering?+[](GstPad*,GstPadProbeInfo* i,gpointer u){if(auto* b=GST_PAD_PROBE_INFO_BUFFER(i))static_cast<Media*>(u)->timing(false,true,b);return GST_PAD_PROBE_OK;}:+[](GstPad*,GstPadProbeInfo* i,gpointer u){if(auto* b=GST_PAD_PROBE_INFO_BUFFER(i)){auto* m=static_cast<Media*>(u);m->decoded.mark();m->timing(false,false,b);}return GST_PAD_PROBE_OK;},this,nullptr);
                    gst_object_unref(p);
                }
            }
            gst_object_unref(decoder);
            auto* p = gst_element_get_static_pad(video_sink_, "sink");
            gst_pad_add_probe(
                p, GST_PAD_PROBE_TYPE_BUFFER,
                +[](GstPad*, GstPadProbeInfo* i, gpointer u) {
                    if (GST_PAD_PROBE_INFO_BUFFER(i))
                        static_cast<Media*>(u)->submitted.mark();
                    return GST_PAD_PROBE_OK;
                },
                this, nullptr);
            gst_object_unref(p);
        }
    }
    auto* sink = gst_element_get_static_pad(bin, "sink");
    auto result = gst_pad_link(pad, sink);
    gst_object_unref(sink);
    if (result != GST_PAD_LINK_OK)
        throw std::runtime_error("Incoming media link failed");
    if (!gst_element_sync_state_with_parent(bin))
        throw std::runtime_error("Incoming decoder failed");
}
bool Media::connected() const {
    GstWebRTCPeerConnectionState s;
    g_object_get(peer_, "connection-state", &s, nullptr);
    return s == GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED;
}
void Media::tick() {
    {
        std::lock_guard lock(error_mutex_);
        if (!error_.empty())
            throw std::runtime_error(error_);
    }
    {
        std::lock_guard lock(input_mutex_);
        if (hooks_.inject && key_receiver_.expired(now_us()))
            hooks_.inject(key_receiver_.release());
    }
#ifdef _WIN32
    if (config_.gaming && (host_ ? cursor_requested_.load() : bool(hooks_.cursor)))
        update_cursor(now_us());
#endif
    auto* bus = gst_element_get_bus(pipeline_);
    while (auto* msg =
               gst_bus_pop_filtered(bus, GstMessageType(GST_MESSAGE_ERROR | GST_MESSAGE_EOS))) {
        std::string text = "Media stream ended";
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError* e = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(msg, &e, &debug);
            text = e ? e->message : text;
            if (debug)
                text += " (" + std::string(debug) + ")";
            g_clear_error(&e);
            g_free(debug);
        }
        gst_message_unref(msg);
        gst_object_unref(bus);
        throw std::runtime_error(text);
    }
    gst_object_unref(bus);
    GstWebRTCPeerConnectionState s;
    g_object_get(peer_, "connection-state", &s, nullptr);
    if (s == GST_WEBRTC_PEER_CONNECTION_STATE_FAILED ||
        s == GST_WEBRTC_PEER_CONNECTION_STATE_CLOSED)
        throw std::runtime_error("WebRTC connection failed");
    if (host_ && !gates_open_ && s == GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED) {
        for (const char* name : {"video_gate", "audio_gate"}) {
            auto* gate = gst_bin_get_by_name(GST_BIN(pipeline_), name);
            if (gate) {
                g_object_set(gate, "drop", FALSE, nullptr);
                gst_object_unref(gate);
            }
        }
        gates_open_ = true;
#if defined(_WIN32) || defined(__APPLE__)
        // Keep the first display frame even when the desktop remains idle.
        if (fresh_capture_)
            fresh_capture_->start();
#endif
    }
    const auto stats_time = now_us();
    if (video_sink_ && stats_time >= next_render_read_) {
        next_render_read_ = stats_time + 1000000;
        GstStructure* stats = nullptr;
        g_object_get(video_sink_, "stats", &stats, nullptr);
        if (stats) {
            guint64 count = 0;
            gst_structure_get_uint64(stats, "rendered", &count);
            auto t = now_us();
            if (!previous_render_time_) {
                previous_render_count_ = count;
                previous_render_time_ = t;
            } else if (t - previous_render_time_ >= 1000000) {
                presented_fps_ = double(count - previous_render_count_) * 1e6 /
                                 double(t - previous_render_time_);
                previous_render_count_ = count;
                previous_render_time_ = t;
            }
            gst_structure_free(stats);
        }
    }
}
std::string Media::statistics() {
    std::ostringstream s;
    s << std::fixed << std::setprecision(1) << "Capture output " << captured.fps() << " | Encode "
      << encoded.fps() << " | Decode " << decoded.fps() << " | Submit " << submitted.fps()
      << " FPS\n";
    auto e = encode_latency.summary(), d = decode_latency.summary(), i = input_latency.summary();
    s << "Encode p50/p95/p99 ";
    if (e.count)
        s << e.median << "/" << e.p95 << "/" << e.p99 << " ms";
    else
        s << "n/a";
    s << " | Decode ";
    if (d.count)
        s << d.median << "/" << d.p95 << "/" << d.p99 << " ms";
    else
        s << "n/a";
    s << "\nInput dispatch p95 ";
    if (i.count)
        s << i.p95 << " ms";
    else
        s << "n/a";
    s << " | Codec " << config_.codec << " | " << encoder_name_ << "\nEncoded payload ";
    if (host_)
        s << double(encoded_bytes_.load()) * 8. / double(now_us() - started_) << " Mbps";
    else
        s << "n/a";
    s << " | Input packets " << input_packets.load() << "\nRTT ";
    if (rtt_ms_)
        s << *rtt_ms_ << " ms";
    else
        s << "n/a";
    s << " | Jitter ";
    if (jitter_ms_)
        s << *jitter_ms_ << " ms";
    else
        s << "n/a";
    s << " | Loss ";
    if (loss_percent_)
        s << *loss_percent_ << "%";
    else
        s << "n/a";
    if (!host_) {
        const auto rtt = input_round_trip.summary();
        const auto cadence = submitted.intervals.summary();
        s << "\nInput channel RTT p95 ";
        if (rtt.count)
            s << rtt.p95 << " ms";
        else
            s << "n/a";
        s << " | Frame interval p95 ";
        if (cadence.count)
            s << cadence.p95 << " ms";
        else
            s << "n/a";
    } else if (config_.automatic) {
        s << " | Adaptive target " << active_bitrate_ / 1000. << " Mbps";
    }
    s << "\nTrue input-to-display and capture duration: unmeasured";
    return s.str();
}
std::string Media::csv_row() {
    std::ostringstream s;
    auto e = encode_latency.summary(), d = decode_latency.summary(), i = input_latency.summary(),
         p = submitted.intervals.summary();
    s << now_us() << ',' << captured.fps() << ',' << encoded.fps() << ',' << decoded.fps() << ','
      << submitted.fps() << ',' << presented_fps_.load() << ',';
    if (e.count)
        s << e.median << ',' << e.p95 << ',' << e.p99;
    else
        s << ",,";
    s << ',';
    if (d.count)
        s << d.median << ',' << d.p95 << ',' << d.p99;
    else
        s << ",,";
    s << ',';
    if (i.count)
        s << i.p95;
    s << ',';
    if (p.count)
        s << p.p95;
    const auto input = input_round_trip.summary();
    s << ',';
    if (input.count)
        s << input.p95;
    s << ',';
    if (interval_loss_)
        s << *interval_loss_;
    s << ',';
    if (host_)
        s << active_bitrate_;
    return s.str();
}
std::string Media::webrtc_statistics() {
    auto* p = gst_promise_new();
    g_signal_emit_by_name(peer_, "get-stats", nullptr, p);
    std::string out;
    if (gst_promise_wait(p) == GST_PROMISE_RESULT_REPLIED) {
        const auto* s = gst_promise_get_reply(p);
        if (s) {
            auto number = [](const GstStructure* s, const char* key) -> std::optional<double> {
                const auto* v = gst_structure_get_value(s, key);
                if (!v)
                    return {};
                if (G_VALUE_HOLDS_DOUBLE(v))
                    return g_value_get_double(v);
                if (G_VALUE_HOLDS_UINT64(v))
                    return double(g_value_get_uint64(v));
                if (G_VALUE_HOLDS_INT64(v))
                    return double(g_value_get_int64(v));
                if (G_VALUE_HOLDS_UINT(v))
                    return g_value_get_uint(v);
                if (G_VALUE_HOLDS_INT(v))
                    return g_value_get_int(v);
                return {};
            };
            std::function<void(const GstStructure*)> visit = [&](const GstStructure* item) {
                int type = -1;
                gst_structure_get_enum(item, "type", GST_TYPE_WEBRTC_STATS_TYPE, &type);
                if (type == GST_WEBRTC_STATS_REMOTE_INBOUND_RTP ||
                    type == GST_WEBRTC_STATS_CANDIDATE_PAIR) {
                    auto r = number(item, type == GST_WEBRTC_STATS_CANDIDATE_PAIR
                                              ? "current-round-trip-time"
                                              : "round-trip-time");
                    if (r && *r >= 0)
                        rtt_ms_ = *r * 1000.;
                }
                const auto* kind = gst_structure_get_string(item, "kind");
                if (type == GST_WEBRTC_STATS_INBOUND_RTP && kind &&
                    std::string_view(kind) == "video") {
                    if (auto j = number(item, "jitter"); j && *j >= 0)
                        jitter_ms_ = *j * 1000.;
                    auto lost = number(item, "packets-lost"),
                         received = number(item, "packets-received");
                    if (lost && received && *lost >= 0 && *received + *lost > 0) {
                        loss_percent_ = *lost * 100. / (*lost + *received);
                        if (inbound_packets_ && inbound_lost_ && *received >= *inbound_packets_ &&
                            *lost >= *inbound_lost_) {
                            auto delta_lost = *lost - *inbound_lost_;
                            auto delta_total = *received - *inbound_packets_ + delta_lost;
                            if (delta_total > 0)
                                interval_loss_ = delta_lost * 100. / delta_total;
                        }
                        inbound_packets_ = *received;
                        inbound_lost_ = *lost;
                    }
                }
                for (int i = 0; i < gst_structure_n_fields(item); ++i) {
                    const auto* v =
                        gst_structure_get_value(item, gst_structure_nth_field_name(item, i));
                    if (GST_VALUE_HOLDS_STRUCTURE(v))
                        visit(gst_value_get_structure(v));
                }
            };
            interval_loss_.reset();
            visit(s);
            auto* text = gst_structure_to_string(s);
            out = text;
            g_free(text);
        }
    }
    gst_promise_unref(p);
    return out;
}
std::string Media::network_feedback() const {
    if (host_ || !config_.automatic || !interval_loss_)
        return {};
    std::ostringstream s;
    s << *interval_loss_ << ' ' << jitter_ms_.value_or(0) << ' ' << latest_input_rtt_.load();
    return s.str();
}
void Media::apply_network_feedback(const std::string& report) {
    if (!host_ || !config_.automatic || !encoder_ || report.size() > 100)
        return;
    double loss, jitter, input_rtt;
    std::istringstream values(report);
    if (!(values >> loss >> jitter >> input_rtt) || !std::isfinite(loss) ||
        !std::isfinite(jitter) || !std::isfinite(input_rtt) || loss < 0 || loss > 100 ||
        jitter < 0 || jitter > 1000 || input_rtt < -1 || input_rtt > 1000)
        return;
    if (input_rtt >= 0 && (!baseline_input_rtt_ || input_rtt < *baseline_input_rtt_))
        baseline_input_rtt_ = input_rtt;
    const bool queue_growth =
        baseline_input_rtt_ && input_rtt > *baseline_input_rtt_ + 10 && jitter > 2;
    int target = active_bitrate_;
    if (loss > 0.5 || queue_growth) {
        target = std::max(5000, active_bitrate_ * 4 / 5);
        healthy_intervals_ = 0;
    } else if (loss < 0.1 && ++healthy_intervals_ >= 6) {
        target = std::min(config_.bitrate, active_bitrate_ + 1000);
        healthy_intervals_ = 0;
    }
    if (target == active_bitrate_)
        return;
    active_bitrate_ = target;
    setting(encoder_, "bitrate", std::to_string(target));
}
std::string Media::capabilities() {
    std::ostringstream s;
    s << gst_version_string() << "\n";
    for (auto n : {"webrtcbin",
                   "nicesrc",
                   "nicesink",
                   "dtlsenc",
                   "srtpenc",
                   "sctpenc",
                   "d3d11screencapturesrc",
                   "nvd3d11h264enc",
                   "nvd3d11h265enc",
                   "nvd3d11av1enc",
                   "amfh264enc",
                   "qsvh264enc",
                   "d3d11h264dec",
                   "d3d11h265dec",
                   "d3d11av1dec",
                   "wasapi2src",
                   "opusenc",
                   "opusdec",
                   "h264parse",
                   "h265parse",
                   "rtph264depay",
                   "rtph265depay",
                   "rtpopusdepay",
                   "osxaudiosink",
                   "appsink",
                   "vtenc_h264_hw",
                   "vtenc_h265_hw",
                   "vtdec_hw",
                   "videotestsrc",
                   "audiotestsrc",
                   "av1parse",
                   "rtpav1depay"})
        s << n << ": " << (exists(n) ? "available" : "unavailable") << '\n';
    return s.str();
}
} // namespace lantern
