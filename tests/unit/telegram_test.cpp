// Le transport Telegram face à un TDLib simulé, qui reproduit les comportements lus dans les sources de la version 1.8.68.
// Ce fichier définit td::ClientManager à la place de TDLib : rien ne sort de la machine.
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
using namespace tgfs;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::MessageMatches;
using td_api::make_object;
using Answer = td_api::object_ptr<td_api::Object>;

namespace {

constexpr std::int64_t server_id = 1 << 20;  // les identifiants définitifs sont des multiples de 2^20

struct Telegram {
    struct Message {
        std::int64_t id;
        std::string caption;  // vide : message de service
        std::string content;
    };
    struct Channel {
        std::string title;
        bool archived = false;
        bool owned = true;
        std::vector<Message> messages = {};
    };
    struct Upload {
        std::int64_t chat;
        std::int64_t id;
        std::string path;
        std::string caption;
    };
    struct Failure {
        std::int32_t method;  // 0 : sendMessage est accepté, puis l'envoi échoue
        int code;
        std::string message;
    };

    Telegram() { current = this; }
    ~Telegram() { current = nullptr; }

    static inline Telegram* current = nullptr;
    static inline void (*log)(int, const char*) = nullptr;  // où TDLib écrit son journal
    std::map<std::int64_t, Channel> channels;
    std::deque<Failure> failures;  // à produire, dans l'ordre
    std::string step = "ready";    // étape de la connexion
    struct Download {
        std::uint64_t request;
        std::size_t begin;
        std::size_t end;
        std::int32_t priority;
    };
    std::map<std::int32_t, std::vector<Download>> downloaded;  // plages en cache, par fichier
    bool slow = false;                                         // les lectures attendent finish_downloads()
    std::map<std::int32_t, Download> downloading;              // une seule plage à la fois par fichier
    bool interrupted = false;  // une lecture en a remplacé une autre : le vrai TDLib finit par couper sa connexion
    std::vector<std::int32_t> priorities;                      // des lectures demandées, dans l'ordre

    void send(std::uint64_t request, td_api::Function& function) {
        const std::lock_guard lock(mutex);
        if (auto answer = handle(request, function)) respond(request, std::move(answer));
        changed.notify_all();
    }

    td::ClientManager::Response receive(double timeout) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::duration<double>(timeout), [&] { return !responses.empty() || !uploads.empty(); });
        if (responses.empty() && !uploads.empty()) finish_upload();
        if (responses.empty()) return {0, 0, nullptr};
        auto response = std::move(responses.front());
        responses.pop_front();
        return response;
    }

    // Attend que `count` lectures aient été demandées en tout.
    void wait_downloads(std::size_t count) {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(10), [&] { return priorities.size() >= count; }));
    }

    void finish_downloads() {
        const std::lock_guard lock(mutex);
        for (const auto& [file, download] : downloading) {
            downloaded[file].push_back(download);
            respond(download.request, make_object<td_api::file>());
        }
        downloading.clear();
        changed.notify_all();
    }

private:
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
            case td_api::createNewSupergroupChat::ID: {
                const auto id = -1000 - static_cast<std::int64_t>(channels.size());
                channels[id].title = static_cast<td_api::createNewSupergroupChat&>(function).title_;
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
            case td_api::resendMessages::ID: {
                auto messages = make_object<td_api::messages>();
                for (const auto id : static_cast<td_api::resendMessages&>(function).message_ids_) {
                    const auto message = failed.extract(id);
                    if (message.empty()) return error("Message not found");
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
                // TDLib peut renvoyer moins de messages que demandé, et inclut celui dont on part.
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
                    return error("fichier effacé pendant une lecture");
                downloaded.erase(static_cast<td_api::deleteFile&>(function).file_id_);
                return check(true);
            case td_api::close::ID:
                for (const auto& [file, download] : downloading)
                    respond(download.request, make_object<td_api::error>(500, "Request aborted"));
                responses.push_back({1, 0, make_object<td_api::updateAuthorizationState>(make_object<td_api::authorizationStateClosed>())});
                return check(true);
            default:
                return error("méthode absente du simulateur");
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

    // Un canal reste inconnu tant qu'aucune liste de discussions ne l'a fait connaître.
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
                if (message.id == file * server_id) return message.content;
        throw std::logic_error("fichier inconnu du simulateur");
    }

    td_api::object_ptr<td_api::message> upload(Upload upload) {
        upload.id = ++last_id;
        uploads.push_back(upload);
        auto message = make_object<td_api::message>();
        message->id_ = upload.id;
        return message;
    }

    // Le fichier est lu pendant l'envoi, donc après la réponse à sendMessage.
    void finish_upload() {
        auto upload = uploads.front();
        uploads.pop_front();
        const auto old_id = upload.id;
        if (!failures.empty() && failures.front().method == 0) {
            upload.id = ++last_id;  // le message en échec change d'identifiant
            failed[upload.id] = upload;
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

// Client d'un compte dont la session est déjà enregistrée.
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

TEST_CASE("Telegram : put, rebuild et get aboutissent malgré les attentes imposées") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"TgFS DATA"}}, {-2, {"TgFS META"}}};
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
        put_file(index, data, meta, folder.path / "source", TgPath::parse("/Été/a.bin"), {folder.path / "staging", 2, random_id()});
    }
    CHECK(server.failures.empty());
    CHECK(server.channels[-1].messages.size() == 2);

    rebuild(index_file, meta, data);
    Index index(index_file);
    get_file(index, data, TgPath::parse("/Été/a.bin"), folder.path / "copie");
    CHECK((read_file(folder.path / "copie") == content));
    CHECK(server.downloaded.empty());
}

TEST_CASE("Telegram : une erreur définitive est rapportée") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"TgFS DATA"}}};
    const auto client = connect(folder);
    TelegramStore data(client, -1);
    write_file(folder.path / "bloc", "contenu");
    const auto put = [&] { data.put(random_id(), folder.path / "bloc").get(); };

    server.failures = {{0, 400, "CHAT_WRITE_FORBIDDEN"}};
    CHECK_THROWS_MATCHES(put(), Error, MessageMatches(ContainsSubstring("CHAT_WRITE_FORBIDDEN")));
    server.failures = {{td_api::sendMessage::ID, 401, "Unauthorized"}};
    CHECK_THROWS_MATCHES(put(), Error, MessageMatches(ContainsSubstring("tgfs login")));
    CHECK(server.channels[-1].messages.empty());
    CHECK_THROWS_AS(data.read(server_id, 0, 1, Priority::interactive).get(), Error);
}

TEST_CASE("Telegram : list, find et remove parcourent tout le canal") {
    const Folder folder;
    Telegram server;
    auto& messages = server.channels[-1].messages;
    std::vector<BlockUid> uids;
    messages.push_back({99 * server_id, "", ""});
    for (int i = 0; i < 70; ++i) {
        uids.push_back(random_id());
        messages.push_back({(100 + i) * server_id, "tgfs1 " + hex(uids.back()), "x"});
    }
    messages.push_back({200 * server_id, "photo de vacances", "x"});

    const auto client = connect(folder);
    TelegramStore data(client, -1);
    CHECK(data.list().get().size() == 70);
    const auto id = 103 * server_id;
    CHECK(data.find(uids[3], 0).get() == id);
    CHECK_FALSE(data.find(uids[3], id).get());
    data.remove(std::vector{id}).get();
    CHECK(data.list().get().size() == 69);
}

TEST_CASE("Telegram : les segments de META reviennent dans l'ordre") {
    const Folder folder;
    Telegram server;
    server.channels = {{-2, {"TgFS META"}}};
    TelegramMetaLog meta(connect(folder), -2);
    for (int i = 1; i <= 40; ++i) meta.append(std::format("{:012}-{:012}.jsonl", i, i), std::to_string(i)).get();
    const auto segments = meta.segments(1000).get();
    REQUIRE(segments.size() == 40);
    CHECK(segments.front() == "1");
    CHECK(segments.back() == "40");
    CHECK(meta.segments(2).get() == std::vector<std::string>{"39", "40"});
}

namespace {

// Un canal dont le message n° 1 contient trois zones reconnaissables de 1000 octets.
void fill(Telegram& server) {
    const auto content = std::string(1000, 'a') + std::string(1000, 'b') + std::string(1000, 'c');
    server.channels[-1] = {"TgFS DATA", false, true, {{server_id, "tgfs1 x", content}}};
}

std::string text(const Bytes& bytes) { return {reinterpret_cast<const char*>(bytes.data()), bytes.size()}; }

}  // namespace

TEST_CASE("Telegram : une lecture urgente passe devant celles qui attendent, sans interrompre celle en cours") {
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
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // le temps que les deux attendent leur tour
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

TEST_CASE("Telegram : fermer la session libère une lecture sans réponse") {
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

TEST_CASE("Telegram : une lecture demandée avant la connexion l'attend, ou rapporte son échec") {
    const Folder folder;
    Telegram server;
    fill(server);
    const auto client = std::make_shared<TelegramClient>(folder.path / "session", folder.path / "cache");
    fs::create_directories(folder.path / "session");
    TelegramStore data(client, -1);
    auto early = std::async(std::launch::async, [&] { return data.read(server_id, 0, 1000, Priority::interactive).get(); });
    SECTION("connexion réussie") {
        CHECK(early.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
        write_file(folder.path / "session" / "api", "42 hash");
        client->connect();
        CHECK(text(early.get()) == std::string(1000, 'a'));
        CHECK(client->online());
    }
    SECTION("aucune session") {
        CHECK_THROWS_AS(client->connect(), Error);
        CHECK_THROWS_MATCHES(early.get(), Error, MessageMatches(ContainsSubstring("tgfs login")));
    }
    SECTION("arrêt avant la connexion") {
        client->close();
        CHECK_THROWS_AS(early.get(), Error);
        CHECK_THROWS_AS(client->connect(), Error);
    }
}

TEST_CASE("Telegram : le journal garde la raison d'une attente, sans identifiant") {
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
    Telegram::log(1, "[ 1]\tautre chose 777\n");
    spdlog::set_default_logger(previous);
    CHECK_THAT(out.str(), ContainsSubstring("5 s : [Error : 420 : FLOOD_WAIT_5]"));
    CHECK_THAT(out.str(), ContainsSubstring("No answer"));
    CHECK_THAT(out.str(), ContainsSubstring("Ping timeout of 12 seconds expired"));
    CHECK_THAT(out.str(), !ContainsSubstring("777") && !ContainsSubstring("888"));
}

TEST_CASE("Telegram : des lectures de plusieurs threads rendent les bons octets") {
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

TEST_CASE("Telegram : init retrouve les canaux du compte, même archivés") {
    const Folder folder;
    Telegram server;
    server.channels = {{-1, {"TgFS DATA", false, false}}, {-2, {"TgFS DATA", true}}};
    const auto client = connect(folder);
    CHECK(client->find_or_create_channel("TgFS DATA") == -2);
    const auto meta = client->find_or_create_channel("TgFS META");
    CHECK(server.channels.size() == 3);
    CHECK(client->find_or_create_channel("TgFS META") == meta);
    CHECK(client->channel_title(meta) == "TgFS META");
    CHECK_THROWS_AS(client->channel_title(-99), Error);
}

TEST_CASE("Telegram : la connexion repose une question refusée et ne garde l'api_id qu'à la fin") {
    const Folder folder;
    Telegram server;
    const auto session = folder.path / "session", cache = folder.path / "cache";
    std::deque<std::string> answers;
    std::vector<std::string> secrets;
    const auto ask = [&](std::string_view, bool secret) {
        if (answers.empty()) throw Error("saisie interrompue");
        const auto answer = answers.front();
        answers.pop_front();
        if (secret) secrets.push_back(answer);
        return answer;
    };
    CHECK_THROWS_MATCHES(TelegramClient(session, cache).connect(), Error, MessageMatches(ContainsSubstring("tgfs login")));

    server.step = "phone";
    answers = {"42", "hash", "+33639980000"};
    CHECK_THROWS_MATCHES(TelegramClient(session, cache).connect(ask), Error, MessageMatches(ContainsSubstring("interrompue")));
    CHECK_FALSE(fs::exists(session / "api"));

    server.step = "phone";
    secrets.clear();
    answers = {"42", "hash", "+33639980000", "00000", "12345", "faux", "secret"};
    CHECK_NOTHROW(TelegramClient(session, cache).connect(ask));
    CHECK(answers.empty());
    CHECK(secrets == std::vector<std::string>{"hash", "faux", "secret"});
    CHECK_NOTHROW(TelegramClient(session, cache).connect());
}
