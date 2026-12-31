#include "sys_health.hpp"

#include <chrono>
#include <cstdio>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif

namespace dc::mixd {

std::string SystemSample::describe() const {
    std::string out;
    char buf[160];
    auto add = [&](const char* text) {
        if (!out.empty()) out += ", ";
        out += text;
    };
    if (dpcPercent >= 0) {
        if (busiestCoreDpcPercent >= 0) std::snprintf(buf, sizeof buf, "dpc %.2f%% (core max %.1f%%)", dpcPercent, busiestCoreDpcPercent);
        else std::snprintf(buf, sizeof buf, "dpc %.2f%%", dpcPercent);
        add(buf);
    }
    if (interruptPercent >= 0) {
        std::snprintf(buf, sizeof buf, "int %.2f%%", interruptPercent);
        add(buf);
    }
    if (nonPagedPoolMb >= 0) {
        std::snprintf(buf, sizeof buf, "nonpaged %.0f MB", nonPagedPoolMb);
        add(buf);
    }
    if (audiodgPid != 0) {
        std::string a = "audiodg pid " + std::to_string(audiodgPid);
        if (audiodgCpuPercent >= 0) {
            std::snprintf(buf, sizeof buf, " cpu %.1f%%", audiodgCpuPercent);
            a += buf;
        }
        if (audiodgHandles >= 0) a += " handles " + std::to_string(audiodgHandles);
        add(a.c_str());
    }
    if (dnscachePid != 0) {
        std::string d = "dnscache pid " + std::to_string(dnscachePid);
        if (dnscacheCpuPercent >= 0) {
            std::snprintf(buf, sizeof buf, " cpu %.1f%%", dnscacheCpuPercent);
            d += buf;
        }
        if (dnscacheThreads >= 0) d += " threads " + std::to_string(dnscacheThreads);
        add(d.c_str());
    }
    std::string self;
    if (selfPrivateMb >= 0) {
        std::snprintf(buf, sizeof buf, " private %.0f MB", selfPrivateMb);
        self += buf;
    }
    if (selfHandles >= 0) self += " handles " + std::to_string(selfHandles);
    if (selfThreads >= 0) self += " threads " + std::to_string(selfThreads);
    if (!self.empty()) add(("mixd" + self).c_str());
    return out;
}

#ifdef _WIN32

namespace {

// SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION with its documented-as-reserved fields named (100 ns units;
// KernelTime includes idle, DPC and interrupt time)
struct ProcessorTimes {
    LARGE_INTEGER idle;
    LARGE_INTEGER kernel;
    LARGE_INTEGER user;
    LARGE_INTEGER dpc;
    LARGE_INTEGER interrupt;
    ULONG interruptCount;
};
static_assert(sizeof(ProcessorTimes) == 48, "SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION is 48 bytes");

constexpr ULONG kSystemProcessorPerformanceInformation = 8;
using NtQuerySystemInformationFn = LONG(WINAPI*)(ULONG, PVOID, ULONG, PULONG);

std::uint64_t fileTimeToU64(const FILETIME& f) { return (std::uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

// The process a service runs in (0 = stopped or not readable).
DWORD servicePid(const wchar_t* name) {
    DWORD pid = 0;
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_QUERY_STATUS)) {
            SERVICE_STATUS_PROCESS ssp{};
            DWORD needed = 0;
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&ssp), sizeof ssp, &needed))
                pid = ssp.dwProcessId;
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    return pid;
}

// CPU use of another process between two calls, as a share of one core.
struct CpuWatch {
    DWORD pid = 0;
    std::uint64_t prevCpu = 0; // kernel + user, 100 ns
    std::chrono::steady_clock::time_point prevAt;

    // < 0 the first time for this pid or when the process cannot be read; handles: -1 when unreadable
    double sample(DWORD newPid, std::int64_t* handles = nullptr) {
        double percent = -1;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, newPid);
        if (!h) return percent;
        DWORD count = 0;
        if (handles && GetProcessHandleCount(h, &count)) *handles = count;
        FILETIME created{}, exited{}, kernel{}, user{};
        if (GetProcessTimes(h, &created, &exited, &kernel, &user)) {
            const std::uint64_t cpuNow = fileTimeToU64(kernel) + fileTimeToU64(user);
            const auto at = std::chrono::steady_clock::now();
            if (newPid == pid) {
                const double wall = std::chrono::duration<double>(at - prevAt).count();
                if (wall > 0) percent = 100.0 * double(cpuNow - prevCpu) * 1e-7 / wall;
            }
            pid = newPid;
            prevCpu = cpuNow;
            prevAt = at;
        }
        CloseHandle(h);
        return percent;
    }
};

} // namespace

struct SystemHealth::Impl {
    NtQuerySystemInformationFn query = nullptr;
    std::vector<ProcessorTimes> prevCpu;
    CpuWatch audiodgCpu, dnscacheCpu;

    Impl() {
        if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
            query = reinterpret_cast<NtQuerySystemInformationFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQuerySystemInformation")));
    }

    bool readCpu(std::vector<ProcessorTimes>& out) {
        if (!query) return false;
        out.assign(256, ProcessorTimes{});
        ULONG len = 0;
        if (query(kSystemProcessorPerformanceInformation, out.data(), static_cast<ULONG>(out.size() * sizeof(ProcessorTimes)), &len) < 0)
            return false;
        out.resize(len / sizeof(ProcessorTimes));
        return !out.empty();
    }

    void cpu(SystemSample& s) {
        std::vector<ProcessorTimes> now;
        if (!readCpu(now)) return;
        if (prevCpu.size() == now.size()) {
            double total = 0, dpc = 0, intr = 0, busiest = -1;
            for (std::size_t i = 0; i < now.size(); ++i) {
                const double t = double(now[i].kernel.QuadPart - prevCpu[i].kernel.QuadPart) +
                                 double(now[i].user.QuadPart - prevCpu[i].user.QuadPart);
                const double d = double(now[i].dpc.QuadPart - prevCpu[i].dpc.QuadPart);
                total += t;
                dpc += d;
                intr += double(now[i].interrupt.QuadPart - prevCpu[i].interrupt.QuadPart);
                if (t > 0 && 100.0 * d / t > busiest) busiest = 100.0 * d / t;
            }
            if (total > 0) {
                s.dpcPercent = 100.0 * dpc / total;
                s.interruptPercent = 100.0 * intr / total;
                s.busiestCoreDpcPercent = busiest;
            }
        }
        prevCpu = std::move(now);
    }

    // audiodg.exe and the DNS Client service's process, and mixd's own thread count
    void processes(SystemSample& s) {
        DWORD audiodg = 0;
        const DWORD dnscache = servicePid(L"Dnscache");
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W e{};
            e.dwSize = sizeof e;
            for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
                if (_wcsicmp(e.szExeFile, L"audiodg.exe") == 0) audiodg = e.th32ProcessID;
                if (e.th32ProcessID == GetCurrentProcessId()) s.selfThreads = e.cntThreads;
                if (dnscache != 0 && e.th32ProcessID == dnscache) s.dnscacheThreads = e.cntThreads;
            }
            CloseHandle(snap);
        }
        if (audiodg != 0) {
            s.audiodgPid = audiodg;
            s.audiodgCpuPercent = audiodgCpu.sample(audiodg, &s.audiodgHandles);
        }
        if (dnscache != 0) {
            s.dnscachePid = dnscache;
            s.dnscacheCpuPercent = dnscacheCpu.sample(dnscache);
        }
    }

    void memory(SystemSample& s) {
        PERFORMANCE_INFORMATION pi{};
        pi.cb = sizeof pi;
        if (GetPerformanceInfo(&pi, sizeof pi))
            s.nonPagedPoolMb = double(pi.KernelNonpaged) * double(pi.PageSize) / (1024.0 * 1024.0);
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof pmc;
        if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
            s.selfPrivateMb = double(pmc.PrivateUsage) / (1024.0 * 1024.0);
        DWORD handles = 0;
        if (GetProcessHandleCount(GetCurrentProcess(), &handles)) s.selfHandles = handles;
    }
};

SystemHealth::SystemHealth() : impl_(std::make_unique<Impl>()) {
    SystemSample discard;
    impl_->cpu(discard); // the first sample only sets the reference point
    impl_->processes(discard);
}

SystemSample SystemHealth::sample() {
    SystemSample s;
    impl_->cpu(s);
    impl_->processes(s);
    impl_->memory(s);
    return s;
}

#else

struct SystemHealth::Impl {};
SystemHealth::SystemHealth() : impl_(std::make_unique<Impl>()) {}
SystemSample SystemHealth::sample() { return {}; }

#endif

SystemHealth::~SystemHealth() = default;

} // namespace dc::mixd
