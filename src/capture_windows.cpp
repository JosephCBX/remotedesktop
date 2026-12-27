#include "lantern/capture.hpp"
#include "cursor_windows.hpp"
#include <atomic>
#include <dxgi1_2.h>
#include <gst/app/gstappsrc.h>
#include <gst/d3d11/gstd3d11device.h>
#include <gst/d3d11/gstd3d11memory.h>
#include <gst/d3d11/gstd3d11utils.h>
#include <stdexcept>
#include <thread>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;
namespace lantern {
static void checked(HRESULT result, const char* action) {
    if (FAILED(result))
        throw std::runtime_error(std::string(action) + " (HRESULT " +
                                 std::to_string(static_cast<uint32_t>(result)) + ")");
}
struct FreshCapture::Impl {
    Config config;
    GstElement* pipeline;
    GstAppSrc* source = nullptr;
    GstD3D11Device* device = nullptr;
    GstD3D11PoolAllocator* allocator = nullptr;
    ComPtr<IDXGIOutputDuplication> duplication;
    RECT desktop_bounds{};
    std::atomic<bool> stop = false;
    std::thread worker;
    std::function<void(const std::string&)> error;
    Impl(Config c, GstElement* p, std::function<void(const std::string&)> e)
        : config(c), pipeline(p), error(std::move(e)) {
        try {
            ComPtr<IDXGIFactory1> factory;
            checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
            ComPtr<IDXGIAdapter1> selected;
            ComPtr<IDXGIOutput> output;
            int current = 0;
            for (UINT a = 0; !output; ++a) {
                ComPtr<IDXGIAdapter1> adapter;
                if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND)
                    break;
                for (UINT o = 0;; ++o) {
                    ComPtr<IDXGIOutput> candidate;
                    if (adapter->EnumOutputs(o, &candidate) == DXGI_ERROR_NOT_FOUND)
                        break;
                    if (current++ == c.monitor) {
                        selected = adapter;
                        output = candidate;
                        break;
                    }
                }
            }
            if (!output)
                throw std::runtime_error("DXGI monitor index is unavailable");
            DXGI_OUTPUT_DESC output_desc{};
            checked(output->GetDesc(&output_desc), "Read DXGI monitor bounds");
            desktop_bounds = output_desc.DesktopCoordinates;
            DXGI_ADAPTER_DESC1 adapter_desc{};
            selected->GetDesc1(&adapter_desc);
            device = gst_d3d11_device_new_for_adapter_luid(
                gst_d3d11_luid_to_int64(&adapter_desc.AdapterLuid),
                D3D11_CREATE_DEVICE_BGRA_SUPPORT);
            if (!device)
                throw std::runtime_error("Cannot create capture D3D11 device");
            ComPtr<IDXGIOutput1> output1;
            checked(output.As(&output1), "Query DXGI output");
            checked(
                output1->DuplicateOutput(gst_d3d11_device_get_device_handle(device), &duplication),
                "Duplicate desktop output");
            DXGI_OUTDUPL_DESC description{};
            duplication->GetDesc(&description);
            if (description.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
                description.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
                throw std::runtime_error(
                    "Rotated monitors require desktop input/capture mode in this prototype");
            D3D11_TEXTURE2D_DESC texture{};
            texture.Width = description.ModeDesc.Width;
            texture.Height = description.ModeDesc.Height;
            texture.MipLevels = texture.ArraySize = 1;
            texture.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            texture.SampleDesc.Count = 1;
            texture.Usage = D3D11_USAGE_DEFAULT;
            texture.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            gst_d3d11_memory_init_once();
            allocator = gst_d3d11_pool_allocator_new(device, &texture);
            gst_d3d11_allocator_set_active(GST_D3D11_ALLOCATOR(allocator), TRUE);
            source = GST_APP_SRC(gst_bin_get_by_name(GST_BIN(p), "fresh_capture"));
            if (!source)
                throw std::runtime_error("Missing fresh-frame appsrc");
            auto* caps = gst_caps_new_simple(
                "video/x-raw", "format", G_TYPE_STRING, "BGRA", "width", G_TYPE_INT,
                int(texture.Width), "height", G_TYPE_INT, int(texture.Height), "framerate",
                GST_TYPE_FRACTION, c.fps, 1, "colorimetry", G_TYPE_STRING, "sRGB", nullptr);
            gst_caps_set_features(caps, 0, gst_caps_features_new("memory:D3D11Memory", nullptr));
            gst_app_src_set_caps(source, caps);
            gst_caps_unref(caps);
            auto* context = gst_d3d11_context_new(device);
            gst_element_set_context(p, context);
            gst_context_unref(context);
        } catch (...) {
            cleanup();
            throw;
        }
    }
    void cleanup() {
        if (source)
            gst_object_unref(source);
        if (allocator) {
            gst_d3d11_allocator_set_active(GST_D3D11_ALLOCATOR(allocator), FALSE);
            gst_object_unref(allocator);
        }
        if (device)
            gst_object_unref(device);
        source = nullptr;
        allocator = nullptr;
        device = nullptr;
    }
    ~Impl() {
        stop = true;
        if (worker.joinable())
            worker.join();
        cleanup();
    }
    void run() {
        try {
            struct Timer {
                HANDLE handle = CreateWaitableTimerExW(
                    nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
                ~Timer() {
                    if (handle)
                        CloseHandle(handle);
                }
            } timer;
            uint64_t next = now_us();
            const uint64_t interval = 1000000 / config.fps;
            while (!stop) {
                auto now = now_us();
                if (now < next) {
                    if (timer.handle) {
                        LARGE_INTEGER due;
                        due.QuadPart = -LONGLONG((next - now) * 10);
                        if (SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE))
                            WaitForSingleObject(timer.handle, 20);
                    } else
                        std::this_thread::sleep_for(std::chrono::microseconds(next - now));
                    continue;
                }
                DXGI_OUTDUPL_FRAME_INFO info{};
                ComPtr<IDXGIResource> desktop;
                auto result = duplication->AcquireNextFrame(8, &info, &desktop);
                if (result == DXGI_ERROR_WAIT_TIMEOUT)
                    continue;
                checked(result, "Acquire DXGI frame; reconnect after display changes");
                // Pointer-only updates and timeouts are not video frames. The duplication API
                // owns the source texture until ReleaseFrame; one GPU copy frees it promptly.
                if (!info.AccumulatedFrames || !info.LastPresentTime.QuadPart) {
                    duplication->ReleaseFrame();
                    continue;
                }
                GstMemory* memory = nullptr;
                auto flow = gst_d3d11_pool_allocator_acquire_memory(allocator, &memory);
                if (flow != GST_FLOW_OK) {
                    duplication->ReleaseFrame();
                    if (stop)
                        break;
                    throw std::runtime_error("Capture texture pool failed");
                }
                ComPtr<ID3D11Texture2D> texture;
                result = desktop.As(&texture);
                if (FAILED(result)) {
                    gst_memory_unref(memory);
                    duplication->ReleaseFrame();
                    checked(result, "Query desktop texture");
                }
                gst_d3d11_device_lock(device);
                gst_d3d11_device_get_device_context_handle(device)->CopyResource(
                    gst_d3d11_memory_get_resource_handle(GST_D3D11_MEMORY_CAST(memory)),
                    texture.Get());
                gst_d3d11_device_unlock(device);
                duplication->ReleaseFrame();
                auto* buffer = gst_buffer_new();
                gst_buffer_append_memory(buffer, memory);
                auto* clock = gst_element_get_clock(pipeline);
                if (!clock) {
                    gst_buffer_unref(buffer);
                    continue;
                }
                GST_BUFFER_PTS(buffer) =
                    gst_clock_get_time(clock) - gst_element_get_base_time(pipeline);
                GST_BUFFER_DURATION(buffer) = GST_SECOND / config.fps;
                gst_object_unref(clock);
                flow = gst_app_src_push_buffer(source, buffer);
                if (flow != GST_FLOW_OK && !stop)
                    throw std::runtime_error("Capture source stopped accepting frames");
                next = std::max(next + interval, now_us());
            }
        } catch (const std::exception& e) {
            if (!stop)
                error(e.what());
        }
    }
};
FreshCapture::FreshCapture(const Config& c, GstElement* p,
                           std::function<void(const std::string&)> e)
    : impl_(std::make_unique<Impl>(c, p, std::move(e))) {
}
FreshCapture::~FreshCapture() = default;
void FreshCapture::start() {
    impl_->worker = std::thread([this] { impl_->run(); });
}
CursorPosition FreshCapture::cursor_position() const {
    CURSORINFO cursor{sizeof(cursor)};
    const auto& bounds = impl_->desktop_bounds;
    if (!GetCursorInfo(&cursor) || !(cursor.flags & CURSOR_SHOWING) ||
        !PtInRect(&bounds, cursor.ptScreenPos))
        return {};
    auto shape = CursorShape::Arrow;
    for (auto i = unsigned(CursorShape::Text); i < unsigned(CursorShape::Count); ++i) {
        const auto candidate = static_cast<CursorShape>(i);
        if (cursor.hCursor == system_cursor(candidate)) {
            shape = candidate;
            break;
        }
    }
    return {uint16_t(MulDiv(cursor.ptScreenPos.x - bounds.left, 65535,
                           std::max(1L, bounds.right - bounds.left - 1))),
            uint16_t(MulDiv(cursor.ptScreenPos.y - bounds.top, 65535,
                           std::max(1L, bounds.bottom - bounds.top - 1))),
            shape};
}
} // namespace lantern
