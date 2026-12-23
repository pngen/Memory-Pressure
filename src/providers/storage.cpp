#include "memory_pressure/providers/storage.h"

#include <filesystem>
#include <string>
#include <system_error>

namespace memory_pressure {

StorageProvider::StorageProvider(std::string path, DomainType type, std::string resource_id)
    : path_(std::move(path)), type_(type), resource_id_(std::move(resource_id)) {}

bool StorageProvider::supported() const noexcept { return true; }

ProviderSample StorageProvider::sample(std::uint64_t now_ms) {
    ProviderSample out;
    out.sampled_at_ms = now_ms;
    out.status = ProviderStatus::Healthy;

    std::error_code ec;
    const std::filesystem::space_info space =
        std::filesystem::space(std::filesystem::path(std::u8string(path_.begin(), path_.end())), ec);
    if (ec) {
        out.status = ProviderStatus::Unavailable;
        out.error = "cannot read the free space of " + path_ + " (error " + std::to_string(ec.value()) + ")";
        return out;
    }
    DomainObservation o;
    o.id = PressureDomainId{0x73746F72ULL, PressureDomainId::fnv1a("storage::" + path_)};
    o.type = type_;
    o.provider = name();
    o.native_resource_id = resource_id_;
    // Capacity and free space both as this process sees them.  The space left
    // on the whole disk may be more than a quota lets it use.
    o.total_capacity = space.capacity;
    o.available = space.available;
    o.committed = space.capacity >= space.available ? space.capacity - space.available : 0;
    o.resident = o.committed;
    o.confidence = Confidence::High;
    o.provenance = Provenance::Filesystem;
    o.validity = Validity::Valid;
    o.observed_at_ms = now_ms;
    o.detail = "path=" + path_;
    out.observations.push_back(std::move(o));
    return out;
}

} // namespace memory_pressure
