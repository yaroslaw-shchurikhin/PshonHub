#include "platform/capture/wasapi_silence.hpp"
#include "core/time.hpp"
#include "live/bitstream.hpp"
#include "live/codec.hpp"
#include "live/frame_assembler.hpp"
#include "live/rate_control.hpp"
#include "live/receiver.hpp"
#include "live/sender.hpp"
#include "live/video_encoder.hpp"
#include "media/byte_pipe.hpp"

#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <future>
#include <semaphore>
#include <cstdint>
#include <memory>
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

TEST_CASE("live latency: waiting for new frames is neither lag nor a stall") {
    latency_controller_t c;
    int64_t t = 0;
    // Плеер догоняет: задержка выше цели, скорость повышена.
    for (; t < 4'000'000; t += 100'000) {
        c.update(t, 600, 20, 2);
    }
    CHECK(c.update(t, 600, 20, 2).m_speed > 1.0);
    // Экран автора не меняется 10 с: плеер показал последний кадр и ждёт.
    for (int64_t end = t + 10'000'000; t < end; t += 100'000) {
        const auto d = c.hold();
        CHECK(d.m_speed == 1.0);
        CHECK_FALSE(d.m_resync);
    }
    // Картинка снова меняется: задержка от нового кадра — не остановка и не повод перезапускать.
    const auto d = c.update(t, 250, 20, 2);
    CHECK_FALSE(d.m_resync);
    CHECK(c.floor_ms() == 0);
}

namespace {

struct test_frame_t {
    std::shared_ptr<std::vector<uint8_t>> m_pixels;
    ph::capture::video_frame_t m_frame;
};

test_frame_t bgra_frame(int w, int h, int64_t capture_us, uint8_t seed) {
    test_frame_t f;
    f.m_pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(w) * h * 4);
    uint32_t x = 2463534242u + seed;
    for (auto& b : *f.m_pixels) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        b = static_cast<uint8_t>(x);
    }
    auto& fr = f.m_frame;
    fr.m_capture_us = capture_us;
    fr.m_width = w;
    fr.m_height = h;
    fr.m_format = ph::capture::pixel_format_t::bgra;
    fr.m_storage = ph::capture::frame_storage_t::cpu;
    fr.m_full_range = true;
    fr.m_cpu.m_format = ph::capture::pixel_format_t::bgra;
    fr.m_cpu.m_planes[0] = f.m_pixels->data();
    fr.m_cpu.m_strides[0] = w * 4;
    fr.m_hold = f.m_pixels;
    return f;
}

} // namespace

TEST_CASE("live sender: unchanged capture frames are recognised and skipped") {
    sender_t sender(sender_config_t{}, sender_t::callbacks_t{});
    // Секунда статичного экрана: новым считается только первый кадр.
    const auto still = bgra_frame(64, 32, 0, 1);
    for (int i = 0; i <= 60; ++i) {
        auto f = still;
        f.m_frame.m_capture_us = 1'000'000 + i * 16'667;
        // Копия пикселей: совпадение должно определяться по содержимому, а не по адресу буфера.
        f.m_pixels = std::make_shared<std::vector<uint8_t>>(*still.m_pixels);
        f.m_frame.m_cpu.m_planes[0] = f.m_pixels->data();
        f.m_frame.m_hold = f.m_pixels;
        sender.push_video(f.m_frame);
    }
    auto st = sender.stats();
    CHECK(st.m_capture_fps == doctest::Approx(61).epsilon(0.02));
    CHECK(st.m_unchanged_fps == doctest::Approx(60).epsilon(0.02));
    // Следующая секунда: в каждом кадре меняется один пиксель в последней строке.
    for (int i = 61; i <= 121; ++i) {
        auto f = still;
        f.m_pixels = std::make_shared<std::vector<uint8_t>>(*still.m_pixels);
        (*f.m_pixels)[f.m_pixels->size() - 4] = static_cast<uint8_t>(i);
        f.m_frame.m_capture_us = 1'000'000 + i * 16'667;
        f.m_frame.m_cpu.m_planes[0] = f.m_pixels->data();
        f.m_frame.m_hold = f.m_pixels;
        sender.push_video(f.m_frame);
    }
    st = sender.stats();
    CHECK(st.m_unchanged_fps == 0);
}

TEST_CASE("live encoder: x264 with capped quality spends little on a still picture and keeps the cap") {
    encoder_config_t config;
    config.m_encoder.m_name = "libx264";
    config.m_encoder.m_codec = video_codec_t::h264;
    config.m_encoder.m_dynamic_bitrate = true;
    config.m_fps = 30;
    config.m_bitrate = 2'000'000;
    const auto first = bgra_frame(320, 180, 0, 7);
    auto opened = video_encoder_t::open(config, first.m_frame);
    if (!opened) {
        MESSAGE("libx264 is not available: " << opened.error().m_message);
        return;
    }
    auto& encoder = **opened;
    CHECK(encoder.capped_quality());
    std::vector<encoded_frame_t> out;
    const auto encode_bytes = [&](int from, int count, bool noise) {
        size_t total = 0;
        for (int i = from; i < from + count; ++i) {
            auto f = noise ? bgra_frame(320, 180, i * 33'333, static_cast<uint8_t>(i)) : first;
            f.m_frame.m_capture_us = i * 33'333;
            out.clear();
            REQUIRE(encoder.encode(f.m_frame, i == 0, out));
            for (const auto& e : out) {
                total += e.m_data->size();
            }
        }
        return total;
    };
    // Опорный кадр, затем 2 с той же картинки: доли процента от потолка (постоянный битрейт тратил
    // бы все 500 КБ; CRF ещё немного уточняет шумную текстуру).
    encode_bytes(0, 1, false);
    const size_t still = encode_bytes(1, 60, false);
    CHECK(still < 50'000);
    // Шум меняется целиком: качество недостижимо, расход упирается в потолок 2 Мбит/с
    // (после буфера 0,5 с, накопленного на статичной картинке).
    encode_bytes(61, 15, true);
    const size_t noise = encode_bytes(76, 60, true);
    CHECK(noise > 400'000);
    CHECK(noise < 2'000'000 / 8 * 2 * 110 / 100);
    // Потолок снижен на ходу (оценка канала зрителя упала): после буфера 0,5 с — не выше 300 кбит/с.
    REQUIRE(encoder.set_bitrate(300'000));
    encode_bytes(136, 15, true);
    const size_t capped = encode_bytes(151, 60, true);
    CHECK(capped < 300'000 / 8 * 2 * 115 / 100);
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

TEST_CASE("live assembler: packet, byte and gap limits preserve the next complete frame") {
    assembler_config_t config;
    config.m_max_packets = 3;
    config.m_max_bytes = 12;
    frame_assembler_t<int> assembler(config);

    SUBCASE("a marker at the exact limit is accepted") {
        assembler.push(1, 10, false, 1, 0);
        assembler.push(2, 10, false, 2, 1);
        assembler.push(3, 10, true, 3, 2);
        CHECK(assembler.retained_slots() == config.m_max_packets);
        CHECK(assembler.retained_bytes() == config.m_max_bytes);
        CHECK(assembler.take_frames() == std::vector<std::vector<int>>{{1, 2, 3}});
        CHECK(assembler.retained_bytes() == 0);
        return;
    }
    SUBCASE("unterminated frame reaches the packet limit") {
        for (uint16_t seq = 1; seq <= 8; ++seq) {
            assembler.push(seq, 10, false, seq, seq, 1);
            CHECK(assembler.retained_slots() <= config.m_max_packets);
        }
    }
    SUBCASE("one partial frame exceeds the byte limit") {
        assembler.push(1, 10, false, 1, 0, 8);
        assembler.push(2, 10, false, 2, 1, 5);
    }
    SUBCASE("a large gap is rejected before recording missing packets") {
        assembler.push(1, 10, false, 1, 0);
        assembler.push(80, 10, false, 80, 1);
        CHECK(assembler.take_nacks(100'000, 0).empty());
    }
    CHECK(assembler.retained_slots() == 0);
    CHECK(assembler.retained_bytes() == 0);
    CHECK(assembler.take_frames().empty());
    CHECK(assembler.take_keyframe_request());
    assembler.push(81, 11, false, 81, 10);
    assembler.push(82, 11, true, 82, 11);
    CHECK(assembler.take_frames() == std::vector<std::vector<int>>{{81, 82}});
}

TEST_CASE("live peer: invalid control fields leave previous stream information intact") {
    remote_info_t info;
    REQUIRE(info.apply_control({{"t", "info"}, {"w", 1280}, {"h", 720}, {"fps", 30}, {"audio", true}}));
    CHECK_FALSE(info.apply_control({{"t", "info"}, {"w", 1920}, {"h", "1080"}, {"audio", false}}));
    CHECK_FALSE(info.apply_control({{"t", "st"}, {"cap", 60}, {"bps", json_t::array()}}));
    CHECK_FALSE(info.apply_control({{"t", false}, {"w", 100}}));
    CHECK(info.m_width == 1280);
    CHECK(info.m_height == 720);
    CHECK(info.m_audio);
    CHECK(info.m_capture_fps == 0);
    REQUIRE(info.apply_control({{"t", "st"}, {"w", 1920}, {"h", 1080}, {"cap", 58}, {"bps", 4'000'000}}));
    CHECK(info.m_width == 1920);
    CHECK(info.m_capture_fps == 58);
    CHECK(info.m_target_bps == 4'000'000);
}

TEST_CASE("live peer: wrong signaling field types do not change receiver state") {
    receiver_t receiver({}, {});
    const auto before = receiver.pipe_generation();
    CHECK_NOTHROW(receiver.handle_signal({{"type", 42}}));
    CHECK_NOTHROW(receiver.handle_signal({{"type", "offer"}, {"sdp", false}}));
    CHECK(receiver.pipe_generation() == before);
    CHECK_FALSE(receiver.started());
}


TEST_CASE("live sender: tick detaches an idle group while its encoder is blocked") {
    using namespace std::chrono_literals;
    ph::capture::video_frame_t frame;
    frame.m_width = 64;
    frame.m_height = 64;
    frame.m_format = ph::capture::pixel_format_t::bgra;
    frame.m_capture_us = ph::time::steady_us();
    auto desc = encoder(video_codec_t::h264, "libx264", false);
    encoder_config_t config;
    config.m_encoder = desc;
    if (!video_encoder_t::open(config, frame)) {
        MESSAGE("libx264 unavailable on this build");
        return;
    }

    auto pixels = std::make_shared<std::array<uint8_t, 64 * 64 * 4>>();
    std::weak_ptr<const void> held = pixels;
    std::binary_semaphore entered(0);
    std::binary_semaphore resume(0);
    frame.m_storage = ph::capture::frame_storage_t::cv_pixel_buffer;
    frame.m_hold = pixels;
    frame.m_map_cpu = [ptr = pixels->data(), &entered, &resume](ph::capture::cpu_view_t& view) {
        entered.release();
        if (!resume.try_acquire_for(8s)) {
            return false;
        }
        view.m_planes[0] = ptr;
        view.m_strides[0] = 64 * 4;
        return true;
    };
    pixels.reset();

    sender_config_t sender_config;
    sender_config.m_audio = false;
    sender_config.m_caps.m_encoders = {desc};
    sender_t sender(sender_config, {});
    sender.add_viewer("viewer", {.m_decoders = {{video_codec_t::h264, false}}});
    sender.push_video(frame);
    frame.m_hold.reset();
    REQUIRE(entered.try_acquire_for(8s));
    sender.remove_viewer("viewer");
    const auto now = ph::time::steady_us();
    sender.tick(now);
    auto retirement_tick = std::async(std::launch::async, [&] { sender.tick(now + 11'000'000); });
    const auto status = retirement_tick.wait_for(1s);
    const bool frame_still_in_use = !held.expired();
    resume.release();
    retirement_tick.get();

    CHECK(status == std::future_status::ready);
    CHECK(frame_still_in_use);
    CHECK(sender.stats().m_groups.empty());
    const auto deadline = ph::time::steady_us() + 2'000'000;
    while (!held.expired() && ph::time::steady_us() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    CHECK(held.expired());
}


TEST_CASE("WASAPI: a long gap reanchors silence at current audio time") {
    constexpr int k_sample_rate = 48'000;
    int64_t timeline_us = 100'000;
    const auto before = ph::capture::wasapi_silence(200'000, false, k_sample_rate, timeline_us);
    CHECK(before.m_capture_us == 100'000);
    CHECK(before.m_frames * 2 * sizeof(float) == 38'400);
    CHECK(timeline_us == 200'000);
    const auto gap = ph::capture::wasapi_silence(60'200'000, false, k_sample_rate, timeline_us);
    CHECK(gap.m_frames == 0);
    CHECK(timeline_us == 60'200'000);
    const auto after = ph::capture::wasapi_silence(60'250'000, false, k_sample_rate, timeline_us);
    CHECK(after.m_capture_us == 60'200'000);
    CHECK(after.m_frames == 2400);
    CHECK(timeline_us == 60'250'000);
}
