#include "platform/capture/capture.hpp"

#include "core/log.hpp"
#include "core/time.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>

#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <mutex>
#include <string_view>

namespace ph::capture {
namespace {

constexpr int64_t k_wait_ns = 5LL * 1000 * 1000 * 1000;
constexpr OSType k_format_p010 = 'x420';

int64_t host_to_steady_us(CMTime pts) {
    const CMTime now = CMClockGetTime(CMClockGetHostTimeClock());
    const double age = CMTimeGetSeconds(CMTimeSubtract(now, pts));
    const int64_t steady = time::steady_us();
    if (!std::isfinite(age) || age < 0 || age > 5) {
        return steady;
    }
    return steady - static_cast<int64_t>(age * 1e6);
}

bool is_apple_silicon() {
    int value = 0;
    size_t size = sizeof(value);
    return sysctlbyname("hw.optional.arm64", &value, &size, nullptr, 0) == 0 && value == 1;
}

bool hdr_supported() {
    if (@available(macOS 15.0, *)) {
        return is_apple_silicon();
    }
    return false;
}

std::string to_utf8(NSString* value) {
    const char* text = value ? [value UTF8String] : nullptr;
    return text ? std::string(text) : std::string();
}

template <typename T>
bool parse_id(std::string_view text, std::string_view prefix, T& out) {
    if (!text.starts_with(prefix)) {
        return false;
    }
    text.remove_prefix(prefix.size());
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    return ec == std::errc{} && ptr == text.data() + text.size();
}

result_t<SCShareableContent*> fetch_content() {
    if (!CGPreflightScreenCaptureAccess()) {
        // Показывает системный запрос один раз; разрешение начинает действовать после перезапуска приложения.
        CGRequestScreenCaptureAccess();
        return make_error(errc_t::permission_denied,
                          "нет разрешения на запись экрана: включите PshonHub в «Системные настройки → "
                          "Конфиденциальность и безопасность → Запись экрана и системного звука» и перезапустите");
    }
    __block SCShareableContent* result = nil;
    __block NSError* failure = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES
                                               onScreenWindowsOnly:YES
                                                 completionHandler:^(SCShareableContent* content, NSError* error) {
                                                   result = content;
                                                   failure = error;
                                                   dispatch_semaphore_signal(done);
                                                 }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, k_wait_ns)) != 0) {
        return make_error(errc_t::timeout, "ScreenCaptureKit не ответил на запрос источников");
    }
    if (!result) {
        return make_error(errc_t::unsupported, "ScreenCaptureKit: " + to_utf8(failure.localizedDescription));
    }
    return result;
}

bool usable_window(SCWindow* window) {
    if (!window.onScreen || window.windowLayer != 0 || window.frame.size.width < 64 || window.frame.size.height < 64) {
        return false;
    }
    if (!window.owningApplication || window.owningApplication.processID == getpid()) {
        return false;
    }
    return window.title.length > 0;
}

void display_pixels(CGDirectDisplayID id, int& width, int& height, double& refresh) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id);
    if (mode) {
        width = static_cast<int>(CGDisplayModeGetPixelWidth(mode));
        height = static_cast<int>(CGDisplayModeGetPixelHeight(mode));
        refresh = CGDisplayModeGetRefreshRate(mode);
        CGDisplayModeRelease(mode);
    }
    if (width <= 0 || height <= 0) {
        width = static_cast<int>(CGDisplayPixelsWide(id));
        height = static_cast<int>(CGDisplayPixelsHigh(id));
    }
}

// Вписать исходный размер в заданный, не увеличивая и сохраняя пропорции; размеры чётные.
void fit_size(int src_w, int src_h, int max_w, int max_h, int& out_w, int& out_h) {
    out_w = src_w;
    out_h = src_h;
    if (max_w > 0 && max_h > 0 && (src_w > max_w || src_h > max_h)) {
        const double scale = std::min(static_cast<double>(max_w) / src_w, static_cast<double>(max_h) / src_h);
        out_w = static_cast<int>(src_w * scale);
        out_h = static_cast<int>(src_h * scale);
    }
    out_w = std::max(2, out_w & ~1);
    out_h = std::max(2, out_h & ~1);
}

// Общее состояние сеанса: живёт, пока на него ссылаются ScreenCaptureKit (через объект вывода) и сеанс.
struct state_t {
    std::mutex m_callback_mutex;
    callbacks_t m_callbacks;
    bool m_stopped = false;
    std::atomic<bool> m_paused{false};
    std::atomic<bool> m_stop_reported{false};

    std::mutex m_last_mutex;
    CVPixelBufferRef m_last = nullptr;
    bool m_hdr = false;

    ~state_t() {
        if (m_last) {
            CVPixelBufferRelease(m_last);
        }
    }

    void remember(CVPixelBufferRef buffer) {
        std::lock_guard lock(m_last_mutex);
        if (m_last) {
            CVPixelBufferRelease(m_last);
        }
        m_last = CVPixelBufferRetain(buffer);
    }

    void report_stop(std::string reason) {
        if (m_stop_reported.exchange(true)) {
            return;
        }
        std::lock_guard lock(m_callback_mutex);
        if (!m_stopped && m_callbacks.m_on_stopped) {
            m_callbacks.m_on_stopped(std::move(reason));
        }
    }
};

// Удерживает буфер кадра; отображение в память процесса — по требованию и один раз.
struct pixel_hold_t {
    CVPixelBufferRef m_buffer = nullptr;
    std::mutex m_mutex;
    bool m_locked = false;

    explicit pixel_hold_t(CVPixelBufferRef buffer) : m_buffer(CVPixelBufferRetain(buffer)) {}
    ~pixel_hold_t() {
        if (m_locked) {
            CVPixelBufferUnlockBaseAddress(m_buffer, kCVPixelBufferLock_ReadOnly);
        }
        CVPixelBufferRelease(m_buffer);
    }
    pixel_hold_t(const pixel_hold_t&) = delete;
    pixel_hold_t& operator=(const pixel_hold_t&) = delete;

    bool map(cpu_view_t& view, pixel_format_t format) {
        std::lock_guard lock(m_mutex);
        if (!m_locked) {
            if (CVPixelBufferLockBaseAddress(m_buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
                return false;
            }
            m_locked = true;
        }
        view.m_format = format;
        if (CVPixelBufferIsPlanar(m_buffer)) {
            for (size_t i = 0; i < 2 && i < CVPixelBufferGetPlaneCount(m_buffer); ++i) {
                view.m_planes[i] = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(m_buffer, i));
                view.m_strides[i] = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(m_buffer, i));
            }
        } else {
            view.m_planes[0] = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(m_buffer));
            view.m_strides[0] = static_cast<int>(CVPixelBufferGetBytesPerRow(m_buffer));
        }
        return view.m_planes[0] != nullptr;
    }
};

void emit_video(state_t& state, CVPixelBufferRef buffer, int64_t capture_us) {
    video_frame_t frame;
    frame.m_capture_us = capture_us;
    frame.m_width = static_cast<int>(CVPixelBufferGetWidth(buffer));
    frame.m_height = static_cast<int>(CVPixelBufferGetHeight(buffer));
    frame.m_storage = frame_storage_t::cv_pixel_buffer;
    frame.m_native = buffer;
    switch (CVPixelBufferGetPixelFormatType(buffer)) {
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange: frame.m_format = pixel_format_t::nv12; break;
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
        frame.m_format = pixel_format_t::nv12;
        frame.m_full_range = true;
        break;
    case k_format_p010: frame.m_format = pixel_format_t::p010; break;
    case kCVPixelFormatType_32BGRA:
        frame.m_format = pixel_format_t::bgra;
        frame.m_full_range = true;
        break;
    default: return;
    }
    frame.m_color = frame.m_format == pixel_format_t::p010 ? color_t::bt2020_pq : color_t::bt709;
    auto hold = std::make_shared<pixel_hold_t>(buffer);
    const pixel_format_t format = frame.m_format;
    pixel_hold_t* raw = hold.get();
    frame.m_map_cpu = [raw, format](cpu_view_t& view) { return raw->map(view, format); };
    frame.m_hold = std::move(hold);
    std::lock_guard lock(state.m_callback_mutex);
    if (!state.m_stopped && state.m_callbacks.m_on_video) {
        state.m_callbacks.m_on_video(frame);
    }
}

void emit_audio(state_t& state, CMSampleBufferRef sample) {
    CMFormatDescriptionRef description = CMSampleBufferGetFormatDescription(sample);
    const AudioStreamBasicDescription* asbd =
        description ? CMAudioFormatDescriptionGetStreamBasicDescription(description) : nullptr;
    if (!asbd || !(asbd->mFormatFlags & kAudioFormatFlagIsFloat) || asbd->mBitsPerChannel != 32) {
        return;
    }
    const CMItemCount count = CMSampleBufferGetNumSamples(sample);
    if (count <= 0) {
        return;
    }
    size_t list_size = 0;
    CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sample, &list_size, nullptr, 0, nullptr, nullptr, 0,
                                                            nullptr);
    std::vector<std::byte> storage(std::max(list_size, sizeof(AudioBufferList)));
    auto* list = reinterpret_cast<AudioBufferList*>(storage.data());
    CMBlockBufferRef block = nullptr;
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sample, nullptr, list, storage.size(), nullptr, nullptr,
            kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block) != noErr) {
        return;
    }
    audio_frame_t frame;
    frame.m_capture_us = host_to_steady_us(CMSampleBufferGetPresentationTimeStamp(sample));
    frame.m_sample_rate = static_cast<int>(asbd->mSampleRate);
    frame.m_channels = 2;
    frame.m_samples.resize(static_cast<size_t>(count) * 2);
    const bool planar = asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved;
    const int channels = static_cast<int>(asbd->mChannelsPerFrame);
    for (CMItemCount i = 0; i < count; ++i) {
        for (int c = 0; c < 2; ++c) {
            const int source = std::min(c, channels - 1);
            float value = 0;
            if (planar) {
                if (source < static_cast<int>(list->mNumberBuffers)) {
                    value = static_cast<const float*>(list->mBuffers[source].mData)[i];
                }
            } else if (list->mNumberBuffers > 0) {
                value = static_cast<const float*>(list->mBuffers[0].mData)[i * channels + source];
            }
            frame.m_samples[static_cast<size_t>(i) * 2 + c] = value;
        }
    }
    if (block) {
        CFRelease(block);
    }
    std::lock_guard lock(state.m_callback_mutex);
    if (!state.m_stopped && state.m_callbacks.m_on_audio) {
        state.m_callbacks.m_on_audio(frame);
    }
}

} // namespace
} // namespace ph::capture

@interface PHCaptureOutput : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
    std::shared_ptr<ph::capture::state_t> m_state;
    BOOL m_video;
    BOOL m_audio;
}
@end

@implementation PHCaptureOutput

- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    (void)stream;
    if (!CMSampleBufferIsValid(sample)) {
        return;
    }
    auto& state = *m_state;
    if (type == SCStreamOutputTypeScreen) {
        if (!m_video || state.m_paused) {
            return;
        }
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
        if (!attachments || CFArrayGetCount(attachments) == 0) {
            return;
        }
        NSDictionary* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(attachments, 0);
        NSNumber* status = info[SCStreamFrameInfoStatus];
        // Idle — экран не менялся: ScreenCaptureKit не присылает новый буфер, повтор кадра — по запросу.
        if (!status || status.integerValue != SCFrameStatusComplete) {
            return;
        }
        CVPixelBufferRef buffer = CMSampleBufferGetImageBuffer(sample);
        if (!buffer) {
            return;
        }
        state.remember(buffer);
        ph::capture::emit_video(state, buffer,
                                ph::capture::host_to_steady_us(CMSampleBufferGetPresentationTimeStamp(sample)));
        return;
    }
    if (type == SCStreamOutputTypeAudio && m_audio) {
        ph::capture::emit_audio(state, sample);
    }
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    auto reason = ph::capture::to_utf8(error.localizedDescription);
    m_state->report_stop(m_audio ? "захват звука прерван: " + reason : std::move(reason));
}

@end

namespace ph::capture {
namespace {

SCStreamConfiguration* make_config(bool hdr) {
    SCStreamConfiguration* config = nil;
    if (hdr) {
        if (@available(macOS 15.0, *)) {
            config = [SCStreamConfiguration
                streamConfigurationWithPreset:SCStreamConfigurationPresetCaptureHDRStreamLocalDisplay];
            config.pixelFormat = k_format_p010;
            config.colorSpaceName = kCGColorSpaceITUR_2100_PQ;
            config.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_2020;
        }
    }
    if (!config) {
        config = [[SCStreamConfiguration alloc] init];
        config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        config.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
        config.colorSpaceName = kCGColorSpaceITUR_709;
    }
    return config;
}

CMTime frame_interval(double fps) {
    if (fps <= 0) {
        return CMTimeMake(1, 1);
    }
    return CMTimeMakeWithSeconds(1.0 / fps, 1'000'000);
}

bool start_stream(SCStream* stream, std::string& error) {
    __block NSError* failure = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [stream startCaptureWithCompletionHandler:^(NSError* e) {
      failure = e;
      dispatch_semaphore_signal(done);
    }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, k_wait_ns)) != 0) {
        error = "ScreenCaptureKit не запустил захват вовремя";
        return false;
    }
    if (failure) {
        error = to_utf8(failure.localizedDescription);
        return false;
    }
    return true;
}

void stop_stream(SCStream* stream) {
    if (!stream) {
        return;
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [stream stopCaptureWithCompletionHandler:^(NSError*) {
      dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2LL * 1000 * 1000 * 1000));
}

class mac_session_t final : public session_t {
public:
    mac_session_t(std::shared_ptr<state_t> state, double fps) : m_state(std::move(state)), m_fps(fps) {}

    ~mac_session_t() override { stop(); }
    audio_mode_t audio_mode() const override { return m_audio_mode; }
    bool excludes_own_audio() const override { return m_excludes_own_audio; }

    result_t<void> start(SCContentFilter* video_filter, SCStreamConfiguration* video_config,
                         SCContentFilter* audio_filter, audio_mode_t audio_mode, bool exclude_own_audio) {
        m_video_queue = dispatch_queue_create("ph.capture.video", DISPATCH_QUEUE_SERIAL);
        m_audio_queue = dispatch_queue_create("ph.capture.audio", DISPATCH_QUEUE_SERIAL);
        std::string error;
        if (video_filter) {
            m_video_output = [[PHCaptureOutput alloc] init];
            m_video_output->m_state = m_state;
            m_video_output->m_video = YES;
            m_video_output->m_audio = NO;
            video_config.capturesAudio = NO;
            m_video = [[SCStream alloc] initWithFilter:video_filter configuration:video_config delegate:m_video_output];
            NSError* add_error = nil;
            if (![m_video addStreamOutput:m_video_output
                                     type:SCStreamOutputTypeScreen
                       sampleHandlerQueue:m_video_queue
                                    error:&add_error]) {
                return make_error(errc_t::internal, "ScreenCaptureKit: " + to_utf8(add_error.localizedDescription));
            }
            m_video_config = video_config;
            if (!start_stream(m_video, error)) {
                m_video = nil;
                return make_error(errc_t::unsupported, "захват изображения не запущен: " + error);
            }
        }
        if (audio_filter) {
            // Отдельный поток для звука: фильтр звука (вся система или одно приложение) не зависит от того,
            // что показывается. Изображение этого потока минимально и отбрасывается.
            SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
            config.width = 2;
            config.height = 2;
            config.minimumFrameInterval = CMTimeMake(1, 1);
            config.queueDepth = 3;
            config.capturesAudio = YES;
            config.sampleRate = 48000;
            config.channelCount = 2;
            config.excludesCurrentProcessAudio = exclude_own_audio;
            m_audio_output = [[PHCaptureOutput alloc] init];
            m_audio_output->m_state = m_state;
            m_audio_output->m_video = NO;
            m_audio_output->m_audio = YES;
            m_audio = [[SCStream alloc] initWithFilter:audio_filter configuration:config delegate:m_audio_output];
            NSError* add_error = nil;
            const bool added =
                [m_audio addStreamOutput:m_audio_output
                                    type:SCStreamOutputTypeScreen
                      sampleHandlerQueue:m_audio_queue
                                   error:&add_error] &&
                [m_audio addStreamOutput:m_audio_output
                                    type:SCStreamOutputTypeAudio
                      sampleHandlerQueue:m_audio_queue
                                   error:&add_error];
            if (!added || !start_stream(m_audio, error)) {
                m_audio = nil;
                return make_error(errc_t::unsupported, "звук не захватывается: " +
                    (added ? error : to_utf8(add_error.localizedDescription)));
            }
            m_audio_mode = audio_mode;
            m_excludes_own_audio = exclude_own_audio;
        }
        return {};
    }

    void set_frame_rate(double fps) override {
        if (!m_video) {
            return;
        }
        std::lock_guard lock(m_mutex);
        const bool pause = fps <= 0;
        m_state->m_paused = pause;
        if (!pause) {
            m_fps = fps;
        }
        // При паузе ScreenCaptureKit продолжает работу раз в секунду: это быстрее, чем остановка и запуск.
        m_video_config.minimumFrameInterval = frame_interval(pause ? 1 : fps);
        [m_video updateConfiguration:m_video_config completionHandler:^(NSError*) {}];
    }

    void repeat_last_frame() override {
        if (!m_video_queue) {
            return;
        }
        std::weak_ptr<state_t> weak = m_state;
        dispatch_async(m_video_queue, ^{
          auto state = weak.lock();
          if (!state || state->m_paused) {
              return;
          }
          CVPixelBufferRef last = nullptr;
          {
              std::lock_guard lock(state->m_last_mutex);
              last = state->m_last ? CVPixelBufferRetain(state->m_last) : nullptr;
          }
          if (last) {
              emit_video(*state, last, time::steady_us());
              CVPixelBufferRelease(last);
          }
        });
    }

    void stop() override {
        {
            std::lock_guard lock(m_state->m_callback_mutex);
            if (m_state->m_stopped) {
                return;
            }
            m_state->m_stopped = true;
        }
        stop_stream(m_video);
        stop_stream(m_audio);
        m_video = nil;
        m_audio = nil;
    }

private:
    std::shared_ptr<state_t> m_state;
    std::mutex m_mutex;
    double m_fps = 60;
    dispatch_queue_t m_video_queue = nil;
    dispatch_queue_t m_audio_queue = nil;
    SCStream* m_video = nil;
    SCStream* m_audio = nil;
    audio_mode_t m_audio_mode = audio_mode_t::none;
    bool m_excludes_own_audio = false;
    SCStreamConfiguration* m_video_config = nil;
    PHCaptureOutput* m_video_output = nil;
    PHCaptureOutput* m_audio_output = nil;
};

SCDisplay* find_display(SCShareableContent* content, CGDirectDisplayID id) {
    for (SCDisplay* display in content.displays) {
        if (display.displayID == id) {
            return display;
        }
    }
    return nil;
}

SCRunningApplication* find_app(SCShareableContent* content, pid_t pid) {
    for (SCRunningApplication* app in content.applications) {
        if (app.processID == pid) {
            return app;
        }
    }
    return nil;
}

// Дисплей, на котором больше всего окон приложения (для захвата приложения целиком).
SCDisplay* display_for_app(SCShareableContent* content, pid_t pid) {
    SCDisplay* best = content.displays.firstObject;
    double best_area = 0;
    for (SCDisplay* display in content.displays) {
        double area = 0;
        for (SCWindow* window in content.windows) {
            if (window.owningApplication.processID == pid && window.onScreen) {
                const CGRect overlap = CGRectIntersection(window.frame, display.frame);
                area += CGRectIsNull(overlap) ? 0 : overlap.size.width * overlap.size.height;
            }
        }
        if (area > best_area) {
            best_area = area;
            best = display;
        }
    }
    return best;
}

class mac_backend_t final : public backend_t {
public:
    backend_caps_t caps() const override {
        backend_caps_t caps;
        caps.m_name = "ScreenCaptureKit";
        caps.m_displays = true;
        caps.m_windows = true;
        caps.m_applications = true;
        caps.m_system_audio = true;
        caps.m_application_audio = true;
        caps.m_exclude_own_audio = true;
        caps.m_hdr = hdr_supported();
        caps.m_scaling = true;
        caps.m_zero_copy = true;
        return caps;
    }

    result_t<std::vector<source_t>> list_sources() override {
        @autoreleasepool {
            auto content = fetch_content();
            if (!content) {
                return content.error();
            }
            std::vector<source_t> sources;
            const bool hdr = hdr_supported();
            int index = 0;
            for (SCDisplay* display in (*content).displays) {
                source_t source;
                source.m_id = "d:" + std::to_string(display.displayID);
                source.m_kind = source_kind_t::display;
                display_pixels(display.displayID, source.m_width, source.m_height, source.m_refresh);
                ++index;
                source.m_title = "Экран " + std::to_string(index) +
                                 (CGDisplayIsBuiltin(display.displayID) ? " (встроенный)" : "");
                source.m_hdr = hdr;
                sources.push_back(std::move(source));
            }
            std::vector<pid_t> apps;
            for (SCWindow* window in (*content).windows) {
                if (!usable_window(window)) {
                    continue;
                }
                source_t source;
                source.m_id = "w:" + std::to_string(window.windowID);
                source.m_kind = source_kind_t::window;
                source.m_title = to_utf8(window.title);
                source.m_app = to_utf8(window.owningApplication.applicationName);
                source.m_hdr = hdr;
                sources.push_back(std::move(source));
                const pid_t pid = window.owningApplication.processID;
                if (std::find(apps.begin(), apps.end(), pid) == apps.end()) {
                    apps.push_back(pid);
                }
            }
            for (const pid_t pid : apps) {
                SCRunningApplication* app = find_app(*content, pid);
                if (!app) {
                    continue;
                }
                source_t source;
                source.m_id = "a:" + std::to_string(pid);
                source.m_kind = source_kind_t::application;
                source.m_title = to_utf8(app.applicationName);
                source.m_app = to_utf8(app.bundleIdentifier);
                source.m_hdr = hdr;
                sources.push_back(std::move(source));
            }
            return sources;
        }
    }

    result_t<std::unique_ptr<session_t>> start(const options_t& options, callbacks_t callbacks) override {
        @autoreleasepool {
            auto fetched = fetch_content();
            if (!fetched) {
                return fetched.error();
            }
            SCShareableContent* content = *fetched;
            SCContentFilter* video_filter = nil;
            int src_w = 0;
            int src_h = 0;
            double refresh = 0;
            uint32_t display_id = 0;
            uint32_t window_id = 0;
            int pid = 0;
            if (parse_id(options.m_source_id, "d:", display_id)) {
                SCDisplay* display = find_display(content, display_id);
                if (!display) {
                    return make_error(errc_t::not_found, "экран не найден (отключён?)");
                }
                video_filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
                display_pixels(display_id, src_w, src_h, refresh);
            } else if (parse_id(options.m_source_id, "w:", window_id)) {
                SCWindow* found = nil;
                for (SCWindow* window in content.windows) {
                    if (window.windowID == window_id) {
                        found = window;
                        break;
                    }
                }
                if (!found) {
                    return make_error(errc_t::not_found, "окно не найдено (закрыто?)");
                }
                video_filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:found];
                double scale = 2;
                if (@available(macOS 14.0, *)) {
                    scale = video_filter.pointPixelScale;
                    src_w = static_cast<int>(video_filter.contentRect.size.width * scale);
                    src_h = static_cast<int>(video_filter.contentRect.size.height * scale);
                } else {
                    src_w = static_cast<int>(found.frame.size.width * scale);
                    src_h = static_cast<int>(found.frame.size.height * scale);
                }
            } else if (parse_id(options.m_source_id, "a:", pid)) {
                SCRunningApplication* app = find_app(content, pid);
                if (!app) {
                    return make_error(errc_t::not_found, "приложение не найдено (завершено?)");
                }
                SCDisplay* display = display_for_app(content, pid);
                video_filter = [[SCContentFilter alloc] initWithDisplay:display
                                                  includingApplications:@[ app ]
                                                       exceptingWindows:@[]];
                display_pixels(display.displayID, src_w, src_h, refresh);
            } else if (!options.m_source_id.empty()) {
                return make_error(errc_t::invalid_argument, "неизвестный источник захвата");
            }

            SCContentFilter* audio_filter = nil;
            if (options.m_audio != audio_mode_t::none) {
                SCDisplay* any = content.displays.firstObject;
                if (!any) {
                    return make_error(errc_t::not_found, "нет экрана для запуска захвата звука");
                }
                int audio_pid = 0;
                if (options.m_audio == audio_mode_t::application) {
                    SCRunningApplication* app =
                        parse_id(options.m_audio_app, "a:", audio_pid) ? find_app(content, audio_pid) : nil;
                    if (!app) {
                        return make_error(errc_t::not_found, "приложение для звука не найдено");
                    }
                    audio_filter = [[SCContentFilter alloc] initWithDisplay:any
                                                      includingApplications:@[ app ]
                                                           exceptingWindows:@[]];
                } else {
                    audio_filter = [[SCContentFilter alloc] initWithDisplay:any excludingWindows:@[]];
                }
            }
            if (!video_filter && !audio_filter) {
                return make_error(errc_t::invalid_argument, "нечего захватывать");
            }

            auto state = std::make_shared<state_t>();
            state->m_callbacks = std::move(callbacks);
            const bool hdr = options.m_hdr && hdr_supported();
            state->m_hdr = hdr;
            SCStreamConfiguration* config = nil;
            if (video_filter) {
                config = make_config(hdr);
                int out_w = 0;
                int out_h = 0;
                fit_size(std::max(src_w, 2), std::max(src_h, 2), options.m_width, options.m_height, out_w, out_h);
                config.width = static_cast<size_t>(out_w);
                config.height = static_cast<size_t>(out_h);
                config.scalesToFit = YES;
                if (@available(macOS 14.0, *)) {
                    config.preservesAspectRatio = YES;
                    config.captureResolution = SCCaptureResolutionBest;
                }
                config.showsCursor = options.m_cursor;
                config.minimumFrameInterval = frame_interval(options.m_fps);
                // Запас буферов: кадр может одновременно ждать в нескольких кодировщиках.
                config.queueDepth = 8;
            }
            auto session = std::make_unique<mac_session_t>(state, options.m_fps);
            auto started = session->start(video_filter, config, audio_filter, options.m_audio, options.m_exclude_own_audio);
            if (!started) {
                return started.error();
            }
            return std::unique_ptr<session_t>(std::move(session));
        }
    }
};

} // namespace

std::unique_ptr<backend_t> make_backend() {
    if (@available(macOS 13.0, *)) {
        return std::make_unique<mac_backend_t>();
    }
    return nullptr;
}

hw_decode_t query_hw_decode() {
    hw_decode_t caps;
    caps.m_h264 = VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
    caps.m_hevc = VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC);
    caps.m_hevc10 = caps.m_hevc && is_apple_silicon();
    caps.m_av1 = VTIsHardwareDecodeSupported('av01');
    return caps;
}

int64_t process_cpu_time_us() {
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        return -1;
    }
    auto us = [](const timeval& tv) { return static_cast<int64_t>(tv.tv_sec) * 1'000'000 + tv.tv_usec; };
    return us(usage.ru_utime) + us(usage.ru_stime);
}

} // namespace ph::capture
