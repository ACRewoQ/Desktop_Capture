#include "capture.hpp"

#include "../capbench/capture_source.hpp"

#include <stdexcept>

namespace dc::gpucontention {

namespace {

namespace cb = dc::capbench;

class OldCapture final : public Capture {
public:
    explicit OldCapture(const std::string& method) {
        const auto monitors = cb::enumerateMonitors();
        const cb::MonitorInfo* m = nullptr;
        for (const auto& x : monitors)
            if (x.primary) m = &x;
        if (!m && !monitors.empty()) m = &monitors.front();
        if (!m) throw std::runtime_error("no monitor");
        dev_ = cb::createDevice(m->adapter.Get());
        source_ = method == "dda" ? cb::createDdaSource(dev_, *m) : cb::createWgcSource(dev_, *m);
    }

    bool poll() override { return source_->poll(); }
    std::string description() const override { return std::string("old ") + source_->name(); }

private:
    cb::Device dev_;
    std::unique_ptr<cb::CaptureSource> source_;
};

}  // namespace

std::unique_ptr<Capture> openOldCapture(const std::string& method) { return std::make_unique<OldCapture>(method); }

}  // namespace dc::gpucontention
