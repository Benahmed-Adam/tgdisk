#include "transport/telegram_store.hpp"

#include <spdlog/spdlog.h>
#include <td/telegram/Client.h>
#include <td/telegram/td_api.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "platform/platform.hpp"

namespace fs = std::filesystem;
namespace td_api = td::td_api;

namespace tgfs {
namespace {

constexpr std::string_view caption_prefix = "tgfs1 ";

std::string_view caption(const td_api::message& message) {
    if (!message.content_ || message.content_->get_id() != td_api::messageDocument::ID) return {};
    return static_cast<const td_api::messageDocument&>(*message.content_).caption_->text_;
}

// TDLib attend ou se reconnecte sans le dire à l'application : seul son journal explique une lecture lente. N'en garde
// que la raison, sans les identifiants de clé, de requête ou de connexion qui l'entourent.
void on_tdlib_log(int level, const char* text) {
    const std::string_view message = text;
    if (level == 0) spdlog::critical("TDLib s'arrête : {}", message);
    const auto between = [&](std::string_view start, std::initializer_list<std::string_view> ends) {
        const auto begin = message.find(start);
        if (begin == std::string_view::npos) return std::string_view();
        auto found = message.substr(begin + start.size());
        for (const auto end : ends) found = found.substr(0, found.find(end));
        return found;
    };
    if (const auto reason = between(" because of ", {" from "}); !reason.empty() && message.find("Delay: ") != std::string_view::npos)
        spdlog::warn("Telegram fait attendre une requête {} s : {}", between("[timeout:", {"]"}), reason);
    if (const auto reason = between(" pending requests was closed: ", {" from auth key", ";", " Session:", "\n"}); !reason.empty())
        spdlog::warn("connexion à Telegram rouverte : {}", reason);
}

}  // namespace

struct TelegramClient::Session {
    using Clock = std::chrono::steady_clock;
    using Lock = std::unique_lock<std::mutex>;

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

    // TDLib fait échouer les requêtes en cours, ce qui libère les threads qui les attendent.
    void close() {
        const Lock lock(mutex);
        if (closing) return;
        closing = true;
        manager.send(client, ++last_request, td_api::make_object<td_api::close>());
        changed.notify_all();
    }

    // Seul thread à recevoir, comme TDLib l'exige.
    void receive() {
        Lock lock(mutex);
        while (!closed) {
            const bool last = closing;
            lock.unlock();
            auto response = manager.receive(10);
            lock.lock();
            if (!response.object) {
                closed = last;  // dix secondes de silence après close : TDLib ne dira plus rien
            } else if (response.request_id == 0) {
                on_update(std::move(response.object));
            } else if (const auto answer = answers.find(response.request_id); answer != answers.end()) {
                answer->second = std::move(response.object);
                changed.notify_all();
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
            case td_api::updateConnectionState::ID:
                online = static_cast<td_api::updateConnectionState&>(*update).state_->get_id() ==
                         td_api::connectionStateReady::ID;
                break;
            case td_api::updateSpeedLimitNotification::ID:
                spdlog::warn("Telegram ralentit en ce moment les transferts de ce compte gratuit");
                break;
            default:
                break;
        }
    }

    // Les méthodes qui prennent `lock` s'appellent avec le mutex pris.

    void wait(Lock& lock, auto ready) {
        changed.wait(lock, [&] { return closed || ready(); });
        if (!ready()) throw Error("connexion à Telegram fermée");
    }

    std::uint64_t post(Lock&, td_api::object_ptr<td_api::Function> function) {
        if (closing || closed) throw Error("connexion à Telegram fermée");
        answers[++last_request] = nullptr;
        manager.send(client, last_request, std::move(function));
        return last_request;
    }

    td_api::object_ptr<td_api::Object> answer(Lock& lock, std::uint64_t request) {
        auto& slot = answers.at(request);
        wait(lock, [&] { return slot != nullptr; });
        return std::move(answers.extract(request).mapped());
    }

    // FLOOD_WAIT : toutes les requêtes attendent le délai imposé, puis l'appelant réessaie. Les autres erreurs sont
    // définitives, car TDLib a déjà réessayé lui-même après une coupure ou une référence de fichier expirée.
    void postpone_or_throw(Lock&, const td_api::error& error) {
        constexpr std::string_view prefix = "Too Many Requests: retry after ";
        int seconds = 0;
        if (error.code_ == 429 && error.message_.starts_with(prefix))
            std::from_chars(error.message_.data() + prefix.size(), error.message_.data() + error.message_.size(), seconds);
        if (error.code_ == 401) throw Error("session Telegram révoquée ou compte fermé : relancez « tgfs login »");
        if (seconds <= 0) throw Error(std::format("Telegram : {} ({})", error.message_, error.code_));
        spdlog::warn("Telegram impose une attente de {} s", seconds);
        resume_at = std::max(resume_at, Clock::now() + std::chrono::seconds(seconds));
    }

    void pause(Lock& lock) {
        while (!closing && Clock::now() < resume_at) {
            const auto until = resume_at;
            changed.wait_until(lock, until);
        }
    }

    // `make` construit la requête : TDLib la consomme, et une attente imposée oblige à la renvoyer.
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

    // Envoie un document et attend que le serveur l'ait accepté. Renvoie l'identifiant définitif du message.
    MessageId send(std::int64_t chat, const fs::path& file, const std::string& text) {
        auto id = call<td_api::message>([&] {
                      return td_api::make_object<td_api::sendMessage>(
                          chat, nullptr, nullptr, nullptr, nullptr,
                          td_api::make_object<td_api::inputMessageDocument>(
                              td_api::make_object<td_api::inputDocument>(
                                  td_api::make_object<td_api::inputFileLocal>(utf8(file)), nullptr, true),
                              td_api::make_object<td_api::formattedText>(
                                  text, std::vector<td_api::object_ptr<td_api::textEntity>>())));
                  })->id_;
        for (;;) {
            Lock lock(mutex);
            wait(lock, [&] { return sent.contains(id); });
            const auto update = std::move(sent.extract(id).mapped());
            if (update->get_id() == td_api::updateMessageSendSucceeded::ID)
                return static_cast<const td_api::updateMessageSendSucceeded&>(*update).message_->id_;
            const auto& failed = static_cast<const td_api::updateMessageSendFailed&>(*update);
            postpone_or_throw(lock, *failed.error_);
            lock.unlock();
            // Le message en échec a changé d'identifiant.
            const auto again = call<td_api::messages>([&] {
                return td_api::make_object<td_api::resendMessages>(chat, std::vector<std::int64_t>{failed.message_->id_},
                                                                   nullptr, 0);
            });
            if (again->messages_.empty() || !again->messages_.front()) throw Error("Telegram : envoi refusé");
            id = again->messages_.front()->id_;
        }
    }

    // Un fichier que TDLib est en train de lire. Il n'y suit qu'une plage à la fois : en demander une autre abandonne la
    // première, et TDLib coupe sa connexion quand il reçoit trop de données abandonnées. Les autres lectures de cette
    // connexion attendent alors plus de 60 s. Une lecture commencée va donc toujours jusqu'au bout.
    struct Transfer {
        int users = 0;
        bool busy = false;
        std::multiset<std::int32_t> waiting;  // priorités des lectures qui attendent leur tour
        bool deleting = false;
    };

    // Le dernier lecteur d'un fichier efface la copie que TDLib garde de tout ce qu'il télécharge.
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
                spdlog::debug("copie de TDLib non effacée : {}", error.what());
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

    // Sur un même fichier, les lectures se suivent, la plus prioritaire d'abord.
    void fetch(std::int32_t file, std::int64_t offset, std::int64_t size, Priority priority) {
        const auto rank = static_cast<std::int32_t>(priority);
        Lock lock(mutex);
        auto& transfer = transfers.at(file);
        for (bool done = false; !done;) {
            pause(lock);
            const auto place = transfer.waiting.insert(rank);
            changed.wait(lock, [&] { return closed || (!transfer.busy && rank == *transfer.waiting.rbegin()); });
            transfer.waiting.erase(place);
            const auto request = post(lock, td_api::make_object<td_api::downloadFile>(file, rank, offset, size, true));
            transfer.busy = true;
            const auto result = answer(lock, request);
            transfer.busy = false;
            changed.notify_all();
            done = result->get_id() != td_api::error::ID;
            if (!done) postpone_or_throw(lock, static_cast<const td_api::error&>(*result));
        }
    }

    // `size` nul : jusqu'à la fin du document.
    Bytes download(std::int64_t chat, MessageId id, std::int64_t offset, std::int64_t size, Priority priority) {
        {
            Lock lock(mutex);
            wait(lock, [&] { return ready || closing; });
            if (!failure.empty()) throw Error(failure);
        }
        const auto start = Clock::now();
        const auto message = call<td_api::message>([&] { return td_api::make_object<td_api::getMessage>(chat, id); });
        const auto found = Clock::now();
        if (caption(*message).empty()) throw Error(std::format("message {} : document introuvable", id));
        const auto file = static_cast<const td_api::messageDocument&>(*message->content_).document_->document_->id_;
        const Lease lease(*this, file);
        const auto leased = Clock::now();
        fetch(file, offset, size, priority);
        const auto seconds = [](auto from, auto to) { return std::chrono::duration<double>(to - from).count(); };
        if (const auto now = Clock::now(); seconds(start, now) > 3)
            spdlog::warn("lecture lente : {:.1f} s pour {} Mio, priorité {} (message {:.1f}, effacement {:.1f}, téléchargement {:.1f})",
                         seconds(start, now), size >> 20, static_cast<std::int32_t>(priority), seconds(start, found),
                         seconds(found, leased), seconds(leased, now));
        const auto part = call<td_api::data>([&] { return td_api::make_object<td_api::readFilePart>(file, offset, size); });
        const auto* data = reinterpret_cast<const std::byte*>(part->data_.data());
        return {data, data + part->data_.size()};
    }

    // Parcourt un canal du message le plus récent au plus ancien, tant que `visit` renvoie vrai.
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
                if (!visit(*message)) return;
            }
            if (!advanced) return;
        }
    }

    // TDLib ne connaît un canal qu'une fois sa liste de discussions chargée, et l'utilisateur a pu archiver les nôtres.
    std::vector<std::int64_t> chats() {
        const auto main = call<td_api::chats>(
            [] { return td_api::make_object<td_api::getChats>(td_api::make_object<td_api::chatListMain>(), 1000); });
        const auto archive = call<td_api::chats>(
            [] { return td_api::make_object<td_api::getChats>(td_api::make_object<td_api::chatListArchive>(), 1000); });
        auto ids = main->chat_ids_;
        ids.insert(ids.end(), archive->chat_ids_.begin(), archive->chat_ids_.end());
        return ids;
    }

    void login(const Ask& ask) {
        // Une réponse refusée (code faux, numéro mal écrit) laisse l'état inchangé : la question est reposée.
        const auto answer = [&](std::string_view question, bool secret, auto make) {
            if (!ask) throw Error("aucune session Telegram : lancez « tgfs login »");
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
                    answer("Numéro de téléphone du compte dédié, au format +33…", false, [](const std::string& text) {
                        return td_api::make_object<td_api::setAuthenticationPhoneNumber>(text, nullptr);
                    });
                    break;
                case td_api::authorizationStateWaitEmailAddress::ID:
                    answer("Adresse e-mail de connexion", false, [](const std::string& text) {
                        return td_api::make_object<td_api::setAuthenticationEmailAddress>(text);
                    });
                    break;
                case td_api::authorizationStateWaitEmailCode::ID:
                    answer("Code reçu par e-mail", false, [](const std::string& text) {
                        return td_api::make_object<td_api::checkAuthenticationEmailCode>(
                            td_api::make_object<td_api::emailAddressAuthenticationCode>(text));
                    });
                    break;
                case td_api::authorizationStateWaitCode::ID:
                    answer("Code reçu dans Telegram ou par SMS", false, [](const std::string& text) {
                        return td_api::make_object<td_api::checkAuthenticationCode>(text);
                    });
                    break;
                case td_api::authorizationStateWaitPassword::ID:
                    answer("Mot de passe de validation en deux étapes", true, [](const std::string& text) {
                        return td_api::make_object<td_api::checkAuthenticationPassword>(text);
                    });
                    break;
                case td_api::authorizationStateWaitRegistration::ID:
                    throw Error("ce numéro n'a pas de compte Telegram : créez-le d'abord dans une application officielle");
                default:
                    throw Error("connexion à Telegram impossible : réessayez depuis une application officielle");
            }
        }
    }

    const fs::path cache;
    td::ClientManager manager;
    std::int32_t client = 0;

    std::mutex mutex;  // protège tout ce qui suit
    std::condition_variable changed;
    std::uint64_t last_request = 0;
    bool closing = false;
    bool closed = false;
    bool ready = false;   // connect() a fini
    std::string failure;  // pourquoi il a échoué
    bool online = false;
    Clock::time_point resume_at{};
    std::map<std::uint64_t, td_api::object_ptr<td_api::Object>> answers;  // nullptr tant que la réponse n'est pas là
    std::map<std::int64_t, td_api::object_ptr<td_api::Object>> sent;  // résultats d'envoi, par identifiant temporaire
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
        if (!ask) throw Error("aucune session Telegram : lancez « tgfs login »");
        const auto text = ask("api_id, à créer sur https://my.telegram.org", false);
        std::from_chars(text.data(), text.data() + text.size(), api_id);
        if (api_id <= 0) throw Error("api_id doit être un nombre");
        api_hash = ask("api_hash", true);
    }
    fs::create_directories(folder_);
    make_private(folder_);  // la session donne accès au compte
    fs::create_directories(session_->cache);

    // Sans base de messages, TDLib ne reprend pas dans notre dos un envoi interrompu.
    session_->call<td_api::ok>([&] {
        return td_api::make_object<td_api::setTdlibParameters>(false, utf8(folder_), utf8(session_->cache / "tdlib"), "",
                                                               true, true, false, false, api_id, api_hash, "fr", "TgFS",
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
    for (const auto id : session_->chats()) {
        const auto chat = session_->call<td_api::chat>([&] { return td_api::make_object<td_api::getChat>(id); });
        if (chat->title_ != title || chat->type_->get_id() != td_api::chatTypeSupergroup::ID) continue;
        // Un tiers peut nous ajouter à un canal du même nom : ne jamais y envoyer nos fichiers.
        const auto group = session_->call<td_api::supergroup>([&] {
            return td_api::make_object<td_api::getSupergroup>(
                static_cast<const td_api::chatTypeSupergroup&>(*chat->type_).supergroup_id_);
        });
        if (group->is_channel_ && group->status_->get_id() == td_api::chatMemberStatusCreator::ID) return id;
    }
    return session_
        ->call<td_api::chat>([&] {
            return td_api::make_object<td_api::createNewSupergroupChat>(
                title, false, true, "Géré par TgFS. Ne rien y publier ni supprimer à la main.", nullptr, 0, false);
        })
        ->id_;
}

std::string TelegramClient::channel_title(std::int64_t chat_id) {
    return session_->call<td_api::chat>([&] { return td_api::make_object<td_api::getChat>(chat_id); })->title_;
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
                if (const auto uid = parse_id(text.substr(caption_prefix.size()))) blocks.push_back({*uid, message.id_});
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
        const auto file = session.cache / name;
        write_file(file, segment);
        session.send(chat_id_, file, std::string(caption_prefix) + name);
        fs::remove(file);
    });
}

Task<std::vector<std::string>> TelegramMetaLog::segments(std::size_t limit) {
    return defer([=, this] {
        auto& session = *client_->session_;
        std::vector<MessageId> ids;
        session.history(chat_id_, [&](const td_api::message& message) {
            const auto text = caption(message);
            if (text.starts_with(caption_prefix) && text.ends_with(".jsonl")) ids.push_back(message.id_);
            return ids.size() < limit;
        });
        std::ranges::reverse(ids);
        std::vector<std::string> segments;
        for (const auto id : ids) {
            const auto bytes = session.download(chat_id_, id, 0, 0, Priority::journal);
            segments.emplace_back(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }
        return segments;
    });
}

}  // namespace tgfs
