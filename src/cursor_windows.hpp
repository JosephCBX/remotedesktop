#pragma once

#include "lantern/core.hpp"
#include <windows.h>

namespace lantern {
inline HCURSOR system_cursor(CursorShape shape) {
    static const std::array<HCURSOR, static_cast<size_t>(CursorShape::Count)> cursors{
        nullptr,                       LoadCursorW(nullptr, IDC_ARROW),
        LoadCursorW(nullptr, IDC_IBEAM), LoadCursorW(nullptr, IDC_HAND),
        LoadCursorW(nullptr, IDC_WAIT),  LoadCursorW(nullptr, IDC_CROSS),
        LoadCursorW(nullptr, IDC_SIZEWE), LoadCursorW(nullptr, IDC_SIZENS),
        LoadCursorW(nullptr, IDC_SIZEALL)
    };
    return cursors[static_cast<size_t>(shape)];
}
} // namespace lantern
