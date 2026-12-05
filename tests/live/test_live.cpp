#include "live/bitstream.hpp"
#include "live/codec.hpp"
#include "live/frame_assembler.hpp"
#include "live/rate_control.hpp"
#include "live/sender.hpp"
#include "media/byte_pipe.hpp"

#include <doctest/doctest.h>

#include <array>
#include <thread>

using namespace ph::live;

namespace {

std::vector<std::byte> bytes(std::initializer_list<int> values) {
    std::vector<std::byte> out;
    for (const int v : values) {
        out.push_back(static_cast<std::byte>(v));
    }
    return out;
}

encoder_desc_t encoder(video_codec_t codec, std::string name, bool hardware) {
    encoder_desc_t e;
    e.m_codec = codec;
    e.m_name = std::move(name);
    e.m_hardware = hardware;
    return e;
}

const std::vector<encoder_desc_t> k_mac_encoders = {
    encoder(video_codec_t::hevc, "hevc_videotoolbox", true),
    encoder(video_codec_t::h264, "h264_videotoolbox", true),
    encoder(video_codec_t::av1, "libsvtav1", false),
    encoder(video_codec_t::hevc, "libx265", false),
    encoder(video_codec_t::h264, "libx264", false),
};

} // namespace

TEST_CASE("live bitstream: keyframes of each codec are recognised") {
    // H.264: SPS, PPS, IDR — опорный; одиночный P-кадр — нет.
    CHECK(is_keyframe(video_codec_t::h264, bytes({0, 0, 0, 1, 0x67, 1, 0, 0, 1, 0x68, 2, 0, 0, 1, 0x65, 3})));
    CHECK_FALSE(is_keyframe(video_codec_t::h264, bytes({0, 0, 0, 1, 0x41, 9, 9})));
    // HEVC: IDR_W_RADL (19) и CRA (21) — опорные; TRAIL_R (1) — нет.
    CHECK(is_keyframe(video_codec_t::hevc, bytes({0, 0, 1, 19 << 1, 1, 7})));
    CHECK(is_keyframe(video_codec_t::hevc, bytes({0, 0, 1, 21 << 1, 1, 7})));
    CHECK_FALSE(is_keyframe(video_codec_t::hevc, bytes({0, 0, 1, 1 << 1, 1, 7})));
    // AV1: временной разделитель, затем заголовок последовательности — опорный.
    CHECK(is_keyframe(video_codec_t::av1, bytes({0x12, 0x00, 0x0A, 0x01, 0x00})));
    // Только кадр (OBU_FRAME, тип 6) — нет; длина за пределами данных — не опорный и без выхода за границу.
    CHECK_FALSE(is_keyframe(video_codec_t::av1, bytes({0x12, 0x00, 0x32, 0x02, 0x10, 0x20})));
    CHECK_FALSE(is_keyframe(video_codec_t::av1, bytes({0x32, 0x7F, 0x01})));
    CHECK_FALSE(is_keyframe(video_codec_t::h264, {}));
}

TEST_CASE("live codec: names round-trip and unknown names are rejected") {
    for (const auto codec : k_all_codecs) {
        CHECK(parse_codec(to_string(codec)) == codec);
    }
    CHECK_FALSE(parse_codec("vp9"));
    CHECK(parse_codec_preference("auto") == codec_preference_t::automatic);
    CHECK(parse_codec_preference(to_string(codec_preference_t::hevc)) == codec_preference_t::hevc);
}

TEST_CASE("live codec: choice prefers hardware on both sides and reuses running encoders") {
    const std::vector<decode_cap_t> hw_all = {{video_codec_t::av1, true}, {video_codec_t::hevc, true},
                                              {video_codec_t::h264, true}};
    const std::vector<decode_cap_t> sw_hevc = {{video_codec_t::hevc, false}, {video_codec_t::h264, true}};
    const std::vector<decode_cap_t> only_h264 = {{video_codec_t::h264, false}};

    SUBCASE("automatic: AV1 has no hardware encoder here, so HEVC is used") {
        const auto c = choose_codec(codec_preference_t::automatic, "", true, k_mac_encoders, hw_all, {});
        REQUIRE(c);
        CHECK(c->m_codec == video_codec_t::hevc);
        CHECK(c->m_encoder.m_name == "hevc_videotoolbox");
    }
    SUBCASE("viewer decodes HEVC only in software: H.264 hardware path wins") {
        const auto c = choose_codec(codec_preference_t::automatic, "", true, k_mac_encoders, sw_hevc, {});
        REQUIRE(c);
        CHECK(c->m_codec == video_codec_t::h264);
    }
    SUBCASE("a running encoder that the viewer decodes in hardware is reused") {
        const auto c = choose_codec(codec_preference_t::automatic, "", true, k_mac_encoders, hw_all,
                                    {video_codec_t::h264});
        REQUIRE(c);
        CHECK(c->m_codec == video_codec_t::h264);
    }
    SUBCASE("explicit codec the viewer cannot decode falls back to automatic") {
        const auto c = choose_codec(codec_preference_t::av1, "", true, k_mac_encoders, only_h264, {});
        REQUIRE(c);
        CHECK(c->m_codec == video_codec_t::h264);
    }
    SUBCASE("explicit software encoder selects its codec") {
        const auto c = choose_codec(codec_preference_t::automatic, "libsvtav1", true, k_mac_encoders, hw_all, {});
        REQUIRE(c);
        CHECK(c->m_codec == video_codec_t::av1);
        CHECK(c->m_encoder.m_name == "libsvtav1");
    }
    SUBCASE("software forbidden and no hardware encoder for any decodable codec: no choice") {
        const std::vector<encoder_desc_t> software_only = {encoder(video_codec_t::h264, "libx264", false)};
        CHECK_FALSE(choose_codec(codec_preference_t::automatic, "", false, software_only, hw_all, {}));
        CHECK(choose_codec(codec_preference_t::automatic, "", true, software_only, hw_all, {}));
    }
    SUBCASE("viewer without decoders: no choice") {
        CHECK_FALSE(choose_codec(codec_preference_t::automatic, "", true, k_mac_encoders, {}, {}));
    }
}

TEST_CASE("live codec: automatic bitrate grows with size and frame rate, has a lower bound") {
    const auto h264_1080 = auto_bitrate(video_codec_t::h264, 1920, 1080, 60, false);
    CHECK(auto_bitrate(video_codec_t::hevc, 1920, 1080, 60, false) < h264_1080);
    CHECK(auto_bitrate(video_codec_t::av1, 1920, 1080, 60, false) <
          auto_bitrate(video_codec_t::hevc, 1920, 1080, 60, false));
    CHECK(auto_bitrate(video_codec_t::h264, 3840, 2160, 60, false) > h264_1080);
    CHECK(auto_bitrate(video_codec_t::h264, 5120, 1440, 60, false) > h264_1080); // сверхширокий
    CHECK(auto_bitrate(video_codec_t::h264, 1920, 1080, 30, false) < h264_1080);
    CHECK(auto_bitrate(video_codec_t::h264, 1920, 1080, 60, true) > h264_1080);
    CHECK(auto_bitrate(video_codec_t::h264, 16, 16, 1, false) == 300'000);
}

TEST_CASE("live sender: outgoing estimate is per viewer with overhead") {
    CHECK(sender_t::estimate_outgoing(10'000'000, 128'000, 0) == 0);
    const auto one = sender_t::estimate_outgoing(10'000'000, 128'000, 1);
    CHECK(one > 10'128'000);
    CHECK(one < 11'500'000);
    CHECK(sender_t::estimate_outgoing(10'000'000, 128'000, 3) == one * 3);
}

TEST_CASE("live assembler: frames are released whole and in order") {
    frame_assembler_t<int> a;
    // Кадр 1: пакеты 10, 11 (маркер); кадр 2: 12 (маркер). Пакет 11 приходит после 12.
    a.push(10, 1000, false, 10, 0);
    a.push(12, 2000, true, 12, 1000);
    CHECK(a.take_frames().empty());
    a.push(11, 1000, true, 11, 2000);
    const auto frames = a.take_frames();
    REQUIRE(frames.size() == 2);
    CHECK(frames[0] == std::vector<int>{10, 11});
    CHECK(frames[1] == std::vector<int>{12});
    CHECK(a.stats().m_lost == 0);
    CHECK_FALSE(a.take_keyframe_request());
}

TEST_CASE("live assembler: missing packet is NACKed, recovered, and given up after the wait limit") {
    assembler_config_t config;
    frame_assembler_t<int> a(config);
    a.push(100, 1, true, 100, 0);
    a.push(102, 2, false, 102, 1000);
    a.push(103, 2, true, 103, 2000);
    CHECK(a.take_frames().size() == 1);
    // Пока не прошло время на переупорядочение — повтор не запрашивается.
    CHECK(a.take_nacks(2000, 10'000).empty());
    auto nacks = a.take_nacks(1000 + config.m_reorder_grace_us, 10'000);
    REQUIRE(nacks.size() == 1);
    CHECK(nacks[0] == 101);
    // Повторный запрос — не раньше интервала.
    CHECK(a.take_nacks(1000 + config.m_reorder_grace_us + 1000, 10'000).empty());

    SUBCASE("recovered") {
        a.push(101, 2, false, 101, 30'000);
        const auto frames = a.take_frames();
        REQUIRE(frames.size() == 1);
        CHECK(frames[0] == std::vector<int>{101, 102, 103});
        CHECK(a.stats().m_recovered == 1);
        CHECK(a.stats().m_lost == 0);
    }
    SUBCASE("lost") {
        a.poll(1000 + config.m_max_wait_us);
        CHECK(a.take_frames().empty()); // неполный кадр декодеру не отдаётся
        CHECK(a.stats().m_lost == 1);
        CHECK(a.take_keyframe_request());
        // Следующий целый кадр проходит.
        a.push(104, 3, true, 104, config.m_max_wait_us + 2000);
        const auto frames = a.take_frames();
        REQUIRE(frames.size() == 1);
        CHECK(frames[0] == std::vector<int>{104});
        // Опоздавший пакет не ломает сборку.
        a.push(101, 2, false, 101, config.m_max_wait_us + 3000);
        CHECK(a.stats().m_late == 1);
        CHECK(a.take_frames().empty());
    }
}

TEST_CASE("live assembler: lost frame tail does not drop the next whole frame") {
    assembler_config_t config;
    frame_assembler_t<int> a(config);
    a.push(1, 10, false, 1, 0);
    // Пакет 2 (маркер кадра 10) потерян; 3 — целый кадр 20.
    a.push(3, 20, true, 3, 1000);
    a.poll(1000 + config.m_max_wait_us);
    const auto frames = a.take_frames();
    REQUIRE(frames.size() == 1);
    CHECK(frames[0] == std::vector<int>{3});
    CHECK(a.stats().m_dropped_frames == 1);
}

TEST_CASE("live assembler: sequence numbers wrap around") {
    frame_assembler_t<int> a;
    a.push(65534, 1, true, 1, 0);
    a.push(65535, 2, true, 2, 0);
    a.push(0, 3, true, 3, 0);
    a.push(1, 4, true, 4, 0);
    CHECK(a.take_frames().size() == 4);
    CHECK(a.stats().m_lost == 0);
}

TEST_CASE("live bandwidth: queueing delay lowers the estimate, a clean link raises it") {
    bandwidth_config_t config;
    config.m_start_bps = 8'000'000;
    SUBCASE("overuse") {
        bandwidth_estimator_t e(config);
        int64_t arrival = 0;
        for (int i = 0; i < 120; ++i) {
            const int64_t capture = i * 16'667;
            arrival = capture + i * 3'000; // каждая следующая задержка на 3 мс больше
            e.on_bytes(arrival, 15'000);
            e.on_frame(arrival, capture);
            e.update(arrival);
        }
        CHECK(e.usage() == bandwidth_usage_t::overuse);
        CHECK(e.estimate_bps() < config.m_start_bps);
    }
    SUBCASE("clean link at the estimate grows") {
        bandwidth_estimator_t e(config);
        int64_t now = 0;
        for (int i = 0; i < 300; ++i) {
            now = i * 16'667;
            e.on_bytes(now, 17'000); // ≈ 8.2 Мбит/с
            e.on_frame(now, now);
            e.update(now);
        }
        CHECK(e.usage() == bandwidth_usage_t::normal);
        CHECK(e.estimate_bps() > config.m_start_bps);
    }
    SUBCASE("heavy loss lowers the estimate") {
        bandwidth_estimator_t e(config);
        e.on_loss(0, 100, 30);
        e.update(1'000'000);
        CHECK(e.estimate_bps() < config.m_start_bps);
        CHECK(e.loss_ratio() > 0.1);
    }
}

TEST_CASE("live latency: speeds up when behind, resyncs when far behind") {
    latency_controller_t c;
    auto d = c.update(0, 60, 20, 2);
    CHECK(d.m_speed == 1.0);
    CHECK_FALSE(d.m_resync);
    d = c.update(100'000, 400, 20, 2);
    CHECK(d.m_speed > 1.0);
    CHECK(d.m_speed <= 1.08 + 1e-9);
    // Далеко позади дольше m_resync_after_us — перезапуск с опорного кадра.
    bool resync = false;
    for (int64_t t = 200'000; t <= 3'000'000; t += 100'000) {
        resync |= c.update(t, 3000, 20, 2).m_resync;
    }
    CHECK(resync);
}

TEST_CASE("live latency: a playback stall at minimum latency sets an output floor") {
    latency_controller_t c;
    // Устройство вывода держит ≈300 мс: ускоренный плеер опускается до 300 и встаёт (скачок).
    int64_t t = 0;
    double latency = 500;
    for (; t < 4'000'000; t += 100'000) {
        c.update(t, latency, 20, 2);
        latency = std::max(300.0, latency - 7);
    }
    CHECK(c.floor_ms() == 0);
    const auto d = c.update(t, 600, 20, 2);
    CHECK(c.floor_ms() == doctest::Approx(340));
    CHECK(d.m_target_ms == doctest::Approx(340));
    CHECK(d.m_speed > 1.0); // 600 > цели: догоняем, но только до границы
    // Скачок сразу после остановки (позиция ещё неустойчива) — не новая остановка.
    c.update(t + 100'000, 560, 20, 2);
    c.update(t + 200'000, 760, 20, 2);
    CHECK(c.floor_ms() == doctest::Approx(340));
    // Граница переносится в новый контроллер и медленно снижается без остановок.
    latency_controller_t next;
    next.set_floor_ms(c.floor_ms());
    CHECK(next.update(0, 340, 20, 2).m_target_ms == doctest::Approx(340));
    for (int64_t u = 100'000; u <= 11'000'000; u += 100'000) {
        next.update(u, 340, 20, 2);
    }
    CHECK(next.floor_ms() < 340);
    CHECK(next.floor_ms() > 300);
}

TEST_CASE("live latency: a jump while not at minimum latency is not a stall") {
    latency_controller_t c;
    int64_t t = 0;
    // Задержка колеблется 300…400 мс; скачок от верхнего значения — сеть, а не опустевший буфер.
    for (; t < 4'000'000; t += 100'000) {
        c.update(t, (t / 100'000) % 2 == 0 ? 300 : 400, 20, 2);
    }
    c.update(t, 400, 20, 2);
    c.update(t + 100'000, 700, 20, 2);
    CHECK(c.floor_ms() == 0);
}

TEST_CASE("byte pipe: bounded, never blocks the writer, reader sees close and cancel") {
    ph::media::byte_pipe_t pipe(4096);
    std::array<uint8_t, 3000> chunk{};
    chunk.fill(7);
    CHECK(pipe.write(chunk.data(), chunk.size()));
    CHECK_FALSE(pipe.write(chunk.data(), chunk.size())); // переполнение — отказ, а не ожидание
    std::array<uint8_t, 8192> out{};
    CHECK(pipe.read(out.data(), out.size()) == 3000);
    CHECK(out[2999] == 7);
    // Кольцевой буфер: запись через границу.
    CHECK(pipe.write(chunk.data(), chunk.size()));
    CHECK(pipe.read(out.data(), 1000) == 1000);
    CHECK(pipe.read(out.data(), out.size()) == 2000);

    std::thread reader([&] {
        std::array<uint8_t, 16> buf{};
        CHECK(pipe.read(buf.data(), buf.size()) == 5);
        CHECK(pipe.read(buf.data(), buf.size()) == 0); // закрыт и пуст
    });
    const uint8_t five[5] = {1, 2, 3, 4, 5};
    CHECK(pipe.write(five, 5));
    // Закрыть после того, как читатель забрал данные.
    while (pipe.buffered() > 0) {
        std::this_thread::yield();
    }
    pipe.close();
    reader.join();

    ph::media::byte_pipe_t cancelled(4096);
    std::thread waiter([&] {
        uint8_t b = 0;
        CHECK(cancelled.read(&b, 1) == -1);
    });
    cancelled.cancel();
    waiter.join();
    CHECK_FALSE(cancelled.write(five, 5));
}
