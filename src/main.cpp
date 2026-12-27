#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <shellapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audioclient.h>
#include <objbase.h>
#include <gdiplus.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>

namespace {

constexpr UINT IDI_APP_ICON = 101;
constexpr UINT ID_TRAY_ICON = 1;
constexpr UINT IDM_EXIT = 1001;

constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_OSD_UPDATE = WM_APP + 2;

constexpr UINT_PTR TIMER_OSD_FADE = 1;
constexpr DWORD OSD_HOLD_MS = 1200;
constexpr DWORD OSD_FADE_MS = 240;
constexpr UINT OSD_TICK_MS = 16;

// {7D4A1E90-4A31-4C9B-B781-319E05C8F210}
constexpr GUID kVolumeEventContext = {
    0x7d4a1e90, 0x4a31, 0x4c9b, {0xb7, 0x81, 0x31, 0x9e, 0x05, 0xc8, 0xf2, 0x10}};

// Shared lock-free state between Mouse Hook (Main thread) and WASAPI Worker thread
HWND g_hwndMain = nullptr;
HHOOK g_mouseHook = nullptr;
int g_wheelAccum = 0;
UINT g_msgTaskbarCreated = 0;

HANDLE g_audioEvent = nullptr;
std::atomic<bool> g_workerStop{false};
std::atomic<bool> g_deviceChanged{false};
std::atomic<bool> g_audioDirty{false};
std::atomic<bool> g_osdPosted{false};

std::atomic<int> g_targetPct{50};
std::atomic<bool> g_targetMuted{false};
std::atomic<bool> g_audioReady{false};

// Minimal RAII COM smart pointer (zero external dependencies, zero leaks)
template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    ComPtr(ComPtr&& other) noexcept : m_ptr(other.m_ptr) { other.m_ptr = nullptr; }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            Reset();
            m_ptr = other.m_ptr;
            other.m_ptr = nullptr;
        }
        return *this;
    }

    void Reset() noexcept {
        if (m_ptr) {
            m_ptr->Release();
            m_ptr = nullptr;
        }
    }

    T* Get() const noexcept { return m_ptr; }
    T* operator->() const noexcept { return m_ptr; }
    explicit operator bool() const noexcept { return m_ptr != nullptr; }

    T** ReleaseAndGetAddressOf() noexcept {
        Reset();
        return &m_ptr;
    }

private:
    T* m_ptr = nullptr;
};

// Listens for default audio output device changes from Windows
class DeviceNotificationClient final : public IMMNotificationClient {
public:
    DeviceNotificationClient() = default;

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        LONG count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(count);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppvObject = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            g_deviceChanged.store(true, std::memory_order_release);
            if (g_audioEvent) {
                SetEvent(g_audioEvent);
            }
        }
        return S_OK;
    }

private:
    ~DeviceNotificationClient() = default;
    std::atomic<LONG> m_refCount{1};
};

// Keeps g_targetPct / g_targetMuted live-synced when external apps or Windows change volume
class EndpointVolumeCallback final : public IAudioEndpointVolumeCallback {
public:
    EndpointVolumeCallback() = default;

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        LONG count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(count);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioEndpointVolumeCallback)) {
            *ppvObject = static_cast<IAudioEndpointVolumeCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA pNotify) override {
        if (!pNotify) return S_OK;
        // Ignore our own volume changes so we never overwrite newer scroll notches
        if (IsEqualGUID(pNotify->guidEventContext, kVolumeEventContext)) {
            return S_OK;
        }
        if (!g_audioDirty.load(std::memory_order_acquire)) {
            int pct = std::clamp(static_cast<int>(std::lround(pNotify->fMasterVolume * 100.0f)), 0, 100);
            g_targetPct.store(pct, std::memory_order_release);
            g_targetMuted.store(pNotify->bMuted != FALSE, std::memory_order_release);
        }
        return S_OK;
    }

private:
    ~EndpointVolumeCallback() = default;
    std::atomic<LONG> m_refCount{1};
};

// Lives exclusively on the dedicated AudioWorkerThread (MTA COM)
class AudioWorker {
public:
    AudioWorker() = default;
    ~AudioWorker() { Shutdown(); }

    AudioWorker(const AudioWorker&) = delete;
    AudioWorker& operator=(const AudioWorker&) = delete;

    bool Init() {
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(m_enumerator.ReleaseAndGetAddressOf()));
        if (FAILED(hr) || !m_enumerator) {
            return false;
        }

        m_deviceNotify = new DeviceNotificationClient();
        m_enumerator->RegisterEndpointNotificationCallback(m_deviceNotify);

        m_volCallback = new EndpointVolumeCallback();
        BindDefaultEndpoint();
        return true;
    }

    void Shutdown() {
        UnbindEndpoint();
        if (m_enumerator && m_deviceNotify) {
            m_enumerator->UnregisterEndpointNotificationCallback(m_deviceNotify);
        }
        if (m_deviceNotify) {
            m_deviceNotify->Release();
            m_deviceNotify = nullptr;
        }
        if (m_volCallback) {
            m_volCallback->Release();
            m_volCallback = nullptr;
        }
        m_enumerator.Reset();
    }

    void RunLoop() {
        while (!g_workerStop.load(std::memory_order_acquire)) {
            WaitForSingleObject(g_audioEvent, INFINITE);
            if (g_workerStop.load(std::memory_order_acquire)) {
                break;
            }

            if (g_deviceChanged.exchange(false, std::memory_order_acq_rel)) {
                BindDefaultEndpoint();
            }

            // Drain any rapid scroll bursts: each loop iteration jumps straight to the latest target!
            while (g_audioDirty.exchange(false, std::memory_order_acq_rel)) {
                if (g_workerStop.load(std::memory_order_acquire)) {
                    break;
                }
                if (g_deviceChanged.exchange(false, std::memory_order_acq_rel)) {
                    BindDefaultEndpoint();
                }

                const int targetPct = g_targetPct.load(std::memory_order_acquire);
                const bool targetMuted = g_targetMuted.load(std::memory_order_acquire);
                ApplyTarget(targetPct, targetMuted);
            }
        }
    }

private:
    void UnbindEndpoint() {
        if (m_endpointVolume && m_volCallback) {
            m_endpointVolume->UnregisterControlChangeNotify(m_volCallback);
        }
        m_endpointVolume.Reset();
        m_lastAppliedPct = -1;
        m_lastAppliedMuted = false;
        g_audioReady.store(false, std::memory_order_release);
    }

    bool BindDefaultEndpoint() {
        UnbindEndpoint();
        if (!m_enumerator) return false;

        ComPtr<IMMDevice> device;
        HRESULT hr = m_enumerator->GetDefaultAudioEndpoint(
            eRender, eConsole, device.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !device) {
            return false;
        }

        hr = device->Activate(
            __uuidof(IAudioEndpointVolume),
            CLSCTX_ALL,
            nullptr,
            reinterpret_cast<void**>(m_endpointVolume.ReleaseAndGetAddressOf()));
        if (FAILED(hr) || !m_endpointVolume) {
            return false;
        }

        if (m_volCallback) {
            m_endpointVolume->RegisterControlChangeNotify(m_volCallback);
        }

        float scalar = 0.0f;
        BOOL muted = FALSE;
        if (SUCCEEDED(m_endpointVolume->GetMasterVolumeLevelScalar(&scalar))) {
            m_endpointVolume->GetMute(&muted);
            int pct = std::clamp(static_cast<int>(std::lround(scalar * 100.0f)), 0, 100);
            m_lastAppliedPct = pct;
            m_lastAppliedMuted = (muted != FALSE);
            g_targetPct.store(pct, std::memory_order_release);
            g_targetMuted.store(muted != FALSE, std::memory_order_release);
            g_audioReady.store(true, std::memory_order_release);
        }
        return true;
    }

    void ApplyTarget(int targetPct, bool targetMuted) {
        if (!m_endpointVolume && !BindDefaultEndpoint()) {
            return;
        }

        auto tryApply = [&]() -> HRESULT {
            if (m_lastAppliedMuted && !targetMuted) {
                HRESULT hr = m_endpointVolume->SetMute(FALSE, &kVolumeEventContext);
                if (FAILED(hr)) return hr;
                m_lastAppliedMuted = false;
            }
            if (targetPct != m_lastAppliedPct) {
                float scalar = static_cast<float>(targetPct) / 100.0f;
                HRESULT hr = m_endpointVolume->SetMasterVolumeLevelScalar(scalar, &kVolumeEventContext);
                if (FAILED(hr)) return hr;
                m_lastAppliedPct = targetPct;
            }
            return S_OK;
        };

        if (FAILED(tryApply())) {
            if (BindDefaultEndpoint()) {
                tryApply();
            }
        }
    }

    ComPtr<IMMDeviceEnumerator> m_enumerator;
    ComPtr<IAudioEndpointVolume> m_endpointVolume;
    DeviceNotificationClient* m_deviceNotify = nullptr;
    EndpointVolumeCallback* m_volCallback = nullptr;
    int m_lastAppliedPct = -1;
    bool m_lastAppliedMuted = false;
};

DWORD WINAPI AudioWorkerThreadProc(LPVOID) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        AudioWorker worker;
        if (worker.Init()) {
            worker.RunLoop();
        }
        worker.Shutdown();
        CoUninitialize();
    }
    return 0;
}

// Helper to create a rounded rectangle GraphicsPath
void AddRoundedRect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    if (d <= 0.0f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

// Translucent, click-through, non-activating OSD pill on the primary monitor.
// Uses a single persistent DIB surface (zero per-frame GDI allocations).
class VolumeOsd {
public:
    VolumeOsd() = default;
    ~VolumeOsd() { Destroy(); }

    VolumeOsd(const VolumeOsd&) = delete;
    VolumeOsd& operator=(const VolumeOsd&) = delete;

    bool Init(HINSTANCE hInst) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &VolumeOsd::WndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = kClassName;
        RegisterClassExW(&wc);

        m_hwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kClassName,
            L"",
            WS_POPUP,
            0, 0, 1, 1,
            nullptr,
            nullptr,
            hInst,
            this);
        return m_hwnd != nullptr;
    }

    void Destroy() {
        if (m_hwnd) {
            KillTimer(m_hwnd, TIMER_OSD_FADE);
            DestroyWindow(m_hwnd);
            m_hwnd = nullptr;
        }
        FreeSurface();
    }

    void ShowVolume(int percent, bool muted) {
        if (!m_hwnd) return;

        m_percent = std::clamp(percent, 0, 100);
        m_muted = muted;
        m_lastShowTick = GetTickCount64();

        UINT dpi = GetPrimaryMonitorDpi();
        EnsureSurface(dpi);
        RenderSurface();

        if (!m_visible) {
            RECT workArea = GetPrimaryWorkArea();
            int marginBottom = MulDiv(48, static_cast<int>(dpi), 96);
            m_posX = workArea.left + ((workArea.right - workArea.left) - m_width) / 2;
            m_posY = workArea.bottom - m_height - marginBottom;
            if (m_posY < workArea.top + 8) m_posY = workArea.top + 8;

            Present(255);
            ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(
                m_hwnd, HWND_TOPMOST, m_posX, m_posY, m_width, m_height,
                SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOMOVE | SWP_SHOWWINDOW);
            m_visible = true;
        } else {
            Present(255);
        }

        if (!m_timerActive) {
            SetTimer(m_hwnd, TIMER_OSD_FADE, OSD_TICK_MS, nullptr);
            m_timerActive = true;
        }
    }

private:
    static constexpr const wchar_t* kClassName = L"MouseVolume_OSD_Window";

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<VolumeOsd*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && msg == WM_TIMER && wParam == TIMER_OSD_FADE) {
            self->OnTimer();
            return 0;
        }
        if (msg == WM_MOUSEACTIVATE) {
            return MA_NOACTIVATE;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void OnTimer() {
        ULONGLONG elapsed = GetTickCount64() - m_lastShowTick;
        if (elapsed < OSD_HOLD_MS) {
            return;
        }
        ULONGLONG fadeElapsed = elapsed - OSD_HOLD_MS;
        if (fadeElapsed >= OSD_FADE_MS) {
            KillTimer(m_hwnd, TIMER_OSD_FADE);
            m_timerActive = false;
            ShowWindow(m_hwnd, SW_HIDE);
            m_visible = false;
            return;
        }
        float t = 1.0f - (static_cast<float>(fadeElapsed) / static_cast<float>(OSD_FADE_MS));
        BYTE alpha = static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(t * 255.0f)), 0, 255));
        Present(alpha);
    }

    static RECT GetPrimaryWorkArea() {
        POINT pt{0, 0};
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            return mi.rcWork;
        }
        RECT rc{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        return rc;
    }

    static UINT GetPrimaryMonitorDpi() {
        using GetDpiForSystemFn = UINT(WINAPI*)();
        static auto fn = reinterpret_cast<GetDpiForSystemFn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem")));
        if (fn) {
            UINT dpi = fn();
            if (dpi >= 96) return dpi;
        }
        HDC hdc = GetDC(nullptr);
        UINT dpi = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
        if (hdc) ReleaseDC(nullptr, hdc);
        return dpi >= 96 ? dpi : 96;
    }

    void EnsureSurface(UINT dpi) {
        if (m_memDC && m_dib && m_dpi == dpi) {
            return;
        }
        FreeSurface();

        m_dpi = dpi;
        m_width = MulDiv(248, static_cast<int>(dpi), 96);
        m_height = MulDiv(56, static_cast<int>(dpi), 96);

        HDC screenDC = GetDC(nullptr);
        m_memDC = CreateCompatibleDC(screenDC);
        ReleaseDC(nullptr, screenDC);

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = m_width;
        bmi.bmiHeader.biHeight = -m_height; // top-down DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        m_dib = CreateDIBSection(m_memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (m_dib) {
            m_oldBmp = static_cast<HBITMAP>(SelectObject(m_memDC, m_dib));
        }

        const float scale = static_cast<float>(dpi) / 96.0f;
        m_fontFamily = new Gdiplus::FontFamily(L"Segoe UI");
        m_font = new Gdiplus::Font(m_fontFamily, 13.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        m_stringFmt = new Gdiplus::StringFormat();
        m_stringFmt->SetAlignment(Gdiplus::StringAlignmentFar);
        m_stringFmt->SetLineAlignment(Gdiplus::StringAlignmentCenter);
    }

    void FreeSurface() {
        delete m_stringFmt;
        m_stringFmt = nullptr;
        delete m_font;
        m_font = nullptr;
        delete m_fontFamily;
        m_fontFamily = nullptr;

        if (m_memDC) {
            if (m_oldBmp) {
                SelectObject(m_memDC, m_oldBmp);
                m_oldBmp = nullptr;
            }
            if (m_dib) {
                DeleteObject(m_dib);
                m_dib = nullptr;
            }
            DeleteDC(m_memDC);
            m_memDC = nullptr;
        }
        m_dpi = 0;
        m_width = 0;
        m_height = 0;
    }

    void RenderSurface() {
        if (!m_memDC || !m_dib) return;

        const float scale = static_cast<float>(m_dpi) / 96.0f;
        const float w = static_cast<float>(m_width);
        const float h = static_cast<float>(m_height);

        Gdiplus::Graphics g(m_memDC);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        const float pad = 4.0f * scale;
        const float cardX = pad;
        const float cardY = pad;
        const float cardW = w - pad * 2.0f;
        const float cardH = h - pad * 2.0f;
        const float radius = cardH * 0.5f;

        {
            Gdiplus::GraphicsPath shadowPath;
            AddRoundedRect(shadowPath, cardX, cardY + 1.5f * scale, cardW, cardH, radius);
            Gdiplus::SolidBrush shadowBrush(Gdiplus::Color(70, 0, 0, 0));
            g.FillPath(&shadowBrush, &shadowPath);
        }

        Gdiplus::GraphicsPath bgPath;
        AddRoundedRect(bgPath, cardX, cardY, cardW, cardH, radius);
        {
            Gdiplus::SolidBrush bgBrush(Gdiplus::Color(234, 24, 26, 32));
            g.FillPath(&bgBrush, &bgPath);

            Gdiplus::Pen borderPen(Gdiplus::Color(55, 255, 255, 255), 1.0f * scale);
            g.DrawPath(&borderPen, &bgPath);
        }

        const bool isEffectivelyMuted = m_muted || m_percent == 0;
        const Gdiplus::Color accentColor = isEffectivelyMuted
            ? Gdiplus::Color(255, 132, 138, 150)
            : Gdiplus::Color(255, 96, 205, 255);
        const Gdiplus::Color iconColor = isEffectivelyMuted
            ? Gdiplus::Color(255, 160, 166, 178)
            : Gdiplus::Color(255, 242, 246, 252);

        const float iconLeft = cardX + 16.0f * scale;
        const float centerY = cardY + cardH * 0.5f;
        {
            Gdiplus::PointF cone[6] = {
                {iconLeft + 0.0f * scale, centerY - 3.2f * scale},
                {iconLeft + 4.2f * scale, centerY - 3.2f * scale},
                {iconLeft + 9.4f * scale, centerY - 7.8f * scale},
                {iconLeft + 9.4f * scale, centerY + 7.8f * scale},
                {iconLeft + 4.2f * scale, centerY + 3.2f * scale},
                {iconLeft + 0.0f * scale, centerY + 3.2f * scale},
            };
            Gdiplus::SolidBrush iconBrush(iconColor);
            g.FillPolygon(&iconBrush, cone, 6);

            Gdiplus::Pen wavePen(isEffectivelyMuted ? iconColor : accentColor, 1.6f * scale);
            wavePen.SetStartCap(Gdiplus::LineCapRound);
            wavePen.SetEndCap(Gdiplus::LineCapRound);

            if (isEffectivelyMuted) {
                g.DrawLine(&wavePen,
                    iconLeft + 12.8f * scale, centerY - 3.5f * scale,
                    iconLeft + 18.8f * scale, centerY + 3.5f * scale);
                g.DrawLine(&wavePen,
                    iconLeft + 18.8f * scale, centerY - 3.5f * scale,
                    iconLeft + 12.8f * scale, centerY + 3.5f * scale);
            } else {
                if (m_percent >= 1) {
                    g.DrawArc(&wavePen,
                        iconLeft + 8.5f * scale, centerY - 4.2f * scale,
                        6.8f * scale, 8.4f * scale, -50.0f, 100.0f);
                }
                if (m_percent >= 35) {
                    g.DrawArc(&wavePen,
                        iconLeft + 10.0f * scale, centerY - 7.0f * scale,
                        10.2f * scale, 14.0f * scale, -50.0f, 100.0f);
                }
            }
        }

        const float barLeft = cardX + 46.0f * scale;
        const float barRight = cardX + cardW - 54.0f * scale;
        const float barW = std::max(20.0f * scale, barRight - barLeft);
        const float barH = 6.0f * scale;
        const float barY = centerY - barH * 0.5f;
        const float barRadius = barH * 0.5f;

        {
            Gdiplus::GraphicsPath trackPath;
            AddRoundedRect(trackPath, barLeft, barY, barW, barH, barRadius);
            Gdiplus::SolidBrush trackBrush(Gdiplus::Color(60, 255, 255, 255));
            g.FillPath(&trackBrush, &trackPath);

            if (m_percent > 0) {
                float fillW = barW * (static_cast<float>(m_percent) / 100.0f);
                if (fillW < barH) fillW = barH;
                Gdiplus::GraphicsPath fillPath;
                AddRoundedRect(fillPath, barLeft, barY, fillW, barH, barRadius);
                Gdiplus::SolidBrush fillBrush(accentColor);
                g.FillPath(&fillBrush, &fillPath);
            }
        }

        if (m_font && m_stringFmt) {
            wchar_t text[16]{};
            std::swprintf(text, 16, L"%d%%", m_percent);

            Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 242, 246, 252));
            Gdiplus::RectF textRect(
                barRight + 4.0f * scale,
                cardY,
                (cardX + cardW - 14.0f * scale) - (barRight + 4.0f * scale),
                cardH);
            g.DrawString(text, -1, m_font, textRect, m_stringFmt, &textBrush);
        }
    }

    void Present(BYTE alpha) {
        if (!m_hwnd || !m_memDC) return;
        POINT ptSrc{0, 0};
        POINT ptDst{m_posX, m_posY};
        SIZE sz{m_width, m_height};
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = alpha;
        bf.AlphaFormat = AC_SRC_ALPHA;

        UpdateLayeredWindow(m_hwnd, nullptr, &ptDst, &sz, m_memDC, &ptSrc, 0, &bf, ULW_ALPHA);
    }

    HWND m_hwnd = nullptr;
    HDC m_memDC = nullptr;
    HBITMAP m_dib = nullptr;
    HBITMAP m_oldBmp = nullptr;
    Gdiplus::FontFamily* m_fontFamily = nullptr;
    Gdiplus::Font* m_font = nullptr;
    Gdiplus::StringFormat* m_stringFmt = nullptr;
    UINT m_dpi = 0;
    int m_width = 0;
    int m_height = 0;
    int m_posX = 0;
    int m_posY = 0;
    int m_percent = 0;
    bool m_muted = false;
    bool m_visible = false;
    bool m_timerActive = false;
    ULONGLONG m_lastShowTick = 0;
};

void ApplyScrollSteps(int steps) {
    if (steps == 0 || !g_audioReady.load(std::memory_order_acquire)) {
        return;
    }

    int cur = g_targetPct.load(std::memory_order_relaxed);
    int next = 0;
    do {
        next = std::clamp(cur + steps, 0, 100);
    } while (!g_targetPct.compare_exchange_weak(
        cur, next, std::memory_order_acq_rel, std::memory_order_relaxed));

    if (steps > 0 && next > 0) {
        g_targetMuted.store(false, std::memory_order_release);
    }

    // Wake background WASAPI worker thread (coalesces rapid bursts automatically)
    g_audioDirty.store(true, std::memory_order_release);
    if (g_audioEvent) {
        SetEvent(g_audioEvent);
    }

    // Post coalesced OSD update to main thread
    if (g_hwndMain && !g_osdPosted.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(g_hwndMain, WM_APP_OSD_UPDATE, 0, 0);
    }
}

LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        if (wParam == WM_LBUTTONUP) {
            g_wheelAccum = 0;
        } else if (wParam == WM_MOUSEWHEEL) {
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
                const short delta = static_cast<short>(HIWORD(ms->mouseData));
                g_wheelAccum += delta;
                const int steps = g_wheelAccum / WHEEL_DELTA;
                if (steps != 0) {
                    g_wheelAccum -= steps * WHEEL_DELTA;
                    ApplyScrollSteps(steps);
                }
                // Consume wheel scroll so the underlying window does not scroll while adjusting volume
                return 1;
            } else {
                g_wheelAccum = 0;
            }
        }
    }
    return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);
}

struct AppState {
    HINSTANCE hInst = nullptr;
    HICON hTrayIcon = nullptr;
    NOTIFYICONDATAW nid{};
    bool trayAdded = false;
    VolumeOsd osd;

    void AddTrayIcon(HWND hwnd) {
        nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = ID_TRAY_ICON;
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY;
        nid.hIcon = hTrayIcon;
        std::wcsncpy(nid.szTip, L"MouseVolume (LMB + Rulla = \u00B11%)", ARRAYSIZE(nid.szTip) - 1);
        trayAdded = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
    }

    void RemoveTrayIcon() {
        if (trayAdded) {
            Shell_NotifyIconW(NIM_DELETE, &nid);
            trayAdded = false;
        }
    }

    void ShowTrayMenu(HWND hwnd) {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;

        AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"MouseVolume");
        AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"Mouse 1 + Rulla = \u00B11% volume");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Lopeta");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        TrackPopupMenuEx(menu, TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd, nullptr);
        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }
};

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }

    auto* app = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!app) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (g_msgTaskbarCreated != 0 && msg == g_msgTaskbarCreated) {
        app->AddTrayIcon(hwnd);
        return 0;
    }

    switch (msg) {
        case WM_APP_OSD_UPDATE: {
            g_osdPosted.store(false, std::memory_order_release);
            const int pct = g_targetPct.load(std::memory_order_acquire);
            const bool muted = g_targetMuted.load(std::memory_order_acquire);
            app->osd.ShowVolume(pct, muted);
            return 0;
        }

        case WM_APP_TRAY:
            if (lParam == WM_RBUTTONUP || lParam == WM_LBUTTONUP || lParam == WM_CONTEXTMENU) {
                app->ShowTrayMenu(hwnd);
            }
            return 0;

        case WM_COMMAND:
            if (LOWORD(wParam) == IDM_EXIT) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;

        case WM_DESTROY:
            app->RemoveTrayIcon();
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void EnableDpiAwareness() {
    using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto fn = reinterpret_cast<SetDpiCtxFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext")));
    if (fn) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    } else {
        SetProcessDPIAware();
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    HANDLE singleInstanceMutex = CreateMutexW(nullptr, TRUE, L"Local\\MouseVolume_SingleInstance_v1");
    if (singleInstanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(singleInstanceMutex);
        return 0;
    }

    EnableDpiAwareness();

    Gdiplus::GdiplusStartupInput gdipInput;
    ULONG_PTR gdipToken = 0;
    bool gdipStarted = (Gdiplus::GdiplusStartup(&gdipToken, &gdipInput, nullptr) == Gdiplus::Ok);

    g_workerStop.store(false, std::memory_order_release);
    g_audioEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE workerThread = CreateThread(nullptr, 0, &AudioWorkerThreadProc, nullptr, 0, nullptr);

    {
        AppState app;
        app.hInst = hInst;
        app.hTrayIcon = static_cast<HICON>(LoadImageW(
            hInst,
            MAKEINTRESOURCEW(IDI_APP_ICON),
            IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON),
            GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR));
        if (!app.hTrayIcon) {
            app.hTrayIcon = LoadIconW(nullptr, IDI_APPLICATION);
        }

        g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &MainWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"MouseVolume_Main_Window";
        RegisterClassExW(&wc);

        g_hwndMain = CreateWindowExW(
            0,
            wc.lpszClassName,
            L"MouseVolume",
            0,
            0, 0, 0, 0,
            nullptr,
            nullptr,
            hInst,
            &app);

        if (g_hwndMain) {
            app.osd.Init(hInst);
            app.AddTrayIcon(g_hwndMain);

            g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &LowLevelMouseProc, hInst, 0);

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            if (g_mouseHook) {
                UnhookWindowsHookEx(g_mouseHook);
                g_mouseHook = nullptr;
            }
            app.RemoveTrayIcon();
            app.osd.Destroy();
            g_hwndMain = nullptr;
        }

        if (app.hTrayIcon) {
            DestroyIcon(app.hTrayIcon);
            app.hTrayIcon = nullptr;
        }
    }

    // Cleanly stop audio worker thread
    g_workerStop.store(true, std::memory_order_release);
    if (g_audioEvent) {
        SetEvent(g_audioEvent);
    }
    if (workerThread) {
        WaitForSingleObject(workerThread, 2000);
        CloseHandle(workerThread);
    }
    if (g_audioEvent) {
        CloseHandle(g_audioEvent);
        g_audioEvent = nullptr;
    }

    if (gdipStarted) {
        Gdiplus::GdiplusShutdown(gdipToken);
    }

    if (singleInstanceMutex) {
        CloseHandle(singleInstanceMutex);
    }
    return 0;
}
