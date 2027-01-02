#include "transport/telegram_store.hpp"

#include <spdlog/spdlog.h>
#include <td/telegram/Client.h>
#include <td/telegram/td_api.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "platform/platform.hpp"

namespace fs = std::filesystem;
namespace td_api = td::td_api;

namespace tgdisk {
namespace {

// Part of the stored format: changing it would hide the files already uploaded.
// How the disks of the account are recognized: "tgdisk Videos DATA", with "Size: 2TiB" in the description.
constexpr std::string_view title_prefix = "tgdisk ";
constexpr std::string_view data_suffix = " DATA";
constexpr std::string_view meta_suffix = " META";
constexpr std::string_view channel_notice = "Managed by tgdisk. Do not post or delete anything here by hand.";
constexpr std::string_view size_label = "\nSize: ";

constexpr std::string_view caption_prefix = "tgfs1 ";

std::string_view caption(const td_api::message& message) {
    if (!message.content_ || message.content_->get_id() != td_api::messageDocument::ID) return {};
    return static_cast<const td_api::messageDocument&>(*message.content_).caption_->text_;
}

// TDLib waits or reconnects without telling the application: only its log explains a slow read. Keeps nothing but the
// reason, without the key, request or connection identifiers around it.
void on_tdlib_log(int level, const char* text) {
    const std::string_view message = text;
    if (level == 0) spdlog::critical("TDLib stops: {}", message);
    const auto between = [&](std::string_view start, std::initializer_list<std::string_view> ends) {
        const auto begin = message.find(start);
        if (begin == std::string_view::npos) return std::string_view();
        auto found = message.substr(begin + start.size());
        for (const auto end : ends) found = found.substr(0, found.find(end));
        return found;
    };
    if (const auto reason = between(" because of ", {" from "}); !reason.empty() && message.find("Delay: ") != std::string_view::npos)
        spdlog::warn("Telegram delays a request by {} s: {}", between("[timeout:", {"]"}), reason);
    if (const auto reason = between(" pending requests was closed: ", {" from auth key", ";", " Session:", "\n"}); !reason.empty())
        spdlog::warn("connection to Telegram reopened: {}", reason);
}

}  // namespace

struct TelegramClient::Session {
    using Clock = std::chrono::steady_clock;
    using Lock = std::unique_lock<std::mutex>;

    static constexpr auto to_the_end = std::numeric_limits<std::int64_t>::max();
    // What TDLib requests ahead is 2 MiB, or 16 MiB for a Premium account. Its parts do not always arrive in order.
    static constexpr std::int64_t on_the_way = 4 << 20, premium_on_the_way = 18 << 20;

    explicit Session(fs::path cache_folder) : cache(std::move(cache_folder)) {
        td::ClientManager::execute(td_api::make_object<td_api::setLogStream>(td_api::make_object<td_api::logStreamEmpty>()));
        td::ClientManager::execute(td_api::make_object<td_api::setLogVerbosityLevel>(2));
        td::ClientManager::set_log_message_callback(2, on_tdlib_log);
        client = manager.create_client_id();
        receiver = std::thread([this] { receive(); });
    }

    ~Session() {
        close();
        receiver.join();
    }

    // TDLib fails the running requests, which frees the threads waiting for them.
    void close() {
        const Lock lock(mutex);
        if (closing) return;
        closing = true;
        manager.send(client, ++last_request, td_api::make_object<td_api::close>());
        changed.notify_all();
    }

    // The only receiving thread, as TDLib requires.
    void receive() {
        Lock lock(mutex);
        while (!closed) {
            const bool last = closing;
            lock.unlock();
            auto response = manager.receive(10);
            lock.lock();
            if (!response.object) {
                closed = last;  // ten seconds of silence after close: TDLib will say nothing more
            } else if (response.request_id == 0) {
                on_update(std::move(response.object));
            } else if (const auto answer = answers.find(response.request_id); answer != answers.end()) {
                answer->second = std::move(response.object);
                changed.notify_all();
            } else if (const auto transfer = std::ranges::find(transfers, response.request_id,
                                                               [](const auto& entry) { return entry.second.request; });
                       transfer != transfers.end()) {
                end_download(transfer->second, *response.object);
            }
        }
        changed.notify_all();
    }

    void on_update(td_api::object_ptr<td_api::Object> update) {
        switch (update->get_id()) {
            case td_api::updateAuthorizationState::ID:
                closed = static_cast<td_api::updateAuthorizationState&>(*update).authorization_state_->get_id() ==
                         td_api::authorizationStateClosed::ID;
                break;
            case td_api::updateMessageSendSucceeded::ID: {
                const auto id = static_cast<td_api::updateMessageSendSucceeded&>(*update).old_message_id_;
                sent[id] = std::move(update);
                changed.notify_all();
                break;
            }
            case td_api::updateMessageSendFailed::ID: {
                const auto id = static_cast<td_api::updateMessageSendFailed&>(*update).old_message_id_;
                sent[id] = std::move(update);
                changed.notify_all();
                break;
            }
            case td_api::updateFile::ID: {
                const auto& file = *static_cast<td_api::updateFile&>(*update).file_;
                const auto found = transfers.find(file.id_);
                if (found == transfers.end()) break;
                auto& transfer = found->second;
                transfer.progress = Clock::now();
                if (transfer.request == 0 || file.local_->download_offset_ != transfer.begin) break;
                transfer.ready = transfer.begin + file.local_->downloaded_prefix_size_;
                free_ready(transfer);
                break;
            }
            case td_api::updateOption::ID: {
                const auto& option = static_cast<td_api::updateOption&>(*update);
                if (option.name_ == "is_premium" && option.value_->get_id() == td_api::optionValueBoolean::ID)
                    premium = static_cast<const td_api::optionValueBoolean&>(*option.value_).value_;
                break;
            }
            case td_api::updateConnectionState::ID:
                online = static_cast<td_api::updateConnectionState&>(*update).state_->get_id() ==
                         td_api::connectionStateReady::ID;
                break;
            case td_api::updateSpeedLimitNotification::ID:
                spdlog::warn("Telegram is currently slowing down the transfers of this free account");
                break;
            default:
                break;
        }
    }

    // Methods taking `lock` are called with the mutex held.

    void wait(Lock& lock, auto ready) {
        changed.wait(lock, [&] { return closed || ready(); });
        if (!ready()) throw Error("connection to Telegram closed");
    }

    std::uint64_t post(Lock&, td_api::object_ptr<td_api::Function> function) {
        if (closing || closed) throw Error("connection to Telegram closed");
        answers[++last_request] = nullptr;
        manager.send(client, last_request, std::move(function));
        return last_request;
    }

    // A connection can die in silence. TDLib only finds out at its next ping, more than 60 s later, whereas Windows gives up
    // on a read after 30 s: a request that stops advancing reopens the connections. TDLib then sends again what had no answer.
    // `progress`: when it last advanced.
    void wait_or_reopen(Lock& lock, auto ready, const Clock::time_point& progress) {
        constexpr std::chrono::seconds patience(10);
        const auto over = [&] { return closed || ready(); };
        for (const auto asked = Clock::now(); !over();) {
            const auto limit = std::max({asked, progress, reopened_at + patience}) + patience;
            if (Clock::now() < limit) {
                changed.wait_until(lock, limit, over);
                continue;
            }
            spdlog::warn("no answer from Telegram for {} s: reopening the connections", patience.count());
            reopened_at = Clock::now();
            manager.send(client, ++last_request, td_api::make_object<td_api::setNetworkType>(nullptr));
        }
        wait(lock, ready);
    }

    td_api::object_ptr<td_api::Object> answer(Lock& lock, std::uint64_t request) {
        auto& slot = answers.at(request);
        wait_or_reopen(lock, [&] { return slot != nullptr; }, Clock::time_point());
        return std::move(answers.extract(request).mapped());
    }

    // FLOOD_WAIT: all requests wait for the imposed delay, then the caller tries again. Other errors are final, because
    // TDLib has already tried again by itself after a cut or an expired file reference. Only the text counts: for a file being
    // sent or downloaded, TDLib turns the code 429 into 400.
    void postpone_or_throw(Lock&, const td_api::error& error) {
        constexpr std::string_view prefix = "Too Many Requests: retry after ";
        int seconds = 0;
        if (error.message_.starts_with(prefix))
            std::from_chars(error.message_.data() + prefix.size(), error.message_.data() + error.message_.size(), seconds);
        if (error.code_ == 401) throw WriteRefused("Telegram session revoked or account closed: run \"tgdisk login\" again");
        if (seconds <= 0) throw Error(std::format("Telegram: {} ({})", error.message_, error.code_));
        spdlog::warn("Telegram imposes a wait of {} s", seconds);
        resume_at = std::max(resume_at, Clock::now() + std::chrono::seconds(seconds));
    }

    void pause(Lock& lock) {
        while (!closing && Clock::now() < resume_at) {
            const auto until = resume_at;
            changed.wait_until(lock, until);
        }
    }

    // `make` builds the request: TDLib consumes it, and an imposed wait means sending it again.
    template <class Result, class Make>
    td_api::object_ptr<Result> call(Make make) {
        Lock lock(mutex);
        for (;;) {
            pause(lock);
            auto result = answer(lock, post(lock, make()));
            if (result->get_id() != td_api::error::ID) return td::move_tl_object_as<Result>(result);
            postpone_or_throw(lock, static_cast<const td_api::error&>(*result));
        }
    }

    static td_api::object_ptr<td_api::inputMessageDocument> document(const fs::path& file, const std::string& text) {
        return td_api::make_object<td_api::inputMessageDocument>(
            td_api::make_object<td_api::inputDocument>(td_api::make_object<td_api::inputFileLocal>(utf8(file)), nullptr, true),
            td_api::make_object<td_api::formattedText>(text, std::vector<td_api::object_ptr<td_api::textEntity>>()));
    }

    // Each channel has its own folder: two disks may publish under the same name at the same time.
    fs::path file_to_send(std::int64_t chat, const std::string& name, const std::string& content) const {
        const auto folder = cache / std::to_string(chat);
        fs::create_directories(folder);
        make_private(folder);  // names of the user's files
        write_file(folder / name, content);
        return folder / name;
    }

    // Sends a document and waits for the server to accept it. Returns the final identifier of the message.
    MessageId send(std::int64_t chat, const fs::path& file, const std::string& text) {
        for (;;) {
            const auto id = call<td_api::message>([&] {
                                return td_api::make_object<td_api::sendMessage>(
                                    chat, nullptr, nullptr, nullptr, nullptr, document(file, text));
                            })->id_;
            Lock lock(mutex);
            wait(lock, [&] { return sent.contains(id); });
            const auto update = std::move(sent.extract(id).mapped());
            if (update->get_id() == td_api::updateMessageSendSucceeded::ID)
                return static_cast<const td_api::updateMessageSendSucceeded&>(*update).message_->id_;
            // Then as a new message: TDLib refuses to send again one whose file failed, but keeps the parts already sent.
            postpone_or_throw(lock, *static_cast<const td_api::updateMessageSendFailed&>(*update).error_);
        }
    }

    struct Read {
        std::int32_t rank;
        std::uint64_t arrival;
        std::int64_t begin, end;
        bool running = false;
        bool done = false;
        td_api::object_ptr<td_api::error> error = nullptr;
    };
    struct Before {
        bool operator()(const Read* a, const Read* b) const {
            return std::pair(-a->rank, a->arrival) < std::pair(-b->rank, b->arrival);
        }
    };

    // A file TDLib is reading. It only follows one range of it at a time: asking for a range that starts elsewhere abandons the
    // first, and TDLib drops its connection when it receives too much abandoned data. The other reads of that connection then
    // wait for more than 60 s. But the end of the range can move, and it has to: TDLib starts each download slowly, which costs
    // 0.3 s. A read that follows the running one therefore extends it, and a more urgent one brings its end closer.
    struct Transfer {
        int users = 0;
        bool deleting = false;
        std::set<Read*, Before> waiting;  // for their turn
        std::deque<Read*> running;        // those the current range serves, which follow one another
        std::uint64_t request = 0;        // the last one about this range, 0 if nothing is running
        std::int32_t rank = 0;
        std::int64_t begin = 0, end = 0, ready = 0;
        Clock::time_point progress{};  // last time TDLib said it received some of it
    };

    // The last read waits for the answer of TDLib instead: the file is never deleted during a download.
    void free_ready(Transfer& transfer) {
        for (auto& running = transfer.running; running.size() > 1 && running.front()->end <= transfer.ready; running.pop_front()) {
            running.front()->done = true;
            running.front()->running = false;
            changed.notify_all();
        }
    }

    // The reads left out by an end brought closer wait for another turn.
    void end_download(Transfer& transfer, const td_api::Object& answer) {
        transfer.request = 0;
        for (auto* read : transfer.running) {
            read->running = false;
            if (answer.get_id() == td_api::error::ID) {
                const auto& error = static_cast<const td_api::error&>(answer);
                read->error = td_api::make_object<td_api::error>(error.code_, error.message_);
            } else {
                read->done = read->end <= transfer.end;
            }
        }
        transfer.running.clear();
        changed.notify_all();
    }

    // Starts the range of `transfer`, or moves its end: TDLib then answers the former request with an error nobody waits for.
    void request_range(Lock&, std::int32_t file, Transfer& transfer, std::int64_t end) {
        if (closing || closed) throw Error("connection to Telegram closed");
        const auto size = end == to_the_end ? 0 : end - transfer.begin;
        transfer.request = ++last_request;  // its answer goes to end_download()
        transfer.end = end;
        manager.send(client, last_request,
                     td_api::make_object<td_api::downloadFile>(file, transfer.rank, transfer.begin, size, true));
    }

    // The last reader of a file deletes the copy TDLib keeps of everything it downloads.
    class Lease {
    public:
        Lease(Session& session, std::int32_t file) : session_(session), file_(file) {
            Lock lock(session_.mutex);
            session_.wait(lock, [&] { return !session_.transfers[file_].deleting; });
            ++session_.transfers[file_].users;
        }
        ~Lease() {
            {
                const Lock lock(session_.mutex);
                auto& transfer = session_.transfers[file_];
                if (--transfer.users > 0) return;
                transfer.deleting = true;
            }
            try {
                session_.call<td_api::ok>([&] { return td_api::make_object<td_api::deleteFile>(file_); });
            } catch (const Error& error) {
                spdlog::debug("TDLib copy not deleted: {}", error.what());
            }
            const Lock lock(session_.mutex);
            session_.transfers.erase(file_);
            session_.changed.notify_all();
        }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

    private:
        Session& session_;
        std::int32_t file_;
    };

    // On a given file, reads follow one another, highest priority first.
    void fetch(std::int32_t file, std::int64_t offset, std::int64_t size, Priority priority) {
        Lock lock(mutex);
        auto& transfer = transfers.at(file);
        Read read{static_cast<std::int32_t>(priority), ++arrivals, offset, size == 0 ? to_the_end : offset + size};
        while (!read.done) {
            pause(lock);
            bool extends = false;
            transfer.waiting.insert(&read);
            changed.wait(lock, [&] {
                if (closing || closed) return true;
                if (*transfer.waiting.begin() != &read) return false;
                if (transfer.request == 0) return true;
                extends = read.rank == transfer.rank && read.begin == transfer.end;
                // What is already on its way must not be abandoned.
                const auto closer = transfer.ready + (premium ? premium_on_the_way : on_the_way);
                if (read.rank > transfer.rank && closer < transfer.end) request_range(lock, file, transfer, closer);
                return extends;
            });
            transfer.waiting.erase(&read);
            if (!extends) {
                transfer.rank = read.rank;
                transfer.begin = transfer.ready = read.begin;
            }
            request_range(lock, file, transfer, read.end);
            read.running = true;
            transfer.running.push_back(&read);
            free_ready(transfer);
            changed.notify_all();  // the next one may extend it in turn
            wait_or_reopen(lock, [&] { return !read.running; }, transfer.progress);
            if (const auto error = std::move(read.error)) postpone_or_throw(lock, *error);
        }
    }

    // Zero `size`: up to the end of the document.
    Bytes download(std::int64_t chat, MessageId id, std::int64_t offset, std::int64_t size, Priority priority) {
        {
            Lock lock(mutex);
            wait(lock, [&] { return ready || closing; });
            if (!failure.empty()) throw Error(failure);
        }
        const auto start = Clock::now();
        const auto message = call<td_api::message>([&] { return td_api::make_object<td_api::getMessage>(chat, id); });
        const auto found = Clock::now();
        if (caption(*message).empty()) throw Error(std::format("message {}: document not found", id));
        const auto file = static_cast<const td_api::messageDocument&>(*message->content_).document_->document_->id_;
        const Lease lease(*this, file);
        const auto leased = Clock::now();
        fetch(file, offset, size, priority);
        const auto seconds = [](auto from, auto to) { return std::chrono::duration<double>(to - from).count(); };
        if (const auto now = Clock::now(); seconds(start, now) > 3)
            spdlog::warn("slow read: {:.1f} s for {} MiB, priority {} (message {:.1f}, deletion {:.1f}, download {:.1f})",
                         seconds(start, now), size >> 20, static_cast<std::int32_t>(priority), seconds(start, found),
                         seconds(found, leased), seconds(leased, now));
        const auto part = call<td_api::data>([&] { return td_api::make_object<td_api::readFilePart>(file, offset, size); });
        const auto* data = reinterpret_cast<const std::byte*>(part->data_.data());
        return {data, data + part->data_.size()};
    }

    // Goes through a channel from the newest message to the oldest, as long as `visit` returns true. TDLib keeps showing the
    // messages that Telegram refused until it is closed: they were never sent.
    template <class Visit>
    void history(std::int64_t chat, Visit visit) {
        for (std::int64_t from = 0;;) {
            const auto page = call<td_api::messages>(
                [&] { return td_api::make_object<td_api::getChatHistory>(chat, from, 0, 100, false); });
            bool advanced = false;
            for (const auto& message : page->messages_) {
                if (!message || (from != 0 && message->id_ >= from)) continue;
                from = message->id_;
                advanced = true;
                if (!message->sending_state_ && !visit(*message)) return;
            }
            if (!advanced) return;
        }
    }

    // TDLib only knows a channel once its chat list is loaded, and the user may have archived ours.
    std::vector<std::int64_t> chats() {
        const auto main = call<td_api::chats>(
            [] { return td_api::make_object<td_api::getChats>(td_api::make_object<td_api::chatListMain>(), 1000); });
        const auto archive = call<td_api::chats>(
            [] { return td_api::make_object<td_api::getChats>(td_api::make_object<td_api::chatListArchive>(), 1000); });
        auto ids = main->chat_ids_;
        ids.insert(ids.end(), archive->chat_ids_.begin(), archive->chat_ids_.end());
        return ids;
    }

    struct Channel {
        std::int64_t id;
        std::int64_t supergroup;
        std::string title;
    };

    // Channels created by this account whose title is `wanted`. A third party can add us to a channel of the same name: never
    // send our files there.
    template <class Wanted>
    std::vector<Channel> owned_channels(Wanted wanted) {
        std::vector<Channel> channels;
        for (const auto id : chats()) {
            const auto chat = call<td_api::chat>([&] { return td_api::make_object<td_api::getChat>(id); });
            if (chat->type_->get_id() != td_api::chatTypeSupergroup::ID || !wanted(chat->title_)) continue;
            const auto supergroup = static_cast<const td_api::chatTypeSupergroup&>(*chat->type_).supergroup_id_;
            const auto group =
                call<td_api::supergroup>([&] { return td_api::make_object<td_api::getSupergroup>(supergroup); });
            if (group->is_channel_ && group->status_->get_id() == td_api::chatMemberStatusCreator::ID)
                channels.push_back({id, supergroup, chat->title_});
        }
        return channels;
    }

    void login(const Ask& ask) {
        // A refused answer (wrong code, mistyped number) leaves the state unchanged: the question is asked again.
        const auto answer = [&](std::string_view question, bool secret, auto make) {
            if (!ask) throw Error("no Telegram session: run \"tgdisk login\"");
            const auto text = ask(question, secret);
            try {
                call<td_api::ok>([&] { return make(text); });
            } catch (const Error& error) {
                spdlog::error("{}", error.what());
            }
        };
        for (;;) {
            const auto state = call<td_api::AuthorizationState>(
                [] { return td_api::make_object<td_api::getAuthorizationState>(); });
            switch (state->get_id()) {
                case td_api::authorizationStateReady::ID:
                    return;
                case td_api::authorizationStateWaitPhoneNumber::ID:
                    answer("Phone number of the dedicated account, in the form +1...", false, [](const std::string& text) {
                        return td_api::make_object<td_api::setAuthenticationPhoneNumber>(text, nullptr);
                    });
                    break;
                case td_api::authorizationStateWaitEmailAddress::ID:
                    answer("Login e-mail address", false, [](const std::string& text) {
                        return td_api::make_object<td_api::setAuthenticationEmailAddress>(text);
                    });
                    break;
                case td_api::authorizationStateWaitEmailCode::ID:
                    answer("Code received by e-mail", false, [](const std::string& text) {
                        return td_api::make_object<td_api::checkAuthenticationEmailCode>(
                            td_api::make_object<td_api::emailAddressAuthenticationCode>(text));
                    });
                    break;
                case td_api::authorizationStateWaitCode::ID:
                    answer("Code received in Telegram or by SMS", false, [](const std::string& text) {
                        return td_api::make_object<td_api::checkAuthenticationCode>(text);
                    });
                    break;
                case td_api::authorizationStateWaitPassword::ID:
                    answer("Two-step verification password", true, [](const std::string& text) {
                        return td_api::make_object<td_api::checkAuthenticationPassword>(text);
                    });
                    break;
                case td_api::authorizationStateWaitRegistration::ID:
                    throw Error("this number has no Telegram account: create it first in an official app");
                default:
                    throw Error("cannot log in to Telegram: try again from an official app");
            }
        }
    }

    const fs::path cache;
    td::ClientManager manager;
    std::int32_t client = 0;

    std::mutex mutex;  // guards everything below
    std::condition_variable changed;
    std::uint64_t last_request = 0;
    std::uint64_t arrivals = 0;  // reads requested so far
    bool premium = false;
    bool closing = false;
    bool closed = false;
    bool ready = false;   // connect() has finished
    std::string failure;  // why it failed
    bool online = false;
    Clock::time_point resume_at{};
    Clock::time_point reopened_at{};
    std::map<std::uint64_t, td_api::object_ptr<td_api::Object>> answers;  // nullptr until the answer is there
    std::map<std::int64_t, td_api::object_ptr<td_api::Object>> sent;  // upload results, by temporary identifier
    std::map<std::int32_t, Transfer> transfers;

    std::thread receiver;
};

TelegramClient::TelegramClient(const fs::path& session, const fs::path& cache)
    : folder_(session), session_(std::make_unique<Session>(cache)) {}

void TelegramClient::connect(const Ask& ask) {
    std::string failure;
    try {
        open(ask);
    } catch (const std::exception& error) {
        failure = error.what();
    }
    {
        const Session::Lock lock(session_->mutex);
        session_->ready = true;
        session_->failure = failure;
        session_->changed.notify_all();
    }
    if (!failure.empty()) throw Error(failure);
}

void TelegramClient::open(const Ask& ask) {
    const auto api_file = folder_ / "api";
    std::int32_t api_id = 0;
    std::string api_hash;
    std::ifstream(api_file) >> api_id >> api_hash;
    const bool known = !api_hash.empty();
    if (!known) {
        if (!ask) throw Error("no Telegram session: run \"tgdisk login\"");
        const auto text = ask("api_id, to be created on https://my.telegram.org", false);
        std::from_chars(text.data(), text.data() + text.size(), api_id);
        if (api_id <= 0) throw Error("api_id must be a number");
        api_hash = ask("api_hash", true);
    }
    fs::create_directories(folder_);
    make_private(folder_);  // the session gives access to the account
    fs::create_directories(session_->cache / "tdlib");
    make_private(session_->cache / "tdlib");  // contents of the user's files

    // Without a message database, TDLib does not resume an interrupted upload behind our back. Without a chat database, it does
    // not answer with a channel description saved long ago.
    session_->call<td_api::ok>([&] {
        return td_api::make_object<td_api::setTdlibParameters>(false, utf8(folder_), utf8(session_->cache / "tdlib"), "",
                                                               true, false, false, false, api_id, api_hash, "en", "tgdisk",
                                                               "", "0.1");
    });
    session_->login(ask);
    if (!known) write_file(api_file, std::format("{} {}\n", api_id, api_hash));
    session_->chats();
}

void TelegramClient::close() { session_->close(); }

bool TelegramClient::online() {
    const Session::Lock lock(session_->mutex);
    return session_->online;
}

TelegramClient::~TelegramClient() = default;

std::int64_t TelegramClient::find_or_create_channel(const std::string& title) {
    const auto channels = session_->owned_channels([&](const std::string& other) { return other == title; });
    if (!channels.empty()) return channels.front().id;
    return session_
        ->call<td_api::chat>([&] {
            return td_api::make_object<td_api::createNewSupergroupChat>(title, false, true, std::string(channel_notice), nullptr,
                                                                       0, false);
        })
        ->id_;
}

std::vector<DiskConfig> TelegramClient::disks() {
    const auto name = [](const std::string& title, std::string_view suffix) {
        const bool ours = title.size() > title_prefix.size() + suffix.size() && title.starts_with(title_prefix) &&
                          title.ends_with(suffix);
        return ours ? title.substr(title_prefix.size(), title.size() - title_prefix.size() - suffix.size()) : std::string();
    };
    std::map<std::string, DiskConfig> disks;
    for (const auto& channel : session_->owned_channels([&](const std::string& title) {
             return !name(title, data_suffix).empty() || !name(title, meta_suffix).empty();
         })) {
        const auto meta = name(channel.title, meta_suffix);
        if (!meta.empty()) {
            auto& id = disks[meta].meta_chat_id;
            if (id == 0) id = channel.id;
            continue;
        }
        auto& disk = disks[name(channel.title, data_suffix)];
        if (disk.data_chat_id != 0) continue;
        disk.data_chat_id = channel.id;
        const auto text = session_
                              ->call<td_api::supergroupFullInfo>([&] {
                                  return td_api::make_object<td_api::getSupergroupFullInfo>(channel.supergroup);
                              })
                              ->description_;
        const auto size = text.rfind(size_label);
        if (size == std::string::npos) continue;
        try {
            disk.size = parse_size(std::string_view(text).substr(size + size_label.size()));
        } catch (const Error&) {
            // Changed by hand: the caller says what to do about a zero size.
        }
    }
    std::vector<DiskConfig> complete;
    for (auto& [disk_name, disk] : disks) {
        disk.name = disk_name;
        if (disk.data_chat_id != 0 && disk.meta_chat_id != 0) complete.push_back(disk);
    }
    return complete;
}

void TelegramClient::describe_disk(const DiskConfig& disk) {
    const auto text = std::string(channel_notice) + std::string(size_label) + exact_size(disk.size);
    for (const auto& [id, suffix] : {std::pair(disk.data_chat_id, data_suffix), std::pair(disk.meta_chat_id, meta_suffix)}) {
        const auto title = std::string(title_prefix) + disk.name + std::string(suffix);
        session_->call<td_api::ok>([&] { return td_api::make_object<td_api::setChatTitle>(id, title); });
        session_->call<td_api::ok>([&] { return td_api::make_object<td_api::setChatDescription>(id, text); });
    }
}

int TelegramClient::delete_disk(const DiskConfig& disk) {
    const auto channels = session_->owned_channels([](const std::string&) { return true; });
    std::vector<std::int64_t> ids;
    for (const auto& [id, suffix] : {std::pair(disk.data_chat_id, data_suffix), std::pair(disk.meta_chat_id, meta_suffix)}) {
        const auto found = std::ranges::find(channels, id, &Session::Channel::id);
        if (found == channels.end()) continue;  // already deleted
        // The identifier comes from a file that can be changed by hand: never delete another channel.
        if (const auto title = std::string(title_prefix) + disk.name + std::string(suffix); found->title != title)
            throw Error(std::format("nothing was deleted: the channel \"{}\" should be named \"{}\"", found->title, title));
        // TDLib only learns here that the channel can be deleted, and refuses to do it otherwise.
        session_->call<td_api::supergroupFullInfo>(
            [&] { return td_api::make_object<td_api::getSupergroupFullInfo>(found->supergroup); });
        ids.push_back(id);
    }
    for (const auto id : ids) session_->call<td_api::ok>([&] { return td_api::make_object<td_api::deleteChat>(id); });
    return static_cast<int>(ids.size());
}

TelegramStore::TelegramStore(std::shared_ptr<TelegramClient> client, std::int64_t chat_id)
    : client_(std::move(client)), chat_id_(chat_id) {}

Task<MessageId> TelegramStore::put(BlockUid uid, const fs::path& block) {
    return defer([=, this] { return client_->session_->send(chat_id_, block, std::string(caption_prefix) + hex(uid)); });
}

Task<Bytes> TelegramStore::read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) {
    return defer([=, this] {
        return client_->session_->download(chat_id_, id, static_cast<std::int64_t>(offset), size, priority);
    });
}

Task<std::optional<MessageId>> TelegramStore::find(BlockUid uid, MessageId after) {
    return defer([=, this] {
        const auto expected = std::string(caption_prefix) + hex(uid);
        std::optional<MessageId> found;
        client_->session_->history(chat_id_, [&](const td_api::message& message) {
            if (message.id_ > after && caption(message) == expected) found = message.id_;
            return message.id_ > after && !found;
        });
        return found;
    });
}

Task<void> TelegramStore::remove(std::span<const MessageId> ids) {
    return defer([this, ids = std::vector(ids.begin(), ids.end())] {
        client_->session_->call<td_api::ok>([&] {
            return td_api::make_object<td_api::deleteMessages>(chat_id_, std::vector<std::int64_t>(ids), true);
        });
    });
}

Task<std::vector<StoredBlock>> TelegramStore::list() {
    return defer([this] {
        std::vector<StoredBlock> blocks;
        client_->session_->history(chat_id_, [&](const td_api::message& message) {
            const auto text = caption(message);
            if (text.starts_with(caption_prefix))
                if (const auto uid = parse_id(text.substr(caption_prefix.size()))) blocks.push_back({*uid, message.id_, message.date_});
            return true;
        });
        return blocks;
    });
}

void TelegramStore::close() { client_->session_->close(); }

TelegramMetaLog::TelegramMetaLog(std::shared_ptr<TelegramClient> client, std::int64_t chat_id)
    : client_(std::move(client)), chat_id_(chat_id) {}

Task<void> TelegramMetaLog::append(const std::string& name, const std::string& segment) {
    return defer([=, this] {
        auto& session = *client_->session_;
        const auto file = session.file_to_send(chat_id_, name, segment);
        session.send(chat_id_, file, std::string(caption_prefix) + name);
        fs::remove(file);
    });
}

std::vector<MessageId> TelegramMetaLog::messages(std::size_t limit) {
    std::vector<MessageId> ids;
    client_->session_->history(chat_id_, [&](const td_api::message& message) {
        const auto text = caption(message);
        if (text.starts_with(caption_prefix) && text.ends_with(segment_suffix)) ids.push_back(message.id_);
        return ids.size() < limit;
    });
    return ids;
}

std::string TelegramMetaLog::segment(MessageId id) {
    const auto bytes = client_->session_->download(chat_id_, id, 0, 0, Priority::journal);
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

Task<std::vector<std::string>> TelegramMetaLog::segments(std::size_t limit) {
    return defer([=, this] {
        auto ids = messages(limit);
        std::ranges::reverse(ids);
        std::vector<std::string> segments;
        for (const auto id : ids) segments.push_back(segment(id));
        return segments;
    });
}

std::pair<MessageId, std::size_t> TelegramMetaLog::last_checkpoint() {
    MessageId id = 0;
    std::size_t newer = 0;
    client_->session_->history(chat_id_, [&](const td_api::message& message) {
        const auto text = caption(message);
        if (!text.starts_with(caption_prefix)) return true;
        if (text.ends_with(checkpoint_suffix)) id = message.id_;
        else if (text.ends_with(segment_suffix)) ++newer;
        return id == 0;
    });
    return {id, newer};
}

Task<std::string> TelegramMetaLog::checkpoint() {
    return defer([this] {
        const auto id = last_checkpoint().first;
        return id == 0 ? std::string() : segment(id);
    });
}

Task<std::size_t> TelegramMetaLog::since_checkpoint() {
    return defer([this] { return last_checkpoint().second; });
}

Task<std::string> TelegramMetaLog::first() {
    return defer([this] {
        const auto ids = messages(std::numeric_limits<std::size_t>::max());
        return ids.empty() ? std::string() : segment(ids.back());
    });
}

Task<void> TelegramMetaLog::replace_first(const std::string& name, const std::string& segment) {
    return defer([=, this] {
        const auto ids = messages(std::numeric_limits<std::size_t>::max());
        if (ids.empty()) throw Error("the journal is empty");
        auto& session = *client_->session_;
        const auto file = session.file_to_send(chat_id_, name, segment);
        // The message is edited, and keeps its place. TDLib answers once the server has accepted the new document.
        session.call<td_api::message>([&] {
            return td_api::make_object<td_api::editMessageMedia>(chat_id_, ids.back(), nullptr,
                                                                 session.document(file, std::string(caption_prefix) + name));
        });
        fs::remove(file);
    });
}

}  // namespace tgdisk
