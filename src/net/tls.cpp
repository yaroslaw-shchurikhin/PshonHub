#include "net/tls.hpp"

#include "core/log.hpp"

#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <array>
#include <filesystem>

#if defined(_WIN32)
#include <windows.h>
#include <wincrypt.h>
#elif defined(__APPLE__)
#include <Security/Security.h>
#endif

namespace ph::net {

namespace {

constexpr std::string_view k_log = "tls";

size_t load_platform_roots(X509_STORE* store) {
    size_t count = 0;
#if defined(_WIN32)
    HCERTSTORE system_store = CertOpenSystemStoreW(0, L"ROOT");
    if (!system_store) {
        return 0;
    }
    PCCERT_CONTEXT context = nullptr;
    while ((context = CertEnumCertificatesInStore(system_store, context)) != nullptr) {
        const unsigned char* data = context->pbCertEncoded;
        X509* cert = d2i_X509(nullptr, &data, static_cast<long>(context->cbCertEncoded));
        if (cert) {
            if (X509_STORE_add_cert(store, cert) == 1) {
                ++count;
            }
            X509_free(cert);
        }
    }
    CertCloseStore(system_store, 0);
#elif defined(__APPLE__)
    CFArrayRef anchors = nullptr;
    if (SecTrustCopyAnchorCertificates(&anchors) == errSecSuccess && anchors) {
        const CFIndex n = CFArrayGetCount(anchors);
        for (CFIndex i = 0; i < n; ++i) {
            auto cert_ref = static_cast<SecCertificateRef>(const_cast<void*>(CFArrayGetValueAtIndex(anchors, i)));
            CFDataRef der = SecCertificateCopyData(cert_ref);
            if (!der) {
                continue;
            }
            const unsigned char* data = CFDataGetBytePtr(der);
            X509* cert = d2i_X509(nullptr, &data, CFDataGetLength(der));
            if (cert) {
                if (X509_STORE_add_cert(store, cert) == 1) {
                    ++count;
                }
                X509_free(cert);
            }
            CFRelease(der);
        }
        CFRelease(anchors);
    }
#else
    (void)store;
    static constexpr std::array k_bundles = {
        "/etc/ssl/certs/ca-certificates.crt", // Debian/Ubuntu/Arch
        "/etc/pki/tls/certs/ca-bundle.crt",   // Fedora/RHEL
        "/etc/ssl/ca-bundle.pem",             // openSUSE
        "/etc/ssl/cert.pem",                  // Alpine
    };
    for (const char* path : k_bundles) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && X509_STORE_load_file(store, path) == 1) {
            ++count;
            break;
        }
    }
#endif
    return count;
}

} // namespace

std::shared_ptr<boost::asio::ssl::context> make_client_tls_context() {
    namespace ssl = boost::asio::ssl;
    auto ctx = std::make_shared<ssl::context>(ssl::context::tls_client);
    ctx->set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::no_sslv3 |
                     ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);
    ctx->set_verify_mode(ssl::verify_peer);
    boost::system::error_code ec;
    ctx->set_default_verify_paths(ec);
    const size_t loaded = load_platform_roots(SSL_CTX_get_cert_store(ctx->native_handle()));
    log::debug(k_log, "loaded {} platform root certificates", loaded);
    return ctx;
}

} // namespace ph::net
