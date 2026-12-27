#pragma once
#include "core.hpp"
#include <atomic>
#include <gst/gst.h>
#include <gst/webrtc/webrtc.h>
#include <map>
#include <memory>

namespace lantern {
class FreshCapture;
struct Hooks {
    uintptr_t video_handle = 0;
    bool headless = false;
    std::function<void(const std::string&)> status;
    std::function<void(const InputDelta&)> inject;
    std::function<void(GstSample*)> video;
    std::function<void(int, int)> video_size;
    std::function<void(CursorPosition)> cursor;
};
class Media {
    Config config_;
    bool host_;
    Hooks hooks_;
    std::function<void(char, const std::string&)> signal_;
    GstElement *pipeline_ = nullptr, *peer_ = nullptr, *encoder_ = nullptr, *video_sink_ = nullptr;
    GstWebRTCDataChannel *motion_ = nullptr, *keys_ = nullptr;
    std::mutex channel_mutex_, input_mutex_, error_mutex_, timing_mutex_;
    InputReceiver motion_receiver_, key_receiver_;
    std::optional<InputState> input_baseline_;
    std::string error_, encoder_name_;
    std::vector<std::pair<unsigned, std::string>> pending_ice_;
    bool remote_description_ = false;
    uint64_t previous_render_count_ = 0, previous_render_time_ = 0, started_ = now_us();
    uint64_t next_render_read_ = 0;
    std::atomic<uint64_t> encoded_bytes_ = 0;
    std::atomic<double> presented_fps_ = 0;
    std::map<uint64_t, uint64_t> encode_times_, decode_times_;
    std::optional<uint64_t> encode_pts_offset_;
    std::optional<double> rtt_ms_, jitter_ms_, loss_percent_;
    std::optional<double> inbound_packets_, inbound_lost_, interval_loss_;
    std::optional<double> baseline_input_rtt_;
    std::atomic<uint64_t> input_probe_ = 0;
    std::atomic<double> latest_input_rtt_ = -1;
#ifdef _WIN32
    std::atomic<bool> cursor_requested_ = false;
    std::atomic<uint64_t> received_cursor_ = 0;
    uint64_t next_cursor_check_ = 0, last_cursor_send_ = 0, cursor_sequence_ = 0;
    std::optional<CursorPosition> last_cursor_;
    void update_cursor(uint64_t now);
    bool send_cursor_packet(std::span<const uint8_t>);
#endif
    int active_bitrate_ = 0;
    unsigned healthy_intervals_ = 0;
    bool gates_open_ = false;
    std::unique_ptr<FreshCapture> fresh_capture_;
    void attach_channel(GstWebRTCDataChannel*);
    void receive_input(GstWebRTCDataChannel*, GBytes*);
    void incoming_pad(GstPad*);
    void fail(const std::string&);
    void description(bool offer);
    void probe(const char* element, const char* pad, GstPadProbeCallback callback);
    void timing(bool encode, bool entering, GstBuffer*);

  public:
    Stage captured, encoded, decoded, submitted, decoded_audio;
    Samples encode_latency, decode_latency, input_latency, input_round_trip;
    std::atomic<uint64_t> input_packets = 0;
    Media(Config, bool host, Hooks, std::function<void(char, const std::string&)>);
    ~Media();
    void offer();
    void signal(char, const std::string&);
    void send_input(const InputState&, bool reliable);
    void probe_input();
    std::string network_feedback() const;
    void apply_network_feedback(const std::string& report);
    void tick();
    std::string statistics();
    std::string csv_row();
    std::string webrtc_statistics();
    double presented_fps() const { return presented_fps_; }
    bool connected() const;
    static std::string capabilities();
};
} // namespace lantern
