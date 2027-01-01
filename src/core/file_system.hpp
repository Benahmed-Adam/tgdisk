#pragma once

#include <span>
#include <unordered_map>
#include <variant>

#include "cache/frame_cache.hpp"

namespace tgfs {

// Erreurs du cœur. Chaque adaptateur les convertit en NTSTATUS ou en errno.
enum class Errc { not_found, not_directory, is_directory, read_only, bad_handle, io };

template <class T>
class Result {
public:
    Result(T value) : content_(std::move(value)) {}
    Result(Errc error) : content_(error) {}

    explicit operator bool() const { return content_.index() == 0; }
    const T& operator*() const { return std::get<0>(content_); }
    const T* operator->() const { return &std::get<0>(content_); }
    Errc error() const { return std::get<1>(content_); }

private:
    std::variant<T, Errc> content_;
};

enum class OpenMode { read, write };
using Handle = std::uint64_t;

// Ce que montrent les adaptateurs du disque, en lecture seule. Sauf mention contraire, aucune méthode ne lève
// d'exception. Toutes acceptent plusieurs threads à la fois. Tant que cet objet existe, lui seul utilise `index` et `data`.
class FileSystemCore {
public:
    // `prefetch_frames` : nombre maximal de trames lues d'avance.
    FileSystemCore(Index& index, BlockStore& data, CacheOptions cache, std::uint32_t prefetch_frames = 32);

    Result<Entry> stat(const TgPath& path);
    Result<std::vector<Entry>> list(const TgPath& folder);
    // Un fichier ouvert garde sa génération, même s'il est remplacé entre-temps.
    Result<Handle> open(const TgPath& path, OpenMode mode);
    // Nombre d'octets lus, inférieur à `out.size()` seulement à la fin du fichier.
    Result<std::size_t> read(Handle handle, std::uint64_t offset, std::span<std::byte> out);
    void close(Handle handle);

    // Octets stockés en tout, et octets présents dans le cache.
    Result<std::uint64_t> stored();
    std::uint64_t cached() { return cache_.used(); }
    // Ajoute ce que META a publié depuis le dernier passage. Lève Error.
    std::int64_t catch_up(MetaLog& meta);

private:
    struct OpenFile;
    struct Position;

    FrameCache::Frame frame(OpenFile& file, const Position& position);

    Index& index_;
    std::mutex index_mutex_;  // jamais pris en même temps que celui du cache
    const std::uint32_t prefetch_frames_;
    std::mutex files_mutex_;
    std::unordered_map<Handle, std::shared_ptr<OpenFile>> files_;
    Handle last_handle_ = 0;
    FrameCache cache_;  // détruit en premier : ses threads écrivent dans l'index
};

}  // namespace tgfs
