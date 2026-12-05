#include "room/service.hpp"

#include "core/strings.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <charconv>
#include <format>
#include <stdexcept>
#include <vector>

namespace ph::room {

namespace {

constexpr int k_pbkdf2_iterations = 20'000;
constexpr size_t k_salt_bytes = 16;
constexpr size_t k_hash_bytes = 32;

std::string to_hex(const unsigned char* data, size_t size) {
    static constexpr char k_digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out.push_back(k_digits[data[i] >> 4]);
        out.push_back(k_digits[data[i] & 0x0F]);
    }
    return out;
}

std::vector<unsigned char> random_bytes(size_t count) {
    std::vector<unsigned char> bytes(count);
    if (RAND_bytes(bytes.data(), static_cast<int>(count)) != 1) {
        throw std::runtime_error("RAND_bytes failed");
    }
    return bytes;
}

std::string derive(std::string_view password, std::string_view salt_hex, int iterations) {
    unsigned char out[k_hash_bytes];
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                          reinterpret_cast<const unsigned char*>(salt_hex.data()), static_cast<int>(salt_hex.size()),
                          iterations, EVP_sha256(), static_cast<int>(sizeof(out)), out) != 1) {
        throw std::runtime_error("PBKDF2 failed");
    }
    return to_hex(out, sizeof(out));
}

bool constant_time_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

} // namespace

crypto_t make_openssl_crypto() {
    crypto_t crypto;
    crypto.m_random_hex = [](size_t bytes) {
        const auto data = random_bytes(bytes);
        return to_hex(data.data(), data.size());
    };
    // Формат: pbkdf2-sha256$<итерации>$<соль hex>$<хеш hex>
    crypto.m_hash_password = [](std::string_view password) {
        const auto salt = random_bytes(k_salt_bytes);
        const std::string salt_hex = to_hex(salt.data(), salt.size());
        return std::format("pbkdf2-sha256${}${}${}", k_pbkdf2_iterations, salt_hex,
                           derive(password, salt_hex, k_pbkdf2_iterations));
    };
    crypto.m_verify_password = [](std::string_view password, std::string_view stored) {
        const auto parts = str::split(stored, '$');
        if (parts.size() != 4 || parts[0] != "pbkdf2-sha256") {
            return false;
        }
        int iterations = 0;
        const auto [ptr, ec] = std::from_chars(parts[1].data(), parts[1].data() + parts[1].size(), iterations);
        if (ec != std::errc() || iterations <= 0 || iterations > 10'000'000) {
            return false;
        }
        return constant_time_equal(derive(password, parts[2], iterations), parts[3]);
    };
    crypto.m_constant_time_equal = constant_time_equal;
    crypto.m_hash_token = [](std::string_view token) {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int size = 0;
        if (EVP_Digest(token.data(), token.size(), digest, &size, EVP_sha256(), nullptr) != 1) {
            throw std::runtime_error("SHA-256 failed");
        }
        return to_hex(digest, size);
    };
    crypto.m_hmac_sha1_base64 = [](std::string_view key, std::string_view data) {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int size = 0;
        if (!HMAC(EVP_sha1(), key.data(), static_cast<int>(key.size()), reinterpret_cast<const unsigned char*>(data.data()),
                  data.size(), digest, &size)) {
            throw std::runtime_error("HMAC-SHA1 failed");
        }
        unsigned char encoded[64] = {};
        const int length = EVP_EncodeBlock(encoded, digest, static_cast<int>(size));
        return std::string(reinterpret_cast<const char*>(encoded), static_cast<size_t>(length));
    };
    return crypto;
}

} // namespace ph::room
