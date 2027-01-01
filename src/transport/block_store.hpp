#pragma once

#include <filesystem>
#include <future>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/types.hpp"

namespace tgdisk {

class Cipher;

// Values passed as is to TDLib, from 1 to 32.
enum class Priority { prefetch = 8, journal = 16, interactive = 32 };

// The work is done in get(), on the calling thread. To read in parallel, call from several threads.
template <class T>
using Task = std::future<T>;

template <class Work>
auto defer(Work work) {
    return std::async(std::launch::deferred, std::move(work));
}

struct StoredBlock {
    BlockUid uid;
    MessageId id;
    std::int64_t time = 0;  // sending date, in seconds since 1970
};

// This computer must stop writing until the user has done what the message says. Trying again is useless.
struct WriteRefused : Error {
    using Error::Error;
};

// DATA channel. read() accepts several threads at once.
class BlockStore {
public:
    virtual ~BlockStore() = default;

    virtual Task<MessageId> put(BlockUid uid, const std::filesystem::path& block) = 0;
    virtual Task<Bytes> read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) = 0;
    // Finds an upload whose confirmation was lost, among the messages later than `after`.
    virtual Task<std::optional<MessageId>> find(BlockUid uid, MessageId after) = 0;
    virtual Task<void> remove(std::span<const MessageId> ids) = 0;
    virtual Task<std::vector<StoredBlock>> list() = 0;
    // Abandons the running operations and refuses the next ones: without a network, they would wait forever.
    virtual void close() {}
    // What decrypts the blocks given by read(), or nullptr if they are not encrypted.
    virtual const Cipher* cipher() const { return nullptr; }
};

inline constexpr std::string_view segment_suffix = ".jsonl", checkpoint_suffix = ".checkpoint";

// META channel.
class MetaLog {
public:
    virtual ~MetaLog() = default;

    // A segment is a JSON Lines text. Names grow in publication order.
    virtual Task<void> append(const std::string& name, const std::string& segment) = 0;
    // The last segments, from oldest to newest.
    virtual Task<std::vector<std::string>> segments(std::size_t limit = std::numeric_limits<std::size_t>::max()) = 0;
    // The last checkpoint, empty if there is none: a message that repeats all the segments published before it. It is added
    // with append(), under a name ending with `checkpoint_suffix`, and the other functions ignore it.
    virtual Task<std::string> checkpoint() = 0;
    // How many segments were published since, or since the beginning if there is none.
    virtual Task<std::size_t> since_checkpoint() = 0;
    // The oldest segment, empty if there is none. That of an encrypted disk is its key record.
    virtual Task<std::string> first() = 0;
    // Puts `segment` in its place, all at once: an interruption leaves the old one or the new one.
    virtual Task<void> replace_first(const std::string& name, const std::string& segment) = 0;
};

}  // namespace tgdisk
