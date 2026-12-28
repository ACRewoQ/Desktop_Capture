// The two ways of capturing the primary monitor that dc-gpu-contention compares, behind one small interface (the
// implementations use capd's and tools/capbench's headers, which cannot share a translation unit).
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace dc::gpucontention {

// A monitor capture, polled like capd's video thread polls its sources (every few milliseconds).
class Capture {
public:
    virtual ~Capture() = default;
    // Takes the newest picture into the capture's own texture (a GPU copy). True when there was a new one.
    virtual bool poll() = 0;
    // New pictures left out because the GPU had not yet run the previous copy (new way only).
    virtual std::uint64_t skipped() const { return 0; }
    virtual std::string description() const = 0;
};

// method: "wgc" or "dda". Both capture the primary monitor on its own D3D11 device.
// Old way (tools/capbench's sources, what capd did until 2026-12): the OS buffer goes back right after the copy is
// queued, so the compositor has to wait for that copy before it can reuse the buffer.
std::unique_ptr<Capture> openOldCapture(const std::string& method);
// New way (capd's sources): the OS buffer goes back only once the GPU has run the copy.
std::unique_ptr<Capture> openNewCapture(const std::string& method);

}  // namespace dc::gpucontention
