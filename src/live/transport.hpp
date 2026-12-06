#pragma once

#include "core/result.hpp"
#include "live/audio_encoder.hpp"
#include "live/codec.hpp"
#include "live/frame_assembler.hpp"
#include "live/video_encoder.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace rtc {
class PeerConnection;
class Track;
class DataChannel;
class PacingHandler;
} // namespace rtc

// Соединение участник↔участник: ICE (STUN/TURN), DTLS-SRTP, RTP — libdatachannel.
// Сигнализация — непрозрачные JSON-сообщения, которые пересылает сервер комнат:
// {"type":"offer"|"answer","sdp":…} и {"type":"candidates","list":[{"c":…,"mid":…}],"done":bool}.
namespace ph::live {

using json_t = nlohmann::json;

struct ice_server_t {
    std::string m_url; // stun:host:port, turn:host:port?transport=udp
    std::string m_username;
    std::string m_credential;
    bool operator==(const ice_server_t&) const = default;
};

struct transport_config_t {
    std::vector<ice_server_t> m_ice;
    bool m_relay_only = false; // только через TURN: адрес участника не виден другим
    // Локальный адрес для ICE (пусто — все интерфейсы). Проверки внутри одной машины: 127.0.0.1.
    std::string m_bind_address;
    // Диагностика: доля исходящих пакетов видео, отбрасываемых до шифрования (имитация потерь сети).
    double m_debug_loss = 0;
};

enum class peer_state_t { connecting, connected, disconnected, failed, closed };
const char* to_string(peer_state_t state);

enum class route_t { unknown, direct, relay };
const char* to_string(route_t route);

struct peer_stats_t {
    peer_state_t m_state = peer_state_t::connecting;
    route_t m_route = route_t::unknown;
    std::string m_local_type;  // host, srflx, prflx, relay
    std::string m_remote_type;
    bool m_ipv6 = false;
    int64_t m_rtt_ms = -1;     // измерено SCTP канала управления; -1 — ещё нет
    uint64_t m_bytes_sent = 0;
    uint64_t m_bytes_received = 0;
};

// Общая часть: PeerConnection, пакетная отправка кандидатов ICE, состояние.
class peer_base_t {
public:
    struct callbacks_t {
        std::function<void(json_t)> m_on_signal;      // отправить другой стороне через сервер
        std::function<void(peer_state_t)> m_on_state;
        std::function<void(const json_t&)> m_on_control; // сообщение канала управления
        std::function<void()> m_on_control_open;
    };

    virtual ~peer_base_t();
    peer_base_t(const peer_base_t&) = delete;
    peer_base_t& operator=(const peer_base_t&) = delete;

    status_t handle_signal(const json_t& message);
    // Сначала отправить локальное описание, затем накопленных кандидатов ICE.
    void flush_signals();
    void send_control(const json_t& message);
    peer_stats_t stats() const;
    peer_state_t state() const { return m_state.load(); }
    void close();

protected:
    peer_base_t(const transport_config_t& config, callbacks_t callbacks);
    void attach_control(std::shared_ptr<rtc::DataChannel> channel);
    virtual void detach_media() {}

    callbacks_t m_callbacks;
    std::shared_ptr<rtc::PeerConnection> m_pc;
    std::shared_ptr<rtc::DataChannel> m_control;
    std::atomic<bool> m_closing{false};
    std::atomic<peer_state_t> m_state{peer_state_t::connecting};
    std::mutex m_mutex;
    json_t m_pending_description;
    std::vector<json_t> m_pending_candidates;
    bool m_gathering_done = false;
    bool m_done_sent = false;
    bool m_description_sent = false;
    // Байты RTP/RTCP (обработчики дорожек могут пережить объект соединения — отсюда shared_ptr).
    std::shared_ptr<std::atomic<uint64_t>> m_media_bytes_sent = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> m_media_bytes_received = std::make_shared<std::atomic<uint64_t>>(0);
};

struct send_peer_config_t {
    std::optional<video_codec_t> m_video;
    bool m_audio = false;
    std::string m_cname;
};

// Отправитель для одного зрителя: создаёт предложение, отправляет кадры, отвечает на NACK и PLI.
class send_peer_t final : public peer_base_t {
public:
    send_peer_t(const transport_config_t& config, const send_peer_config_t& media, callbacks_t callbacks,
                std::function<void()> on_keyframe_request);
    ~send_peer_t() override;

    void start();
    bool video_open() const;
    bool audio_open() const;
    void send_video(const encoded_frame_t& frame, uint32_t rtp_timestamp);
    void send_audio(const encoded_audio_t& frame, uint32_t rtp_timestamp);
    // Скорость равномерной отправки пакетов: кадры не уходят в сеть пачкой.
    void set_pacing(int64_t bps);
    uint64_t pacing_overflows() const { return m_overflows->load(); }

private:
    send_peer_config_t m_media;
    std::shared_ptr<rtc::Track> m_video;
    std::shared_ptr<rtc::Track> m_audio;
    std::shared_ptr<rtc::PacingHandler> m_pacing;
    struct keyframe_callback_t;
    void detach_media() override;

    std::shared_ptr<keyframe_callback_t> m_keyframe_callback;
    std::shared_ptr<std::atomic<uint64_t>> m_overflows = std::make_shared<std::atomic<uint64_t>>(0);
};

struct receive_stats_t {
    uint64_t m_packets = 0;
    uint64_t m_lost = 0;
    uint64_t m_recovered = 0;
    uint64_t m_frames = 0;
    uint64_t m_dropped_frames = 0;
    uint64_t m_nacked = 0; // запрошено повторов
    double m_jitter_ms = 0;
};

// Зритель: принимает предложение, отвечает, собирает кадры (повторы, отказ от неполных кадров).
class receive_peer_t final : public peer_base_t {
public:
    struct media_callbacks_t {
        // Поток libdatachannel; данные кадра — в формате, который ждёт декодер FFmpeg.
        std::function<void(std::vector<std::byte> data, uint32_t rtp_timestamp, int64_t arrival_us)> m_on_video;
        std::function<void(std::vector<std::byte> data, uint32_t rtp_timestamp, int64_t arrival_us)> m_on_audio;
        std::function<void(int64_t arrival_us, uint32_t rtp_timestamp)> m_on_video_frame_start;
        std::function<void(int64_t arrival_us, size_t bytes)> m_on_video_bytes;
    };

    receive_peer_t(const transport_config_t& config, callbacks_t callbacks, media_callbacks_t media);
    ~receive_peer_t() override;

    std::optional<video_codec_t> video_codec() const;
    bool has_audio() const;
    // Периодически: кандидаты ICE и опорный кадр после потерь.
    void service();
    void request_keyframe();
    receive_stats_t video_stats() const;
    receive_stats_t audio_stats() const;
    void set_rtt(int64_t rtt_us);

private:
    void on_track(std::shared_ptr<rtc::Track> track);

    void detach_media() override;

    std::shared_ptr<struct receive_media_state_t> m_media;
    mutable std::mutex m_tracks_mutex;
    std::shared_ptr<rtc::Track> m_video;
    std::shared_ptr<rtc::Track> m_audio;
    std::optional<video_codec_t> m_video_codec;
    std::shared_ptr<class receive_handler_t> m_video_handler;
    std::shared_ptr<class receive_handler_t> m_audio_handler;
    std::atomic<int64_t> m_last_pli_us{0};
};

} // namespace ph::live
