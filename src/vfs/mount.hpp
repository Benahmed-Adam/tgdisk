#pragma once

#include <memory>
#include <string>

#include "core/file_system.hpp"

namespace tgdisk {

// A mounted disk. Destroying it unmounts it.
class Mount {
public:
    virtual ~Mount() = default;
    // Changes the size shown by Explorer.
    virtual void resize(std::uint64_t size) = 0;
};

// Mounts `core` read-only on `point`, a letter such as "T:" or a folder, and shows it as a disk of `size` bytes. Throws
// Error if the driver is missing or the place is taken.
std::unique_ptr<Mount> mount_disk(FileSystemCore& core, const std::string& point, const std::string& label, std::uint64_t size);

}  // namespace tgdisk
