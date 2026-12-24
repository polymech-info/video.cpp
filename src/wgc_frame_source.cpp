#if defined(_WIN32) && defined(FEATURE_VIDEO) && FEATURE_VIDEO

#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include "wgc_frame_source.hpp"

#include "pm/video/hooks.hpp"
#include "pm/video/win_capture_target.hpp"
#include "pm/video/win_dpi.hpp"
#include "pm/video/window_bounds.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(FEATURE_SESSION_VIDEO_RECORDER) && FEATURE_SESSION_VIDEO_RECORDER
#  include <winrt/base.h>
#  include <winrt/Windows.Foundation.h>
#  include <winrt/Windows.Graphics.h>
#  include <winrt/Windows.Graphics.Capture.h>
#  include <winrt/Windows.Graphics.DirectX.h>
#  include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#  include <robmikh.common/capture.desktop.interop.h>
#  include <robmikh.common/direct3d11.interop.h>
#  pragma comment(lib, "d3d11.lib")
#  pragma comment(lib, "dxgi.lib")
#  pragma comment(lib, "windowsapp.lib")
#  pragma comment(lib, "RuntimeObject.lib")
#endif

namespace pm::video {
namespace {

using ThreadDpiPerMonitorScope = media::win::ThreadDpiPerMonitorScope;

// Only the capture worker uses this clock. When a frame arrives early,
// keep the newest one until the next deadline, even if motion stops.
class ScreenPacer {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    explicit ScreenPacer(int fps)
        : period_(std::chrono::ceil<Clock::duration>(
              std::chrono::duration<double>(1.0 / std::clamp(fps, 1, 1000)))) {}
    Time due() const noexcept { return due_; }
    void consumed(Time now) noexcept {
        if (!primed_ || now >= due_ + period_) {
            due_ = now;
            primed_ = true;
        }
        due_ += period_;
    }
private:
    Clock::duration period_;
    Time due_{};
    bool primed_ = false;
};

class FastScreenSource final : public IFrameSource {
public:
    FastScreenSource(std::string input_spec, ScreenSpec spec)
        : input_spec_(std::move(input_spec))
        , spec_(std::move(spec))
    {}

    ~FastScreenSource() override { stop(); }

    void start(int width, int height, int fps, Callback cb) override
    {
        if (running_.load(std::memory_order_acquire))
            return;
        stop(); // Reap a worker that exited because its capture item closed.
        fps_ = fps > 0 ? fps : 10;
        cb_ = std::move(cb);
        std::string wgc_error;
        backend_ = "wgc";
        if (try_start_wgc(wgc_error))
            return;
        if (!wgc_error.empty())
            log_warn("[video-stream] WGC capture unavailable: " + wgc_error + "; using GDI");
        auto fallback = std::make_unique<ScreenSource>(spec_);
        fallback->start(width, height, fps_, cb_);
        {
            std::lock_guard<std::mutex> lk(desc_mu_);
            gdi_ = std::move(fallback);
        }
        backend_ = "gdi";
        running_.store(true, std::memory_order_release);
        refresh_description();
    }

    void stop() noexcept override
    {
        running_.store(false, std::memory_order_release);
        stop_wgc();
        std::unique_ptr<ScreenSource> old;
        {
            std::lock_guard<std::mutex> lock(desc_mu_);
            old = std::move(gdi_);
        }
        if (old)
            old->stop();
        cb_ = {};
    }

    bool is_running() const noexcept override
    {
        return running_.load(std::memory_order_acquire);
    }

    std::string description() const override
    {
        std::lock_guard<std::mutex> lk(desc_mu_);
        if (gdi_) {
            const std::string d = gdi_->description();
            if (!d.empty())
                return d + " [gdi]";
        }
        return desc_;
    }

private:
    void refresh_description()
    {
        std::ostringstream s;
        s << input_spec_ << " @ " << fps_ << " fps [" << backend_ << "]";
        std::lock_guard<std::mutex> lk(desc_mu_);
        desc_ = s.str();
    }

#if defined(FEATURE_SESSION_VIDEO_RECORDER) && FEATURE_SESSION_VIDEO_RECORDER
    using FramePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool;
    using PixelFormatWgc = winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
    using Frame = winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame;

    // The free-threaded events never touch the owner or any D3D object.
    // Each run gets a fresh signal so a late callback cannot wake its successor.
    struct Wake {
        std::mutex mu;
        std::condition_variable cv;
        bool dirty = false;
        bool closed = false;
        bool stop = false;
    };
    std::shared_ptr<Wake> wake_;

    bool try_start_wgc(std::string& error)
    {
        WinCaptureTarget target;
        if (!resolve_wgc_capture_target(input_spec_, target, error))
            return false;

        wake_ = std::make_shared<Wake>();
        worker_stop_.store(false, std::memory_order_release);
        first_frame_ = false;
        start_error_.clear();
        worker_ = std::thread([this, target] { wgc_thread(target); });

        std::unique_lock<std::mutex> lk(frame_mu_);
        const bool ready = frame_cv_.wait_for(lk, std::chrono::milliseconds(2000), [&] {
            return first_frame_ || !start_error_.empty() || worker_stop_.load(std::memory_order_acquire);
        });
        if (first_frame_)
            return true;
        error = start_error_.empty()
            ? (ready ? "WGC capture stopped before the first frame" : "WGC first frame timed out")
            : start_error_;
        worker_stop_.store(true, std::memory_order_release);
        lk.unlock();
        stop_wgc();
        return false;
    }

    void stop_wgc() noexcept
    {
        worker_stop_.store(true, std::memory_order_release);
        auto wake = wake_;
        if (wake) {
            {
                std::lock_guard<std::mutex> lock(wake->mu);
                wake->stop = true;
            }
            wake->cv.notify_all();
        }
        frame_cv_.notify_all();
        if (worker_.joinable())
            worker_.join();
        wake_.reset();
    }

    void wgc_thread(WinCaptureTarget target)
    {
        ThreadDpiPerMonitorScope dpi_scope;
        bool initialized = false;
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized = true;
        } catch (const winrt::hresult_error& e) {
            if (e.code() != RPC_E_CHANGED_MODE) {
                fail_start("WinRT apartment init failed");
                running_.store(false, std::memory_order_release);
                return;
            }
        }

        try {
            open_wgc(target);
            run_frames(target);
        } catch (const winrt::hresult_error& e) {
            fail_start(winrt::to_string(e.message()));
        } catch (const std::exception& e) {
            fail_start(e.what());
        } catch (...) {
            fail_start("WGC worker failed");
        }
        running_.store(false, std::memory_order_release);
        close_wgc();
        if (initialized)
            winrt::uninit_apartment();
    }

    void run_frames(const WinCaptureTarget& target)
    {
        const auto wake = wake_;
        ScreenPacer pace(fps_);
        Frame pending{nullptr};
        VideoFrame out;
        int last_width = 0, last_height = 0;
        while (!worker_stop_.load(std::memory_order_acquire)) {
            bool pull = false;
            {
                std::unique_lock<std::mutex> lk(wake->mu);
                const auto ready = [&] { return wake->stop || wake->closed || wake->dirty; };
                if (pending)
                    wake->cv.wait_until(lk, pace.due(), ready);
                else
                    wake->cv.wait(lk, ready);
                if (wake->stop)
                    break;
                if (wake->closed) {
                    lk.unlock();
                    fail_start("WGC target closed");
                    break;
                }
                pull = std::exchange(wake->dirty, false);
            }
            // Bound the drain so continuous arrivals cannot starve delivery.
            if (pull) {
                for (int i = 0; i < 3; ++i) {
                    auto fresh = pool_.TryGetNextFrame();
                    if (!fresh) break;
                    if (pending) pending.Close();
                    pending = std::move(fresh);
                }
            }
            const auto now = ScreenPacer::Clock::now();
            if (!pending || now < pace.due())
                continue;
            const auto size = pending.ContentSize();
            if (size.Width <= 0 || size.Height <= 0) {
                pending.Close();
                pending = nullptr;
                continue;
            }
            if (size.Width != pool_w_ || size.Height != pool_h_) {
                // A growth notification may describe more pixels than this
                // frame's texture contains. Never read the old surface here.
                pending.Close();
                pending = nullptr;
                pool_.Recreate(wr_device_, fmt_, 3, size);
                configure_crop(target, size.Width, size.Height);
                continue;
            }
            pace.consumed(now);
            const auto stamp = pending.SystemRelativeTime();
            bool valid = false;
            {
                auto tex = GetDXGIInterfaceFromObject<ID3D11Texture2D>(pending.Surface());
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                const int width = std::min(pool_w_, static_cast<int>(td.Width));
                const int height = std::min(pool_h_, static_cast<int>(td.Height));
                valid = readback_crop(tex.get(), width, height, out);
            }
            pending.Close();
            pending = nullptr;
            if (!valid)
                continue;
            out.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(stamp).count();
            if (last_width != out.width || last_height != out.height) {
                last_width = out.width;
                last_height = out.height;
                std::ostringstream s;
                s << input_spec_ << " " << out.width << "x" << out.height
                  << " @ " << fps_ << " fps [wgc]";
                std::lock_guard<std::mutex> lk(desc_mu_);
                desc_ = s.str();
            }
            if (!first_frame_) {
                std::lock_guard<std::mutex> lk(frame_mu_);
                first_frame_ = true;
                running_.store(true, std::memory_order_release);
                frame_cv_.notify_all();
            }
            if (cb_ && !worker_stop_.load(std::memory_order_acquire))
                cb_(out);
        }
        if (pending) pending.Close();
    }

    void fail_start(std::string message)
    {
        if (first_frame_)
            log_warn("[video-stream] " + message);
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            start_error_ = std::move(message);
        }
        frame_cv_.notify_all();
    }

    HMONITOR monitor_for_target(const WinCaptureTarget& target) const
    {
        if (target.monitor)
            return target.monitor;
        if (target.window)
            return ::MonitorFromWindow(target.window, MONITOR_DEFAULTTONEAREST);
        return nullptr;
    }

    winrt::com_ptr<IDXGIAdapter1> adapter_for_monitor(HMONITOR monitor)
    {
        if (!monitor)
            return {};
        winrt::com_ptr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void())))
            return {};
        for (UINT ai = 0;; ++ai) {
            winrt::com_ptr<IDXGIAdapter1> adapter;
            if (FAILED(factory->EnumAdapters1(ai, adapter.put())) || !adapter)
                break;
            for (UINT oi = 0;; ++oi) {
                winrt::com_ptr<IDXGIOutput> output;
                if (FAILED(adapter->EnumOutputs(oi, output.put())) || !output)
                    break;
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor)
                    return adapter;
            }
        }
        return {};
    }

    void create_device(HMONITOR monitor)
    {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        const UINT nlevels = static_cast<UINT>(sizeof(levels) / sizeof(levels[0]));
        D3D_FEATURE_LEVEL got{};
        auto adapter = adapter_for_monitor(monitor);
        HRESULT hr = E_FAIL;
        if (adapter) {
            hr = D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                   levels, nlevels, D3D11_SDK_VERSION,
                                   d3d_.put(), &got, ctx_.put());
        }
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   levels, nlevels, D3D11_SDK_VERSION,
                                   d3d_.put(), &got, ctx_.put());
        }
        if (hr == DXGI_ERROR_UNSUPPORTED) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                                   levels, nlevels, D3D11_SDK_VERSION,
                                   d3d_.put(), &got, ctx_.put());
        }
        winrt::check_hresult(hr);
        winrt::com_ptr<ID3D11Multithread> mt;
        if (SUCCEEDED(ctx_->QueryInterface(IID_PPV_ARGS(mt.put()))))
            mt->SetMultithreadProtected(TRUE);
        else if (SUCCEEDED(d3d_->QueryInterface(IID_PPV_ARGS(mt.put()))))
            mt->SetMultithreadProtected(TRUE);
        winrt::com_ptr<IDXGIDevice> dxgi = d3d_.as<IDXGIDevice>();
        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put()));
        wr_device_ = inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
    }

    void compute_window_content(HWND hwnd, int pool_w, int pool_h)
    {
        content_l_ = 0;
        content_t_ = 0;
        content_w_ = pool_w;
        content_h_ = pool_h;
        if (!hwnd)
            return;
        RECT outer{};
        RECT visible{};
        const bool have_outer = ::GetWindowRect(hwnd, &outer) != FALSE
            && outer.right > outer.left && outer.bottom > outer.top;
        if (!media::win::visible_window_bounds(hwnd, visible))
            return;
        const int visible_w = visible.right - visible.left;
        const int visible_h = visible.bottom - visible.top;
        if (visible_w <= 0 || visible_h <= 0)
            return;
        if (!have_outer) {
            content_w_ = visible_w;
            content_h_ = visible_h;
            return;
        }
        const int outer_w = outer.right - outer.left;
        const int outer_h = outer.bottom - outer.top;
        if (outer_w <= 0 || outer_h <= 0)
            return;
        const double sx = static_cast<double>(pool_w) / static_cast<double>(outer_w);
        const double sy = static_cast<double>(pool_h) / static_cast<double>(outer_h);
        content_l_ = std::max(0, static_cast<int>(std::lround((visible.left - outer.left) * sx)));
        content_t_ = std::max(0, static_cast<int>(std::lround((visible.top - outer.top) * sy)));
        content_w_ = std::max(2, std::min(static_cast<int>(std::lround(visible_w * sx)), pool_w - content_l_));
        content_h_ = std::max(2, std::min(static_cast<int>(std::lround(visible_h * sy)), pool_h - content_t_));
    }

    void configure_crop(const WinCaptureTarget& target, int width, int height)
    {
        pool_w_ = width;
        pool_h_ = height;
        compute_window_content(target.window, pool_w_, pool_h_);
        crop_l_ = content_l_ + (target.has_crop ? target.crop_left : 0);
        crop_t_ = content_t_ + (target.has_crop ? target.crop_top : 0);
        crop_w_ = target.has_crop ? target.crop_width : content_w_;
        crop_h_ = target.has_crop ? target.crop_height : content_h_;
    }

    void open_wgc(const WinCaptureTarget& target)
    {
        create_device(monitor_for_target(target));
        if (target.window)
            item_ = robmikh::common::desktop::CreateCaptureItemForWindow(target.window);
        else
            item_ = robmikh::common::desktop::CreateCaptureItemForMonitor(target.monitor);
        fmt_ = PixelFormatWgc::B8G8R8A8UIntNormalized;
        const auto size = item_.Size();
        if (size.Width <= 0 || size.Height <= 0)
            throw std::runtime_error("Empty WGC capture target");
        configure_crop(target, size.Width, size.Height);
        pool_ = FramePool::CreateFreeThreaded(wr_device_, fmt_, 3, size);
        session_ = pool_.CreateCaptureSession(item_);
        try {
            session_.IsBorderRequired(false);
        } catch (const winrt::hresult_error& e) {
            if (e.code() != E_NOINTERFACE)
                throw;
        }
        try {
            session_.IsCursorCaptureEnabled(spec_.include_cursor);
        } catch (const winrt::hresult_error& e) {
            if (e.code() != E_NOINTERFACE)
                throw;
        }
        const auto wake = wake_;
        frame_token_ = pool_.FrameArrived(
            [wake](FramePool const&, winrt::Windows::Foundation::IInspectable const&) {
                {
                    std::lock_guard<std::mutex> lk(wake->mu);
                    wake->dirty = true;
                }
                wake->cv.notify_one();
            });
        closed_token_ = item_.Closed([wake](auto const&, auto const&) {
            {
                std::lock_guard<std::mutex> lk(wake->mu);
                wake->closed = true;
            }
            wake->cv.notify_one();
        });
        session_.StartCapture();
    }

    void close_wgc() noexcept
    {
        try {
            if (item_ && closed_token_.value)
                item_.Closed(closed_token_);
        } catch (...) {}
        closed_token_ = {};
        try {
            if (pool_ && frame_token_.value)
                pool_.FrameArrived(frame_token_);
        } catch (...) {}
        frame_token_ = {};
        try {
            if (session_)
                session_.Close();
        } catch (...) {
        }
        try {
            if (pool_)
                pool_.Close();
        } catch (...) {
        }
        session_ = nullptr;
        pool_ = nullptr;
        item_ = nullptr;
        staging_ = nullptr;
        wr_device_ = nullptr;
        ctx_ = nullptr;
        d3d_ = nullptr;
        staging_w_ = 0;
        staging_h_ = 0;
    }

    bool ensure_staging(int w, int h)
    {
        if (staging_ && staging_w_ == w && staging_h_ == h)
            return true;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        winrt::com_ptr<ID3D11Texture2D> staging;
        if (FAILED(d3d_->CreateTexture2D(&td, nullptr, staging.put())))
            return false;
        staging_ = std::move(staging);
        staging_w_ = w;
        staging_h_ = h;
        return true;
    }

    bool readback_crop(ID3D11Texture2D* src, int src_w, int src_h, VideoFrame& out)
    {
        int crop_l = std::max(0, std::min(crop_l_, src_w - 1));
        int crop_t = std::max(0, std::min(crop_t_, src_h - 1));
        int crop_w = std::max(0, std::min(crop_w_, src_w - crop_l));
        int crop_h = std::max(0, std::min(crop_h_, src_h - crop_t));
        if (crop_w < 2 || crop_h < 2)
            return false;
        if (!ensure_staging(crop_w, crop_h))
            return false;
        const D3D11_BOX box{
            static_cast<UINT>(crop_l),
            static_cast<UINT>(crop_t),
            0,
            static_cast<UINT>(crop_l + crop_w),
            static_cast<UINT>(crop_t + crop_h),
            1,
        };
        // Allocate before Map so an allocation failure cannot strand a mapping.
        out.data.resize(static_cast<size_t>(crop_w) * 3 * static_cast<size_t>(crop_h));
        ctx_->CopySubresourceRegion(staging_.get(), 0, 0, 0, 0, src, 0, &box);
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &map)))
            return false;
        out.width = crop_w;
        out.height = crop_h;
        out.stride = crop_w * 3;
        out.format = PixelFormat::BGR24;
        const auto* src_bits = static_cast<const uint8_t*>(map.pData);
        uint8_t* dst = out.data.data();
        for (int y = 0; y < crop_h; ++y) {
            const uint8_t* row = src_bits + static_cast<size_t>(y) * map.RowPitch;
            uint8_t* drow = dst + static_cast<size_t>(y) * static_cast<size_t>(out.stride);
            for (int x = 0; x < crop_w; ++x) {
                drow[x * 3 + 0] = row[x * 4 + 0];
                drow[x * 3 + 1] = row[x * 4 + 1];
                drow[x * 3 + 2] = row[x * 4 + 2];
            }
        }
        ctx_->Unmap(staging_.get(), 0);
        return true;
    }

    winrt::com_ptr<ID3D11Device> d3d_;
    winrt::com_ptr<ID3D11DeviceContext> ctx_;
    winrt::com_ptr<ID3D11Texture2D> staging_;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice wr_device_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item_{nullptr};
    FramePool pool_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    winrt::event_token frame_token_{};
    PixelFormatWgc fmt_{PixelFormatWgc::B8G8R8A8UIntNormalized};
    int pool_w_ = 0;
    int pool_h_ = 0;
    int staging_w_ = 0;
    int staging_h_ = 0;
    int content_l_ = 0;
    int content_t_ = 0;
    int content_w_ = 0;
    int content_h_ = 0;
    int crop_l_ = 0;
    int crop_t_ = 0;
    int crop_w_ = 0;
    int crop_h_ = 0;
    winrt::event_token closed_token_{};
#else
    bool try_start_wgc(std::string& error)
    {
        error = "WGC capture is not compiled in this build";
        return false;
    }
    void stop_wgc() noexcept {}
#endif

    std::string input_spec_;
    ScreenSpec spec_;
    int fps_ = 10;
    Callback cb_;
    std::unique_ptr<ScreenSource> gdi_;
    std::string backend_ = "gdi";
    std::atomic<bool> running_{false};

    mutable std::mutex desc_mu_;
    std::string desc_;

    std::thread worker_;
    std::atomic<bool> worker_stop_{false};
    std::mutex frame_mu_;
    std::condition_variable frame_cv_;
    bool first_frame_ = false;
    std::string start_error_;
};

} // namespace

FrameSourcePtr make_screen_frame_source(const std::string& input_spec, ScreenSpec spec)
{
    return std::make_unique<FastScreenSource>(input_spec, std::move(spec));
}

} // namespace pm::video

#endif
