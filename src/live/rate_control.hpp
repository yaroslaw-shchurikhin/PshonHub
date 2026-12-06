#pragma once

#include <cstdint>
#include <deque>
#include <optional>

namespace ph::live {

struct bandwidth_config_t {
    int64_t m_min_bps = 150'000;
    int64_t m_max_bps = 1'000'000'000;
    int64_t m_start_bps = 4'000'000;
    double m_increase_per_second = 0.08; // мультипликативный рост без признаков перегрузки
    double m_decrease_factor = 0.85;     // доля измеренной скорости приёма при перегрузке
};

enum class bandwidth_usage_t { normal, overuse, underuse };

// Оценка пропускной способности на стороне зрителя (по образцу GCC, RFC draft-ietf-rmcat-gcc):
// рост задержки между кадрами относительно времени захвата (линейный тренд накопленной задержки
// с адаптивным порогом) и доля потерь. Результат отправляется отправителю, он выбирает битрейт.
// Чистая логика, время внедряется.
class bandwidth_estimator_t {
public:
    explicit bandwidth_estimator_t(bandwidth_config_t config = {});

    // Первый пакет кадра: момент прихода и время захвата кадра (из метки RTP).
    void on_frame(int64_t arrival_us, int64_t capture_us);
    void on_bytes(int64_t arrival_us, size_t bytes);
    // Итог интервала: сколько пакетов ожидалось и сколько потеряно (после повторов).
    void on_loss(int64_t now_us, uint64_t expected, uint64_t lost);
    void update(int64_t now_us);

    int64_t estimate_bps() const { return m_estimate; }
    int64_t receive_rate_bps() const { return m_receive_rate; }
    double loss_ratio() const { return m_loss; }
    bandwidth_usage_t usage() const { return m_usage; }
    double trend_ms() const { return m_trend; }

private:
    void detect(int64_t now_us);

    bandwidth_config_t m_config;
    int64_t m_estimate;
    int64_t m_receive_rate = 0;
    double m_loss = 0;
    bandwidth_usage_t m_usage = bandwidth_usage_t::normal;
    int64_t m_last_update_us = 0;
    int64_t m_last_decrease_us = 0;

    struct sample_t {
        int64_t m_arrival_us;
        double m_delay_ms;
    };
    bool m_have_prev = false;
    int64_t m_prev_arrival_us = 0;
    int64_t m_prev_capture_us = 0;
    double m_accumulated_ms = 0;
    double m_smoothed_ms = 0;
    std::deque<sample_t> m_window;
    double m_trend = 0;
    double m_threshold = 12.5;
    int64_t m_last_threshold_us = 0;
    int64_t m_overuse_since_us = 0;

    std::deque<std::pair<int64_t, size_t>> m_bytes;
};

struct latency_config_t {
    double m_min_target_ms = 50;
    double m_max_target_ms = 2000;
    double m_tolerance_ms = 40;   // отклонение, при котором ускорение ещё не нужно
    double m_max_speedup = 0.08;  // не быстрее 1.08 — звук без заметных искажений
    double m_resync_ms = 1500;    // настолько позади — проще начать с нового опорного кадра
    int64_t m_resync_after_us = 2'000'000;
    double m_stall_jump_ms = 120;  // рост задержки за одно измерение при ускорении — остановка плеера
    double m_floor_margin_ms = 40;
    int64_t m_floor_decay_us = 5'000'000; // граница снижается на 10 мс за этот срок без остановок
    double m_floor_decay_ms = 10;
    double m_stall_near_min_ms = 30; // остановка — только если перед скачком задержка была минимальной
    int64_t m_warmup_us = 3'000'000;
};

// Удержание задержки воспроизведения прямой трансляции: если плеер отстал от цели (сеть,
// декодер, буфер звука), он немного ускоряется; при большом отставании — перезапуск потока.
// Ошибки не накапливаются: цель пересчитывается от измеренной сетевой задержки и джиттера.
class latency_controller_t {
public:
    explicit latency_controller_t(latency_config_t config = {}) : m_config(config) {}

    struct decision_t {
        double m_speed = 1.0;
        bool m_resync = false;
        double m_target_ms = 0;
    };

    // latency_ms — оценка задержки от захвата до показа, rtt_ms и jitter_ms — сети.
    decision_t update(int64_t now_us, double latency_ms, double rtt_ms, double jitter_ms);
    // Плеер показал всё, что пришло, а новых данных нет (картинка автора не меняется): это не
    // отставание, ускорять и перезапускать нечего.
    decision_t hold();
    void reset();
    // Найденная граница задержки устройства вывода (переносится в следующий поток того же плеера).
    double floor_ms() const { return m_floor_ms; }
    void set_floor_ms(double floor_ms) { m_floor_ms = floor_ms; }

private:
    latency_config_t m_config;
    double m_speed = 1.0;
    int64_t m_behind_since_us = 0;
    // Нижняя граница, найденная по остановкам: вывод звука (например, Bluetooth) держит свою
    // задержку, и при попытке опуститься ниже плеер опустошает буфер и останавливается.
    double m_floor_ms = 0;
    double m_last_latency_ms = -1;
    int64_t m_last_us = 0;
    int64_t m_floor_changed_us = 0;
    int64_t m_started_us = 0;            // первое измерение после сброса (запуск плеера — не остановка)
    double m_min_ms[2] = {1e9, 1e9};      // минимум задержки: текущая и предыдущая секунда
    int64_t m_min_window_us = 0;
};

} // namespace ph::live
