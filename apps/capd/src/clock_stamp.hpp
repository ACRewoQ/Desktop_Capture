// "HH:MM:SS " in local time for capd's log lines. The tray writes capd's output straight into capd.log without a
// time of its own, so the lines that matter later (outputs starting and stopping, the camera being read, GPU resets,
// the per-minute video line) carry one, as mixd's do: they can then be matched with when someone noticed a problem.
#pragma once

#include <chrono>
#include <ctime>
#include <string>

namespace dc::capd {

inline std::string clockStamp() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char buf[16];
    std::strftime(buf, sizeof buf, "%H:%M:%S ", &tm);
    return buf;
}

}  // namespace dc::capd
