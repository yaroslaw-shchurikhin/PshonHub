#include "net/sha256.hpp"

#include <openssl/evp.h>

#include <array>

namespace ph::net {

std::string sha256_hex(std::string_view data) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int size = 0;
    EVP_Digest(data.data(), data.size(), digest.data(), &size, EVP_sha256(), nullptr);
    static constexpr char k_digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (unsigned i = 0; i < size; ++i) {
        out.push_back(k_digits[digest[i] >> 4]);
        out.push_back(k_digits[digest[i] & 0x0F]);
    }
    return out;
}

} // namespace ph::net
