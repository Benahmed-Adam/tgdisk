#pragma once

#include <memory>
#include <string>

#include "core/file_system.hpp"

namespace tgfs {

// Un disque monté. Le détruire le démonte.
class Mount {
public:
    virtual ~Mount() = default;
};

// Monte `core` en lecture seule sur `point`, une lettre comme « T: » ou un dossier. Lève Error si le pilote manque ou si
// l'emplacement est pris.
std::unique_ptr<Mount> mount_disk(FileSystemCore& core, const std::string& point, const std::string& label);

}  // namespace tgfs
