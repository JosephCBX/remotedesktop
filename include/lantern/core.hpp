#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace lantern {
using Bytes = std::vector<uint8_t>;
uint64_t now_us();
struct Config {
    int width = 1920, height = 1080, fps = 60, bitrate = 50000, monitor = 0;
    std::string codec = "h264", encoder = "auto", preset = "p1";
    bool audio = true, gaming = true, test = false, overlay = true, automatic = false;
    int jitter_ms = 2;
    void validate() const;
    std::string serialize() const;
    static Config parse(const std::string&);
};
// Versioned, endian-independent input snapshots. Cumulative movement and scroll
// recover missing datagrams without applying duplicate deltas.
struct InputState {
    uint64_t sequence = 0;
    int64_t x = 0, y = 0, wheel = 0, horizontal_wheel = 0;
    std::array<uint8_t, 32> keys{}; // USB HID keyboard usages 0..255
    uint8_t buttons = 0;
    bool gaming = true;
    uint16_t absolute_x = 0, absolute_y = 0; // desktop mode only
    Bytes encode() const;
    static std::optional<InputState> decode(std::span<const uint8_t>);
    void key(unsigned usage, bool down);
};
struct InputDelta {
    int64_t x = 0, y = 0, wheel = 0, horizontal_wheel = 0;
    std::array<uint8_t, 32> pressed{}, released{};
    uint8_t buttons_down = 0, buttons_up = 0;
    bool gaming = true;
    bool move_absolute = false;
    uint16_t absolute_x = 0, absolute_y = 0;
};
enum class CursorShape : uint8_t {
    Hidden, Arrow, Text, Hand, Wait, Crosshair, ResizeHorizontal, ResizeVertical, Move, Count
};
struct CursorPosition {
    uint16_t x = 0, y = 0;
    CursorShape shape = CursorShape::Hidden;
    bool operator==(const CursorPosition&) const = default;
};
struct CursorUpdate {
    uint64_t sequence = 0;
    CursorPosition position;
    Bytes encode() const;
    static std::optional<CursorUpdate> decode(std::span<const uint8_t>);
};
class InputReceiver {
    InputState previous_{};
    uint64_t received_at_ = 0;

  public:
    std::optional<InputDelta> accept(const InputState&, uint64_t time_us);
    InputDelta release();
    bool expired(uint64_t time_us) const;
};
class Samples {
    mutable std::mutex mutex_;
    std::vector<double> values_;
    size_t next_ = 0;

  public:
    void add(double value);
    struct Summary {
        size_t count = 0;
        double median = 0, p95 = 0, p99 = 0;
    };
    Summary summary() const;
};
struct Stage {
    mutable std::mutex mutex;
    uint64_t count = 0, first = 0, last = 0;
    Samples intervals;
    std::deque<uint64_t> recent;
    void mark(uint64_t time_us = now_us());
    double fps(uint64_t time_us = now_us()) const;
};
std::string hex(std::span<const uint8_t>);
std::optional<Bytes> unhex(const std::string&);
} // namespace lantern
