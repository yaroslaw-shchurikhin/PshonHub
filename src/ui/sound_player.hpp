#pragma once

#include <SDL3/SDL_audio.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace ph::ui {

enum class sound_effect_t : size_t {
    member_joined = 0,
    stream_started = 1,
    watch_started = 2,
    count = 3,
};

// Проигрыватель коротких звуковых сигналов уведомлений поверх SDL3 Audio.
// Методы вызываются из GUI-потока.
class sound_player_t {
public:
    explicit sound_player_t(const std::filesystem::path& resources, bool null_audio = false);
    ~sound_player_t();

    sound_player_t(const sound_player_t&) = delete;
    sound_player_t& operator=(const sound_player_t&) = delete;
    sound_player_t(sound_player_t&&) = delete;
    sound_player_t& operator=(sound_player_t&&) = delete;

    void play(sound_effect_t effect, int volume_percent);
    void set_volume(int volume_percent);
    void tick(int64_t now_ms);
    int64_t next_wakeup_ms() const;
    void shutdown();

private:
    struct clip_t {
        SDL_AudioSpec m_spec{};
        uint8_t* m_data = nullptr;
        uint32_t m_len = 0;
        SDL_AudioStream* m_stream = nullptr;
    };

    static constexpr size_t k_count = static_cast<size_t>(sound_effect_t::count);

    bool ensure_device();
    static float volume_to_gain(int volume_percent);

    bool m_disabled = false;
    bool m_audio_inited = false;
    bool m_device_active = false;
    int64_t m_idle_since_ms = 0;
    SDL_AudioDeviceID m_device = 0;
    std::array<clip_t, k_count> m_clips{};
};

} // namespace ph::ui
