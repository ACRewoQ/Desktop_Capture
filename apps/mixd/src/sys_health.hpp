#pragma once

// System-wide numbers for mixd's health log line (Controller, every few minutes): how busy the
// kernel's interrupt and DPC work is, the non-paged pool, the Windows audio engine (audiodg.exe), the
// DNS Client service (Dnscache, which mixd's LAN discovery uses; it can only be restarted with Windows) and
// mixd itself. Problems that outlive mixd (sound breaking up on every device until Windows restarts)
// show up here first, so the log tells when they began and what changed with them. Read-only, no
// administrator rights needed. Other platforms report nothing (all values stay unknown).

#include <cstdint>
#include <memory>
#include <string>

namespace dc::mixd {

struct SystemSample {
    // since the previous sample, as a share of all CPU time; < 0 = unknown (first sample, not Windows)
    double dpcPercent = -1;
    double interruptPercent = -1;
    double busiestCoreDpcPercent = -1; // the core with the most DPC time (usually core 0)
    double nonPagedPoolMb = -1;
    double audiodgCpuPercent = -1; // of one core, since the previous sample
    std::int64_t audiodgHandles = -1;
    std::uint32_t audiodgPid = 0;
    double dnscacheCpuPercent = -1; // of one core, since the previous sample
    std::int64_t dnscacheThreads = -1;
    std::uint32_t dnscachePid = 0;
    double selfPrivateMb = -1;
    std::int64_t selfHandles = -1;
    std::int64_t selfThreads = -1;

    // "dpc 0.17% (core max 2.6%), int 0.24%, nonpaged 1095 MB, audiodg pid 1234 cpu 1.1% handles 258,
    // dnscache pid 3288 cpu 0.1% threads 12, mixd private 120 MB handles 450 threads 38" (unknown values left out)
    std::string describe() const;
};

class SystemHealth {
public:
    SystemHealth();
    ~SystemHealth();
    SystemHealth(const SystemHealth&) = delete;
    SystemHealth& operator=(const SystemHealth&) = delete;

    // Not thread-safe: call from one thread (the control thread's timer).
    SystemSample sample();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dc::mixd
