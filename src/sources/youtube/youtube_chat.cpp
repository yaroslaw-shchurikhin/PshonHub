#include "sources/youtube/youtube_chat.hpp"

#include "core/cancel.hpp"
#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/http_client.hpp"
#include "sources/chat_common.hpp"
#include "sources/youtube/youtube_source.hpp"
#include "sources/ytdlp_formats.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <utility>

namespace ph::sources {

namespace asio = boost::asio;
using nlohmann::json;

namespace {

constexpr std::string_view k_log = "youtube_chat";
constexpr int k_max_failures = 5;
constexpr size_t k_max_response_bytes = 4 * 1024 * 1024;
constexpr int64_t k_min_poll_ms = 1000;
constexpr int64_t k_max_poll_ms = 10000;
constexpr int64_t k_default_poll_ms = 5000;

int64_t read_json_int(const json& obj, std::string_view key, int64_t fallback) {
    const auto it = obj.find(key);
    if (it == obj.end()) {
        return fallback;
    }
    if (it->is_number_integer()) {
        return it->get<int64_t>();
    }
    if (it->is_number_unsigned()) {
        return static_cast<int64_t>(it->get<uint64_t>());
    }
    return fallback;
}

bool read_json_bool(const json& obj, std::string_view key, bool fallback) {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

std::string extract_quoted_value(std::string_view html, std::string_view key) {
    const std::string needle = std::format("\"{}\"", key);
    size_t pos = html.find(needle);
    if (pos == std::string_view::npos) {
        return {};
    }
    pos += needle.size();
    while (pos < html.size() && (html[pos] == ' ' || html[pos] == ':')) {
        ++pos;
    }
    if (pos >= html.size() || html[pos] != '"') {
        return {};
    }
    ++pos;
    std::string out;
    while (pos < html.size() && html[pos] != '"') {
        if (html[pos] == '\\' && pos + 1 < html.size()) {
            ++pos;
        }
        out.push_back(html[pos++]);
    }
    return out;
}

std::optional<std::string_view> extract_initial_data_json(std::string_view html) {
    static constexpr std::string_view k_markers[] = {
        "ytInitialData =",
        "ytInitialData=",
        "window[\"ytInitialData\"] =",
        "window[\"ytInitialData\"]=",
        "window['ytInitialData'] =",
        "window['ytInitialData']=",
    };
    size_t start = std::string_view::npos;
    for (const std::string_view marker : k_markers) {
        const size_t pos = html.find(marker);
        if (pos != std::string_view::npos) {
            const size_t brace = html.find('{', pos + marker.size());
            if (brace != std::string_view::npos && brace - (pos + marker.size()) < 32) {
                start = brace;
                break;
            }
        }
    }
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (size_t i = start; i < html.size(); ++i) {
        const char c = html[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                return html.substr(start, i - start + 1);
            }
        }
    }
    return std::nullopt;
}

std::string continuation_from_entry(const json& entry, int64_t* timeout_ms = nullptr) {
    if (!entry.is_object()) {
        return {};
    }
    for (const char* key : {"invalidationContinuationData", "timedContinuationData", "reloadContinuationData"}) {
        const auto it = entry.find(key);
        if (it != entry.end() && it->is_object()) {
            const std::string c = json_string(*it, "continuation");
            if (!c.empty()) {
                if (timeout_ms) {
                    const int64_t ms = read_json_int(*it, "timeoutMs", k_default_poll_ms);
                    *timeout_ms = std::clamp(ms, k_min_poll_ms, k_max_poll_ms);
                }
                return c;
            }
        }
    }
    return {};
}

std::string parse_runs_text(const json& runs_holder) {
    if (!runs_holder.is_object()) {
        return {};
    }
    if (const std::string simple = json_string(runs_holder, "simpleText"); !simple.empty()) {
        return simple;
    }
    const auto runs = runs_holder.find("runs");
    if (runs == runs_holder.end() || !runs->is_array()) {
        return {};
    }
    std::string out;
    for (const auto& run : *runs) {
        if (!run.is_object()) {
            continue;
        }
        if (const std::string text = json_string(run, "text"); !text.empty()) {
            out += text;
            continue;
        }
        const auto emoji = run.find("emoji");
        if (emoji != run.end() && emoji->is_object()) {
            const bool custom = read_json_bool(*emoji, "isCustomEmoji", false);
            if (custom) {
                const auto shortcuts = emoji->find("shortcuts");
                if (shortcuts != emoji->end() && shortcuts->is_array() && !shortcuts->empty() &&
                    shortcuts->front().is_string()) {
                    out += shortcuts->front().get<std::string>();
                    continue;
                }
            }
            if (const std::string eid = json_string(*emoji, "emojiId"); !eid.empty()) {
                out += eid;
            }
        }
    }
    return out;
}

std::vector<media::chat_badge_t> parse_yt_badges(const json& renderer) {
    std::vector<media::chat_badge_t> out;
    const auto badges = renderer.find("authorBadges");
    if (badges == renderer.end() || !badges->is_array()) {
        return out;
    }
    const auto push_unique = [&](media::chat_badge_t b) {
        if (std::ranges::find(out, b) == out.end()) {
            out.push_back(b);
        }
    };
    for (const auto& entry : *badges) {
        if (!entry.is_object()) {
            continue;
        }
        const auto br = entry.find("liveChatAuthorBadgeRenderer");
        if (br == entry.end() || !br->is_object()) {
            continue;
        }
        if (const auto icon = br->find("icon"); icon != br->end() && icon->is_object()) {
            const std::string type = json_string(*icon, "iconType");
            if (type == "OWNER") {
                push_unique(media::chat_badge_t::broadcaster);
            } else if (type == "MODERATOR") {
                push_unique(media::chat_badge_t::moderator);
            } else if (type == "VERIFIED") {
                push_unique(media::chat_badge_t::verified);
            }
        }
        if (const auto thumb = br->find("customThumbnail"); thumb != br->end() && thumb->is_object()) {
            push_unique(media::chat_badge_t::member);
        }
    }
    return out;
}

std::string parse_yt_author(const json& renderer) {
    if (const auto name = renderer.find("authorName"); name != renderer.end() && name->is_object()) {
        return clean_chat_text(parse_runs_text(*name), k_chat_max_author_bytes);
    }
    return {};
}

class youtube_session_t final : public media::chat_session_t {
public:
    struct impl_t : std::enable_shared_from_this<impl_t> {
        asio::io_context& m_io;
        net::http_client_t& m_http;
        std::string m_video_id;
        std::optional<net::socks_proxy_t> m_proxy;
        media::chat_events_t m_events;
        asio::steady_timer m_timer;
        cancel_source_t m_cancel;
        bool m_closed = false;
        bool m_connected = false;
        int m_failures = 0;
        std::string m_api_key;
        std::string m_client_version;
        std::string m_continuation;

        impl_t(asio::io_context& io, net::http_client_t& http, std::string video_id,
               std::optional<net::socks_proxy_t> proxy, media::chat_events_t events)
            : m_io(io), m_http(http), m_video_id(std::move(video_id)), m_proxy(std::move(proxy)),
              m_events(std::move(events)), m_timer(io) {}

        void start() {
            emit_state(media::chat_state_t::connecting, "Подключение к чату YouTube…");
            fetch_bootstrap();
        }

        void close() {
            if (m_closed) {
                return;
            }
            m_closed = true;
            m_cancel.cancel();
            m_timer.cancel();
        }

    private:
        void emit_state(media::chat_state_t state, std::string text) {
            if (!m_closed && m_events.m_on_state) {
                m_events.m_on_state(state, std::move(text));
            }
        }

        std::string page_url() const {
            return std::format("https://www.youtube.com/live_chat?is_popout=1&v={}", m_video_id);
        }

        std::vector<std::pair<std::string, std::string>> common_headers() const {
            return {
                {"User-Agent", std::string(chat_user_agent())},
                {"Accept-Language", "ru,en;q=0.8"},
                // Статичное согласие на cookies, чтобы в ЕС не перенаправляло на страницу consent.
                {"Cookie", "SOCS=CAI"},
            };
        }

        void fetch_bootstrap() {
            if (m_closed) {
                return;
            }
            net::http_request_t req;
            req.m_url = page_url();
            req.m_https_only = true;
            req.m_proxy = m_proxy;
            req.m_timeout = std::chrono::seconds(20);
            req.m_max_body = k_max_response_bytes;
            req.m_headers = common_headers();

            std::weak_ptr<impl_t> weak = shared_from_this();
            m_http.get_async(std::move(req), m_cancel.token(), [weak](result_t<net::http_response_t> res) {
                if (auto self = weak.lock()) {
                    self->on_bootstrap(std::move(res));
                }
            });
        }

        void on_bootstrap(result_t<net::http_response_t> res) {
            if (m_closed) {
                return;
            }
            if (!res) {
                if (res.error().m_code == errc_t::cancelled) {
                    return;
                }
                handle_error(res.error().m_message, true);
                return;
            }
            if (res->m_status != 200) {
                handle_error(std::format("YouTube ответил HTTP {}", res->m_status), true);
                return;
            }
            auto parsed = youtube_chat_t::parse_bootstrap(res->m_body);
            if (!parsed) {
                if (parsed.error().m_code == errc_t::not_found) {
                    emit_state(media::chat_state_t::failed, parsed.error().m_message);
                    return;
                }
                handle_error(parsed.error().m_message, true);
                return;
            }
            m_api_key = std::move(parsed->m_api_key);
            m_client_version = std::move(parsed->m_client_version);
            m_continuation = std::move(parsed->m_continuation);
            m_failures = 0;
            m_connected = true;
            emit_state(media::chat_state_t::connected, {});
            poll_next();
        }

        void poll_next() {
            if (m_closed) {
                return;
            }
            net::http_request_t req;
            req.m_method = "POST";
            req.m_url = std::format("https://www.youtube.com/youtubei/v1/live_chat/get_live_chat?key={}&prettyPrint=false",
                                    m_api_key);
            req.m_content_type = "application/json";
            req.m_https_only = true;
            req.m_proxy = m_proxy;
            req.m_timeout = std::chrono::seconds(20);
            req.m_max_body = k_max_response_bytes;
            req.m_headers = common_headers();
            req.m_headers.emplace_back("Origin", "https://www.youtube.com");
            req.m_headers.emplace_back("Referer", page_url());

            const json body = {
                {"context",
                 {{"client",
                   {{"clientName", "WEB"},
                    {"clientVersion", m_client_version.empty() ? "2.20261201.00.00" : m_client_version},
                    {"hl", "ru"}}}}},
                {"continuation", m_continuation},
            };
            req.m_body = body.dump();

            std::weak_ptr<impl_t> weak = shared_from_this();
            m_http.get_async(std::move(req), m_cancel.token(), [weak](result_t<net::http_response_t> res) {
                if (auto self = weak.lock()) {
                    self->on_poll(std::move(res));
                }
            });
        }

        void on_poll(result_t<net::http_response_t> res) {
            if (m_closed) {
                return;
            }
            if (!res) {
                if (res.error().m_code == errc_t::cancelled) {
                    return;
                }
                handle_error(res.error().m_message, false);
                return;
            }
            if (res->m_status != 200) {
                handle_error(std::format("YouTube ответил HTTP {}", res->m_status), false);
                return;
            }
            auto batch = youtube_chat_t::parse_chat_response(res->m_body);
            if (!batch) {
                handle_error(batch.error().m_message, false);
                return;
            }
            m_failures = 0;
            if (!batch->m_messages.empty() && m_events.m_on_messages) {
                m_events.m_on_messages(std::move(batch->m_messages));
            }
            if (!batch->m_deleted.empty() && m_events.m_on_deleted) {
                m_events.m_on_deleted(std::move(batch->m_deleted));
            }
            if (m_events.m_on_author_cleared) {
                for (auto& author : batch->m_cleared_authors) {
                    m_events.m_on_author_cleared(std::move(author));
                }
            }
            if (batch->m_ended) {
                emit_state(media::chat_state_t::ended, "Эфир завершён");
                return;
            }
            m_continuation = std::move(batch->m_continuation);
            schedule_after(batch->m_timeout_ms, false);
        }

        void handle_error(const std::string& reason, bool bootstrap) {
            if (m_closed) {
                return;
            }
            ++m_failures;
            log::warn(k_log, "youtube chat {} error ({}/{}): {}", bootstrap ? "bootstrap" : "poll", m_failures,
                      k_max_failures, reason);
            if (m_failures >= k_max_failures) {
                emit_state(media::chat_state_t::failed, std::format("Чат YouTube недоступен: {}", reason));
                return;
            }
            if (!m_connected) {
                emit_state(media::chat_state_t::connecting, "Переподключение…");
            }
            schedule_after(chat_backoff_ms(m_failures - 1), bootstrap);
        }

        void schedule_after(int64_t delay_ms, bool bootstrap) {
            if (m_closed) {
                return;
            }
            m_timer.expires_after(std::chrono::milliseconds(delay_ms));
            std::weak_ptr<impl_t> weak = shared_from_this();
            m_timer.async_wait([weak, bootstrap](const boost::system::error_code& ec) {
                if (ec) {
                    return;
                }
                if (auto self = weak.lock()) {
                    if (bootstrap) {
                        self->fetch_bootstrap();
                    } else {
                        self->poll_next();
                    }
                }
            });
        }
    };

    explicit youtube_session_t(std::shared_ptr<impl_t> impl) : m_impl(std::move(impl)) {
        asio::post(m_impl->m_io, [impl = m_impl] { impl->start(); });
    }

    ~youtube_session_t() override { close(); }

    void close() override {
        if (!m_impl) {
            return;
        }
        auto impl = std::move(m_impl);
        asio::post(impl->m_io, [impl] { impl->close(); });
    }

private:
    std::shared_ptr<impl_t> m_impl;
};

} // namespace

result_t<youtube_chat_bootstrap_t> youtube_chat_t::parse_bootstrap(std::string_view html) {
    youtube_chat_bootstrap_t out;
    out.m_api_key = extract_quoted_value(html, "INNERTUBE_API_KEY");
    out.m_client_version = extract_quoted_value(html, "INNERTUBE_CONTEXT_CLIENT_VERSION");

    const auto data_slice = extract_initial_data_json(html);
    if (!data_slice) {
        return make_error(errc_t::parse, "в ответе YouTube не найдены данные чата");
    }
    const json data = json::parse(*data_slice, nullptr, false);
    if (data.is_discarded() || !data.is_object()) {
        return make_error(errc_t::parse, "некорректные данные чата YouTube");
    }
    const auto contents = data.find("contents");
    if (contents == data.end() || !contents->is_object()) {
        return make_error(errc_t::not_found, "У этой трансляции чат недоступен или отключён");
    }
    const auto renderer = contents->find("liveChatRenderer");
    if (renderer == contents->end() || !renderer->is_object()) {
        return make_error(errc_t::not_found, "У этой трансляции чат недоступен или отключён");
    }

    // Последний пункт меню режимов — «Чат» (все сообщения по порядку), а не «Топ».
    const json* sub_items = nullptr;
    if (const auto hdr = renderer->find("header"); hdr != renderer->end() && hdr->is_object()) {
        if (const auto lchr = hdr->find("liveChatHeaderRenderer"); lchr != hdr->end() && lchr->is_object()) {
            if (const auto vs = lchr->find("viewSelector"); vs != lchr->end() && vs->is_object()) {
                if (const auto sf = vs->find("sortFilterSubMenuRenderer"); sf != vs->end() && sf->is_object()) {
                    if (const auto items = sf->find("subMenuItems"); items != sf->end() && items->is_array()) {
                        sub_items = &(*items);
                    }
                }
            }
        }
    }
    if (sub_items && !sub_items->empty()) {
        for (auto it = sub_items->rbegin(); it != sub_items->rend(); ++it) {
            if (it->is_object() && it->contains("continuation")) {
                out.m_continuation = continuation_from_entry((*it)["continuation"]);
                if (!out.m_continuation.empty()) {
                    break;
                }
            }
        }
    }
    if (out.m_continuation.empty()) {
        if (const auto conts = renderer->find("continuations");
            conts != renderer->end() && conts->is_array() && !conts->empty()) {
            out.m_continuation = continuation_from_entry(conts->front());
        }
    }
    if (out.m_api_key.empty() || out.m_continuation.empty()) {
        return make_error(errc_t::not_found, "У этой трансляции чат недоступен или отключён");
    }
    return out;
}

result_t<youtube_chat_batch_t> youtube_chat_t::parse_chat_response(std::string_view body) {
    const json root = json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return make_error(errc_t::parse, "некорректный ответ чата YouTube");
    }
    const auto cc = root.find("continuationContents");
    if (cc == root.end() || !cc->is_object()) {
        return make_error(errc_t::parse, "в ответе YouTube нет continuationContents");
    }
    const auto lcc = cc->find("liveChatContinuation");
    if (lcc == cc->end() || !lcc->is_object()) {
        youtube_chat_batch_t ended;
        ended.m_ended = true;
        return ended;
    }

    youtube_chat_batch_t batch;
    if (const auto actions = lcc->find("actions"); actions != lcc->end() && actions->is_array()) {
        for (const auto& action : *actions) {
            if (!action.is_object()) {
                continue;
            }
            if (const auto add = action.find("addChatItemAction"); add != action.end() && add->is_object()) {
                const auto item = add->find("item");
                if (item == add->end() || !item->is_object()) {
                    continue;
                }
                if (const auto r = item->find("liveChatTextMessageRenderer"); r != item->end() && r->is_object()) {
                    media::chat_message_t msg;
                    msg.m_id = json_string(*r, "id");
                    msg.m_author = parse_yt_author(*r);
                    msg.m_author_id = json_string(*r, "authorExternalChannelId");
                    msg.m_badges = parse_yt_badges(*r);
                    if (const auto m = r->find("message"); m != r->end()) {
                        msg.m_text = clean_chat_text(parse_runs_text(*m), k_chat_max_text_bytes);
                    }
                    if (!msg.m_author.empty() && !msg.m_text.empty()) {
                        batch.m_messages.push_back(std::move(msg));
                    }
                } else if (const auto paid = item->find("liveChatPaidMessageRenderer");
                           paid != item->end() && paid->is_object()) {
                    media::chat_message_t msg;
                    msg.m_id = json_string(*paid, "id");
                    msg.m_author = parse_yt_author(*paid);
                    msg.m_author_id = json_string(*paid, "authorExternalChannelId");
                    msg.m_badges = parse_yt_badges(*paid);
                    msg.m_highlight = true;
                    std::string amount;
                    if (const auto p = paid->find("purchaseAmountText"); p != paid->end()) {
                        amount = clean_chat_text(parse_runs_text(*p), 64);
                    }
                    msg.m_highlight_label = amount.empty() ? std::string("Super Chat")
                                                           : std::format("Super Chat · {}", amount);
                    if (const auto m = paid->find("message"); m != paid->end()) {
                        msg.m_text = clean_chat_text(parse_runs_text(*m), k_chat_max_text_bytes);
                    }
                    if (!msg.m_author.empty()) {
                        batch.m_messages.push_back(std::move(msg));
                    }
                } else if (const auto mem = item->find("liveChatMembershipItemRenderer");
                           mem != item->end() && mem->is_object()) {
                    media::chat_message_t msg;
                    msg.m_id = json_string(*mem, "id");
                    msg.m_author = parse_yt_author(*mem);
                    msg.m_author_id = json_string(*mem, "authorExternalChannelId");
                    msg.m_badges = parse_yt_badges(*mem);
                    msg.m_highlight = true;
                    std::string header;
                    if (const auto hs = mem->find("headerSubtext"); hs != mem->end()) {
                        header = clean_chat_text(parse_runs_text(*hs), 160);
                    }
                    std::string text;
                    if (const auto m = mem->find("message"); m != mem->end()) {
                        text = clean_chat_text(parse_runs_text(*m), k_chat_max_text_bytes);
                    }
                    msg.m_highlight_label = header.empty() ? std::string("Спонсорство") : header;
                    msg.m_text = text.empty() ? header : text;
                    if (!msg.m_author.empty()) {
                        batch.m_messages.push_back(std::move(msg));
                    }
                }
            } else if (const auto del = action.find("markChatItemAsDeletedAction");
                       del != action.end() && del->is_object()) {
                if (const std::string target = json_string(*del, "targetItemId"); !target.empty()) {
                    batch.m_deleted.push_back(target);
                }
            } else if (const auto clr = action.find("markChatItemsByAuthorAsDeletedAction");
                       clr != action.end() && clr->is_object()) {
                if (const std::string author = json_string(*clr, "externalChannelId"); !author.empty()) {
                    batch.m_cleared_authors.push_back(author);
                }
            }
        }
    }

    if (const auto conts = lcc->find("continuations"); conts != lcc->end() && conts->is_array() && !conts->empty()) {
        batch.m_continuation = continuation_from_entry(conts->front(), &batch.m_timeout_ms);
    }
    if (batch.m_continuation.empty()) {
        batch.m_ended = true;
    }
    return batch;
}

bool youtube_chat_t::supports(const media_item_t& item) const {
    return item.m_source == "youtube" && youtube_source_t::video_id(item.m_locator).has_value();
}

std::unique_ptr<media::chat_session_t> youtube_chat_t::open(const media_item_t& item, const media::chat_context_t& ctx,
                                                            media::chat_events_t events) {
    if (!ctx.m_io || !ctx.m_http) {
        return nullptr;
    }
    const auto id = youtube_source_t::video_id(item.m_locator);
    if (!id) {
        return nullptr;
    }
    auto impl = std::make_shared<youtube_session_t::impl_t>(*ctx.m_io, *ctx.m_http, *id, ctx.m_proxy, std::move(events));
    return std::make_unique<youtube_session_t>(std::move(impl));
}

} // namespace ph::sources
