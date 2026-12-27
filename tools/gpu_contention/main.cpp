// dc-gpu-contention: does the screen capture make the desktop stutter while a game keeps the GPU busy?
//
// Bug report 2026-12-27: during a game that saturates the GPU (no frame rate cap) the mouse pointer and the desktop
// stuttered until capd was killed. capd handed each OS capture buffer back right after queueing its GPU copy, so
// the compositor (DWM) had to wait for that copy before reusing the buffer, and the copy itself waited behind the
// game's work.
//
// The tool runs, a few seconds each:
//   idle       nothing
//   old, new   a capture of the primary monitor, old way / new way (see capture.hpp), without load
//   load       an off-screen GPU load like an uncapped game (own D3D11 device, never shown)
//   load+old   the load and the old capture
//   load+new   the load and capd's capture sources
// and measures how regularly DWM composes: a 1x1 window at the corner of the primary monitor, fully transparent,
// presents every refresh without drawing anything (no GPU work of its own that the load could delay) and records
// when DWM takes each frame. "late" = an interval longer than 1.5 refresh periods.
//
// Nothing is shown and nothing is played. The GPU load does slow down the PC's own rendering while it runs (that
// is the game it stands for), so run it when the PC is not in use, or say so first.
//
//   dc-gpu-contention [--seconds S] [--rounds N] [--method wgc|dda] [--draw-ms MS]
// One RESULT line per case.

#include "capture.hpp"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buf[160];
        std::snprintf(buf, sizeof buf, "%s failed (hr=0x%08lX)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

std::int64_t qpcNow() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

double qpcFreq() {
    static const double f = [] {
        LARGE_INTEGER v;
        QueryPerformanceFrequency(&v);
        return double(v.QuadPart);
    }();
    return f;
}

// Sleeps about ms milliseconds with a high-resolution waitable timer (Sleep() can round up to 15.6 ms).
class Ticker {
public:
    Ticker() {
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    ~Ticker() {
        if (timer_) CloseHandle(timer_);
    }
    void sleepMs(double ms) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(ms * 10'000.0);
        if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer_, 1000);
        else Sleep(static_cast<DWORD>(ms));
    }

private:
    HANDLE timer_ = nullptr;
};

// --- DWM cadence probe -------------------------------------------------------------------------------------------

class DwmProbe {
public:
    struct Sample {
        std::vector<double> intervalsMs;  // between DWM taking two of our frames
        std::uint64_t dwmFrames = 0;      // DWM's composed frames and refreshes in the same time (DWM_TIMING_INFO)
        std::uint64_t dwmRefreshes = 0;
    };

    DwmProbe() {
        thread_ = std::thread([this] { run(); });
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] { return ready_; });
        if (!error_.empty()) {
            lock.unlock();
            thread_.join();
            throw std::runtime_error("probe window: " + error_);
        }
    }
    ~DwmProbe() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
    }

    double refreshMs() const { return refreshMs_; }

    // Everything since the last call.
    Sample take() {
        Sample s;
        DWM_TIMING_INFO ti{};
        ti.cbSize = sizeof ti;
        const bool timing = SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti));
        std::lock_guard lock(mutex_);
        s.intervalsMs.swap(intervals_);
        if (timing) {
            if (lastFrame_ != 0) {
                s.dwmFrames = ti.cFrame - lastFrame_;
                s.dwmRefreshes = ti.cRefresh - lastRefresh_;
            }
            lastFrame_ = ti.cFrame;
            lastRefresh_ = ti.cRefresh;
        }
        return s;
    }

private:
    void run() {
        try {
            setup();
        } catch (const std::exception& e) {
            cleanup();
            std::lock_guard lock(mutex_);
            error_ = e.what();
            ready_ = true;
            cv_.notify_all();
            return;
        }
        {
            std::lock_guard lock(mutex_);
            ready_ = true;
        }
        cv_.notify_all();
        loop();
        cleanup();
    }

    void setup() {
        const HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = inst;
        wc.lpszClassName = L"DcGpuContentionProbe";
        RegisterClassExW(&wc);
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
        // 1x1 in the bottom-right corner, click-through, never activated, not in the taskbar or Alt+Tab.
        hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST |
                                    WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                wc.lpszClassName, L"", WS_POPUP, mi.rcMonitor.right - 1, mi.rcMonitor.bottom - 1, 1, 1,
                                nullptr, nullptr, inst, nullptr);
        if (!hwnd_) throw std::runtime_error("CreateWindowEx failed");
        SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);

        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                D3D11_SDK_VERSION, &device_, nullptr, &context_),
              "D3D11CreateDevice (probe)");
        ComPtr<IDXGIDevice> dxgiDevice;
        check(device_.As(&dxgiDevice), "IDXGIDevice");
        ComPtr<IDXGIAdapter> adapter;
        check(dxgiDevice->GetAdapter(&adapter), "GetAdapter");
        ComPtr<IDXGIFactory2> factory;
        check(adapter->GetParent(IID_PPV_ARGS(&factory)), "IDXGIFactory2");
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = 16;
        d.Height = 16;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        check(factory->CreateSwapChainForComposition(device_.Get(), &d, nullptr, &swap_), "CreateSwapChainForComposition");
        ComPtr<IDXGISwapChain2> swap2;
        check(swap_.As(&swap2), "IDXGISwapChain2");
        check(swap2->SetMaximumFrameLatency(1), "SetMaximumFrameLatency");
        waitable_ = swap2->GetFrameLatencyWaitableObject();

        check(DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&dcomp_)), "DCompositionCreateDevice");
        check(dcomp_->CreateTargetForHwnd(hwnd_, TRUE, &target_), "CreateTargetForHwnd");
        check(dcomp_->CreateVisual(&visual_), "CreateVisual");
        check(visual_->SetContent(swap_.Get()), "SetContent");
        check(target_->SetRoot(visual_.Get()), "SetRoot");
        check(dcomp_->Commit(), "Commit");

        // Both buffers fully transparent (premultiplied 0,0,0,0). Later frames are presented without drawing.
        ComPtr<ID3D11Texture2D> buffer;
        check(swap_->GetBuffer(0, IID_PPV_ARGS(&buffer)), "GetBuffer");
        ComPtr<ID3D11RenderTargetView> rtv;
        check(device_->CreateRenderTargetView(buffer.Get(), nullptr, &rtv), "CreateRenderTargetView");
        const float clear[4] = {0, 0, 0, 0};
        for (int i = 0; i < 2; ++i) {
            WaitForSingleObjectEx(waitable_, 1000, FALSE);
            context_->ClearRenderTargetView(rtv.Get(), clear);
            swap_->Present(0, 0);
        }
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);

        DWM_TIMING_INFO ti{};
        ti.cbSize = sizeof ti;
        if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0)
            refreshMs_ = double(ti.qpcRefreshPeriod) * 1000.0 / qpcFreq();
    }

    void pump() {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    void loop() {
        std::int64_t last = 0;
        while (!stop_) {
            DWORD w = WAIT_TIMEOUT;
            while (!stop_ && (w = WaitForSingleObjectEx(waitable_, 50, FALSE)) == WAIT_TIMEOUT) pump();
            if (stop_ || w != WAIT_OBJECT_0) break;
            const std::int64_t now = qpcNow();
            if (last != 0) {
                std::lock_guard lock(mutex_);
                intervals_.push_back(double(now - last) * 1000.0 / qpcFreq());
            }
            last = now;
            swap_->Present(1, 0);
            pump();
        }
    }

    void cleanup() {
        if (hwnd_) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        // the waitable object belongs to the swap chain; it is closed with CloseHandle by the owner
        if (waitable_) CloseHandle(waitable_);
        waitable_ = nullptr;
    }

    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
    bool ready_ = false;
    std::string error_;
    std::vector<double> intervals_;
    std::uint64_t lastFrame_ = 0, lastRefresh_ = 0;
    double refreshMs_ = 1000.0 / 60.0;

    HWND hwnd_ = nullptr;
    HANDLE waitable_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain1> swap_;
    ComPtr<IDCompositionDevice> dcomp_;
    ComPtr<IDCompositionTarget> target_;
    ComPtr<IDCompositionVisual> visual_;
};

// --- GPU load ------------------------------------------------------------------------------------------------------

const char kShaders[] = R"(
cbuffer Params : register(b0) { uint iters; float seed; float2 pad; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    float2 p = frac(pos.xy * 0.000731 + seed);
    float a = 0;
    [loop] for (uint i = 0; i < iters; ++i) {
        p = frac(float2(p.x * p.x - p.y * p.y, 2.0 * p.x * p.y) + float2(0.3137, 0.1719));
        a += p.x * p.y;
    }
    return float4(frac(a), p, 1);
}
)";

// Draws a heavy full-screen pass into an off-screen 1920x1080 target, three passes in flight at all times, like a
// game without a frame rate cap. Each pass takes about drawMs on the GPU (calibrated), far below the 2 s TDR limit.
class GpuLoad {
public:
    explicit GpuLoad(double drawMs) {
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device_,
                                nullptr, &context_),
              "D3D11CreateDevice (load)");
        ComPtr<ID3DBlob> vsBlob, psBlob, errors;
        check(D3DCompile(kShaders, sizeof kShaders - 1, "load", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsBlob, &errors),
              "D3DCompile vs");
        check(D3DCompile(kShaders, sizeof kShaders - 1, "load", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psBlob, &errors),
              "D3DCompile ps");
        check(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs_), "vs");
        check(device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps_), "ps");
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 1920;
        td.Height = 1080;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        check(device_->CreateTexture2D(&td, nullptr, &target_), "load target");
        check(device_->CreateRenderTargetView(target_.Get(), nullptr, &rtv_), "load rtv");
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        check(device_->CreateBuffer(&bd, nullptr, &params_), "load params");
        const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        for (auto& q : done_) check(device_->CreateQuery(&qd, &q), "load query");
        calibrate(drawMs);
    }
    ~GpuLoad() { stop(); }

    void start() {
        if (running_) return;
        running_ = true;
        thread_ = std::thread([this] { loop(); });
    }
    void stop() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }
    std::uint64_t draws() const { return draws_.load(); }
    double drawMs() const { return drawMs_; }
    unsigned iterations() const { return iters_; }

private:
    void draw() {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context_->Map(params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            struct {
                unsigned iters;
                float seed;
                float pad[2];
            } p{iters_, float(draws_.load() % 1000) * 0.001f, {0, 0}};
            std::memcpy(m.pData, &p, sizeof p);
            context_->Unmap(params_.Get(), 0);
        }
        const D3D11_VIEWPORT vp{0, 0, 1920, 1080, 0, 1};
        context_->RSSetViewports(1, &vp);
        context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(vs_.Get(), nullptr, 0);
        context_->PSSetShader(ps_.Get(), nullptr, 0);
        context_->PSSetConstantBuffers(0, 1, params_.GetAddressOf());
        context_->Draw(3, 0);
    }

    // GPU time of one pass at the current iteration count, in ms.
    double measure() {
        const D3D11_QUERY_DESC dj{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, ts{D3D11_QUERY_TIMESTAMP, 0};
        ComPtr<ID3D11Query> disjoint, t0, t1;
        check(device_->CreateQuery(&dj, &disjoint), "disjoint");
        check(device_->CreateQuery(&ts, &t0), "ts0");
        check(device_->CreateQuery(&ts, &t1), "ts1");
        context_->Begin(disjoint.Get());
        context_->End(t0.Get());
        draw();
        context_->End(t1.Get());
        context_->End(disjoint.Get());
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        while (context_->GetData(disjoint.Get(), &d, sizeof d, 0) == S_FALSE) SwitchToThread();
        UINT64 a = 0, b = 0;
        while (context_->GetData(t0.Get(), &a, sizeof a, 0) == S_FALSE) SwitchToThread();
        while (context_->GetData(t1.Get(), &b, sizeof b, 0) == S_FALSE) SwitchToThread();
        if (d.Disjoint || d.Frequency == 0 || b < a) return -1;
        return double(b - a) * 1000.0 / double(d.Frequency);
    }

    void calibrate(double targetMs) {
        iters_ = 32;
        double ms = 0;
        for (int round = 0; round < 16; ++round) {
            ms = -1;
            for (int k = 0; k < 3 && ms < 0; ++k) ms = measure();
            if (ms <= 0) continue;
            if (ms > targetMs * 0.8 && ms < targetMs * 1.25) break;
            const double scale = std::clamp(targetMs / ms, 0.25, 4.0);
            iters_ = std::clamp(static_cast<unsigned>(double(iters_) * scale), 1u, 1u << 20);
        }
        drawMs_ = ms;
    }

    void loop() {
        std::size_t i = 0, inFlight = 0;
        while (running_) {
            if (inFlight == done_.size()) {
                while (running_ && context_->GetData(done_[i].Get(), nullptr, 0, 0) == S_FALSE) SwitchToThread();
                --inFlight;
            }
            draw();
            context_->End(done_[i].Get());
            context_->Flush();
            ++inFlight;
            ++draws_;
            i = (i + 1) % done_.size();
        }
        // let the queued passes finish before the device goes away
        for (auto& q : done_)
            while (context_->GetData(q.Get(), nullptr, 0, 0) == S_FALSE) SwitchToThread();
    }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11Texture2D> target_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    ComPtr<ID3D11Buffer> params_;
    std::array<ComPtr<ID3D11Query>, 3> done_;
    unsigned iters_ = 32;
    double drawMs_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> draws_{0};
    std::thread thread_;
};

// --- capture thread ------------------------------------------------------------------------------------------------

// Polls a capture every 8 ms on its own thread (capd's video thread polls at least every 10 ms).
class CaptureRun {
public:
    explicit CaptureRun(std::unique_ptr<dc::gpucontention::Capture> capture) : capture_(std::move(capture)) {
        thread_ = std::thread([this] {
            Ticker ticker;
            while (running_) {
                try {
                    if (capture_->poll()) ++frames_;
                } catch (const std::exception& e) {
                    std::lock_guard lock(mutex_);
                    if (error_.empty()) error_ = e.what();
                }
                ticker.sleepMs(8);
            }
        });
    }
    ~CaptureRun() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }
    std::uint64_t frames() const { return frames_.load(); }
    std::uint64_t skipped() const { return capture_->skipped(); }
    std::string description() const { return capture_->description(); }
    std::string error() const {
        std::lock_guard lock(mutex_);
        return error_;
    }

private:
    std::unique_ptr<dc::gpucontention::Capture> capture_;
    std::atomic<bool> running_{true};
    std::atomic<std::uint64_t> frames_{0};
    mutable std::mutex mutex_;
    std::string error_;
    std::thread thread_;
};

// --- statistics ----------------------------------------------------------------------------------------------------

struct Stats {
    std::size_t n = 0;
    double mean = 0, p50 = 0, p99 = 0, max = 0, latePct = 0;
};

Stats statsOf(std::vector<double> v, double refreshMs) {
    Stats s;
    s.n = v.size();
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    double sum = 0;
    std::size_t late = 0;
    for (double x : v) {
        sum += x;
        if (x > refreshMs * 1.5) ++late;
    }
    auto pct = [&](double p) { return v[std::min(v.size() - 1, static_cast<std::size_t>(p * double(v.size() - 1) + 0.5))]; };
    s.mean = sum / double(v.size());
    s.p50 = pct(0.50);
    s.p99 = pct(0.99);
    s.max = v.back();
    s.latePct = 100.0 * double(late) / double(v.size());
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    double seconds = 10, drawMs = 6;
    int rounds = 2;
    std::string method = "wgc";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("missing value for " + a);
            return argv[++i];
        };
        try {
            if (a == "--seconds") seconds = std::atof(next().c_str());
            else if (a == "--rounds") rounds = std::max(1, std::atoi(next().c_str()));
            else if (a == "--method") method = next();
            else if (a == "--draw-ms") drawMs = std::atof(next().c_str());
            else {
                std::fprintf(stderr, "usage: dc-gpu-contention [--seconds S] [--rounds N] [--method wgc|dda] [--draw-ms MS]\n");
                return 2;
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "%s\n", e.what());
            return 2;
        }
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    try {
        DwmProbe probe;
        GpuLoad load(drawMs);
        std::printf("refresh %.2f ms, load pass %.2f ms on the GPU (%u iterations), capture %s, %g s per case\n",
                    probe.refreshMs(), load.drawMs(), load.iterations(), method.c_str(), seconds);
        std::printf("%-10s %7s %7s %7s %7s %8s %9s %8s %9s\n", "case", "late%", "p50", "p99", "max", "dwm f/r",
                    "capture/s", "skipped", "load/s");

        std::vector<std::string> cases = {"idle", "old", "new", "load"};
        for (int r = 0; r < rounds; ++r) {
            cases.push_back("load+old");
            cases.push_back("load+new");
        }
        int failures = 0;
        for (const auto& name : cases) {
            const bool withLoad = name.rfind("load", 0) == 0;
            const bool old = name.find("old") != std::string::npos;
            const bool fresh = name.find("new") != std::string::npos;
            std::unique_ptr<CaptureRun> capture;
            std::string error;
            try {
                if (old) capture = std::make_unique<CaptureRun>(dc::gpucontention::openOldCapture(method));
                if (fresh) capture = std::make_unique<CaptureRun>(dc::gpucontention::openNewCapture(method));
            } catch (const std::exception& e) {
                error = e.what();
            }
            if (withLoad) load.start();
            std::this_thread::sleep_for(std::chrono::seconds(1));  // settle
            probe.take();
            const std::uint64_t f0 = capture ? capture->frames() : 0, s0 = capture ? capture->skipped() : 0;
            const std::uint64_t d0 = load.draws();
            const auto t0 = std::chrono::steady_clock::now();
            std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
            const auto sample = probe.take();
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const std::uint64_t frames = capture ? capture->frames() - f0 : 0, skipped = capture ? capture->skipped() - s0 : 0;
            const std::uint64_t draws = load.draws() - d0;
            if (capture && error.empty()) error = capture->error();
            if (withLoad) load.stop();
            capture.reset();
            std::this_thread::sleep_for(std::chrono::milliseconds(500));  // let the GPU drain between cases

            const Stats st = statsOf(sample.intervalsMs, probe.refreshMs());
            char dwm[32];
            std::snprintf(dwm, sizeof dwm, "%llu/%llu", static_cast<unsigned long long>(sample.dwmFrames),
                          static_cast<unsigned long long>(sample.dwmRefreshes));
            std::printf("%-10s %7.2f %7.2f %7.2f %7.2f %8s %9.1f %8llu %9.1f%s%s\n", name.c_str(), st.latePct, st.p50,
                        st.p99, st.max, dwm, double(frames) / elapsed, static_cast<unsigned long long>(skipped),
                        double(draws) / elapsed, error.empty() ? "" : "  ERROR: ", error.c_str());
            std::printf("RESULT case=%s n=%zu late=%.3f mean=%.3f p50=%.3f p99=%.3f max=%.3f dwm_frames=%llu "
                        "dwm_refreshes=%llu capfps=%.2f skipped=%llu loadfps=%.2f error=\"%s\"\n",
                        name.c_str(), st.n, st.latePct, st.mean, st.p50, st.p99, st.max,
                        static_cast<unsigned long long>(sample.dwmFrames),
                        static_cast<unsigned long long>(sample.dwmRefreshes), double(frames) / elapsed,
                        static_cast<unsigned long long>(skipped), double(draws) / elapsed, error.c_str());
            std::fflush(stdout);
            if (!error.empty()) ++failures;
        }
        return failures == 0 ? 0 : 3;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
