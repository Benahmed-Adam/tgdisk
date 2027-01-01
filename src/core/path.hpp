#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace tgfs {

struct TgPath {
    std::vector<std::string> names;  // vide pour la racine

    // « /films/a.mkv », barre initiale facultative. Lève Error pour un nom que Windows refuserait.
    static TgPath parse(std::string_view text);
    std::string str() const;
};

// Forme comparée d'un nom : Unicode NFC, sans distinction de casse.
std::string name_key(std::string_view name);

}  // namespace tgfs
