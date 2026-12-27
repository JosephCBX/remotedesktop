#pragma once
#include "core.hpp"
#include <gst/gst.h>
#include <memory>
namespace lantern {
class FreshCapture {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    FreshCapture(const Config&, GstElement* pipeline,
                 std::function<void(const std::string&)> error);
    ~FreshCapture();
    void start();
#ifdef _WIN32
    CursorPosition cursor_position() const;
#endif
};
} // namespace lantern
