#pragma once
#include "core.hpp"
#include <CoreGraphics/CoreGraphics.h>

namespace lantern {
std::vector<CGDirectDisplayID> mac_displays();
CGDirectDisplayID mac_display(int index);
std::function<void(const InputDelta&)> mac_host_input(const Config&, bool interactive);
} // namespace lantern
