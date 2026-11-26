#pragma once

#include <cstdint>
#include <deque>

namespace ph::sync {

struct drift_config_t {
    double m_dead_zone = 0.050;       // начинать коррекцию скоростью при |drift| выше, с
    double m_settle_zone = 0.015;     // прекращать коррекцию при |drift| ниже, с (гистерезис)
    double m_seek_threshold = 1.5;    // принудительная перемотка при |drift| выше, с
    double m_max_rate_adjust = 0.05;  // максимальное относительное изменение скорости
    double m_correction_time = 3.0;   // за сколько секунд стремимся устранить отклонение
    int64_t m_seek_cooldown_ms = 3000;
    int64_t m_settle_after_seek_ms = 1200; // после перемотки замеры какое-то время игнорируются
};

struct drift_input_t {
    double m_local_position = 0;    // экстраполированная позиция плеера, с
    double m_expected_position = 0; // позиция по шкале комнаты, с
    double m_room_rate = 1.0;
    bool m_playing = false;         // комната воспроизводит (не пауза, не удержание)
    bool m_local_stable = false;    // плеер не буферизует и не перематывает
    bool m_seekable = true;
    int64_t m_now_ms = 0;
};

enum class drift_action_t { none, set_rate, seek };

struct drift_decision_t {
    drift_action_t m_action = drift_action_t::none;
    double m_rate = 1.0;       // скорость, которую следует установить плееру
    double m_seek_to = 0;      // для action == seek
    double m_drift = 0;        // сглаженное отклонение (плюс — клиент впереди)
    bool m_correcting = false; // идёт ли коррекция скоростью
};

// Регулятор рассинхронизации. Не знает ни о плеере, ни о сети: на вход —
// измерения, на выход — решение. Это позволяет тестировать его детерминированно.
class drift_controller_t {
public:
    explicit drift_controller_t(drift_config_t config = {}) : m_config(config) {}

    drift_decision_t update(const drift_input_t& input);

    // Сообщить о перемотке, выполненной не регулятором (пользователь, смена элемента).
    void notify_external_seek(int64_t now_ms);
    void reset();

    const drift_config_t& config() const noexcept { return m_config; }
    void set_config(const drift_config_t& config) { m_config = config; }

    double seek_compensation() const noexcept { return m_seek_compensation; }
    double current_rate() const noexcept { return m_current_rate; }

private:
    double filtered_drift(double raw);

    drift_config_t m_config;
    std::deque<double> m_recent;
    double m_current_rate = 1.0;
    bool m_correcting = false;
    int64_t m_last_seek_ms = -1'000'000;
    bool m_measure_after_seek = false;
    // Перемотка в потоке занимает время; регулятор учится перематывать с упреждением.
    double m_seek_compensation = 0.0;
};

} // namespace ph::sync
