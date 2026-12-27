// DXGI Desktop Duplication source. Each new desktop image is copied (GPU to GPU) into our own texture, because the
// duplication surface is only valid until ReleaseFrame().
//
// The frame is released just before the next AcquireNextFrame (as the API documentation recommends) and only once
// the GPU has run our copy. Released earlier, the compositor (DWM) would have to wait for our pending copy before
// writing the next desktop image into the surface, and when a game keeps the GPU busy our copy waits behind the
// game, so the whole desktop and the mouse pointer would stutter. While we hold the frame the system just
// collects the changes for the next one.

#include "capture_source.hpp"

#include <dxgi1_2.h>

namespace dc::capd {

namespace {

class DdaSource final : public CaptureSource {
public:
    DdaSource(const Device& dev, const MonitorInfo& monitor) : dev_(dev), output_(monitor.output) {
        const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        DC_HR(dev_.device->CreateQuery(&qd, &copyDone_));
        open();
    }

    ~DdaSource() override {
        if (dup_ && holding_) dup_->ReleaseFrame();
    }

    const char* name() const override { return "dda"; }

    bool poll() override {
        if (!dup_) {
            // Lost earlier (mode change, secure desktop, full-screen exclusive app). Retry now and then.
            if (GetTickCount64() < retryAt_) return false;
            try {
                open();
            } catch (const HrError&) {
                retryAt_ = GetTickCount64() + 250;
                return false;
            }
        }

        if (holding_) {
            if (!copyFinished()) {
                // The GPU has not run our copy of the last image yet (busy, e.g. with a game): keep holding it.
                ++skipped_;
                return false;
            }
            const HRESULT rel = dup_->ReleaseFrame();
            holding_ = false;
            if (lost(rel)) return false;
            DC_HR(rel);
        }

        // Drain: AcquireNextFrame accumulates updates, so one successful acquire gives the newest image.
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> resource;
        const HRESULT hr = dup_->AcquireNextFrame(0, &info, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
        if (lost(hr)) return false;
        DC_HR(hr);
        holding_ = true;

        // LastPresentTime == 0 means only the mouse moved; the image is unchanged.
        if (info.LastPresentTime.QuadPart != 0) {
            ComPtr<ID3D11Texture2D> src;
            DC_HR(resource.As(&src));
            D3D11_TEXTURE2D_DESC desc{};
            src->GetDesc(&desc);
            if (!texture_ || desc.Width != width_ || desc.Height != height_) {
                width_ = desc.Width;
                height_ = desc.Height;
                texture_ = createBgraTexture(dev_.device.Get(), width_, height_);
            }
            dev_.context->CopyResource(texture_.Get(), src.Get());
            dev_.context->End(copyDone_.Get());
            frameQpc_ = info.LastPresentTime.QuadPart;
            return true;  // the frame stays acquired until the copy has run (released by a later poll)
        }
        // Nothing of ours reads this frame: give it back at once.
        const HRESULT rel = dup_->ReleaseFrame();
        holding_ = false;
        if (!lost(rel)) DC_HR(rel);
        return false;
    }

    ID3D11Texture2D* texture() const override { return texture_.Get(); }
    UINT width() const override { return width_; }
    UINT height() const override { return height_; }
    std::int64_t frameQpc() const override { return frameQpc_; }
    std::uint64_t recoveries() const override { return recoveries_; }

    std::uint64_t skipped() const override { return skipped_; }

private:
    // Access lost (mode change, secure desktop, full-screen exclusive app): drop the duplication, poll() reopens it.
    bool lost(HRESULT hr) {
        if (hr != DXGI_ERROR_ACCESS_LOST && hr != DXGI_ERROR_INVALID_CALL) return false;
        dup_.Reset();
        holding_ = false;
        ++recoveries_;
        return true;
    }

    // True once the GPU has run the copy out of the acquired frame. GetData submits the queued commands if needed.
    // A failure (device lost) counts as finished.
    bool copyFinished() {
        BOOL done = FALSE;
        const HRESULT hr = dev_.context->GetData(copyDone_.Get(), &done, sizeof done, 0);
        return hr != S_FALSE && (FAILED(hr) || done);
    }

    void open() {
        ComPtr<IDXGIOutput1> out1;
        DC_HR(output_.As(&out1));
        ComPtr<IDXGIOutputDuplication> dup;
        DC_HR(out1->DuplicateOutput(dev_.device.Get(), &dup));
        // The image comes in the output's native orientation; rotated monitors are not handled yet (P3).
        dup_ = dup;
    }

    Device dev_;
    ComPtr<IDXGIOutput> output_;
    ComPtr<IDXGIOutputDuplication> dup_;
    ComPtr<ID3D11Texture2D> texture_;
    UINT width_ = 0, height_ = 0;
    std::int64_t frameQpc_ = 0;
    std::uint64_t recoveries_ = 0;
    std::uint64_t skipped_ = 0;
    ComPtr<ID3D11Query> copyDone_;  // signalled when the copy out of the acquired frame has run
    ULONGLONG retryAt_ = 0;
    bool holding_ = false;          // a frame is acquired (released just before the next AcquireNextFrame)
};

}  // namespace

std::unique_ptr<CaptureSource> createDdaSource(const Device& dev, const MonitorInfo& monitor) {
    return std::make_unique<DdaSource>(dev, monitor);
}

}  // namespace dc::capd
