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
//   load       an off-screen GPU load that keeps the GPU's queue busy like an uncapped game, on only a few of its
//              cores (own D3D11 device, never shown; see GpuLoad)
//   load+old   the load and the old capture
//   load+new   the load and capd's capture sources
// and measures how regularly DWM composes: a 1x1 window at the corner of the primary monitor, fully transparent,
// presents every refresh without drawing anything (no GPU work of its own that the load could delay) and records
// when DWM takes each frame. "late" = an interval longer than 1.5 refresh periods.
//
// The GPU's board power is read through NVML 20 times a second during the whole run; the load stops at once above
// --max-watts (default 280, at most 300: Reo's limit for tests on his PC), and without NVML nothing runs.
// Nothing is shown and nothing is played, but the load can slow down the PC's own rendering while it runs (that is
// the game it stands for), so run it only when the PC is not in use.
//
//   dc-gpu-contention [--seconds S] [--rounds N] [--method wgc|dda] [--pass-ms MS] [--load-groups N] [--max-watts W]
// One RESULT line per case, then RESULT power (the highest reading).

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
#include <memory>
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

// --- GPU power guard -----------------------------------------------------------------------------------------------

struct nvmlDevice_st;  // NVML's opaque device handle

// Watches the board power of the NVIDIA GPU(s) through NVML (nvml.dll comes with the driver; reading needs no admin
// rights), 20 times a second. Reo's limit for tests on his PC is 300 W: the load stops as soon as one reading is
// above the limit given (280 W by default), or when the power cannot be read for half a second. Without NVML the
// tool refuses to run, because the power could not be watched.
class PowerGuard {
public:
    struct Stats {
        double avgW = 0, maxW = 0;
        std::size_t n = 0;
    };

    explicit PowerGuard(double limitW) : limitW_(limitW) {
        lib_ = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib_) {
            wchar_t dir[MAX_PATH] = {};
            const DWORD n = GetEnvironmentVariableW(L"ProgramW6432", dir, MAX_PATH);
            if (n > 0 && n < MAX_PATH) {
                const std::wstring path = std::wstring(dir) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
                lib_ = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            }
        }
        if (!lib_) throw std::runtime_error("NVML (nvml.dll) not found: the GPU power cannot be watched, so no load is run");
        try {
            init_ = fn<InitFn>("nvmlInit_v2");
            shutdown_ = fn<ShutdownFn>("nvmlShutdown");
            const auto count = fn<CountFn>("nvmlDeviceGetCount_v2");
            const auto handle = fn<HandleFn>("nvmlDeviceGetHandleByIndex_v2");
            const auto name = fn<NameFn>("nvmlDeviceGetName");
            power_ = fn<PowerFn>("nvmlDeviceGetPowerUsage");
            fields_ = fn<FieldsFn>("nvmlDeviceGetFieldValues", false);  // instant readings, newer drivers
            if (init_() != 0) throw std::runtime_error("nvmlInit failed");
            inited_ = true;
            unsigned n = 0;
            if (count(&n) != 0 || n == 0) throw std::runtime_error("NVML sees no NVIDIA GPU");
            for (unsigned i = 0; i < n; ++i) {
                nvmlDevice_st* d = nullptr;
                if (handle(i, &d) != 0) continue;
                devices_.push_back(d);
                char text[96] = {};
                if (name(d, text, sizeof text) == 0) names_ += (names_.empty() ? "" : ", ") + std::string(text);
            }
            if (devices_.empty()) throw std::runtime_error("NVML gives no GPU handle");
            double w = 0;
            instant_ = fields_ != nullptr && read(true, w) && w > 1.0;
            if (!instant_ && !read(false, w)) throw std::runtime_error("NVML gives no power reading");
        } catch (...) {
            close();
            throw;
        }
        thread_ = std::thread([this] { loop(); });
    }
    ~PowerGuard() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        close();
    }
    PowerGuard(const PowerGuard&) = delete;
    PowerGuard& operator=(const PowerGuard&) = delete;

    const std::atomic<bool>& tripped() const { return tripped_; }
    double limitW() const { return limitW_; }
    const std::string& gpus() const { return names_; }
    const char* reading() const { return instant_ ? "instant readings" : "1 s averages"; }
    std::string tripReason() const {
        std::lock_guard lock(mutex_);
        return tripReason_;
    }
    double peakW() const {
        std::lock_guard lock(mutex_);
        return peak_;
    }
    // The readings since the last call.
    Stats take() {
        std::lock_guard lock(mutex_);
        Stats s;
        s.n = n_;
        s.avgW = n_ ? sum_ / double(n_) : 0;
        s.maxW = max_;
        sum_ = max_ = 0;
        n_ = 0;
        return s;
    }

private:
    // nvmlFieldValue_t (nvml.h)
    struct FieldValue {
        unsigned int fieldId;
        unsigned int scopeId;
        long long timestamp;
        long long latencyUsec;
        int valueType;
        int nvmlReturn;
        union {
            double dVal;
            int siVal;
            unsigned int uiVal;
            unsigned long ulVal;
            unsigned long long ullVal;
            long long sllVal;
            unsigned short usVal;
        } value;
    };
    static_assert(sizeof(FieldValue) == 40, "nvmlFieldValue_t layout");
    static constexpr unsigned kPowerInstant = 186;  // NVML_FI_DEV_POWER_INSTANT, milliwatts

    using InitFn = int (*)();
    using ShutdownFn = int (*)();
    using CountFn = int (*)(unsigned int*);
    using HandleFn = int (*)(unsigned int, nvmlDevice_st**);
    using NameFn = int (*)(nvmlDevice_st*, char*, unsigned int);
    using PowerFn = int (*)(nvmlDevice_st*, unsigned int*);  // milliwatts; a 1 s average on Ampere and newer
    using FieldsFn = int (*)(nvmlDevice_st*, int, FieldValue*);

    template <typename F>
    F fn(const char* name, bool required = true) {
        const FARPROC p = GetProcAddress(lib_, name);
        if (!p) {
            if (required) throw std::runtime_error(std::string("nvml.dll lacks ") + name);
            return nullptr;
        }
        F f = nullptr;
        static_assert(sizeof f == sizeof p, "function pointer size");
        std::memcpy(&f, &p, sizeof f);
        return f;
    }

    // Total board power of all NVIDIA GPUs, in watts.
    bool read(bool instant, double& watts) const {
        double total = 0;
        for (auto* d : devices_) {
            double mw = 0;
            if (instant) {
                FieldValue v{};
                v.fieldId = kPowerInstant;
                if (fields_(d, 1, &v) != 0 || v.nvmlReturn != 0) return false;
                switch (v.valueType) {
                case 0: mw = v.value.dVal; break;
                case 1: mw = double(v.value.uiVal); break;
                case 2: mw = double(v.value.ulVal); break;
                case 3: mw = double(v.value.ullVal); break;
                case 4: mw = double(v.value.sllVal); break;
                case 5: mw = double(v.value.siVal); break;
                case 6: mw = double(v.value.usVal); break;
                default: return false;
                }
            } else {
                unsigned int value = 0;
                if (power_(d, &value) != 0) return false;
                mw = double(value);
            }
            total += mw / 1000.0;
        }
        watts = total;
        return true;
    }

    void loop() {
        Ticker ticker;
        int failures = 0;
        while (!stop_) {
            double w = 0;
            if (read(instant_, w)) {
                failures = 0;
                std::lock_guard lock(mutex_);
                sum_ += w;
                ++n_;
                max_ = std::max(max_, w);
                peak_ = std::max(peak_, w);
                if (w > limitW_ && !tripped_) {
                    char buf[96];
                    std::snprintf(buf, sizeof buf, "GPU power %.0f W above the %.0f W limit", w, limitW_);
                    tripReason_ = buf;
                    tripped_ = true;
                }
            } else if (++failures >= 10 && !tripped_) {
                std::lock_guard lock(mutex_);
                tripReason_ = "the GPU power could not be read";
                tripped_ = true;
            }
            ticker.sleepMs(50);
        }
    }

    void close() {
        if (inited_ && shutdown_) shutdown_();
        inited_ = false;
        if (lib_) FreeLibrary(lib_);
        lib_ = nullptr;
    }

    double limitW_;
    HMODULE lib_ = nullptr;
    bool inited_ = false;
    bool instant_ = false;
    InitFn init_ = nullptr;
    ShutdownFn shutdown_ = nullptr;
    PowerFn power_ = nullptr;
    FieldsFn fields_ = nullptr;
    std::vector<nvmlDevice_st*> devices_;
    std::string names_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> tripped_{false};
    mutable std::mutex mutex_;
    std::string tripReason_;
    double sum_ = 0, max_ = 0, peak_ = 0;
    std::size_t n_ = 0;
};

// --- GPU load ------------------------------------------------------------------------------------------------------

const char kShader[] = R"(
cbuffer Params : register(b0) { uint iters; float seed; float2 pad; };
RWStructuredBuffer<float> sink : register(u0);
[numthreads(64, 1, 1)]
void cs(uint3 id : SV_DispatchThreadID) {
    float2 p = frac(float2(id.x * 0.000731, id.x * 0.000117) + seed);
    float a = 0;
    [loop] for (uint i = 0; i < iters; ++i) {
        p = frac(float2(p.x * p.x - p.y * p.y, 2.0 * p.x * p.y) + float2(0.3137, 0.1719));
        a += p.x * p.y;
    }
    sink[id.x] = a + p.x;
}
)";

// Keeps the GPU's queue busy at all times, like a game without a frame rate cap, but on only a few of the GPU's
// cores: `groups` thread groups of 64 threads, and one group runs on one SM (the RTX 5090 has 170). What capd's copy
// waits for is the GPU switching from the game's work to ours, and that switch is the same however few cores the
// other process keeps busy, so the load stays far below Reo's 300 W limit (the power guard checks every reading).
// Consecutive dispatches write the same buffer, so the driver runs them one after another, never more than `groups`
// groups at once. Each dispatch takes about 1 ms on the GPU (calibrated, far below the 2 s TDR limit), a pass is
// passMs worth of dispatches, and three passes are in flight.
class GpuLoad {
public:
    GpuLoad(double passMs, unsigned groups, const std::atomic<bool>& halt) : groups_(groups), halt_(halt) {
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device_,
                                nullptr, &context_),
              "D3D11CreateDevice (load)");
        ComPtr<ID3DBlob> blob, errors;
        check(D3DCompile(kShader, sizeof kShader - 1, "load", nullptr, nullptr, "cs", "cs_5_0", 0, 0, &blob, &errors),
              "D3DCompile cs");
        check(device_->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs_), "cs");
        D3D11_BUFFER_DESC sd{};
        sd.ByteWidth = static_cast<UINT>(groups_ * 64 * sizeof(float));
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        sd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        sd.StructureByteStride = sizeof(float);
        check(device_->CreateBuffer(&sd, nullptr, &sink_), "load sink");
        check(device_->CreateUnorderedAccessView(sink_.Get(), nullptr, &uav_), "load uav");
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        check(device_->CreateBuffer(&bd, nullptr, &params_), "load params");
        const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        for (auto& q : done_) check(device_->CreateQuery(&qd, &q), "load query");
        context_->CSSetShader(cs_.Get(), nullptr, 0);
        context_->CSSetConstantBuffers(0, 1, params_.GetAddressOf());
        context_->CSSetUnorderedAccessViews(0, 1, uav_.GetAddressOf(), nullptr);
        calibrate();
        perPass_ = std::max(1u, static_cast<unsigned>(passMs / std::max(dispatchMs_, 0.05) + 0.5));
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
    std::uint64_t passes() const { return passes_.load(); }
    double dispatchMs() const { return dispatchMs_; }
    unsigned dispatchesPerPass() const { return perPass_; }
    unsigned iterations() const { return iters_; }
    unsigned groups() const { return groups_; }

private:
    void setIterations(unsigned iters) {
        D3D11_MAPPED_SUBRESOURCE m{};
        check(context_->Map(params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m), "load params map");
        const struct {
            unsigned iters;
            float seed;
            float pad[2];
        } p{iters, 0.123f, {0, 0}};
        std::memcpy(m.pData, &p, sizeof p);
        context_->Unmap(params_.Get(), 0);
        iters_ = iters;
    }

    // GPU time of one dispatch at the current iteration count, in ms (-1 if the timestamps are unusable).
    double measure() {
        const D3D11_QUERY_DESC dj{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, ts{D3D11_QUERY_TIMESTAMP, 0};
        ComPtr<ID3D11Query> disjoint, t0, t1;
        check(device_->CreateQuery(&dj, &disjoint), "disjoint");
        check(device_->CreateQuery(&ts, &t0), "ts0");
        check(device_->CreateQuery(&ts, &t1), "ts1");
        context_->Begin(disjoint.Get());
        context_->End(t0.Get());
        context_->Dispatch(groups_, 1, 1);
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

    void calibrate() {
        constexpr double kTargetMs = 1.0;
        unsigned iters = 256;
        double ms = -1;
        for (int round = 0; round < 16 && !halt_; ++round) {
            setIterations(iters);
            ms = -1;
            for (int k = 0; k < 3 && ms < 0; ++k) ms = measure();
            if (ms <= 0) continue;
            if (ms > kTargetMs * 0.8 && ms < kTargetMs * 1.25) break;
            const double scale = std::clamp(kTargetMs / ms, 0.25, 4.0);
            iters = std::clamp(static_cast<unsigned>(double(iters) * scale), 1u, 1u << 24);
        }
        dispatchMs_ = ms;
    }

    void loop() {
        std::array<bool, 3> issued{};
        std::size_t i = 0, inFlight = 0;
        while (running_ && !halt_) {
            if (inFlight == done_.size()) {
                while (running_ && !halt_ && context_->GetData(done_[i].Get(), nullptr, 0, 0) == S_FALSE) SwitchToThread();
                if (!running_ || halt_) break;
                --inFlight;
            }
            for (unsigned k = 0; k < perPass_; ++k) context_->Dispatch(groups_, 1, 1);
            context_->End(done_[i].Get());
            context_->Flush();
            issued[i] = true;
            ++inFlight;
            ++passes_;
            i = (i + 1) % done_.size();
        }
        // let the queued passes finish before the device goes away
        for (std::size_t k = 0; k < done_.size(); ++k)
            if (issued[k])
                while (context_->GetData(done_[k].Get(), nullptr, 0, 0) == S_FALSE) SwitchToThread();
    }

    unsigned groups_;
    const std::atomic<bool>& halt_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11ComputeShader> cs_;
    ComPtr<ID3D11Buffer> sink_;
    ComPtr<ID3D11UnorderedAccessView> uav_;
    ComPtr<ID3D11Buffer> params_;
    std::array<ComPtr<ID3D11Query>, 3> done_;
    unsigned iters_ = 0;
    unsigned perPass_ = 1;
    double dispatchMs_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> passes_{0};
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
    double seconds = 10, passMs = 6, maxWatts = 280;
    int rounds = 2;
    unsigned groups = 4;
    std::string method = "wgc";
    const char* usage =
        "usage: dc-gpu-contention [--seconds S] [--rounds N] [--method wgc|dda] [--pass-ms MS] [--load-groups N]\n"
        "                         [--max-watts W]   (W at most 300)\n";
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
            else if (a == "--pass-ms") passMs = std::clamp(std::atof(next().c_str()), 1.0, 50.0);
            else if (a == "--load-groups") groups = static_cast<unsigned>(std::clamp(std::atoi(next().c_str()), 1, 64));
            else if (a == "--max-watts") maxWatts = std::atof(next().c_str());
            else {
                std::fprintf(stderr, "%s", usage);
                return 2;
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "%s\n", e.what());
            return 2;
        }
    }
    if (!(maxWatts > 0 && maxWatts <= 300)) {
        std::fprintf(stderr, "--max-watts must be above 0 and at most 300 (Reo's limit for tests on his PC)\n");
        return 2;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    try {
        PowerGuard guard(maxWatts);
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const PowerGuard::Stats idle = guard.take();
        DwmProbe probe;
        GpuLoad load(passMs, groups, guard.tripped());
        if (guard.tripped()) throw std::runtime_error(guard.tripReason() + " before any load ran");
        std::printf("GPU %s: %.0f W before the test (%s), the load stops above %.0f W\n", guard.gpus().c_str(),
                    idle.avgW, guard.reading(), guard.limitW());
        std::printf("refresh %.2f ms; load: %u groups of 64 threads, passes of %u dispatches x %.2f ms (%u iterations); "
                    "capture %s; %g s per case\n",
                    probe.refreshMs(), load.groups(), load.dispatchesPerPass(), load.dispatchMs(), load.iterations(),
                    method.c_str(), seconds);
        std::printf("%-10s %7s %7s %7s %7s %8s %9s %8s %9s %11s\n", "case", "late%", "p50", "p99", "max", "dwm f/r",
                    "capture/s", "skipped", "load/s", "W avg/max");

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
            guard.take();
            const std::uint64_t f0 = capture ? capture->frames() : 0, s0 = capture ? capture->skipped() : 0;
            const std::uint64_t p0 = load.passes();
            const auto t0 = std::chrono::steady_clock::now();
            // wait for the case to end, or for the power guard to stop the load
            while (std::chrono::steady_clock::now() - t0 < std::chrono::duration<double>(seconds) && !guard.tripped())
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const auto sample = probe.take();
            const PowerGuard::Stats power = guard.take();
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const std::uint64_t frames = capture ? capture->frames() - f0 : 0, skipped = capture ? capture->skipped() - s0 : 0;
            const std::uint64_t passes = load.passes() - p0;
            if (capture && error.empty()) error = capture->error();
            if (withLoad) load.stop();
            capture.reset();
            if (guard.tripped()) error = guard.tripReason() + "; the load was stopped and the test ended";
            std::this_thread::sleep_for(std::chrono::milliseconds(500));  // let the GPU drain between cases

            const Stats st = statsOf(sample.intervalsMs, probe.refreshMs());
            char dwm[32], watts[32];
            std::snprintf(dwm, sizeof dwm, "%llu/%llu", static_cast<unsigned long long>(sample.dwmFrames),
                          static_cast<unsigned long long>(sample.dwmRefreshes));
            std::snprintf(watts, sizeof watts, "%.0f/%.0f", power.avgW, power.maxW);
            std::printf("%-10s %7.2f %7.2f %7.2f %7.2f %8s %9.1f %8llu %9.1f %11s%s%s\n", name.c_str(), st.latePct,
                        st.p50, st.p99, st.max, dwm, double(frames) / elapsed, static_cast<unsigned long long>(skipped),
                        double(passes) / elapsed, watts, error.empty() ? "" : "  ERROR: ", error.c_str());
            std::printf("RESULT case=%s n=%zu late=%.3f mean=%.3f p50=%.3f p99=%.3f max=%.3f dwm_frames=%llu "
                        "dwm_refreshes=%llu capfps=%.2f skipped=%llu loadfps=%.2f power_avg_w=%.1f power_max_w=%.1f "
                        "error=\"%s\"\n",
                        name.c_str(), st.n, st.latePct, st.mean, st.p50, st.p99, st.max,
                        static_cast<unsigned long long>(sample.dwmFrames),
                        static_cast<unsigned long long>(sample.dwmRefreshes), double(frames) / elapsed,
                        static_cast<unsigned long long>(skipped), double(passes) / elapsed, power.avgW, power.maxW,
                        error.c_str());
            std::fflush(stdout);
            if (!error.empty()) ++failures;
            if (guard.tripped()) break;
        }
        std::printf("RESULT power peak_w=%.1f limit_w=%.0f readings=\"%s\" stopped=%d\n", guard.peakW(), guard.limitW(),
                    guard.reading(), guard.tripped() ? 1 : 0);
        return failures == 0 ? 0 : 3;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
