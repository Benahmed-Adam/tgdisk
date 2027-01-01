#include "cache/frame_cache.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <set>

#include "codec/block.hpp"
#include "core/frames.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgfs {
namespace {

// Téléchargements simultanés, pour qu'un dossier de vidéos dont l'explorateur crée les miniatures ne sature pas la
// connexion. La lecture anticipée n'en prend que la moitié : un saut trouve toujours une place.
constexpr int max_downloads = 4;
constexpr int max_prefetches = 2;

std::uint64_t size_of_frame(const CachedBlock& block, std::uint32_t index) {
    const auto offset = std::uint64_t{index} * FrameCodec::frame_payload;
    return std::min<std::uint64_t>(block.ref.data_size - offset, FrameCodec::frame_payload);
}

}  // namespace

FrameCache::FrameCache(BlockStore& data, CacheOptions options, Learned learned)
    : data_(data), options_(std::move(options)), learned_(std::move(learned)) {
    try {
        open();
    } catch (const Error& error) {
        spdlog::warn("cache illisible, il repart de zéro : {}", error.what());
        db_.reset();
        fs::remove_all(options_.folder);
        open();
    }
    for (int i = 0; i < max_downloads; ++i) threads_.emplace_back([this] { work(); });
}

FrameCache::~FrameCache() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    work_.notify_all();
    data_.close();
    for (auto& thread : threads_) thread.join();
}

void FrameCache::open() {
    fs::create_directories(options_.folder);
    make_private(options_.folder);  // contenu des fichiers de l'utilisateur
    db_ = open_database(options_.folder / "cache.db");
    execute(db_.get(), R"(
        PRAGMA synchronous = NORMAL;
        CREATE TABLE IF NOT EXISTS frames (
          uid   BLOB NOT NULL,
          frame INTEGER NOT NULL,
          size  INTEGER NOT NULL,
          small INTEGER NOT NULL,
          used  INTEGER NOT NULL,
          PRIMARY KEY (uid, frame)
        );
        CREATE INDEX IF NOT EXISTS frames_used ON frames(small, used);)");
    Statement check(db_.get(), "PRAGMA quick_check");
    if (!check.step() || check.text(0) != "ok") throw Error("base abîmée");

    // Un arrêt brutal peut laisser un fichier sans ligne. L'inverse est traité à la lecture.
    used_ = 0;
    std::set<std::string> known;
    for (Statement row(db_.get(), "SELECT uid, frame, size, used FROM frames"); row.step();) {
        known.insert(utf8(file({row.id(0), static_cast<std::uint32_t>(row.integer(1))}).filename()));
        used_ += static_cast<std::uint64_t>(row.integer(2));
        clock_ = std::max(clock_, row.integer(3));
    }
    for (const auto& entry : fs::directory_iterator(options_.folder)) {
        const auto name = utf8(entry.path().filename());
        std::error_code ignored;
        if (!name.starts_with("cache.db") && !known.contains(name)) fs::remove(entry.path(), ignored);
    }
}

fs::path FrameCache::file(const Key& key) const {
    return options_.folder / std::format("{}-{}.bin", hex(key.uid), key.index);
}

bool FrameCache::contains(const Key& key) {
    return Statement(db_.get(), "SELECT 1 FROM frames WHERE uid = ? AND frame = ?", key.uid, std::int64_t{key.index}).step();
}

// Trame gardée sur le disque, ou nullptr. Son hash est revérifié : un arrêt brutal a pu la tronquer.
FrameCache::Frame FrameCache::load(const Key& key, const CachedBlock& block) {
    if (block.ref.frame_hashes.empty()) return nullptr;
    Statement row(db_.get(), "SELECT size FROM frames WHERE uid = ? AND frame = ?", key.uid, std::int64_t{key.index});
    if (!row.step()) return nullptr;
    const auto size = static_cast<std::uint64_t>(row.integer(0));
    if (size == size_of_frame(block, key.index)) {
        Bytes bytes(size);
        std::ifstream in(file(key), std::ios::binary);
        in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
        if (in && frames_valid(bytes, View(block.ref.frame_hashes).subspan(key.index * hash_size))) {
            Statement(db_.get(), "UPDATE frames SET used = ? WHERE uid = ? AND frame = ?", ++clock_, key.uid,
                      std::int64_t{key.index})
                .step();
            return std::make_shared<const Bytes>(std::move(bytes));
        }
    }
    drop(key, size);
    return nullptr;
}

void FrameCache::drop(const Key& key, std::uint64_t size) {
    std::error_code ignored;  // un fichier resté là sera effacé au prochain démarrage
    fs::remove(file(key), ignored);
    Statement(db_.get(), "DELETE FROM frames WHERE uid = ? AND frame = ?", key.uid, std::int64_t{key.index}).step();
    used_ -= size;
}

// Retire les trames les moins récentes, celles des petits fichiers en dernier. Faux si cela ne suffit pas.
bool FrameCache::make_room(std::uint64_t size) {
    while (used_ + size > options_.max_bytes ||
           fs::space(options_.folder).available < options_.min_disk_free + size) {
        Key key{};
        std::uint64_t freed = 0;
        {
            Statement row(db_.get(), "SELECT uid, frame, size FROM frames ORDER BY small, used LIMIT 1");
            if (!row.step()) return false;
            key = {row.id(0), static_cast<std::uint32_t>(row.integer(1))};
            freed = static_cast<std::uint64_t>(row.integer(2));
        }
        drop(key, freed);
    }
    return true;
}

// Un échec n'est pas une erreur de lecture : la trame est déjà en mémoire.
void FrameCache::store(const Fetch& fetch) {
    const View bytes = *fetch.frame;
    try {
        if (contains(fetch.key)) return;  // gardée avant un rebuild, qui a fait oublier son hash
        storing_ = make_room(bytes.size());
        if (!storing_) return;
        write_file(file(fetch.key), {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        Statement(db_.get(), "INSERT INTO frames (uid, frame, size, small, used) VALUES (?, ?, ?, ?, ?)", fetch.key.uid,
                  std::int64_t{fetch.key.index}, static_cast<std::int64_t>(bytes.size()),
                  std::int64_t{fetch.block->small}, ++clock_)
            .step();
        used_ += bytes.size();
    } catch (const std::exception& error) {
        storing_ = false;
        spdlog::warn("trame non gardée en cache : {}", error.what());
    }
}

FrameCache::Frame FrameCache::read(const Block& block, std::uint32_t index) {
    const auto deadline = std::chrono::steady_clock::now() + options_.timeout;
    const Key key{block->ref.uid, index};
    std::unique_lock lock(mutex_);
    auto found = fetches_.find(key);
    if (found == fetches_.end()) {
        if (auto frame = load(key, *block)) return frame;
        found = fetches_.emplace(key, std::make_shared<Fetch>(Fetch{key, block, Priority::interactive, ++order_})).first;
        work_.notify_one();
    } else if (!found->second->running && found->second->priority != Priority::interactive) {
        found->second->priority = Priority::interactive;
        found->second->order = ++order_;
        work_.notify_one();
    }
    const auto fetch = found->second;
    ++fetch->waiters;
    const bool done = done_.wait_until(lock, deadline, [&] { return fetch->done; });
    --fetch->waiters;
    if (!done) {
        if (!fetch->running && fetch->waiters == 0) fetches_.erase(key);
        throw Error("Telegram ne répond pas : contenu absent du cache");
    }
    if (fetch->error) std::rethrow_exception(fetch->error);
    return fetch->frame;
}

void FrameCache::prefetch(const std::vector<std::pair<Block, std::uint32_t>>& frames, std::uint64_t reader) {
    const std::lock_guard lock(mutex_);
    if (!storing_) return;  // sans place pour les garder, ces trames seraient téléchargées deux fois
    for (const auto& [block, index] : frames) {
        const Key key{block->ref.uid, index};
        if (fetches_.contains(key) || contains(key)) continue;
        fetches_.emplace(key, std::make_shared<Fetch>(Fetch{key, block, Priority::prefetch, ++order_, reader}));
    }
    work_.notify_all();
}

void FrameCache::cancel(std::uint64_t reader) {
    const std::lock_guard lock(mutex_);
    std::erase_if(fetches_, [&](const auto& entry) {
        const auto& fetch = *entry.second;
        return fetch.priority == Priority::prefetch && fetch.reader == reader && !fetch.running;
    });
}

std::uint64_t FrameCache::used() {
    const std::lock_guard lock(mutex_);
    return used_;
}

// Prochaines trames à télécharger en une requête : une seule si une application l'attend, sinon plusieurs à la suite.
FrameCache::Group FrameCache::next() {
    std::shared_ptr<Fetch> first;
    for (const auto& [key, fetch] : fetches_) {
        if (fetch->running || (fetch->priority == Priority::prefetch && prefetching_ == max_prefetches)) continue;
        if (!first || fetch->priority > first->priority ||
            (fetch->priority == first->priority && fetch->order < first->order))
            first = fetch;
    }
    if (!first) return {};
    Group group{first};
    while (first->priority == Priority::prefetch && group.size() < prefetch_group) {
        const auto found = fetches_.find({first->key.uid, first->key.index + static_cast<std::uint32_t>(group.size())});
        if (found == fetches_.end() || found->second->running || found->second->priority != Priority::prefetch) break;
        group.push_back(found->second);
    }
    for (const auto& fetch : group) fetch->running = true;
    return group;
}

void FrameCache::work() {
    std::unique_lock lock(mutex_);
    for (;;) {
        Group group;
        work_.wait(lock, [&] { return stopping_ || !(group = next()).empty(); });
        if (stopping_) return;
        const auto block = group.front()->block;
        const auto priority = group.front()->priority;
        auto ref = block->ref;
        if (priority == Priority::prefetch) ++prefetching_;
        lock.unlock();

        Bytes bytes;
        std::exception_ptr error;
        try {
            if (ref.frame_hashes.empty()) {
                ref.frame_hashes = read_hashes(data_, ref, block->file_id, block->index, priority);
                learned_(ref.uid, ref.frame_hashes);
            }
            bytes = read_frames(data_, ref, group.front()->key.index, static_cast<std::uint32_t>(group.size()), priority);
        } catch (...) {
            error = std::current_exception();
        }

        lock.lock();
        if (block->ref.frame_hashes.empty()) block->ref.frame_hashes = std::move(ref.frame_hashes);
        if (priority == Priority::prefetch) --prefetching_;
        for (std::size_t i = 0; i < group.size(); ++i) {
            auto& fetch = *group[i];
            if (error && group.size() > 1 && fetch.waiters > 0) {
                // La faute vient peut-être d'une autre trame du groupe : celle-ci repart seule.
                fetch.running = false;
                fetch.priority = Priority::interactive;
                continue;
            }
            if (!error) {
                const auto begin = bytes.begin() + static_cast<std::ptrdiff_t>(i * FrameCodec::frame_payload);
                const auto size = static_cast<std::ptrdiff_t>(size_of_frame(*block, fetch.key.index));
                fetch.frame = std::make_shared<const Bytes>(begin, begin + size);
                store(fetch);
            }
            fetch.error = error;
            fetch.done = true;
            fetches_.erase(fetch.key);
        }
        done_.notify_all();
        work_.notify_all();
    }
}

}  // namespace tgfs
