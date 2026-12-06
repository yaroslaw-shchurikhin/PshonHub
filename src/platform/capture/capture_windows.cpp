#include "platform/capture/capture.hpp"
#include "platform/capture/wasapi_silence.hpp"

#include "core/log.hpp"
#include "core/time.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <audioclient.h>
#include <audiopolicy.h>
#if __has_include(<audioclientactivationparams.h>)
#include <audioclientactivationparams.h>
#else
// Старые заголовки MinGW: определения петли по процессам из Windows SDK 10.0.19041.
enum AUDIOCLIENT_ACTIVATION_TYPE {
    AUDIOCLIENT_ACTIVATION_TYPE_DEFAULT = 0,
    AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
};
enum PROCESS_LOOPBACK_MODE {
    PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE = 0,
    PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE = 1
};
struct AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS {
    DWORD TargetProcessId;
    PROCESS_LOOPBACK_MODE ProcessLoopbackMode;
};
struct AUDIOCLIENT_ACTIVATION_PARAMS {
    AUDIOCLIENT_ACTIVATION_TYPE ActivationType;
    union {
        AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS ProcessLoopbackParams;
    };
};
#define VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK L"VAD\\Process_Loopback"
#endif
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

namespace ph::capture {
namespace {

using Microsoft::WRL::ComPtr;

constexpr const char* k_log = "capture";
// Кадр может одновременно ждать в нескольких группах кодирования (последний, ожидающий, отложенный)
// и храниться отправителем для сравнения со следующим; при нехватке буфера захват пропускает кадр.
constexpr int k_pool_size = 8;
constexpr int k_sample_rate = 48000;

// Профили декодирования D3D11 (объявлены здесь: в старых заголовках MinGW их нет).
constexpr GUID k_profile_h264 = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr GUID k_profile_hevc = {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
constexpr GUID k_profile_hevc10 = {0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};
constexpr GUID k_profile_av1 = {0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};

std::string to_utf8(const wchar_t* text, int length = -1) {
    if (!text) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), size, nullptr, nullptr);
    while (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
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

// COM в потоке: освобождается, только если инициализирован здесь.
struct com_scope_t {
    bool m_ok = false;
    com_scope_t() : m_ok(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~com_scope_t() {
        if (m_ok) {
            CoUninitialize();
        }
    }
    com_scope_t(const com_scope_t&) = delete;
    com_scope_t& operator=(const com_scope_t&) = delete;
};

struct sink_t {
    std::mutex m_mutex;
    callbacks_t m_callbacks;
    bool m_stopped = false;
    std::atomic<bool> m_stop_reported{false};

    void video(const video_frame_t& frame) {
        std::lock_guard lock(m_mutex);
        if (!m_stopped && m_callbacks.m_on_video) {
            m_callbacks.m_on_video(frame);
        }
    }
    void audio(const audio_frame_t& frame) {
        std::lock_guard lock(m_mutex);
        if (!m_stopped && m_callbacks.m_on_audio) {
            m_callbacks.m_on_audio(frame);
        }
    }
    void stopped(std::string reason) {
        if (m_stop_reported.exchange(true)) {
            return;
        }
        std::lock_guard lock(m_mutex);
        if (!m_stopped && m_callbacks.m_on_stopped) {
            m_callbacks.m_on_stopped(std::move(reason));
        }
    }
    void close() {
        std::lock_guard lock(m_mutex);
        m_stopped = true;
    }
};

// Растр GDI (DIB, сверху вниз, BGRA): в него копируется кадр и рисуется указатель, кодировщик
// читает его память напрямую.
struct dib_t {
    HDC m_dc = nullptr;
    HBITMAP m_bitmap = nullptr;
    HGDIOBJ m_previous = nullptr;
    uint8_t* m_bits = nullptr;
    int m_width = 0;
    int m_height = 0;

    bool create(int width, int height) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        m_dc = CreateCompatibleDC(nullptr);
        void* bits = nullptr;
        m_bitmap = CreateDIBSection(m_dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!m_dc || !m_bitmap || !bits) {
            return false;
        }
        m_previous = SelectObject(m_dc, m_bitmap);
        m_bits = static_cast<uint8_t*>(bits);
        m_width = width;
        m_height = height;
        return true;
    }
    ~dib_t() {
        if (m_dc && m_previous) {
            SelectObject(m_dc, m_previous);
        }
        if (m_bitmap) {
            DeleteObject(m_bitmap);
        }
        if (m_dc) {
            DeleteDC(m_dc);
        }
    }
};

class dib_pool_t {
public:
    // nullptr — все растры ещё у кодировщиков: кадр пропускается, очередь не растёт.
    std::shared_ptr<dib_t> acquire(int width, int height) {
        for (auto& d : m_pool) {
            if (d.use_count() == 1 && d->m_width == width && d->m_height == height) {
                return d;
            }
        }
        if (m_pool.size() >= k_pool_size) {
            std::erase_if(m_pool, [](const auto& d) { return d.use_count() == 1; });
            if (m_pool.size() >= k_pool_size) {
                return nullptr;
            }
        }
        auto dib = std::make_shared<dib_t>();
        if (!dib->create(width, height)) {
            return nullptr;
        }
        m_pool.push_back(dib);
        return dib;
    }

private:
    std::vector<std::shared_ptr<dib_t>> m_pool;
};

void draw_cursor(dib_t& dib, int origin_x, int origin_y) {
    CURSORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetCursorInfo(&info) || !(info.flags & CURSOR_SHOWING) || !info.hCursor) {
        return;
    }
    ICONINFO icon{};
    if (!GetIconInfo(info.hCursor, &icon)) {
        return;
    }
    const int x = info.ptScreenPos.x - static_cast<int>(icon.xHotspot) - origin_x;
    const int y = info.ptScreenPos.y - static_cast<int>(icon.yHotspot) - origin_y;
    if (icon.hbmMask) {
        DeleteObject(icon.hbmMask);
    }
    if (icon.hbmColor) {
        DeleteObject(icon.hbmColor);
    }
    DrawIconEx(dib.m_dc, x, y, info.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    GdiFlush();
}

video_frame_t dib_frame(const std::shared_ptr<dib_t>& dib) {
    // GDI оставляет альфу нулевой: для BGRA она не важна, кодировщик берёт только цвет.
    video_frame_t frame;
    frame.m_capture_us = time::steady_us();
    frame.m_width = dib->m_width & ~1;
    frame.m_height = dib->m_height & ~1;
    frame.m_format = pixel_format_t::bgra;
    frame.m_storage = frame_storage_t::cpu;
    frame.m_full_range = true;
    frame.m_cpu.m_format = pixel_format_t::bgra;
    frame.m_cpu.m_planes[0] = dib->m_bits;
    frame.m_cpu.m_strides[0] = dib->m_width * 4;
    frame.m_hold = dib;
    return frame;
}

struct pacing_t {
    std::mutex m_mutex;
    double m_fps = 60;
    std::atomic<bool> m_repeat{false};

    double fps() {
        std::lock_guard lock(m_mutex);
        return m_fps;
    }
    void set(double fps) {
        std::lock_guard lock(m_mutex);
        m_fps = fps;
    }
};

// ---------------------------------------------------------------------------------------------
// Экраны: DXGI Desktop Duplication. Кадр приходит, только когда экран изменился.

struct output_ref_t {
    ComPtr<IDXGIAdapter1> m_adapter;
    ComPtr<IDXGIOutput1> m_output;
    DXGI_OUTPUT_DESC m_desc{};
};

std::vector<output_ref_t> list_outputs() {
    std::vector<output_ref_t> out;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf())))) {
        return out;
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++a) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++o) {
            output_ref_t ref;
            ref.m_adapter = adapter;
            if (FAILED(output.As(&ref.m_output)) || FAILED(output->GetDesc(&ref.m_desc)) ||
                !ref.m_desc.AttachedToDesktop) {
                continue;
            }
            out.push_back(std::move(ref));
        }
    }
    return out;
}

std::string output_id(const DXGI_OUTPUT_DESC& desc) {
    return "dd:" + to_utf8(desc.DeviceName);
}

double output_refresh(const DXGI_OUTPUT_DESC& desc) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1) {
        return mode.dmDisplayFrequency;
    }
    return 0;
}

class duplication_session_t final : public session_t {
public:
    duplication_session_t(std::shared_ptr<sink_t> sink, std::string device, double fps, bool cursor)
        : m_sink(std::move(sink)), m_device_name(std::move(device)), m_cursor(cursor) {
        m_pacing.set(fps);
        m_thread = std::thread([this] { loop(); });
    }
    ~duplication_session_t() override { stop(); }

    void set_frame_rate(double fps) override { m_pacing.set(fps); }
    void repeat_last_frame() override { m_pacing.m_repeat = true; }
    void stop() override {
        m_sink->close();
        m_stop = true;
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

private:
    bool open(std::string& error) {
        m_duplication.Reset();
        m_staging.Reset();
        m_context.Reset();
        m_device.Reset();
        for (auto& ref : list_outputs()) {
            if (output_id(ref.m_desc) != m_device_name) {
                continue;
            }
            const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
            if (FAILED(D3D11CreateDevice(ref.m_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2,
                                         D3D11_SDK_VERSION, m_device.GetAddressOf(), nullptr,
                                         m_context.GetAddressOf()))) {
                error = "D3D11 недоступен";
                return false;
            }
            const HRESULT hr = ref.m_output->DuplicateOutput(m_device.Get(), m_duplication.GetAddressOf());
            if (FAILED(hr)) {
                error = hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE ? "слишком много программ захватывают экран"
                        : hr == E_ACCESSDENIED                   ? "экран недоступен (блокировка или UAC)"
                                                                 : "дублирование экрана не поддерживается";
                return false;
            }
            m_origin_x = ref.m_desc.DesktopCoordinates.left;
            m_origin_y = ref.m_desc.DesktopCoordinates.top;
            return true;
        }
        error = "экран не найден (отключён?)";
        return false;
    }

    void loop() {
        com_scope_t com;
        std::string error;
        if (!open(error)) {
            m_sink->stopped(error);
            return;
        }
        int64_t last_emit_us = 0;
        int64_t reopen_after_us = 0;
        while (!m_stop) {
            if (!m_duplication) {
                if (time::steady_us() < reopen_after_us) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    continue;
                }
                if (!open(error)) {
                    // Рабочий стол переключился (UAC, блокировка): ждём возвращения.
                    reopen_after_us = time::steady_us() + 500'000;
                    continue;
                }
            }
            const double fps = m_pacing.fps();
            const int timeout = fps > 0 ? std::max(1, static_cast<int>(1000 / fps)) : 50;
            DXGI_OUTDUPL_FRAME_INFO info{};
            ComPtr<IDXGIResource> resource;
            const HRESULT hr = m_duplication->AcquireNextFrame(static_cast<UINT>(timeout), &info, resource.GetAddressOf());
            if (hr == DXGI_ERROR_ACCESS_LOST) {
                m_duplication.Reset();
                continue;
            }
            const bool repeat = m_pacing.m_repeat.exchange(false);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                // Экран не менялся: повтор последнего кадра по запросу (опорный кадр новому зрителю).
                if (repeat && m_last && fps > 0) {
                    auto frame = dib_frame(m_last);
                    m_sink->video(frame);
                }
                continue;
            }
            if (FAILED(hr)) {
                m_duplication.Reset();
                continue;
            }
            const int64_t now = time::steady_us();
            const bool due = fps > 0 && (now - last_emit_us >= static_cast<int64_t>(0.9e6 / fps) || repeat);
            if (due && info.LastPresentTime.QuadPart != 0) {
                ComPtr<ID3D11Texture2D> texture;
                if (SUCCEEDED(resource.As(&texture)) && copy_out(texture.Get())) {
                    last_emit_us = now;
                }
            } else if (repeat && m_last && fps > 0) {
                m_sink->video(dib_frame(m_last));
            }
            m_duplication->ReleaseFrame();
        }
    }

    bool copy_out(ID3D11Texture2D* texture) {
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            return false;
        }
        if (!m_staging || m_staging_w != static_cast<int>(desc.Width) || m_staging_h != static_cast<int>(desc.Height)) {
            D3D11_TEXTURE2D_DESC staging = desc;
            staging.Usage = D3D11_USAGE_STAGING;
            staging.BindFlags = 0;
            staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            staging.MiscFlags = 0;
            staging.MipLevels = 1;
            staging.ArraySize = 1;
            m_staging.Reset();
            if (FAILED(m_device->CreateTexture2D(&staging, nullptr, m_staging.GetAddressOf()))) {
                return false;
            }
            m_staging_w = static_cast<int>(desc.Width);
            m_staging_h = static_cast<int>(desc.Height);
        }
        auto dib = m_pool.acquire(m_staging_w, m_staging_h);
        if (!dib) {
            return false;
        }
        m_context->CopyResource(m_staging.Get(), texture);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(m_context->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }
        const size_t row = static_cast<size_t>(m_staging_w) * 4;
        for (int y = 0; y < m_staging_h; ++y) {
            std::memcpy(dib->m_bits + row * y, static_cast<const uint8_t*>(mapped.pData) + mapped.RowPitch * y, row);
        }
        m_context->Unmap(m_staging.Get(), 0);
        if (m_cursor) {
            draw_cursor(*dib, m_origin_x, m_origin_y);
        }
        m_last = dib;
        m_sink->video(dib_frame(dib));
        return true;
    }

    std::shared_ptr<sink_t> m_sink;
    std::string m_device_name;
    bool m_cursor;
    pacing_t m_pacing;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    ComPtr<IDXGIOutputDuplication> m_duplication;
    ComPtr<ID3D11Texture2D> m_staging;
    int m_staging_w = 0;
    int m_staging_h = 0;
    int m_origin_x = 0;
    int m_origin_y = 0;
    dib_pool_t m_pool;
    std::shared_ptr<dib_t> m_last;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

// ---------------------------------------------------------------------------------------------
// Окна: PrintWindow с PW_RENDERFULLCONTENT (работает и для окон с аппаратным выводом).

constexpr UINT k_print_client_full = 0x00000001 | 0x00000002; // PW_CLIENTONLY | PW_RENDERFULLCONTENT

class window_session_t final : public session_t {
public:
    window_session_t(std::shared_ptr<sink_t> sink, HWND window, double fps, bool cursor)
        : m_sink(std::move(sink)), m_window(window), m_cursor(cursor) {
        m_pacing.set(fps);
        m_thread = std::thread([this] { loop(); });
    }
    ~window_session_t() override { stop(); }

    void set_frame_rate(double fps) override { m_pacing.set(fps); }
    void repeat_last_frame() override { m_pacing.m_repeat = true; }
    void stop() override {
        m_sink->close();
        m_stop = true;
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

private:
    void loop() {
        auto next = std::chrono::steady_clock::now();
        while (!m_stop) {
            const double fps = m_pacing.fps();
            const bool repeat = m_pacing.m_repeat.exchange(false);
            if (fps <= 0 && !repeat) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                next = std::chrono::steady_clock::now();
                continue;
            }
            if (fps > 0) {
                next += std::chrono::microseconds(static_cast<int64_t>(1e6 / fps));
                const auto now = std::chrono::steady_clock::now();
                if (next < now - std::chrono::milliseconds(100)) {
                    next = now;
                }
                std::this_thread::sleep_until(next);
            }
            if (!IsWindow(m_window)) {
                m_sink->stopped("окно закрыто");
                return;
            }
            if (IsIconic(m_window)) {
                continue; // свёрнутое окно не рисуется
            }
            RECT rect{};
            if (!GetClientRect(m_window, &rect)) {
                continue;
            }
            const int w = (rect.right - rect.left) & ~1;
            const int h = (rect.bottom - rect.top) & ~1;
            if (w < 2 || h < 2) {
                continue;
            }
            auto dib = m_pool.acquire(w, h);
            if (!dib) {
                continue;
            }
            if (!PrintWindow(m_window, dib->m_dc, k_print_client_full)) {
                continue;
            }
            if (m_cursor) {
                POINT origin{0, 0};
                ClientToScreen(m_window, &origin);
                draw_cursor(*dib, origin.x, origin.y);
            }
            GdiFlush();
            m_sink->video(dib_frame(dib));
        }
    }

    std::shared_ptr<sink_t> m_sink;
    HWND m_window;
    bool m_cursor;
    pacing_t m_pacing;
    dib_pool_t m_pool;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

struct window_info_t {
    HWND m_hwnd = nullptr;
    std::string m_title;
    std::string m_app;
    int m_width = 0;
    int m_height = 0;
};

std::string process_name(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return {};
    }
    wchar_t path[MAX_PATH];
    DWORD size = MAX_PATH;
    std::string name;
    if (QueryFullProcessImageNameW(process, 0, path, &size)) {
        std::wstring_view view(path, size);
        const auto slash = view.find_last_of(L"\\/");
        if (slash != std::wstring_view::npos) {
            view.remove_prefix(slash + 1);
        }
        if (view.size() > 4 && (view.ends_with(L".exe") || view.ends_with(L".EXE"))) {
            view.remove_suffix(4);
        }
        name = to_utf8(view.data(), static_cast<int>(view.size()));
    }
    CloseHandle(process);
    return name;
}

std::vector<window_info_t> list_windows() {
    std::vector<window_info_t> out;
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto* list = reinterpret_cast<std::vector<window_info_t>*>(param);
            if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) {
                return TRUE;
            }
            if (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == GetCurrentProcessId()) {
                return TRUE;
            }
            wchar_t title[512];
            const int length = GetWindowTextW(hwnd, title, 512);
            RECT rect{};
            if (length <= 0 || !GetClientRect(hwnd, &rect) || rect.right < 64 || rect.bottom < 64) {
                return TRUE;
            }
            window_info_t info;
            info.m_hwnd = hwnd;
            info.m_title = to_utf8(title, length);
            info.m_app = process_name(pid);
            info.m_width = rect.right & ~1;
            info.m_height = rect.bottom & ~1;
            list->push_back(std::move(info));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&out));
    return out;
}

// ---------------------------------------------------------------------------------------------
// Звук: петля WASAPI. Если ОС позволяет (Windows 10 2004+), — петля по процессам: звук одного
// приложения или всей системы без самого PshonHub.

class activation_handler_t final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    activation_handler_t() : m_event(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~activation_handler_t() {
        if (m_event) {
            CloseHandle(m_event);
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        } else if (riid == __uuidof(IAgileObject)) {
            *out = static_cast<IAgileObject*>(this);
        } else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --m_refs;
        if (refs == 0) {
            delete this;
        }
        return refs;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        HRESULT activated = E_FAIL;
        ComPtr<IUnknown> unknown;
        if (SUCCEEDED(operation->GetActivateResult(&activated, unknown.GetAddressOf())) && SUCCEEDED(activated)) {
            unknown.As(&m_client);
        }
        SetEvent(m_event);
        return S_OK;
    }

    HANDLE m_event;
    ComPtr<IAudioClient> m_client;

private:
    std::atomic<ULONG> m_refs{1};
};

ComPtr<IAudioClient> activate_process_loopback(DWORD pid, bool include) {
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = include ? PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE
                                                               : PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT variant{};
    variant.vt = VT_BLOB;
    variant.blob.cbSize = sizeof(params);
    variant.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    auto* handler = new activation_handler_t();
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    ComPtr<IAudioClient> client;
    if (SUCCEEDED(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &variant,
                                              handler, operation.GetAddressOf())) &&
        WaitForSingleObject(handler->m_event, 5000) == WAIT_OBJECT_0) {
        client = handler->m_client;
    }
    handler->Release();
    return client;
}

WAVEFORMATEX float_format() {
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = 2;
    format.nSamplesPerSec = k_sample_rate;
    format.wBitsPerSample = 32;
    format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    return format;
}

class audio_session_t {
public:
    audio_session_t(std::shared_ptr<sink_t> sink, audio_mode_t mode, DWORD app_pid, bool exclude_own)
        : m_sink(std::move(sink)), m_mode(mode), m_pid(app_pid), m_exclude_own(exclude_own) {}
    ~audio_session_t() { stop(); }

    std::string start() {
        std::promise<std::string> ready;
        auto result = ready.get_future();
        m_thread = std::thread([this, ready = std::move(ready)]() mutable { loop(ready); });
        return result.get();
    }

    void stop() {
        m_stop = true;
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

private:
    ComPtr<IAudioClient> open() {
        WAVEFORMATEX format = float_format();
        constexpr REFERENCE_TIME k_buffer = 2'000'000; // 200 мс
        if (m_mode == audio_mode_t::application || m_exclude_own) {
            const bool include = m_mode == audio_mode_t::application;
            if (auto client = activate_process_loopback(include ? m_pid : GetCurrentProcessId(), include)) {
                if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                 AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                                                 k_buffer, 0, &format, nullptr))) {
                    return client;
                }
            }
            return nullptr;
        }
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                    reinterpret_cast<void**>(enumerator.GetAddressOf()))) ||
            FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())) ||
            FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(client.GetAddressOf())))) {
            return nullptr;
        }
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                      AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                          AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                      k_buffer, 0, &format, nullptr))) {
            return nullptr;
        }
        return client;
    }

    void loop(std::promise<std::string>& ready) {
        com_scope_t com;
        ComPtr<IAudioClient> client = open();
        ComPtr<IAudioCaptureClient> capture;
        if (!client || FAILED(client->GetService(__uuidof(IAudioCaptureClient),
                                                 reinterpret_cast<void**>(capture.GetAddressOf()))) ||
            FAILED(client->Start())) {
            if (m_mode == audio_mode_t::application) {
                ready.set_value("WASAPI: не удалось запустить захват звука выбранного приложения");
            } else if (m_exclude_own) {
                ready.set_value("WASAPI: захват с исключением PshonHub недоступен");
            } else {
                ready.set_value("WASAPI: не удалось запустить захват устройства вывода");
            }
            return;
        }
        ready.set_value({});
        // Без воспроизведения петля молчит; тишина дополняется, чтобы время звука не прерывалось.
        int64_t timeline_us = time::steady_us();
        while (!m_stop) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            UINT32 packet = 0;
            bool got = false;
            HRESULT status = capture->GetNextPacketSize(&packet);
            while (SUCCEEDED(status) && packet > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                status = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(status)) {
                    break;
                }
                audio_frame_t frame;
                frame.m_sample_rate = k_sample_rate;
                frame.m_channels = 2;
                frame.m_samples.resize(static_cast<size_t>(frames) * 2);
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                    std::memcpy(frame.m_samples.data(), data, frame.m_samples.size() * sizeof(float));
                }
                status = capture->ReleaseBuffer(frames);
                if (FAILED(status)) {
                    break;
                }
                const int64_t now = time::steady_us();
                frame.m_capture_us = now - static_cast<int64_t>(frames) * 1'000'000 / k_sample_rate;
                timeline_us = now;
                got = true;
                m_sink->audio(frame);
                status = capture->GetNextPacketSize(&packet);
            }
            if (FAILED(status)) {
                if (!m_stop) {
                    m_sink->stopped("захват звука прерван: устройство WASAPI недоступно");
                }
                break;
            }
            const auto planned = wasapi_silence(time::steady_us(), got, k_sample_rate, timeline_us);
            if (planned.m_frames != 0) {
                audio_frame_t silence;
                silence.m_capture_us = planned.m_capture_us;
                silence.m_samples.assign(planned.m_frames * 2, 0.0f);
                m_sink->audio(silence);
            }
        }
        client->Stop();
    }

    std::shared_ptr<sink_t> m_sink;
    audio_mode_t m_mode;
    DWORD m_pid;
    bool m_exclude_own;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

struct audio_app_t {
    DWORD m_pid = 0;
    std::string m_name;
};

// Приложения со звуковыми сеансами на устройстве вывода по умолчанию.
std::vector<audio_app_t> list_audio_apps() {
    std::vector<audio_app_t> out;
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioSessionManager2> manager;
    ComPtr<IAudioSessionEnumerator> sessions;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(enumerator.GetAddressOf()))) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())) ||
        FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(manager.GetAddressOf()))) ||
        FAILED(manager->GetSessionEnumerator(sessions.GetAddressOf()))) {
        return out;
    }
    int count = 0;
    sessions->GetCount(&count);
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> control;
        ComPtr<IAudioSessionControl2> control2;
        if (FAILED(sessions->GetSession(i, control.GetAddressOf())) || FAILED(control.As(&control2))) {
            continue;
        }
        DWORD pid = 0;
        if (control2->IsSystemSoundsSession() == S_OK || FAILED(control2->GetProcessId(&pid)) || pid == 0 ||
            pid == GetCurrentProcessId()) {
            continue;
        }
        if (std::any_of(out.begin(), out.end(), [&](const auto& a) { return a.m_pid == pid; })) {
            continue;
        }
        audio_app_t app;
        app.m_pid = pid;
        app.m_name = process_name(pid);
        if (!app.m_name.empty()) {
            out.push_back(std::move(app));
        }
    }
    return out;
}

bool process_loopback_supported() {
    // Петля по процессам — с Windows 10 2004 (сборка 19041).
    using rtl_get_version_t = LONG(WINAPI*)(OSVERSIONINFOW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto get_version =
        ntdll ? reinterpret_cast<rtl_get_version_t>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")))
              : nullptr;
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    return get_version && get_version(&info) == 0 && (info.dwMajorVersion > 10 || info.dwBuildNumber >= 19041);
}

class windows_session_t final : public session_t {
public:
    explicit windows_session_t(std::shared_ptr<sink_t> sink) : m_sink(std::move(sink)) {}
    ~windows_session_t() override { stop(); }
    audio_mode_t audio_mode() const override { return m_audio_mode; }
    bool excludes_own_audio() const override { return m_excludes_own_audio; }

    void set_frame_rate(double fps) override {
        if (m_video) {
            m_video->set_frame_rate(fps);
        }
    }
    void repeat_last_frame() override {
        if (m_video) {
            m_video->repeat_last_frame();
        }
    }
    void stop() override {
        m_sink->close();
        if (m_video) {
            m_video->stop();
        }
        if (m_audio) {
            m_audio->stop();
        }
    }

    std::shared_ptr<sink_t> m_sink;
    std::unique_ptr<session_t> m_video;
    std::unique_ptr<audio_session_t> m_audio;
    audio_mode_t m_audio_mode = audio_mode_t::none;
    bool m_excludes_own_audio = false;
};

class windows_backend_t final : public backend_t {
public:
    windows_backend_t() : m_process_loopback(process_loopback_supported()) {}

    backend_caps_t caps() const override {
        backend_caps_t caps;
        caps.m_name = "DXGI Desktop Duplication";
        caps.m_displays = true;
        caps.m_windows = true;
        caps.m_system_audio = true;
        caps.m_application_audio = m_process_loopback;
        caps.m_exclude_own_audio = m_process_loopback;
        return caps;
    }

    result_t<std::vector<source_t>> list_sources() override {
        com_scope_t com;
        std::vector<source_t> sources;
        int index = 0;
        for (const auto& ref : list_outputs()) {
            const RECT& r = ref.m_desc.DesktopCoordinates;
            source_t s;
            s.m_id = output_id(ref.m_desc);
            s.m_kind = source_kind_t::display;
            s.m_width = r.right - r.left;
            s.m_height = r.bottom - r.top;
            s.m_refresh = output_refresh(ref.m_desc);
            MONITORINFO info{};
            info.cbSize = sizeof(info);
            const bool primary = GetMonitorInfoW(ref.m_desc.Monitor, &info) && (info.dwFlags & MONITORINFOF_PRIMARY);
            s.m_title = "Экран " + std::to_string(++index) + (primary ? " (основной)" : "");
            sources.push_back(std::move(s));
        }
        for (const auto& w : list_windows()) {
            source_t s;
            s.m_id = "w:" + std::to_string(reinterpret_cast<uintptr_t>(w.m_hwnd));
            s.m_kind = source_kind_t::window;
            s.m_title = w.m_title;
            s.m_app = w.m_app;
            s.m_width = w.m_width;
            s.m_height = w.m_height;
            sources.push_back(std::move(s));
        }
        if (m_process_loopback) {
            for (const auto& app : list_audio_apps()) {
                source_t s;
                s.m_id = "a:" + std::to_string(app.m_pid);
                s.m_kind = source_kind_t::application;
                s.m_title = app.m_name;
                sources.push_back(std::move(s));
            }
        }
        if (sources.empty()) {
            return make_error(errc_t::unsupported, "нет доступных экранов");
        }
        return sources;
    }

    result_t<std::unique_ptr<session_t>> start(const options_t& options, callbacks_t callbacks) override {
        com_scope_t com;
        auto sink = std::make_shared<sink_t>();
        sink->m_callbacks = std::move(callbacks);
        auto session = std::make_unique<windows_session_t>(sink);
        const std::string& id = options.m_source_id;
        uintptr_t hwnd = 0;
        if (id.starts_with("dd:")) {
            const auto outputs = list_outputs();
            if (std::none_of(outputs.begin(), outputs.end(), [&](const auto& o) { return output_id(o.m_desc) == id; })) {
                return make_error(errc_t::not_found, "экран не найден (отключён?)");
            }
            session->m_video = std::make_unique<duplication_session_t>(sink, id, options.m_fps, options.m_cursor);
        } else if (parse_id(id, "w:", hwnd)) {
            const auto window = reinterpret_cast<HWND>(hwnd);
            if (!IsWindow(window)) {
                return make_error(errc_t::not_found, "окно не найдено (закрыто?)");
            }
            session->m_video = std::make_unique<window_session_t>(sink, window, options.m_fps, options.m_cursor);
        } else if (!id.empty()) {
            return make_error(errc_t::invalid_argument, "неизвестный источник захвата");
        }
        if (options.m_audio != audio_mode_t::none) {
            DWORD pid = 0;
            if (options.m_audio == audio_mode_t::application &&
                (!parse_id(options.m_audio_app, "a:", pid) || pid == GetCurrentProcessId() || process_name(pid).empty())) {
                return make_error(errc_t::not_found, "приложение для звука не найдено");
            }
            session->m_audio = std::make_unique<audio_session_t>(sink, options.m_audio, pid, options.m_exclude_own_audio);
            if (auto error = session->m_audio->start(); !error.empty()) {
                return make_error(errc_t::unsupported, std::move(error));
            }
            session->m_audio_mode = options.m_audio;
            session->m_excludes_own_audio = options.m_audio == audio_mode_t::system && options.m_exclude_own_audio;
        }
        if (!session->m_video && !session->m_audio) {
            return make_error(errc_t::invalid_argument, "нечего захватывать");
        }
        return std::unique_ptr<session_t>(std::move(session));
    }

private:
    bool m_process_loopback;
};

} // namespace

std::unique_ptr<backend_t> make_backend() {
    return std::make_unique<windows_backend_t>();
}

hw_decode_t query_hw_decode() {
    hw_decode_t caps;
    ComPtr<ID3D11Device> device;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 device.GetAddressOf(), nullptr, nullptr))) {
        return caps;
    }
    ComPtr<ID3D11VideoDevice> video;
    if (FAILED(device.As(&video))) {
        return caps;
    }
    const UINT count = video->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < count; ++i) {
        GUID profile{};
        if (FAILED(video->GetVideoDecoderProfile(i, &profile))) {
            continue;
        }
        caps.m_h264 |= IsEqualGUID(profile, k_profile_h264) != 0;
        caps.m_hevc |= IsEqualGUID(profile, k_profile_hevc) != 0;
        caps.m_hevc10 |= IsEqualGUID(profile, k_profile_hevc10) != 0;
        caps.m_av1 |= IsEqualGUID(profile, k_profile_av1) != 0;
    }
    return caps;
}

int64_t process_cpu_time_us() {
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        return -1;
    }
    auto us = [](const FILETIME& t) {
        return static_cast<int64_t>((static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 10;
    };
    return us(kernel) + us(user);
}

} // namespace ph::capture
