// Windows.Graphics.Capture source (monitor or window capture). Uses a free-threaded frame pool that the video mix drains with
// TryGetNextFrame(), so no dispatcher queue or message loop is needed. The newest surface is copied (GPU to GPU) into
// our own texture.
//
// The pool buffer goes back to the system only after the GPU has run that copy. If it went back at once, the
// compositor (DWM) would have to wait for our pending copy before drawing the next screen image into the buffer,
// and when a game keeps the GPU busy our copy waits behind the game: the whole desktop, mouse pointer included,
// then stutters for as long as the capture runs. Holding the buffer instead only makes the system skip capture
// frames while we are behind.

#include "capture_source.hpp"

#include <inspectable.h>

#include <atomic>
#include <mutex>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

namespace dc::capd {

namespace {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

// One buffer we may hold while our copy is pending, the others for the system to fill meanwhile.
constexpr int kPoolBuffers = 3;

class WgcSource final : public CaptureSource {
public:
    WgcSource(const Device& dev, HMONITOR monitor, HWND window, bool cursor) : dev_(dev), window_(window) {
        if (!wgc::GraphicsCaptureSession::IsSupported())
            throw std::runtime_error("Windows.Graphics.Capture is not supported on this system");

        ComPtr<IDXGIDevice> dxgi;
        DC_HR(dev_.device.As(&dxgi));
        winrt::com_ptr<::IInspectable> inspectable;
        DC_HR(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()));
        rtDevice_ = inspectable.as<wgd::Direct3D11::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        if (window)
            DC_HR(interop->CreateForWindow(window, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item_)));
        else
            DC_HR(interop->CreateForMonitor(monitor, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item_)));
        // The window closed or the monitor was detached.
        closedToken_ = item_.Closed([this](auto&&, auto&&) { closed_ = true; });

        size_ = item_.Size();
        pool_ = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            rtDevice_, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, kPoolBuffers, size_);
        session_ = pool_.CreateCaptureSession(item_);
        session_.IsCursorCaptureEnabled(cursor);
        // Win11: no yellow border. Older builds lack the property; Win10 shows the yellow border (accepted in the design).
        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired"))
                session_.IsBorderRequired(false);
        } catch (const winrt::hresult_error&) {
        }
        const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        DC_HR(dev_.device->CreateQuery(&qd, &copyDone_));
        session_.StartCapture();

        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        qpcFreq_ = f.QuadPart;
    }

    ~WgcSource() override {
        try {
            if (held_) held_.Close();
            item_.Closed(closedToken_);
            session_.Close();
            pool_.Close();
        } catch (const winrt::hresult_error&) {
        }
    }

    const char* name() const override { return "wgc"; }

    bool poll() override {
        // The frame copied last time goes back to the pool once the GPU has run the copy.
        if (held_ && copyFinished()) {
            held_.Close();
            held_ = nullptr;
        }

        // Keep only the newest frame; older ones are dropped (nothing of ours reads them, so they go back at once).
        wgc::Direct3D11CaptureFrame newest{nullptr};
        for (;;) {
            auto f = pool_.TryGetNextFrame();
            if (!f) break;
            if (newest) newest.Close();
            newest = f;
        }
        if (!newest) return false;
        if (held_) {
            // The GPU has not run our previous copy yet (it is busy, e.g. with a game). Queueing another copy would
            // only add to the backlog: skip this frame, the system keeps filling the free buffers.
            newest.Close();
            ++skipped_;
            return false;
        }

        const auto contentSize = newest.ContentSize();
        if (contentSize.Width != size_.Width || contentSize.Height != size_.Height) {
            // Monitor resolution changed: resize the pool and skip this frame.
            size_ = contentSize;
            newest.Close();
            pool_.Recreate(rtDevice_, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, kPoolBuffers, size_);
            ++recoveries_;
            return false;
        }

        auto access = newest.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> src;
        DC_HR(access->GetInterface(IID_PPV_ARGS(&src)));
        D3D11_TEXTURE2D_DESC desc{};
        src->GetDesc(&desc);
        const UINT w = static_cast<UINT>(size_.Width), h = static_cast<UINT>(size_.Height);
        if (!texture_ || w != width_ || h != height_) {
            width_ = w;
            height_ = h;
            texture_ = createBgraTexture(dev_.device.Get(), width_, height_);
        }
        if (desc.Width == w && desc.Height == h) {
            dev_.context->CopyResource(texture_.Get(), src.Get());
        } else {
            // Pool surfaces can be larger than the content.
            const D3D11_BOX box{0, 0, 0, w, h, 1};
            dev_.context->CopySubresourceRegion(texture_.Get(), 0, 0, 0, 0, src.Get(), 0, &box);
        }
        dev_.context->End(copyDone_.Get());
        // SystemRelativeTime is QPC-based, in 100 ns units.
        const auto t100ns = newest.SystemRelativeTime().count();
        frameQpc_ = static_cast<std::int64_t>(static_cast<double>(t100ns) * static_cast<double>(qpcFreq_) / 1e7);
        held_ = newest;  // returned to the pool by a later poll(), once the copy has run
        return true;
    }

    ID3D11Texture2D* texture() const override { return texture_.Get(); }
    UINT width() const override { return width_; }
    UINT height() const override { return height_; }
    std::int64_t frameQpc() const override { return frameQpc_; }
    std::uint64_t recoveries() const override { return recoveries_; }
    std::uint64_t skipped() const override { return skipped_; }
    // Closed is not always raised for a window item when the window goes away, so the handle is checked as well.
    bool closed() const override { return closed_ || (window_ && !IsWindow(window_)); }

private:
    // True once the GPU has run the copy out of held_. GetData submits the queued commands if needed, so the copy
    // cannot sit unsent in our command buffer. A failure (device lost) counts as finished: the frame must go back.
    bool copyFinished() {
        BOOL done = FALSE;
        const HRESULT hr = dev_.context->GetData(copyDone_.Get(), &done, sizeof done, 0);
        return hr != S_FALSE && (FAILED(hr) || done);
    }

    Device dev_;
    HWND window_ = nullptr;
    wgd::Direct3D11::IDirect3DDevice rtDevice_{nullptr};
    wgc::GraphicsCaptureItem item_{nullptr};
    wgc::Direct3D11CaptureFramePool pool_{nullptr};
    wgc::GraphicsCaptureSession session_{nullptr};
    winrt::Windows::Graphics::SizeInt32 size_{};
    ComPtr<ID3D11Texture2D> texture_;
    UINT width_ = 0, height_ = 0;
    std::int64_t frameQpc_ = 0;
    std::int64_t qpcFreq_ = 1;
    std::uint64_t recoveries_ = 0;
    std::uint64_t skipped_ = 0;
    wgc::Direct3D11CaptureFrame held_{nullptr};  // copied into texture_; the copy may still be pending on the GPU
    ComPtr<ID3D11Query> copyDone_;               // signalled when that copy has run
    winrt::event_token closedToken_{};
    std::atomic<bool> closed_{false};
};

void initApartment() {
    static std::once_flag once;
    std::call_once(once, [] {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error&) {
            // already initialised on this thread in another mode; WGC's free-threaded pool works either way
        }
    });
}

}  // namespace

std::unique_ptr<CaptureSource> createWgcSource(const Device& dev, const MonitorInfo& monitor, bool cursor) {
    initApartment();
    return std::make_unique<WgcSource>(dev, monitor.monitor, nullptr, cursor);
}

std::unique_ptr<CaptureSource> createWgcWindowSource(const Device& dev, HWND window, bool cursor) {
    initApartment();
    return std::make_unique<WgcSource>(dev, nullptr, window, cursor);
}

}  // namespace dc::capd
