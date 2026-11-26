#pragma once

#include <boost/asio/ssl/context.hpp>

#include <memory>

namespace ph::net {

// Клиентский TLS-контекст с проверкой сертификатов по системному хранилищу
// (Keychain на macOS, ROOT-хранилище на Windows, стандартные пути OpenSSL на Linux).
std::shared_ptr<boost::asio::ssl::context> make_client_tls_context();

} // namespace ph::net
