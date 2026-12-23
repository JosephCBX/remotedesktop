#pragma once
#include <array>
#include <cstdint>
namespace lantern {
// USB HID usage -> PC/AT set-1 scan code; bit 8 carries the E0 prefix.
inline constexpr auto hid_scans = [] {
    std::array<uint16_t, 256> a{};
    constexpr uint16_t letters[] = {0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17,
                                    0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13,
                                    0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c};
    for (unsigned i = 0; i < 26; ++i)
        a[i + 4] = letters[i];
    for (unsigned i = 0; i < 9; ++i)
        a[30 + i] = uint16_t(2 + i);
    a[39] = 0x0b;
    a[40] = 0x1c;
    a[41] = 1;
    a[42] = 0x0e;
    a[43] = 0x0f;
    a[44] = 0x39;
    a[45] = 0x0c;
    a[46] = 0x0d;
    a[47] = 0x1a;
    a[48] = 0x1b;
    a[49] = 0x2b;
    a[50] = 0x56;
    a[51] = 0x27;
    a[52] = 0x28;
    a[53] = 0x29;
    a[54] = 0x33;
    a[55] = 0x34;
    a[56] = 0x35;
    a[57] = 0x3a;
    for (unsigned i = 0; i < 10; ++i)
        a[58 + i] = uint16_t(0x3b + i);
    a[68] = 0x57;
    a[69] = 0x58;
    a[70] = 0x137;
    a[71] = 0x46;
    a[73] = 0x152;
    a[74] = 0x147;
    a[75] = 0x149;
    a[76] = 0x153;
    a[77] = 0x14f;
    a[78] = 0x151;
    a[79] = 0x14d;
    a[80] = 0x14b;
    a[81] = 0x150;
    a[82] = 0x148;
    a[83] = 0x45;
    a[84] = 0x135;
    a[85] = 0x37;
    a[86] = 0x4a;
    a[87] = 0x4e;
    a[88] = 0x11c;
    constexpr uint16_t num[] = {0x4f, 0x50, 0x51, 0x4b, 0x4c, 0x4d, 0x47, 0x48, 0x49, 0x52, 0x53};
    for (unsigned i = 0; i < 11; ++i)
        a[89 + i] = num[i];
    a[100] = 0x56;
    a[101] = 0x15d;
    a[224] = 0x1d;
    a[225] = 0x2a;
    a[226] = 0x38;
    a[227] = 0x15b;
    a[228] = 0x11d;
    a[229] = 0x36;
    a[230] = 0x138;
    a[231] = 0x15c;
    return a;
}();
inline unsigned scan_to_hid(uint16_t scan) {
    for (unsigned i = 4; i < 256; ++i)
        if (hid_scans[i] == scan)
            return i;
    return 0;
}
} // namespace lantern
