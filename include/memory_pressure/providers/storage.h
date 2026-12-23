#pragma once
#include <cstdint>
#include <string>
#include "memory_pressure/providers/provider.h"

namespace memory_pressure {

// Filesystem / persistent capacity provider.  Reports capacity and usage of the
// file system that holds `path` (UTF-8) and maps it to a FILE_BACKED_MEMORY or
// PERSISTENT_STORAGE_CAPACITY pressure domain.  What this process cannot use,
// such as space beyond its quota, counts as committed.
class StorageProvider : public Provider {
public:
    StorageProvider(std::string path, DomainType type = DomainType::PersistentStorageCapacity,
                    std::string resource_id = "filesystem");
    ~StorageProvider() override = default;

    // "storage:<path>", so that one runtime can watch several file systems.
    std::string name() const noexcept override { return "storage:" + path_; }
    bool supported() const noexcept override;
    ProviderSample sample(std::uint64_t now_ms) override;

private:
    std::string path_;
    DomainType type_;
    std::string resource_id_;
};

} // namespace memory_pressure
