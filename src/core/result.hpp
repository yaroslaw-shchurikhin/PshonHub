#pragma once

#include <string>
#include <utility>
#include <variant>

namespace ph {

enum class errc_t {
    invalid_argument,
    not_found,
    unsupported,
    network,
    timeout,
    cancelled,
    external_tool,
    parse,
    permission_denied,
    conflict,
    limit_exceeded,
    internal,
};

struct error_t {
    errc_t m_code = errc_t::internal;
    std::string m_message;
};

inline error_t make_error(errc_t code, std::string message) {
    return error_t{code, std::move(message)};
}

constexpr const char* errc_name(errc_t code) {
    switch (code) {
    case errc_t::invalid_argument: return "invalid_argument";
    case errc_t::not_found: return "not_found";
    case errc_t::unsupported: return "unsupported";
    case errc_t::network: return "network";
    case errc_t::timeout: return "timeout";
    case errc_t::cancelled: return "cancelled";
    case errc_t::external_tool: return "external_tool";
    case errc_t::parse: return "parse";
    case errc_t::permission_denied: return "permission_denied";
    case errc_t::conflict: return "conflict";
    case errc_t::limit_exceeded: return "limit_exceeded";
    case errc_t::internal: return "internal";
    }
    return "unknown";
}

// Минимальная замена std::expected (C++23) для C++20.
template <typename T>
class [[nodiscard]] result_t {
public:
    // Пустой результат считается ошибкой (нужен для асинхронных обработчиков).
    result_t() : m_data(std::in_place_index<1>, error_t{errc_t::internal, "uninitialized result"}) {}
    result_t(T value) : m_data(std::in_place_index<0>, std::move(value)) {}
    result_t(error_t error) : m_data(std::in_place_index<1>, std::move(error)) {}

    bool ok() const noexcept { return m_data.index() == 0; }
    explicit operator bool() const noexcept { return ok(); }

    T& value() & { return std::get<0>(m_data); }
    const T& value() const& { return std::get<0>(m_data); }
    T&& value() && { return std::get<0>(std::move(m_data)); }

    const error_t& error() const { return std::get<1>(m_data); }

    T* operator->() { return &value(); }
    const T* operator->() const { return &value(); }
    T& operator*() & { return value(); }
    const T& operator*() const& { return value(); }

private:
    std::variant<T, error_t> m_data;
};

template <>
class [[nodiscard]] result_t<void> {
public:
    result_t() = default;
    result_t(error_t error) : m_error(std::move(error)), m_ok(false) {}

    bool ok() const noexcept { return m_ok; }
    explicit operator bool() const noexcept { return m_ok; }
    const error_t& error() const { return m_error; }

private:
    error_t m_error;
    bool m_ok = true;
};

using status_t = result_t<void>;

} // namespace ph
