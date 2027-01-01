#pragma once

#include <chrono>
#include <compare>
#include <condition_variable>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgfs {

struct CacheOptions {
    std::filesystem::path folder;  // réservé au cache : tout autre fichier y est effacé
    std::uint64_t max_bytes = 20ull << 30;
    std::uint64_t min_disk_free = 5ull << 30;
    std::chrono::milliseconds timeout{30'000};  // attente maximale d'une trame absente
};

// Bloc d'un fichier ouvert. La table de hash de `ref` peut être vide : le cache la complète à la première lecture.
struct CachedBlock {
    BlockRef ref;
    Id file_id;
    std::uint32_t index;
    bool small;  // fichier d'une seule trame, retiré du cache en dernier
};

// Trames déjà lues, gardées sur le disque, et téléchargement des autres. Utilisable depuis plusieurs threads.
class FrameCache {
public:
    using Block = std::shared_ptr<CachedBlock>;
    using Frame = std::shared_ptr<const Bytes>;
    using Learned = std::function<void(const BlockUid&, View hashes)>;

    // `learned` reçoit les tables de hash que l'index ne connaissait pas, depuis un thread du cache.
    FrameCache(BlockStore& data, CacheOptions options, Learned learned);
    // Ferme `data`, pour ne pas attendre un réseau absent. Plus aucune lecture ne doit être en cours.
    ~FrameCache();
    FrameCache(const FrameCache&) = delete;
    FrameCache& operator=(const FrameCache&) = delete;

    // Lève Error si la trame reste introuvable, abîmée ou sans réponse.
    Frame read(const Block& block, std::uint32_t index);
    // Demande des trames en priorité basse pour le compte de `reader`, et rend la main aussitôt. Les donner ensemble
    // permet de les télécharger par groupes.
    void prefetch(const std::vector<std::pair<Block, std::uint32_t>>& frames, std::uint64_t reader);
    // Oublie les trames demandées d'avance par `reader` qui ne sont pas encore en route.
    void cancel(std::uint64_t reader);
    std::uint64_t used();

private:
    struct Key {
        BlockUid uid;
        std::uint32_t index;
        auto operator<=>(const Key&) const = default;
    };
    struct Fetch {
        Key key;
        Block block;
        Priority priority;
        std::uint64_t order;
        std::uint64_t reader = 0;
        int waiters = 0;
        bool running = false;
        bool done = false;
        Frame frame = nullptr;
        std::exception_ptr error = nullptr;
    };
    using Group = std::vector<std::shared_ptr<Fetch>>;

    void open();
    std::filesystem::path file(const Key& key) const;
    bool contains(const Key& key);
    Frame load(const Key& key, const CachedBlock& block);
    void store(const Fetch& fetch);
    void drop(const Key& key, std::uint64_t size);
    bool make_room(std::uint64_t size);

    Group next();
    void work();

    BlockStore& data_;
    const CacheOptions options_;
    const Learned learned_;

    // shortcut: un seul verrou, tenu aussi pendant la lecture d'une trame sur le disque ; en séparer les fichiers si
    // plusieurs lecteurs simultanés sont freinés par le cache plutôt que par le réseau.
    std::mutex mutex_;
    std::condition_variable work_;
    std::condition_variable done_;
    Database db_;
    std::uint64_t used_ = 0;    // octets en cache
    std::int64_t clock_ = 0;    // croît à chaque lecture, pour trouver la trame la moins récente
    std::uint64_t order_ = 0;
    bool storing_ = true;       // faux quand le disque est trop plein pour garder une trame
    bool stopping_ = false;
    int prefetching_ = 0;
    std::map<Key, std::shared_ptr<Fetch>> fetches_;  // trames attendues ou en route
    std::vector<std::thread> threads_;
};

}  // namespace tgfs
