#include "capture.hpp"

#include "../../apps/capd/src/capture_source.hpp"

#include <stdexcept>

namespace dc::gpucontention {

namespace {

namespace cd = dc::capd;

class NewCapture final : public Capture {
public:
    explicit NewCapture(const std::string& method) {
        const auto monitors = cd::enumerateMonitors();
        const cd::MonitorInfo* m = nullptr;
        for (const auto& x : monitors)
            if (x.primary) m = &x;
        if (!m && !monitors.empty()) m = &monitors.front();
        if (!m) throw std::runtime_error("no monitor");
        dev_ = cd::createDevice(m->adapter.Get());
        source_ = method == "dda" ? cd::createDdaSource(dev_, *m) : cd::createWgcSource(dev_, *m, true);
    }

    bool poll() override { return source_->poll(); }
    std::uint64_t skipped() const override { return source_->skipped(); }
    std::string description() const override { return std::string("new ") + source_->name(); }

private:
    cd::Device dev_;
    std::unique_ptr<cd::CaptureSource> source_;
};

}  // namespace

std::unique_ptr<Capture> openNewCapture(const std::string& method) { return std::make_unique<NewCapture>(method); }

}  // namespace dc::gpucontention
