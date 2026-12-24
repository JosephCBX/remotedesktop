#include "lantern/macos.hpp"
#import <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <algorithm>
#include <bit>
#include <stdexcept>

namespace lantern {
std::vector<CGDirectDisplayID> mac_displays() {
    uint32_t count = 0;
    if (CGGetActiveDisplayList(0, nullptr, &count) != kCGErrorSuccess)
        throw std::runtime_error("Could not enumerate active displays");
    std::vector<CGDirectDisplayID> displays(count);
    if (count && CGGetActiveDisplayList(count, displays.data(), &count) != kCGErrorSuccess)
        throw std::runtime_error("Could not enumerate active displays");
    displays.resize(count);
    std::sort(displays.begin(), displays.end());
    auto main = std::find(displays.begin(), displays.end(), CGMainDisplayID());
    if (main != displays.end())
        std::rotate(displays.begin(), main, main + 1);
    return displays;
}

CGDirectDisplayID mac_display(int index) {
    auto displays = mac_displays();
    if (index < 0 || size_t(index) >= displays.size())
        throw std::runtime_error("Selected monitor is unavailable");
    return displays[index];
}

namespace {
constexpr auto keycodes = [] {
    std::array<int, 256> codes;
    codes.fill(-1);
    constexpr int letters[] = {
        kVK_ANSI_A, kVK_ANSI_B, kVK_ANSI_C, kVK_ANSI_D, kVK_ANSI_E, kVK_ANSI_F, kVK_ANSI_G,
        kVK_ANSI_H, kVK_ANSI_I, kVK_ANSI_J, kVK_ANSI_K, kVK_ANSI_L, kVK_ANSI_M, kVK_ANSI_N,
        kVK_ANSI_O, kVK_ANSI_P, kVK_ANSI_Q, kVK_ANSI_R, kVK_ANSI_S, kVK_ANSI_T, kVK_ANSI_U,
        kVK_ANSI_V, kVK_ANSI_W, kVK_ANSI_X, kVK_ANSI_Y, kVK_ANSI_Z};
    for (unsigned i = 0; i < std::size(letters); ++i)
        codes[4 + i] = letters[i];
    constexpr int standard[] = {
        kVK_ANSI_1, kVK_ANSI_2, kVK_ANSI_3, kVK_ANSI_4, kVK_ANSI_5, kVK_ANSI_6,
        kVK_ANSI_7, kVK_ANSI_8, kVK_ANSI_9, kVK_ANSI_0, kVK_Return, kVK_Escape,
        kVK_Delete, kVK_Tab, kVK_Space, kVK_ANSI_Minus, kVK_ANSI_Equal, kVK_ANSI_LeftBracket,
        kVK_ANSI_RightBracket, kVK_ANSI_Backslash, kVK_ISO_Section, kVK_ANSI_Semicolon,
        kVK_ANSI_Quote, kVK_ANSI_Grave, kVK_ANSI_Comma, kVK_ANSI_Period, kVK_ANSI_Slash,
        kVK_CapsLock, kVK_F1, kVK_F2, kVK_F3, kVK_F4, kVK_F5, kVK_F6, kVK_F7, kVK_F8,
        kVK_F9, kVK_F10, kVK_F11, kVK_F12, kVK_F13, kVK_F14, kVK_F15, kVK_Help,
        kVK_Home, kVK_PageUp, kVK_ForwardDelete, kVK_End, kVK_PageDown,
        kVK_RightArrow, kVK_LeftArrow, kVK_DownArrow, kVK_UpArrow, kVK_ANSI_KeypadClear,
        kVK_ANSI_KeypadDivide, kVK_ANSI_KeypadMultiply, kVK_ANSI_KeypadMinus,
        kVK_ANSI_KeypadPlus, kVK_ANSI_KeypadEnter, kVK_ANSI_Keypad1, kVK_ANSI_Keypad2,
        kVK_ANSI_Keypad3, kVK_ANSI_Keypad4, kVK_ANSI_Keypad5, kVK_ANSI_Keypad6,
        kVK_ANSI_Keypad7, kVK_ANSI_Keypad8, kVK_ANSI_Keypad9, kVK_ANSI_Keypad0,
        kVK_ANSI_KeypadDecimal};
    for (unsigned i = 0; i < std::size(standard); ++i)
        codes[30 + i] = standard[i];
    codes[100] = kVK_ISO_Section;
    codes[103] = kVK_ANSI_KeypadEquals;
    constexpr int modifiers[] = {kVK_Control, kVK_Shift, kVK_Option, kVK_Command,
                                 kVK_RightControl, kVK_RightShift, kVK_RightOption, kVK_RightCommand};
    for (unsigned i = 0; i < std::size(modifiers); ++i)
        codes[224 + i] = modifiers[i];
    return codes;
}();

struct Injector {
    CGDirectDisplayID display;
    uint8_t buttons = 0, modifiers = 0;
    int64_t vertical = 0, horizontal = 0;
    CGPoint previous_absolute{};
    bool has_absolute = false;

    static void post(CGEventRef event, CGEventFlags flags) {
        if (event) {
            CGEventSetFlags(event, flags);
            CGEventPost(kCGHIDEventTap, event);
            CFRelease(event);
        }
    }

    CGEventFlags flags() const {
        constexpr CGEventFlags masks[] = {kCGEventFlagMaskControl, kCGEventFlagMaskShift,
                                          kCGEventFlagMaskAlternate, kCGEventFlagMaskCommand};
        CGEventFlags result = 0;
        for (unsigned i = 0; i < 4; ++i)
            if (modifiers & (0x11 << i))
                result |= masks[i];
        return result;
    }

    void key(const InputDelta& delta, unsigned usage) {
        int code = keycodes[usage];
        if (code < 0)
            return;
        unsigned bit = 1u << (usage % 8);
        for (bool down : {false, true}) {
            auto& keys = down ? delta.pressed : delta.released;
            if (!(keys[usage / 8] & bit))
                continue;
            if (usage >= 224 && usage < 232) {
                auto mask = uint8_t(1u << (usage - 224));
                modifiers = down ? modifiers | mask : modifiers & ~mask;
            }
            post(CGEventCreateKeyboardEvent(nullptr, CGKeyCode(code), down), flags());
        }
    }

    void operator()(const InputDelta& delta) {
        for (unsigned usage = 224; usage < 232; ++usage)
            key(delta, usage);
        for (unsigned usage = 4; usage < 224; ++usage)
            key(delta, usage);

        auto cursor = CGEventCreate(nullptr);
        if (!cursor)
            return;
        auto point = CGEventGetLocation(cursor);
        CFRelease(cursor);
        bool moved = delta.x || delta.y;
        if (delta.gaming) {
            has_absolute = false;
            auto rect = CGDisplayBounds(display);
            if (!CGRectIsEmpty(rect) && moved) {
                point.x = std::clamp(point.x + delta.x, CGRectGetMinX(rect), CGRectGetMaxX(rect) - 1);
                point.y = std::clamp(point.y + delta.y, CGRectGetMinY(rect), CGRectGetMaxY(rect) - 1);
            }
        } else if (delta.move_absolute) {
            auto rect = CGDisplayBounds(display);
            if (!CGRectIsEmpty(rect)) {
                auto target = CGPointMake(rect.origin.x + (rect.size.width - 1) * delta.absolute_x / 65535.,
                                          rect.origin.y + (rect.size.height - 1) * delta.absolute_y / 65535.);
                moved = !has_absolute || !CGPointEqualToPoint(target, previous_absolute);
                has_absolute = true;
                point = previous_absolute = target;
            }
        }

        constexpr CGEventType drags[] = {kCGEventLeftMouseDragged, kCGEventRightMouseDragged,
                                        kCGEventOtherMouseDragged};
        if (moved) {
            unsigned button = buttons ? std::countr_zero(unsigned(buttons)) : 0;
            auto type = buttons ? drags[std::min(button, 2u)] : kCGEventMouseMoved;
            auto event = CGEventCreateMouseEvent(nullptr, type, point, CGMouseButton(button));
            if (event && delta.gaming) {
                CGEventSetIntegerValueField(event, kCGMouseEventDeltaX, delta.x);
                CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, delta.y);
            }
            post(event, flags());
        }
        constexpr CGEventType presses[] = {kCGEventLeftMouseDown, kCGEventRightMouseDown,
                                          kCGEventOtherMouseDown};
        constexpr CGEventType releases[] = {kCGEventLeftMouseUp, kCGEventRightMouseUp,
                                           kCGEventOtherMouseUp};
        for (unsigned button = 0; button < 5; ++button) {
            const auto mask = uint8_t(1u << button);
            for (bool down : {false, true}) {
                if (!((down ? delta.buttons_down : delta.buttons_up) & mask))
                    continue;
                buttons = down ? buttons | mask : buttons & ~mask;
                auto type = (down ? presses : releases)[std::min(button, 2u)];
                post(CGEventCreateMouseEvent(nullptr, type, point, CGMouseButton(button)), flags());
            }
        }
        vertical += delta.wheel;
        horizontal += delta.horizontal_wheel;
        if (vertical / 120 || horizontal / 120) {
            post(CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitLine, 2,
                                               int32_t(vertical / 120), int32_t(horizontal / 120)),
                 flags());
            vertical %= 120;
            horizontal %= 120;
        }
    }
};
} // namespace

std::function<void(const InputDelta&)> mac_host_input(const Config& config, bool interactive) {
    if (config.codec == "av1" || config.encoder != "auto")
        throw std::runtime_error("Mac hosting supports H.264 and H.265 with the automatic hardware encoder");
    if (!config.test && !CGPreflightScreenCaptureAccess() &&
        (!interactive || !CGRequestScreenCaptureAccess()))
        throw std::runtime_error("Allow Lantern in System Settings → Privacy & Security → Screen & System Audio Recording, then reopen it");
    if (!CGPreflightPostEventAccess() && (!interactive || !CGRequestPostEventAccess()))
        throw std::runtime_error("Allow Lantern in System Settings → Privacy & Security → Accessibility, then reopen it");
    return Injector{mac_display(config.monitor)};
}
} // namespace lantern
