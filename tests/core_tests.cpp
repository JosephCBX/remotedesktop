#include "lantern/core.hpp"
#include <cmath>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
using namespace lantern;
static int checks = 0;
static void check(bool b, const char* m) {
    ++checks;
    if (!b)
        throw std::runtime_error(m);
}
template <class F> void rejects(F f) {
    bool failed = false;
    try {
        f();
    } catch (...) {
        failed = true;
    }
    check(failed, "expected validation rejection");
}
int main() {
    try {
        Config c;
        check(Config::parse(c.serialize()).fps == 60, "default FPS");
        for (int fps : {30, 60, 90, 120, 144, 165, 180, 240}) {
            c.fps = fps;
            c.validate();
        }
        c.fps = 241;
        rejects([&] { c.validate(); });
        c = Config{};
        c.bitrate = 500000;
        c.validate();
        c.width = 1919;
        rejects([&] { c.validate(); });
        c = Config{};
        c.codec = "h264 ! filesink";
        rejects([&] { c.validate(); });
        rejects([] { Config::parse("garbage"); });
        InputState s;
        s.sequence = 1;
        s.x = -123;
        s.y = 456;
        s.wheel = -120;
        s.horizontal_wheel = 30;
        s.buttons = 5;
        s.key(4, true);
        s.key(224, true);
        s.absolute_x = 65535;
        s.absolute_y = 1234;
        auto b = s.encode();
        check(b.size() == 79, "wire size");
        auto round = InputState::decode(b);
        check(round && round->encode() == b, "wire round trip");
        b.pop_back();
        check(!InputState::decode(b), "reject truncation");
        b = s.encode();
        b[74] = 2;
        check(!InputState::decode(b), "reject invalid mode");
        const CursorUpdate cursor{0x0102030405060708ULL, {0xabcd, 0x1234, CursorShape::Hand}};
        auto cursor_bytes = cursor.encode();
        check(cursor_bytes == Bytes{'C', 1, 2, 3, 4, 5, 6, 7, 8, uint8_t(CursorShape::Hand),
                                    0xab, 0xcd, 0x12, 0x34}, "cursor wire format");
        auto received_cursor = CursorUpdate::decode(cursor_bytes);
        check(received_cursor && received_cursor->sequence == cursor.sequence &&
                  received_cursor->position == cursor.position, "cursor wire round trip");
        cursor_bytes[9] = uint8_t(CursorShape::Count);
        check(!CursorUpdate::decode(cursor_bytes), "reject unknown cursor shape");
        cursor_bytes.pop_back();
        check(!CursorUpdate::decode(cursor_bytes), "reject truncated cursor update");
        const auto hidden_cursor = CursorUpdate::decode(CursorUpdate{9, {}}.encode());
        check(hidden_cursor && hidden_cursor->position.shape == CursorShape::Hidden,
              "hidden cursor update");
        InputReceiver r;
        auto d = r.accept(s, 100);
        check(d && d->x == -123 && d->pressed[0] == 16, "initial input");
        check(!r.accept(s, 200), "duplicate suppression");
        auto old = s;
        old.sequence = 0;
        check(!r.accept(old, 200), "reorder suppression");
        s.sequence = 4;
        s.x += 31;
        s.y -= 90;
        d = r.accept(s, 300);
        check(d && d->x == 31 && d->y == -90, "loss recovery cumulative deltas");
        check(r.expired(250301), "input watchdog");
        d = r.release();
        check(d->released[0] == 16 && d->buttons_up == 5, "release held state");
        check(!r.expired(300000), "watchdog resets");
        s.sequence = 5;
        s.x += 1;
        d = r.accept(s, 400000);
        check(d && d->x == 1, "release retains motion baseline");
        auto bad = s;
        bad.sequence = 6;
        bad.x = std::numeric_limits<int64_t>::min();
        check(!r.accept(bad, 400001), "reject overflow");
        bad.x = s.x + 1000001;
        check(!r.accept(bad, 400001), "reject implausible delta");
        // Random loss, duplication and reordering: delivered total must equal newest cumulative
        // position.
        std::mt19937 gen(42);
        InputReceiver receiver;
        InputState input;
        int64_t total_x = 0, total_y = 0;
        for (int i = 0; i < 10000; ++i) {
            ++input.sequence;
            input.x += int(gen() % 101) - 50;
            input.y += int(gen() % 101) - 50;
            if (gen() % 4) {
                auto delta = receiver.accept(input, now_us());
                if (delta) {
                    total_x += delta->x;
                    total_y += delta->y;
                }
                check(!receiver.accept(input, now_us()), "random duplicate");
            }
        }
        ++input.sequence;
        auto delta = receiver.accept(input, now_us());
        total_x += delta->x;
        total_y += delta->y;
        check(total_x == input.x && total_y == input.y, "lossy motion conservation");
        Samples samples;
        for (int i = 1; i <= 100; ++i)
            samples.add(i);
        samples.add(std::nan(""));
        auto q = samples.summary();
        check(q.count == 100 && q.median == 50 && q.p95 == 95 && q.p99 == 99,
              "nearest rank percentiles");
        Stage stage;
        stage.mark(1000000);
        stage.mark(1001000);
        check(stage.fps(1001000) == 1000, "measured FPS");
        check(stage.fps(3000000) == 0, "stalled stage is not live FPS");
        check(unhex(hex({reinterpret_cast<const uint8_t*>("abc"), 3})).value() ==
                  Bytes({'a', 'b', 'c'}),
              "hex round trip");
        check(!unhex("zz") && !unhex("a"), "hex validation");
        std::cout << "PASS " << checks << " checks\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
