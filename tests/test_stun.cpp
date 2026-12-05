#include "net/stun.hpp"

#include <doctest/doctest.h>

using namespace ph::net;

namespace {

std::vector<uint8_t> request(const stun::transaction_id_t& id, uint16_t type = 0x0001) {
    std::vector<uint8_t> out = {static_cast<uint8_t>(type >> 8), static_cast<uint8_t>(type), 0, 0, 0x21, 0x12, 0xA4, 0x42};
    out.insert(out.end(), id.begin(), id.end());
    return out;
}

} // namespace

TEST_CASE("stun: binding request is answered with the XOR-mapped address") {
    const stun::transaction_id_t id = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    const auto parsed = stun::parse_binding_request(request(id));
    REQUIRE(parsed);
    CHECK(*parsed == id);

    stun::address_t v4;
    v4.m_bytes = {203, 0, 113, 7};
    v4.m_port = 50'000;
    const auto response = stun::make_binding_response(id, v4);
    CHECK(response.size() == 32);
    const auto mapped = stun::parse_binding_response(response, id);
    REQUIRE(mapped);
    CHECK_FALSE(mapped->m_ipv6);
    CHECK(mapped->m_port == 50'000);
    CHECK(mapped->m_bytes[0] == 203);
    CHECK(mapped->m_bytes[3] == 7);

    stun::address_t v6;
    v6.m_ipv6 = true;
    v6.m_bytes = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x42};
    v6.m_port = 3478;
    const auto mapped6 = stun::parse_binding_response(stun::make_binding_response(id, v6), id);
    REQUIRE(mapped6);
    CHECK(mapped6->m_ipv6);
    CHECK(mapped6->m_bytes == v6.m_bytes);
    CHECK(mapped6->m_port == 3478);

    // Ответ на чужую транзакцию не принимается.
    stun::transaction_id_t other = id;
    other[0] = 99;
    CHECK_FALSE(stun::parse_binding_response(response, other));
}

TEST_CASE("stun: everything except a well-formed binding request is ignored") {
    const stun::transaction_id_t id{};
    CHECK_FALSE(stun::parse_binding_request({}));
    CHECK_FALSE(stun::parse_binding_request(request(id, 0x0101)));  // ответ
    CHECK_FALSE(stun::parse_binding_request(request(id, 0x0011)));  // индикация
    auto bad_cookie = request(id);
    bad_cookie[4] = 0;
    CHECK_FALSE(stun::parse_binding_request(bad_cookie));
    auto bad_length = request(id);
    bad_length[3] = 3;
    bad_length.insert(bad_length.end(), {0, 0, 0});
    CHECK_FALSE(stun::parse_binding_request(bad_length));
    auto wrong_length = request(id);
    wrong_length[3] = 8;
    CHECK_FALSE(stun::parse_binding_request(wrong_length));
    std::vector<uint8_t> huge = request(id);
    huge.resize(stun::k_max_request + 4);
    huge[2] = static_cast<uint8_t>((huge.size() - 20) >> 8);
    huge[3] = static_cast<uint8_t>(huge.size() - 20);
    CHECK_FALSE(stun::parse_binding_request(huge));
    // Запрос с атрибутами (например, SOFTWARE) допустим.
    auto with_attr = request(id);
    with_attr[3] = 8;
    with_attr.insert(with_attr.end(), {0x80, 0x22, 0, 4, 'p', 'h', 'u', 'b'});
    CHECK(stun::parse_binding_request(with_attr));
}
