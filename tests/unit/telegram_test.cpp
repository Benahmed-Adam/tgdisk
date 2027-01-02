// The Telegram transport against a simulated TDLib, which reproduces the behaviours read in the sources of version 1.8.68.
// This file defines td::ClientManager in place of TDLib: nothing leaves the machine.
#include "transport/telegram_store.hpp"

#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <td/telegram/Client.h>
#include <td/telegram/td_api.h>

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#include "core/transfer.hpp"
#include "folder.hpp"
#include "meta/journal.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;
namespace td_api = td::td_api;
using namespace tgdisk;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::MessageMatches;
using td_api::make_object;
using Answer = td_api::object_ptr<td_api::Object>;

namespace {

constexpr std::int64_t server_id = 1 << 20;  // final identifiers are multiples of 2^20

struct Telegram {
    struct Message {
        std::int64_t id;
        std::string caption;  // empty: service message
        std::string content;
        bool refused = false;  // stays in the channel, for this client only
    };
    struct Channel {
        std::string title;
        bool archived = false;
        bool owned = true;
        std::vector<Message> messages = {};
        std::string description = {};
    };
    struct Upload {
        std::int64_t chat;
        std::int64_t id;
        std::string path;
        std::string caption;
    };
    struct Failure {
        std::int32_t method;  // 0: sendMessage is accepted, then the upload fails
        int code;
        std::string message;
    };

    Telegram() { current = this; }
    ~Telegram() { current = nullptr; }

    static inline Telegram* current = nullptr;
    static inline void (*log)(int, const char*) = nullptr;  // where TDLib writes its log
    std::map<std::int64_t, Channel> channels;
    std::int64_t undeletable = 0;  // channel whose deletion is refused
    std::set<std::int64_t> detailed;  // TDLib refuses to delete a channel before its full information was requested
    std::deque<Failure> failures;  // to be produced, in order
    std::string step = "ready";    // login step
    struct Download {
        std::uint64_t request;
        std::size_t begin;
        std::size_t end;
        std::int32_t priority;
    };
    std::map<std::int32_t, std::vector<Download>> downloaded;  // cached ranges, by file
    bool slow = false;                                         // reads wait for finish_downloads()
    std::size_t together = 1;                                  // no file is read before this many uploads are requested
    std::map<std::int32_t, Download> downloading;              // one range at a time per file
    bool interrupted = false;  // a read replaced another one: the real TDLib ends up dropping its connection
    std::vector<std::int32_t> priorities;                      // of the requested reads, in order
    std::atomic<int> reopened = 0;                             // times the connections were reopened

    void send(std::uint64_t request, td_api::Function& function) {
        const std::lock_guard lock(mutex);
        if (auto answer = handle(request, function)) respond(request, std::move(answer));
        changed.notify_all();
    }

    td::ClientManager::Response receive(double timeout) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::duration<double>(timeout),
                         [&] { return !responses.empty() || uploads.size() >= together; });
        if (responses.empty() && uploads.size() >= together)
            while (!uploads.empty()) finish_upload();
        if (responses.empty()) return {0, 0, nullptr};
        auto response = std::move(responses.front());
        responses.pop_front();
        return response;
    }

    void wait_upload() {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(10), [&] { return !uploads.empty(); }));
    }

    // Waits until `count` reads have been requested in total.
    void wait_downloads(std::size_t count) {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(10), [&] { return priorities.size() >= count; }));
    }

    // Tells the client that a little more of each file has arrived.
    void advance_downloads() {
        const std::lock_guard lock(mutex);
        for (const auto& [id, download] : downloading) {
            auto file = make_object<td_api::file>();
            file->id_ = id;
            responses.push_back({1, 0, make_object<td_api::updateFile>(std::move(file))});
        }
        changed.notify_all();
    }

    void finish_downloads() {
        const std::lock_guard lock(mutex);
        complete_downloads();
        changed.notify_all();
    }

private:
    void complete_downloads() {
        for (const auto& [file, download] : downloading) {
            downloaded[file].push_back(download);
            respond(download.request, make_object<td_api::file>());
        }
        downloading.clear();
    }

    void respond(std::uint64_t request, Answer answer) { responses.push_back({1, request, std::move(answer)}); }

    Answer handle(std::uint64_t request_id, td_api::Function& function) {
        if (!failures.empty() && failures.front().method == function.get_id()) return next_failure();
        switch (function.get_id()) {
            case td_api::setTdlibParameters::ID: {
                const auto& request = static_cast<td_api::setTdlibParameters&>(function);
                return check(request.api_id_ > 0 && !request.api_hash_.empty(), "Valid api_id must be provided");
            }
            case td_api::getAuthorizationState::ID:
                responses.push_back({1, 0, make_object<td_api::updateConnectionState>(make_object<td_api::connectionStateReady>())});
                if (step == "phone") return make_object<td_api::authorizationStateWaitPhoneNumber>();
                if (step == "code") return make_object<td_api::authorizationStateWaitCode>();
                if (step == "password") return make_object<td_api::authorizationStateWaitPassword>();
                return make_object<td_api::authorizationStateReady>();
            case td_api::setAuthenticationPhoneNumber::ID:
                step = "code";
                return check(true);
            case td_api::checkAuthenticationCode::ID:
                if (static_cast<td_api::checkAuthenticationCode&>(function).code_ != "12345") return error("PHONE_CODE_INVALID");
                step = "password";
                return check(true);
            case td_api::checkAuthenticationPassword::ID:
                if (static_cast<td_api::checkAuthenticationPassword&>(function).password_ != "secret")
                    return error("PASSWORD_HASH_INVALID");
                step = "ready";
                return check(true);
            case td_api::getChats::ID: {
                const auto list = static_cast<td_api::getChats&>(function).chat_list_->get_id();
                auto chats = make_object<td_api::chats>();
                for (const auto& [id, channel] : channels)
                    if (channel.archived == (list == td_api::chatListArchive::ID)) chats->chat_ids_.push_back(id);
                loaded.insert(chats->chat_ids_.begin(), chats->chat_ids_.end());
                return chats;
            }
            case td_api::getChat::ID:
                return chat(static_cast<td_api::getChat&>(function).chat_id_);
            case td_api::getSupergroup::ID: {
                auto group = make_object<td_api::supergroup>();
                group->is_channel_ = true;
                if (channels.at(static_cast<td_api::getSupergroup&>(function).supergroup_id_).owned)
                    group->status_ = make_object<td_api::chatMemberStatusCreator>();
                else
                    group->status_ = make_object<td_api::chatMemberStatusMember>();
                return group;
            }
            case td_api::getSupergroupFullInfo::ID: {
                auto info = make_object<td_api::supergroupFullInfo>();
                const auto id = static_cast<td_api::getSupergroupFullInfo&>(function).supergroup_id_;
                info->description_ = channels.at(id).description;
                detailed.insert(id);
                return info;
            }
            case td_api::setChatTitle::ID: {
                const auto& request = static_cast<td_api::setChatTitle&>(function);
                channels.at(request.chat_id_).title = request.title_;
                return check(true);
            }
            case td_api::setChatDescription::ID: {
                const auto& request = static_cast<td_api::setChatDescription&>(function);
                channels.at(request.chat_id_).description = request.description_;
                return check(true);
            }
            case td_api::deleteChat::ID: {
                const auto id = static_cast<td_api::deleteChat&>(function).chat_id_;
                if (id == undeletable || !detailed.contains(id)) return error("The chat can't be deleted");
                channels.erase(id);
                return check(true);
            }
            case td_api::createNewSupergroupChat::ID: {
                const auto id = -1000 - static_cast<std::int64_t>(channels.size());
                channels[id].title = static_cast<td_api::createNewSupergroupChat&>(function).title_;
                channels[id].description = static_cast<td_api::createNewSupergroupChat&>(function).description_;
                channels[id].messages.push_back({++last_id * server_id, "", ""});
                loaded.insert(id);
                return chat(id);
            }
            case td_api::sendMessage::ID: {
                const auto& request = static_cast<td_api::sendMessage&>(function);
                if (!loaded.contains(request.chat_id_)) return error("Chat not found");
                const auto& content = static_cast<const td_api::inputMessageDocument&>(*request.input_message_content_);
                const auto& file = static_cast<const td_api::inputFileLocal&>(*content.document_->document_);
                return upload({request.chat_id_, 0, file.path_, content.caption_->text_});
            }
            case td_api::editMessageMedia::ID: {
                const auto& request = static_cast<td_api::editMessageMedia&>(function);
                const auto& content = static_cast<const td_api::inputMessageDocument&>(*request.input_message_content_);
                for (auto& message : channels.at(request.chat_id_).messages) {
                    if (message.id != request.message_id_) continue;
                    message.caption = content.caption_->text_;
                    message.content = read_file(static_cast<const td_api::inputFileLocal&>(*content.document_->document_).path_);
                    return describe(message);
                }
                return error("Message not found");
            }
            case td_api::resendMessages::ID: {
                auto messages = make_object<td_api::messages>();
                for (const auto id : static_cast<td_api::resendMessages&>(function).message_ids_) {
                    const auto message = failed.extract(id);
                    if (message.empty()) return error("Message not found");
                    std::erase_if(channels.at(message.mapped().chat).messages, [&](const Message& other) { return other.id == id; });
                    messages->messages_.push_back(upload(message.mapped()));
                }
                return messages;
            }
            case td_api::getMessage::ID: {
                const auto& request = static_cast<td_api::getMessage&>(function);
                if (!loaded.contains(request.chat_id_)) return error("Chat not found");
                for (const auto& message : channels.at(request.chat_id_).messages)
                    if (message.id == request.message_id_) return describe(message);
                return error("Not Found");
            }
            case td_api::getChatHistory::ID: {
                // TDLib may return fewer messages than requested, and includes the one it starts from.
                const auto& request = static_cast<td_api::getChatHistory&>(function);
                auto page = make_object<td_api::messages>();
                const auto& messages = channels.at(request.chat_id_).messages;
                for (auto message = messages.rbegin(); message != messages.rend() && page->messages_.size() < 30; ++message)
                    if (request.from_message_id_ == 0 || message->id <= request.from_message_id_)
                        page->messages_.push_back(describe(*message));
                return page;
            }
            case td_api::deleteMessages::ID: {
                const auto& request = static_cast<td_api::deleteMessages&>(function);
                std::erase_if(channels.at(request.chat_id_).messages, [&](const Message& message) {
                    return std::ranges::find(request.message_ids_, message.id) != request.message_ids_.end();
                });
                return check(true);
            }
            case td_api::downloadFile::ID: {
                const auto& request = static_cast<td_api::downloadFile&>(function);
                const auto size = content(request.file_id_).size();
                const auto offset = static_cast<std::size_t>(request.offset_);
                const auto limit = request.limit_ == 0 ? size : static_cast<std::size_t>(request.limit_);
                const Download download{request_id, offset, std::min(size, offset + limit), request.priority_};
                priorities.push_back(request.priority_);
                if (const auto previous = downloading.extract(request.file_id_)) {
                    interrupted = true;
                    respond(previous.mapped().request,
                            make_object<td_api::error>(200, "Canceled by another downloadFile request"));
                }
                if (slow) {
                    downloading[request.file_id_] = download;
                    return nullptr;
                }
                downloaded[request.file_id_].push_back(download);
                return make_object<td_api::file>();
            }
            case td_api::readFilePart::ID: {
                const auto& request = static_cast<td_api::readFilePart&>(function);
                const auto offset = static_cast<std::size_t>(request.offset_);
                for (const auto& [_, begin, end, priority] : downloaded[request.file_id_]) {
                    const auto count = request.count_ == 0 ? end - offset : static_cast<std::size_t>(request.count_);
                    if (offset >= begin && offset + count <= end)
                        return make_object<td_api::data>(content(request.file_id_).substr(offset, count));
                }
                return error("There is not enough downloaded bytes in the file to read");
            }
            case td_api::deleteFile::ID:
                if (downloading.contains(static_cast<td_api::deleteFile&>(function).file_id_))
                    return error("file deleted during a read");
                downloaded.erase(static_cast<td_api::deleteFile&>(function).file_id_);
                return check(true);
            case td_api::setNetworkType::ID:
                ++reopened;
                complete_downloads();
                return check(true);
            case td_api::close::ID:
                for (const auto& [file, download] : downloading)
                    respond(download.request, make_object<td_api::error>(500, "Request aborted"));
                responses.push_back({1, 0, make_object<td_api::updateAuthorizationState>(make_object<td_api::authorizationStateClosed>())});
                return check(true);
            default:
                return error("method missing from the simulator");
        }
    }

    std::mutex mutex;
    std::condition_variable changed;
    std::deque<td::ClientManager::Response> responses;

    static Answer error(const std::string& message) { return make_object<td_api::error>(400, message); }
    static Answer check(bool valid, const std::string& message = {}) {
        if (valid) return make_object<td_api::ok>();
        return error(message);
    }

    td_api::object_ptr<td_api::error> next_failure() {
        const auto failure = failures.front();
        failures.pop_front();
        return make_object<td_api::error>(failure.code, failure.message);
    }

    // A channel stays unknown until a chat list has made it known.
    Answer chat(std::int64_t id) {
        if (!loaded.contains(id)) return error("Chat not found");
        auto chat = make_object<td_api::chat>();
        chat->id_ = id;
        chat->title_ = channels.at(id).title;
        chat->type_ = make_object<td_api::chatTypeSupergroup>(id, true);
        return chat;
    }

    static td_api::object_ptr<td_api::message> describe(const Message& message) {
        auto result = make_object<td_api::message>();
        result->id_ = message.id;
        if (message.refused) result->sending_state_ = make_object<td_api::messageSendingStateFailed>();
        if (message.caption.empty()) {
            result->content_ = make_object<td_api::messageSupergroupChatCreate>();
            return result;
        }
        auto document = make_object<td_api::document>();
        document->document_ = make_object<td_api::file>();
        document->document_->id_ = static_cast<std::int32_t>(message.id / server_id);
        auto caption = make_object<td_api::formattedText>();
        caption->text_ = message.caption;
        result->content_ = make_object<td_api::messageDocument>(std::move(document), std::move(caption));
        return result;
    }

    const std::string& content(std::int32_t file) {
        for (const auto& [id, channel] : channels)
            for (const auto& message : channel.messages)
                if (message.id / server_id == file) return message.content;
        throw std::logic_error("file unknown to the simulator");
    }

    td_api::object_ptr<td_api::message> upload(Upload upload) {
        upload.id = ++last_id;
        uploads.push_back(upload);
        auto message = make_object<td_api::message>();
        message->id_ = upload.id;
        return message;
    }

    // The file is read during the upload, hence after the answer to sendMessage.
    void finish_upload() {
        auto upload = uploads.front();
        uploads.pop_front();
        const auto old_id = upload.id;
        if (!failures.empty() && failures.front().method == 0) {
            upload.id = ++last_id * server_id + 1;  // the failed message changes its identifier, for a local one
            failed[upload.id] = upload;
            channels.at(upload.chat).messages.push_back({upload.id, upload.caption, read_file(upload.path), true});
            auto message = make_object<td_api::message>();
            message->id_ = upload.id;
            responses.push_back({1, 0, make_object<td_api::updateMessageSendFailed>(std::move(message), old_id, next_failure())});
        } else {
            const Message message{++last_id * server_id, upload.caption, read_file(upload.path)};
            channels.at(upload.chat).messages.push_back(message);
            responses.push_back({1, 0, make_object<td_api::updateMessageSendSucceeded>(describe(message), old_id)});
        }
    }

    std::int64_t last_id = 0;
    std::set<std::int64_t> loaded;
    std::deque<Upload> uploads;
    std::map<std::int64_t, Upload> failed;
};

// Client of an account whose session is already saved.
std::shared_ptr<TelegramClient> connect(const Folder& folder) {
    fs::create_directories(folder.path / "session");
    write_file(folder.path / "session" / "api", "42 hash");
    const auto client = std::make_shared<TelegramClient>(folder.path / "session", folder.path / "cache");
    client->connect();
    return client;
}

constexpr auto* flood_wait = "Too Many Requests: retry after 1";

}  // namespace

namespace td {

class ClientManager::Impl {};
ClientManager::ClientManager() = default;
ClientManager::~ClientManager() = default;
ClientManager::ClientId ClientManager::create_client_id() { return 1; }
void ClientManager::send(ClientId, RequestId id, td_api::object_ptr<td_api::Function>&& request) {
    Telegram::current->send(id, *request);
}
void ClientManager::set_log_message_callback(int, LogMessageCallbackPtr callback) { Telegram::log = callback; }
ClientManager::Response ClientManager::receive(double timeout) { return Telegram::current->receive(timeout); }
td_api::object_ptr<td_api::Object> ClientManager::execute(td_api::object_ptr<td_api::Function>&&) {
    return make_object<td_api::ok>();
}

}  // namespace td

TEST_CASE("Telegram: put, rebuild and get succeed despite the imposed waits") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"tgdisk DATA"}}, {-2, {"tgdisk META"}}};
    const auto client = connect(folder);
    TelegramStore data(client, -1);
    TelegramMetaLog meta(client, -2);
    server.failures = {{td_api::sendMessage::ID, 429, flood_wait}, {0, 429, flood_wait}};

    std::string content(5 * 512 * 1024 + 7, 'x');
    for (std::size_t i = 0; i < content.size(); i += 1000) content[i] = static_cast<char>(i / 1000);
    write_file(folder.path / "source", content);
    const auto index_file = folder.path / "index.db";
    {
        Index index(index_file);
        put_file(index, data, meta, folder.path / "source", TgPath::parse("/Café/a.bin"), {folder.path / "staging", 2, random_id()});
    }
    CHECK(server.failures.empty());
    CHECK(server.channels[-1].messages.size() == 2);

    rebuild(index_file, meta, data);
    Index index(index_file);
    get_file(index, data, TgPath::parse("/Café/a.bin"), folder.path / "copy");
    CHECK((read_file(folder.path / "copy") == content));
    CHECK(server.downloaded.empty());
}

TEST_CASE("Telegram: a final error is reported") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"tgdisk DATA"}}};
    const auto client = connect(folder);
    TelegramStore data(client, -1);
    write_file(folder.path / "block", "content");
    const auto put = [&] { data.put(random_id(), folder.path / "block").get(); };

    server.failures = {{0, 400, "CHAT_WRITE_FORBIDDEN"}};
    CHECK_THROWS_MATCHES(put(), Error, MessageMatches(ContainsSubstring("CHAT_WRITE_FORBIDDEN")));
    server.failures = {{td_api::sendMessage::ID, 401, "Unauthorized"}};
    CHECK_THROWS_MATCHES(put(), Error, MessageMatches(ContainsSubstring("tgdisk login")));
    CHECK(data.list().get().empty());
    CHECK_THROWS_AS(data.read(server_id, 0, 1, Priority::interactive).get(), Error);
}

TEST_CASE("Telegram: what was refused once is not taken for sent, and can be sent again") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"tgdisk DATA"}}, {-2, {"tgdisk META"}}};
    const auto client = connect(folder);
    write_file(folder.path / "block", "content");

    TelegramStore data(client, -1);
    const auto uid = random_id();
    server.failures = {{0, 400, "MEDIA_INVALID"}};
    CHECK_THROWS_AS(data.put(uid, folder.path / "block").get(), Error);
    CHECK_FALSE(data.find(uid, 0).get());
    const auto id = data.put(uid, folder.path / "block").get();
    CHECK(data.find(uid, 0).get() == id);

    TelegramMetaLog meta(client, -2);
    const auto append = [&](int i) { meta.append(std::format("{:012}-{:012}.jsonl", i, i), std::to_string(i)).get(); };
    append(1);
    server.failures = {{0, 400, "MEDIA_INVALID"}};
    CHECK_THROWS_AS(append(2), Error);
    CHECK(meta.segments(1).get() == std::vector<std::string>{"1"});
    append(2);
    CHECK(meta.segments(1000).get() == std::vector<std::string>{"1", "2"});
}

TEST_CASE("Telegram: list, find and remove go through the whole channel") {
    const Folder folder;
    Telegram server;
    auto& messages = server.channels[-1].messages;
    std::vector<BlockUid> uids;
    messages.push_back({99 * server_id, "", ""});
    for (int i = 0; i < 70; ++i) {
        uids.push_back(random_id());
        messages.push_back({(100 + i) * server_id, "tgfs1 " + hex(uids.back()), "x"});
    }
    messages.push_back({200 * server_id, "holiday photo", "x"});

    const auto client = connect(folder);
    TelegramStore data(client, -1);
    CHECK(data.list().get().size() == 70);
    const auto id = 103 * server_id;
    CHECK(data.find(uids[3], 0).get() == id);
    CHECK_FALSE(data.find(uids[3], id).get());
    data.remove(std::vector{id}).get();
    CHECK(data.list().get().size() == 69);
}

TEST_CASE("Telegram: the META segments come back in order") {
    const Folder folder;
    Telegram server;
    server.channels = {{-2, {"tgdisk META"}}};
    TelegramMetaLog meta(connect(folder), -2);
    for (int i = 1; i <= 40; ++i) meta.append(std::format("{:012}-{:012}.jsonl", i, i), std::to_string(i)).get();
    const auto segments = meta.segments(1000).get();
    REQUIRE(segments.size() == 40);
    CHECK(segments.front() == "1");
    CHECK(segments.back() == "40");
    CHECK(meta.first().get() == "1");
    CHECK(meta.segments(2).get() == std::vector<std::string>{"39", "40"});

    CHECK(meta.checkpoint().get().empty());
    CHECK(meta.since_checkpoint().get() == 40);
    meta.append("000000000040.checkpoint", "1 to 40").get();
    CHECK(meta.since_checkpoint().get() == 0);
    meta.append("000000000041-000000000041.jsonl", "41").get();
    CHECK(meta.since_checkpoint().get() == 1);
    CHECK(meta.checkpoint().get() == "1 to 40");
    CHECK(meta.segments(1000).get().size() == 41);  // without the checkpoint
    CHECK(meta.segments(2).get() == std::vector<std::string>{"40", "41"});
    CHECK(meta.first().get() == "1");

    // The first one is replaced where it is, even after an imposed wait.
    server.failures = {{td_api::editMessageMedia::ID, 429, flood_wait}};
    meta.replace_first("000000000000-key.jsonl", "new").get();
    CHECK(meta.first().get() == "new");
    CHECK(meta.segments(1000).get().size() == 41);
    CHECK(meta.segments(40).get().front() == "2");
    server.failures = {{td_api::editMessageMedia::ID, 400, "Message can't be edited"}};
    CHECK_THROWS_WITH(meta.replace_first("000000000000-key.jsonl", "refused").get(), ContainsSubstring("can't be edited"));
    CHECK(meta.first().get() == "new");
}

TEST_CASE("Telegram: two disks that publish at once under the same name keep their own journal") {
    const Folder folder;
    Telegram server;
    server.channels = {{-2, {"tgdisk META"}}, {-4, {"other META"}}};
    server.together = 2;
    const auto client = connect(folder);
    TelegramMetaLog meta(client, -2), other(client, -4);
    const std::string name = "000000000001-000000000001.jsonl";
    auto publication = std::async(std::launch::async, [&] { meta.append(name, "of this disk").get(); });
    server.wait_upload();  // its file is written, and not read yet
    other.append(name, "of the other").get();
    publication.get();
    CHECK(meta.first().get() == "of this disk");
    CHECK(other.first().get() == "of the other");
}

namespace {

// A channel whose message 1 holds three recognizable areas of 1000 bytes.
void fill(Telegram& server) {
    const auto content = std::string(1000, 'a') + std::string(1000, 'b') + std::string(1000, 'c');
    server.channels[-1] = {"tgdisk DATA", false, true, {{server_id, "tgfs1 x", content}}};
}

std::string text(const Bytes& bytes) { return {reinterpret_cast<const char*>(bytes.data()), bytes.size()}; }

}  // namespace

TEST_CASE("Telegram: an urgent read goes ahead of those waiting, without interrupting the running one") {
    const Folder folder;
    Telegram server;
    fill(server);
    TelegramStore data(connect(folder), -1);
    server.slow = true;
    const auto read = [&](std::uint64_t offset, Priority priority) {
        return std::async(std::launch::async,
                          [&data, offset, priority] { return text(data.read(server_id, offset, 1000, priority).get()); });
    };
    auto running = read(0, Priority::prefetch);
    server.wait_downloads(1);
    auto behind = read(2000, Priority::prefetch);
    auto jump = read(1000, Priority::interactive);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // time for both to be waiting for their turn
    for (std::size_t count = 2; count <= 3; ++count) {
        server.finish_downloads();
        server.wait_downloads(count);
    }
    server.finish_downloads();
    CHECK(running.get() == std::string(1000, 'a'));
    CHECK(jump.get() == std::string(1000, 'b'));
    CHECK(behind.get() == std::string(1000, 'c'));
    CHECK(server.priorities == std::vector{8, 32, 8});
    CHECK_FALSE(server.interrupted);
    CHECK(server.downloaded.empty());
}

TEST_CASE("Telegram: closing the session frees an unanswered read") {
    const Folder folder;
    Telegram server;
    fill(server);
    TelegramStore data(connect(folder), -1);
    server.slow = true;
    auto blocked = std::async(std::launch::async, [&] { return data.read(server_id, 0, 10, Priority::interactive).get(); });
    server.wait_downloads(1);
    data.close();
    CHECK_THROWS_AS(blocked.get(), Error);
    CHECK_THROWS_AS(data.read(server_id, 0, 10, Priority::interactive).get(), Error);
}

TEST_CASE("Telegram: a read that stops advancing reopens the connections", "[stall]") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"tgdisk DATA", false, true, {{server_id, "tgfs1 x", "content"}}}}};
    const auto client = connect(folder);
    TelegramStore data(client, -1);
    server.slow = true;
    std::string received;
    std::jthread reader([&] {
        const auto bytes = data.read(server_id, 0, 7, Priority::interactive).get();
        received.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    });
    server.wait_downloads(1);
    std::this_thread::sleep_for(std::chrono::seconds(6));
    server.advance_downloads();
    std::this_thread::sleep_for(std::chrono::seconds(6));
    CHECK(server.reopened == 0);  // slow, but still advancing
    reader.join();
    CHECK(server.reopened == 1);
    CHECK(received == "content");
}

TEST_CASE("Telegram: a read requested before the connection waits for it, or reports its failure") {
    const Folder folder;
    Telegram server;
    fill(server);
    const auto client = std::make_shared<TelegramClient>(folder.path / "session", folder.path / "cache");
    fs::create_directories(folder.path / "session");
    TelegramStore data(client, -1);
    auto early = std::async(std::launch::async, [&] { return data.read(server_id, 0, 1000, Priority::interactive).get(); });
    SECTION("successful connection") {
        CHECK(early.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
        write_file(folder.path / "session" / "api", "42 hash");
        client->connect();
        CHECK(text(early.get()) == std::string(1000, 'a'));
        CHECK(client->online());
    }
    SECTION("no session") {
        CHECK_THROWS_AS(client->connect(), Error);
        CHECK_THROWS_MATCHES(early.get(), Error, MessageMatches(ContainsSubstring("tgdisk login")));
    }
    SECTION("stop before the connection") {
        client->close();
        CHECK_THROWS_AS(early.get(), Error);
        CHECK_THROWS_AS(client->connect(), Error);
    }
}

TEST_CASE("Telegram: the log keeps the reason of a wait, without identifiers") {
    const Folder folder;
    Telegram server;
    const auto client = connect(folder);
    std::ostringstream out;
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("test", std::make_shared<spdlog::sinks::ostream_sink_mt>(out)));
    Telegram::log(2, "[ 2][t 4][1.2][NetQueryDelayer.cpp:111][#1]\tDelay: [Query:[id:777][tl:0xbe5335be]] [timeout:5]"
                     "[total_timeout:5] because of [Error : 420 : FLOOD_WAIT_5] from 888\n");
    Telegram::log(2, "[ 2][Session.cpp:669]\tSession connection with 3 pending requests was closed: [Error : 0 : No answer from "
                     "auth key 777 for [Query:[id:888]] for 61s after ping] name\n");
    Telegram::log(2, "[ 2][Session.cpp:669]\tSession connection with 0 pending requests was closed: [Error : 0 : Ping timeout of "
                     "12 seconds expired; last pong was received 777] name\n");
    Telegram::log(1, "[ 1]\tsomething else 777\n");
    spdlog::set_default_logger(previous);
    CHECK_THAT(out.str(), ContainsSubstring("5 s: [Error : 420 : FLOOD_WAIT_5]"));
    CHECK_THAT(out.str(), ContainsSubstring("No answer"));
    CHECK_THAT(out.str(), ContainsSubstring("Ping timeout of 12 seconds expired"));
    CHECK_THAT(out.str(), !ContainsSubstring("777") && !ContainsSubstring("888"));
}

TEST_CASE("Telegram: reads from several threads return the right bytes") {
    const Folder folder;
    Telegram server;
    fill(server);
    TelegramStore data(connect(folder), -1);
    std::atomic<int> wrong = 0;
    std::vector<std::thread> threads;
    for (int thread = 0; thread < 8; ++thread)
        threads.emplace_back([&, thread] {
            for (int i = 0; i < 300; ++i) {
                const auto zone = (i + thread) % 3;
                const auto priority = (i * 7 + thread) % 2 ? Priority::interactive : Priority::prefetch;
                try {
                    const auto bytes = data.read(server_id, zone * 1000, 1000, priority).get();
                    wrong += text(bytes) != std::string(1000, static_cast<char>('a' + zone));
                } catch (const Error&) {
                    ++wrong;
                }
            }
        });
    for (auto& thread : threads) thread.join();
    CHECK(wrong == 0);
    CHECK_FALSE(server.interrupted);
    CHECK(server.downloaded.empty());
}

TEST_CASE("Telegram: init finds the channels of the account, even archived") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"tgdisk DATA", false, false}}, {-2, {"tgdisk DATA", true}}};
    const auto client = connect(folder);
    CHECK(client->find_or_create_channel("tgdisk DATA") == -2);
    const auto meta = client->find_or_create_channel("tgdisk META");
    CHECK(server.channels.size() == 3);
    CHECK(client->find_or_create_channel("tgdisk META") == meta);
}

TEST_CASE("Telegram: the disks of the account are found with their size") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"TgFS DATA"}}, {-2, {"TgFS META", true}}, {-3, {"tgdisk DATA"}}, {-4, {"tgdisk  META"}},
                       {-5, {"tgdisk Alone DATA"}}, {-6, {"tgdisk Theirs DATA", false, false}},
                       {-7, {"tgdisk Theirs META", false, false}}, {-8, {"Holidays"}}};
    const auto client = connect(folder);
    CHECK(client->disks().empty());

    // Renames the channels of the first version.
    client->describe_disk({"My DATA é", "T:", 1536ull << 20, -1, -2});
    CHECK(server.channels[-1].title == "tgdisk My DATA é DATA");
    CHECK(server.channels[-2].title == "tgdisk My DATA é META");
    CHECK(server.channels[-2].description.ends_with("\nSize: 1536MiB"));
    auto disks = client->disks();
    REQUIRE(disks.size() == 1);
    CHECK(disks[0].name == "My DATA é");
    CHECK(disks[0].size == 1536ull << 20);
    CHECK(disks[0].data_chat_id == -1);
    CHECK(disks[0].meta_chat_id == -2);

    for (const auto* text : {"", "holiday pictures", "Managed by tgdisk.\nSize: big"}) {
        server.channels[-1].description = text;
        disks = client->disks();
        REQUIRE(disks.size() == 1);
        CHECK(disks[0].size == 0);
    }
}

TEST_CASE("Telegram: a disk is deleted with its two channels and nothing else") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"tgdisk A DATA"}}, {-2, {"tgdisk A META", true}}, {-3, {"tgdisk B DATA"}}, {-4, {"tgdisk B META"}},
                       {-5, {"Holidays"}}, {-6, {"tgdisk A DATA", false, false}}};
    const auto client = connect(folder);
    // Identifiers changed by hand, or a disk of another account: nothing is touched.
    CHECK_THROWS_MATCHES(client->delete_disk({"A", "T:", 1, -1, -5}), Error, MessageMatches(ContainsSubstring("Holidays")));
    CHECK_THROWS_AS(client->delete_disk({"A", "T:", 1, -1, -4}), Error);
    CHECK(client->delete_disk({"A", "T:", 1, -6, 0}) == 0);
    CHECK(server.channels.size() == 6);

    // Interrupted between the two channels, then run again.
    server.undeletable = -2;
    CHECK_THROWS_AS(client->delete_disk({"A", "T:", 1, -1, -2}), Error);
    CHECK_FALSE(server.channels.contains(-1));
    server.undeletable = 0;
    CHECK(client->delete_disk({"A", "T:", 1, -1, -2}) == 1);
    CHECK(client->delete_disk({"A", "T:", 1, -1, -2}) == 0);
    CHECK(server.channels.size() == 4);
    CHECK(client->disks().size() == 1);
}

TEST_CASE("Telegram: login asks a refused question again and only keeps the api_id at the end") {
    const Folder folder;
    Telegram server;
    const auto session = folder.path / "session", cache = folder.path / "cache";
    std::deque<std::string> answers;
    std::vector<std::string> secrets;
    const auto ask = [&](std::string_view, bool secret) {
        if (answers.empty()) throw Error("input interrupted");
        const auto answer = answers.front();
        answers.pop_front();
        if (secret) secrets.push_back(answer);
        return answer;
    };
    CHECK_THROWS_MATCHES(TelegramClient(session, cache).connect(), Error, MessageMatches(ContainsSubstring("tgdisk login")));

    server.step = "phone";
    answers = {"42", "hash", "+33639980000"};
    CHECK_THROWS_MATCHES(TelegramClient(session, cache).connect(ask), Error, MessageMatches(ContainsSubstring("interrupted")));
    CHECK_FALSE(fs::exists(session / "api"));

    server.step = "phone";
    secrets.clear();
    answers = {"42", "hash", "+33639980000", "00000", "12345", "wrong", "secret"};
    CHECK_NOTHROW(TelegramClient(session, cache).connect(ask));
    CHECK(answers.empty());
    CHECK(secrets == std::vector<std::string>{"hash", "wrong", "secret"});
    CHECK_NOTHROW(TelegramClient(session, cache).connect());
}
