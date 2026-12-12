#include "client/media_service.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"

#include <algorithm>

#include <format>

namespace ph::client {

namespace {

bool host_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.';
}

} // namespace

std::string normalize_link(std::string_view input) {
    std::string_view text = str::trim(input);
    while (text.size() >= 2 && ((text.front() == '<' && text.back() == '>') || (text.front() == '"' && text.back() == '"') ||
                                (text.front() == '\'' && text.back() == '\''))) {
        text = str::trim(text.substr(1, text.size() - 2));
    }
    if (text.find("://") != std::string_view::npos || text.find_first_of(" \t") != std::string_view::npos) {
        return std::string(text);
    }
    // Похоже на «домен/путь»: в имени хоста есть точка и зона из букв (youtube.com, x.com, m.vk.ru).
    const std::string_view host = text.substr(0, text.find_first_of("/?#"));
    const size_t dot = host.rfind('.');
    const bool looks_like_host = !host.empty() && host.front() != '.' && std::ranges::all_of(host, host_char) &&
                                 dot != std::string_view::npos && host.size() - dot - 1 >= 2 &&
                                 std::ranges::all_of(host.substr(dot + 1), [](char c) {
                                     return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
                                 });
    return looks_like_host ? "https://" + std::string(text) : std::string(text);
}

media_service_t::media_service_t(media::source_registry_t& registry, worker_pool_t& pool, task_queue_t& main,
                                 context_factory_t context_factory)
    : m_registry(registry), m_pool(pool), m_main(main), m_context_factory(std::move(context_factory)) {}

media_service_t::~media_service_t() {
    *m_alive = false;
}

template <typename result_type>
std::shared_ptr<cancel_source_t> media_service_t::run(std::function<result_type(const cancel_token_t&)> job,
                                                      std::function<void(result_type)> callback) {
    auto cancel = std::make_shared<cancel_source_t>();
    m_pool.submit([job = std::move(job), callback = std::move(callback), cancel, main = &m_main,
                   alive = m_alive]() mutable {
        if (cancel->cancelled()) {
            return;
        }
        auto result = job(cancel->token());
        main->post([callback = std::move(callback), result = std::move(result), cancel, alive]() mutable {
            // Отменённые операции не доставляют результат (их инициатор уже не ждёт).
            if (*alive && !cancel->cancelled()) {
                callback(std::move(result));
            }
        });
    });
    return cancel;
}

std::shared_ptr<cancel_source_t> media_service_t::resolve_input(std::string input, items_callback_t callback) {
    using result_type = result_t<std::vector<media_item_t>>;
    input = normalize_link(input);
    media::source_t* source = m_registry.match(input);
    if (!source) {
        callback(make_error(errc_t::unsupported, "ссылка не распознана ни одним источником"));
        return std::make_shared<cancel_source_t>();
    }
    auto ctx = m_context_factory(*source);
    return run<result_type>(
        [source, input = std::move(input), ctx](const cancel_token_t& token) mutable -> result_type {
            ctx.m_cancel = token;
            return source->resolve_input(input, ctx);
        },
        std::move(callback));
}

std::optional<media_item_t> media_service_t::quick_item(std::string_view input) const {
    const std::string link = normalize_link(input);
    const media::source_t* source = m_registry.match(link);
    return source ? source->quick_item(link) : std::nullopt;
}

std::shared_ptr<cancel_source_t> media_service_t::skip_segments(media_item_t item, segments_callback_t callback) {
    using result_type = result_t<std::vector<media::skip_segment_t>>;
    media::source_t* source = m_registry.find(item.m_source);
    if (!source || !source->info().m_caps.has(media::capability_t::skip_segments)) {
        callback(make_error(errc_t::unsupported, "источник не знает отрезков для пропуска"));
        return std::make_shared<cancel_source_t>();
    }
    auto ctx = m_context_factory(*source);
    return run<result_type>(
        [source, item = std::move(item), ctx](const cancel_token_t& token) mutable -> result_type {
            ctx.m_cancel = token;
            return source->skip_segments(item, ctx);
        },
        std::move(callback));
}

std::shared_ptr<cancel_source_t> media_service_t::resolve_thumbnail(media_item_t item, thumbnail_callback_t callback) {
    using result_type = result_t<std::string>;
    media::source_t* source = m_registry.find(item.m_source);
    if (!source || !source->info().m_caps.has(media::capability_t::lazy_thumbnail)) {
        callback(std::string{});
        return std::make_shared<cancel_source_t>();
    }
    auto ctx = m_context_factory(*source);
    return run<result_type>(
        [source, item = std::move(item), ctx](const cancel_token_t& token) mutable -> result_type {
            ctx.m_cancel = token;
            return source->resolve_thumbnail(item, ctx);
        },
        std::move(callback));
}

std::shared_ptr<cancel_source_t> media_service_t::search(std::string source_id, std::string query, size_t limit,
                                                         items_callback_t callback) {
    using result_type = result_t<std::vector<media_item_t>>;
    media::source_t* source = m_registry.find(source_id);
    if (!source || !source->info().m_caps.has(media::capability_t::search)) {
        callback(make_error(errc_t::unsupported, "источник не поддерживает поиск"));
        return std::make_shared<cancel_source_t>();
    }
    auto ctx = m_context_factory(*source);
    return run<result_type>(
        [source, query = std::move(query), limit, ctx](const cancel_token_t& token) mutable -> result_type {
            ctx.m_cancel = token;
            return source->search(query, limit, ctx);
        },
        std::move(callback));
}

std::shared_ptr<cancel_source_t> media_service_t::resolve_playback(media_item_t item,
                                                                   media::playback_preferences_t prefs,
                                                                   playback_callback_t callback) {
    using result_type = result_t<media::playback_request_t>;
    media::source_t* source = m_registry.find(item.m_source);
    if (!source) {
        callback(make_error(errc_t::unsupported,
                            std::format("источник «{}» не поддерживается этой версией приложения", item.m_source)));
        return std::make_shared<cancel_source_t>();
    }
    auto ctx = m_context_factory(*source);
    return run<result_type>(
        [source, item = std::move(item), prefs = std::move(prefs), ctx](const cancel_token_t& token) mutable
            -> result_type {
            ctx.m_cancel = token;
            return source->resolve_playback(item, prefs, ctx);
        },
        std::move(callback));
}

void media_service_t::invalidate(const media_item_t& item) {
    if (media::source_t* source = m_registry.find(item.m_source)) {
        source->invalidate(item);
    }
}

} // namespace ph::client
