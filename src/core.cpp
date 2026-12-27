#include "lantern/core.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace lantern {
uint64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void Config::validate() const {
    if ((width == 0) != (height == 0) || (width && (width < 160 || height < 64 || width > 7680 ||
                                                    height > 4320 || width % 2 || height % 2)))
        throw std::runtime_error(
            "Resolution must be native (0x0) or even dimensions within 160x64..7680x4320");
    constexpr int rates[] = {30, 60, 90, 120, 144, 165, 180, 240};
    if (std::find(std::begin(rates), std::end(rates), fps) == std::end(rates))
        throw std::runtime_error("Unsupported FPS selection");
    if (bitrate < 5000 || bitrate > 500000)
        throw std::runtime_error("Bitrate must be 5000..500000 kbit/s");
    if (codec != "h264" && codec != "h265" && codec != "av1")
        throw std::runtime_error("Codec must be h264, h265 or av1");
    if (encoder != "auto" && encoder != "nv" && encoder != "amf" && encoder != "qsv")
        throw std::runtime_error("Unknown encoder");
    if (preset != "p1" && preset != "p4")
        throw std::runtime_error("Preset must be p1 or p4");
    if (monitor < 0 || monitor > 31 || jitter_ms < 0 || jitter_ms > 30)
        throw std::runtime_error("Invalid monitor or jitter buffer");
}
std::string Config::serialize() const {
    validate();
    std::ostringstream s;
    s << width << ' ' << height << ' ' << fps << ' ' << bitrate << ' ' << monitor << ' ' << codec
      << ' ' << encoder << ' ' << preset << ' ' << audio << ' ' << gaming << ' ' << test << ' '
      << jitter_ms << ' ' << automatic;
    return s.str();
}
Config Config::parse(const std::string& s) {
    Config c;
    std::istringstream i(s);
    std::string extra;
    if (!(i >> c.width >> c.height >> c.fps >> c.bitrate >> c.monitor >> c.codec >> c.encoder >>
          c.preset >> c.audio >> c.gaming >> c.test >> c.jitter_ms >> c.automatic) ||
        (i >> extra))
        throw std::runtime_error("Invalid session configuration");
    c.validate();
    return c;
}
static void put(Bytes& b, uint64_t n, unsigned count) {
    for (unsigned i = count; i; --i)
        b.push_back(static_cast<uint8_t>(n >> ((i - 1) * 8)));
}
static uint64_t get(std::span<const uint8_t> b, size_t& p, unsigned n) {
    uint64_t v = 0;
    while (n--)
        v = (v << 8) | b[p++];
    return v;
}
Bytes CursorUpdate::encode() const {
    Bytes result;
    result.reserve(14);
    result.push_back('C');
    put(result, sequence, 8);
    result.push_back(static_cast<uint8_t>(position.shape));
    put(result, position.x, 2);
    put(result, position.y, 2);
    return result;
}
std::optional<CursorUpdate> CursorUpdate::decode(std::span<const uint8_t> bytes) {
    if (bytes.size() != 14 || bytes[0] != 'C' ||
        bytes[9] >= static_cast<uint8_t>(CursorShape::Count))
        return {};
    size_t offset = 1;
    CursorUpdate update;
    update.sequence = get(bytes, offset, 8);
    if (!update.sequence)
        return {};
    update.position.shape = static_cast<CursorShape>(bytes[offset++]);
    update.position.x = uint16_t(get(bytes, offset, 2));
    update.position.y = uint16_t(get(bytes, offset, 2));
    return update;
}
Bytes InputState::encode() const {
    Bytes b;
    b.reserve(80);
    b.push_back(1);
    put(b, sequence, 8);
    put(b, static_cast<uint64_t>(x), 8);
    put(b, static_cast<uint64_t>(y), 8);
    put(b, static_cast<uint64_t>(wheel), 8);
    put(b, static_cast<uint64_t>(horizontal_wheel), 8);
    b.insert(b.end(), keys.begin(), keys.end());
    b.push_back(buttons);
    b.push_back(gaming);
    put(b, absolute_x, 2);
    put(b, absolute_y, 2);
    return b;
}
std::optional<InputState> InputState::decode(std::span<const uint8_t> b) {
    if (b.size() != 79 || b[0] != 1 || b[74] > 1 || b[73] > 31)
        return std::nullopt;
    InputState s;
    size_t p = 1;
    s.sequence = get(b, p, 8);
    s.x = static_cast<int64_t>(get(b, p, 8));
    s.y = static_cast<int64_t>(get(b, p, 8));
    s.wheel = static_cast<int64_t>(get(b, p, 8));
    s.horizontal_wheel = static_cast<int64_t>(get(b, p, 8));
    std::copy_n(b.begin() + p, 32, s.keys.begin());
    p += 32;
    s.buttons = b[p++];
    s.gaming = b[p++];
    s.absolute_x = static_cast<uint16_t>(get(b, p, 2));
    s.absolute_y = static_cast<uint16_t>(get(b, p, 2));
    return s;
}
void InputState::key(unsigned u, bool down) {
    if (u >= 256)
        return;
    auto& b = keys[u / 8];
    if (down)
        b |= uint8_t(1u << (u % 8));
    else
        b &= uint8_t(~(1u << (u % 8)));
}
std::optional<InputDelta> InputReceiver::accept(const InputState& s, uint64_t time) {
    if (s.sequence <= previous_.sequence)
        return std::nullopt;
    // Bounded arithmetic rejects malformed peers without signed overflow.
    auto difference = [](int64_t a, int64_t b) -> std::optional<int64_t> {
        constexpr int64_t limit = 1000000;
        if (a > std::numeric_limits<int64_t>::max() - limit ||
            a < std::numeric_limits<int64_t>::min() + limit)
            return {};
        if (b > a + limit || b < a - limit)
            return {};
        return a - b;
    };
    auto x = difference(s.x, previous_.x), y = difference(s.y, previous_.y),
         w = difference(s.wheel, previous_.wheel),
         h = difference(s.horizontal_wheel, previous_.horizontal_wheel);
    if (!x || !y || !w || !h)
        return {};
    InputDelta d;
    d.x = *x;
    d.y = *y;
    d.wheel = *w;
    d.horizontal_wheel = *h;
    d.gaming = s.gaming;
    d.absolute_x = s.absolute_x;
    d.absolute_y = s.absolute_y;
    d.move_absolute =
        !s.gaming && (!received_at_ || previous_.gaming || s.absolute_x != previous_.absolute_x ||
                      s.absolute_y != previous_.absolute_y);
    for (size_t i = 0; i < 32; ++i) {
        d.pressed[i] = s.keys[i] & ~previous_.keys[i];
        d.released[i] = previous_.keys[i] & ~s.keys[i];
    }
    d.buttons_down = s.buttons & ~previous_.buttons;
    d.buttons_up = previous_.buttons & ~s.buttons;
    previous_ = s;
    received_at_ = time;
    return d;
}
InputDelta InputReceiver::release() {
    InputDelta d;
    d.released = previous_.keys;
    d.buttons_up = previous_.buttons;
    previous_.keys.fill(0);
    previous_.buttons = 0;
    received_at_ = 0;
    return d;
}
bool InputReceiver::expired(uint64_t time) const {
    return received_at_ && time - received_at_ > 250000;
}
void Samples::add(double v) {
    if (!std::isfinite(v) || v < 0)
        return;
    std::lock_guard lock(mutex_);
    if (values_.size() < 16384)
        values_.push_back(v);
    else {
        values_[next_] = v;
        next_ = (next_ + 1) % values_.size();
    }
}
Samples::Summary Samples::summary() const {
    std::vector<double> v;
    {
        std::lock_guard lock(mutex_);
        v = values_;
    }
    if (v.empty())
        return {};
    std::sort(v.begin(), v.end());
    auto q = [&](double p) {
        return v[std::min(v.size() - 1, size_t(std::ceil(p * v.size()) - 1))];
    };
    return {v.size(), q(.5), q(.95), q(.99)};
}
void Stage::mark(uint64_t t) {
    std::lock_guard lock(mutex);
    if (count)
        intervals.add(double(t - last) / 1000.);
    else
        first = t;
    last = t;
    ++count;
    recent.push_back(t);
    while (recent.size() > 1 && t - recent.front() > 2000000)
        recent.pop_front();
}
double Stage::fps(uint64_t t) const {
    std::lock_guard lock(mutex);
    if (recent.size() < 2 || t < last || t - last > 1000000)
        return 0;
    return double(recent.size() - 1) * 1e6 / double(std::max(last, t) - recent.front());
}
std::string hex(std::span<const uint8_t> b) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2);
    for (auto v : b) {
        s += d[v >> 4];
        s += d[v & 15];
    }
    return s;
}
std::optional<Bytes> unhex(const std::string& s) {
    if (s.size() % 2)
        return {};
    Bytes b;
    for (size_t p = 0; p < s.size(); p += 2) {
        unsigned v;
        auto r = std::from_chars(s.data() + p, s.data() + p + 2, v, 16);
        if (r.ec != std::errc{} || r.ptr != s.data() + p + 2)
            return {};
        b.push_back(uint8_t(v));
    }
    return b;
}
} // namespace lantern
