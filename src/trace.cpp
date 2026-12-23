#include "memory_pressure/trace.h"

namespace memory_pressure {

TraceProvider::TraceProvider(std::shared_ptr<const PressureTrace> trace)
    : trace_(std::move(trace)) {}

ProviderSample TraceProvider::sample(std::uint64_t now_ms) {
    ProviderSample out;
    out.sampled_at_ms = now_ms;
    if (exhausted()) {
        // Nothing more is known; a healthy report without domains would say
        // that every domain is gone.
        out.status = ProviderStatus::Unavailable;
        out.error = "the trace has ended";
        return out;
    }
    const TraceFrame& frame = trace_->frames[index_++];
    out.status = ProviderStatus::Healthy;
    out.observations = frame.observations;
    // The recorded providers replay as one: it is as healthy as the worst of them.
    auto rank = [](ProviderStatus s) {
        switch (s) {
            case ProviderStatus::Healthy:     return 0;
            case ProviderStatus::Partial:     return 1;
            case ProviderStatus::Stale:       return 2;
            case ProviderStatus::Unavailable: return 3;
            case ProviderStatus::Failed:      return 4;
        }
        return 4;
    };
    for (const auto& [name, st] : frame.provider_health) {
        if (rank(st) <= rank(out.status)) continue;
        out.status = st;
        out.error = "recorded: " + name + " " + to_string(st);
    }
    return out;
}

} // namespace memory_pressure
