#pragma once

#include <filesystem>
#include <future>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "core/types.hpp"

namespace tgfs {

// Valeurs transmises telles quelles à TDLib, de 1 à 32.
enum class Priority { prefetch = 8, journal = 16, interactive = 32 };

// Le travail se fait dans get(), sur le thread appelant. Pour lire en parallèle, appeler depuis plusieurs threads.
template <class T>
using Task = std::future<T>;

template <class Work>
auto defer(Work work) {
    return std::async(std::launch::deferred, std::move(work));
}

struct StoredBlock {
    BlockUid uid;
    MessageId id;
};

// Canal DATA. read() accepte plusieurs threads à la fois.
class BlockStore {
public:
    virtual ~BlockStore() = default;

    virtual Task<MessageId> put(BlockUid uid, const std::filesystem::path& block) = 0;
    virtual Task<Bytes> read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) = 0;
    // Retrouve un envoi dont la confirmation s'est perdue, parmi les messages postérieurs à `after`.
    virtual Task<std::optional<MessageId>> find(BlockUid uid, MessageId after) = 0;
    virtual Task<void> remove(std::span<const MessageId> ids) = 0;
    virtual Task<std::vector<StoredBlock>> list() = 0;
    // Abandonne les opérations en cours et refuse les suivantes : sans réseau, elles attendraient sans fin.
    virtual void close() {}
};

// Canal META.
class MetaLog {
public:
    virtual ~MetaLog() = default;

    // Un segment est un texte JSON Lines. Les noms croissent dans l'ordre de publication.
    virtual Task<void> append(const std::string& name, const std::string& segment) = 0;
    // Les derniers segments, du plus ancien au plus récent.
    virtual Task<std::vector<std::string>> segments(std::size_t limit = std::numeric_limits<std::size_t>::max()) = 0;
};

}  // namespace tgfs
