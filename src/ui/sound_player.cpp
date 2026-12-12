#include "ui/sound_player.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"

#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>

#include <algorithm>
#include <climits>
#include <string_view>

namespace ph::ui {

namespace {

constexpr std::string_view k_log = "sound";
constexpr int64_t k_idle_pause_ms = 300;
constexpr int64_t k_active_poll_ms = 250;

constexpr std::array<const char*, static_cast<size_t>(sound_effect_t::count)> k_filenames = {
    "member_joined.wav",
    "stream_started.wav",
    "watch_started.wav",
};

} // namespace

sound_player_t::sound_player_t(const std::filesystem::path& resources, bool null_audio) {
    if (null_audio) {
        m_disabled = true;
        return;
    }
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        log::warn(k_log, "SDL audio unavailable: {}", SDL_GetError());
        m_disabled = true;
        return;
    }
    m_audio_inited = true;

    const std::filesystem::path dir = resources / "sounds";
    for (size_t i = 0; i < k_count; ++i) {
        const std::filesystem::path file = dir / k_filenames[i];
        const std::string utf8 = path_to_utf8(file);
        clip_t& clip = m_clips[i];
        if (!SDL_LoadWAV(utf8.c_str(), &clip.m_spec, &clip.m_data, &clip.m_len)) {
            log::warn(k_log, "cannot load {}: {}", utf8, SDL_GetError());
            clip.m_data = nullptr;
            clip.m_len = 0;
        }
    }
}

sound_player_t::~sound_player_t() {
    shutdown();
}

float sound_player_t::volume_to_gain(int volume_percent) {
    const float norm = static_cast<float>(std::clamp(volume_percent, 0, 100)) / 100.0f;
    return norm * norm;
}

bool sound_player_t::ensure_device() {
    if (m_device != 0) {
        return true;
    }
    m_device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
    if (m_device == 0) {
        log::warn(k_log, "cannot open audio device: {}", SDL_GetError());
        return false;
    }
    return true;
}

void sound_player_t::play(sound_effect_t effect, int volume_percent) {
    if (m_disabled || volume_percent <= 0) {
        return;
    }
    const size_t idx = static_cast<size_t>(effect);
    if (idx >= k_count) {
        return;
    }
    clip_t& clip = m_clips[idx];
    if (!clip.m_data || clip.m_len == 0 || clip.m_len > static_cast<uint32_t>(INT_MAX)) {
        return;
    }
    if (!ensure_device()) {
        return;
    }
    if (!clip.m_stream) {
        clip.m_stream = SDL_CreateAudioStream(&clip.m_spec, nullptr);
        if (!clip.m_stream) {
            log::warn(k_log, "cannot create audio stream: {}", SDL_GetError());
            return;
        }
        if (!SDL_BindAudioStream(m_device, clip.m_stream)) {
            log::warn(k_log, "cannot bind audio stream: {}", SDL_GetError());
            SDL_DestroyAudioStream(clip.m_stream);
            clip.m_stream = nullptr;
            return;
        }
    }
    SDL_SetAudioStreamGain(clip.m_stream, volume_to_gain(volume_percent));
    SDL_ClearAudioStream(clip.m_stream);
    if (!SDL_PutAudioStreamData(clip.m_stream, clip.m_data, static_cast<int>(clip.m_len))) {
        log::warn(k_log, "cannot queue audio data: {}", SDL_GetError());
        return;
    }
    SDL_FlushAudioStream(clip.m_stream);
    SDL_ResumeAudioDevice(m_device);
    m_device_active = true;
    m_idle_since_ms = 0;
}

void sound_player_t::set_volume(int volume_percent) {
    const float gain = volume_to_gain(volume_percent);
    for (auto& clip : m_clips) {
        if (clip.m_stream) {
            SDL_SetAudioStreamGain(clip.m_stream, gain);
        }
    }
}

void sound_player_t::tick(int64_t now_ms) {
    if (m_device == 0 || !m_device_active) {
        return;
    }
    bool busy = false;
    for (const auto& clip : m_clips) {
        if (!clip.m_stream) {
            continue;
        }
        if (SDL_GetAudioStreamQueued(clip.m_stream) > 0 || SDL_GetAudioStreamAvailable(clip.m_stream) > 0) {
            busy = true;
            break;
        }
    }
    if (busy) {
        m_idle_since_ms = 0;
        return;
    }
    if (m_idle_since_ms == 0) {
        m_idle_since_ms = now_ms;
        return;
    }
    // Выдерживаем паузу после опустошения потока, чтобы доиграл аппаратный буфер.
    if (now_ms - m_idle_since_ms >= k_idle_pause_ms) {
        SDL_PauseAudioDevice(m_device);
        m_device_active = false;
        m_idle_since_ms = 0;
    }
}

int64_t sound_player_t::next_wakeup_ms() const {
    return m_device_active ? k_active_poll_ms : INT64_MAX;
}

void sound_player_t::shutdown() {
    for (auto& clip : m_clips) {
        if (clip.m_stream) {
            SDL_DestroyAudioStream(clip.m_stream);
            clip.m_stream = nullptr;
        }
    }
    if (m_device != 0) {
        SDL_CloseAudioDevice(m_device);
        m_device = 0;
    }
    m_device_active = false;
    m_idle_since_ms = 0;
    for (auto& clip : m_clips) {
        if (clip.m_data) {
            SDL_free(clip.m_data);
            clip.m_data = nullptr;
            clip.m_len = 0;
        }
    }
    if (m_audio_inited) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        m_audio_inited = false;
    }
}

} // namespace ph::ui
