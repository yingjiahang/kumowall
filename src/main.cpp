// kumowall - a tiny, resource-efficient video live wallpaper for Windows 10/11.
//
// Design goals (in priority order):
//   1. Next to no cost when the wallpaper can't be seen: decoder paused, only a cheap window check
//      a few times a second (and none at all while locked, on battery or with the screen off).
//   2. Minimal cost while visible: Media Foundation hardware-decodes into its own swap chain,
//      which DirectComposition hands straight to DWM (overlay-capable). The app's thread never
//      touches a frame - it sleeps in GetMessage the whole time the video plays.
//   3. Small footprint: one native exe, no runtime, no framework, audio streams never decoded.
//
// Copyright (C) 2026 Jiahang Ying
//
// This program is free software: you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation, either version 3 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without
// even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
// General Public License for more details. You should have received a copy of the GNU General
// Public License along with this program. If not, see <https://www.gnu.org/licenses/>.
//
// Additional terms under GNU GPL version 3 section 7 (see NOTICE): the author attribution and
// project link shown in the About screen must be kept in all copies and modified versions, and
// modified versions must be marked as changed from the original.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <wtsapi32.h>
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <mfreadwrite.h>
#include <codecapi.h>
#include <commctrl.h>
#include <intrin.h>
#include <wrl/client.h>
#include <vector>
#include <string>
#include <algorithm>
#include <atomic>
#include <memory>
#include <cmath>
#include "version.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------------------------
// Constants & state
// ---------------------------------------------------------------------------------------------
static const wchar_t* kAppName      = L"kumowall";
static const wchar_t* kMainClass    = L"kumowall.Main";
static const wchar_t* kSurfaceClass = L"kumowall.Surface";
static const wchar_t* kRunKey       = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

enum : UINT { WM_APP_TRAY = WM_APP + 1, WM_APP_MEDIA, WM_APP_RESET, WM_APP_CONVERT };
enum : UINT_PTR { TIMER_OCCLUSION = 1, TIMER_OCC_DEBOUNCE, TIMER_REBUILD, TIMER_RESET, TIMER_SAVED_VIDEO };
enum : UINT {
    ID_PAUSE = 100, ID_OPEN, ID_BATTERY, ID_ALLMON, ID_STARTUP, ID_EXIT, ID_TIPS, ID_DESKTOPONLY, ID_CANCELCOPY, ID_ABOUT,
    ID_TIP_COPY = 200, // command links in the performance tips dialog
};

struct Config {
    std::wstring video;
    std::wstring tipsShownFor;     // video the "may be heavy" notice was last shown for (shown once per video)
    bool pauseOnBattery = true;
    bool allMonitors    = true;
    bool desktopOnly    = false;   // play only while the desktop itself is in front
};

struct Surface {
    HWND hwnd = nullptr;
    RECT work{};                          // monitor work area (screen coords) for occlusion
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;   // shows the shared video surface, scaled/cropped to "cover"
    bool covered = false;
    HRGN uncovered = nullptr;             // during a check: the part of the work area no window hides yet
};

static HINSTANCE g_inst;
static HWND      g_main;
static HICON     g_icon;
static UINT      g_msgTaskbarCreated;
static Config    g_cfg;
static std::wstring g_ini;

static ComPtr<ID3D11Device>         g_dev;
static ComPtr<IMFDXGIDeviceManager> g_mgr;
static UINT                          g_mgrToken;
static ComPtr<IDCompositionDevice>  g_dcomp;
static ComPtr<IMFMediaEngine>       g_engine;
static ComPtr<IUnknown>             g_videoSurface; // DComp surface wrapping the engine's swap chain

static std::vector<Surface> g_surfaces;
static bool   g_legacyDesktop = false;
static int    g_parentRetries = 0;   // rebuild attempts while the desktop windows aren't ready yet
static DWORD  g_vw = 0, g_vh = 0;
static bool   g_ready = false, g_playing = false, g_loadFailed = false;
static std::wstring g_source;        // video actually loaded; differs from g_cfg.video while the saved file is missing
static WORD   g_engineGen = 0;       // bumped per engine, so events from an old engine are ignored
static int    g_resetTries = 0;      // device resets since the last good frame
static int    g_savedRetries = 0;    // checks for a saved video that was missing at startup
static bool   g_manualPause = false, g_locked = false, g_displayOff = false, g_onBattery = false, g_allCovered = false;
static bool   g_appInFront = false;  // desktop-only mode: some app has the focus
static HWINEVENTHOOK g_hooks[2];

// What the performance check found about this PC and the current video.
struct PerfInfo {
    std::wstring cpu, gpu, codec;
    UINT   threads = 0, gpuMemMB = 0;
    double ramGB = 0;
    bool   simulated = false, hasBattery = false;
    // Current video (read from its file, independent of the engine)
    UINT   vw = 0, vh = 0, fpsNum = 0, fpsDen = 1;
    double durationSec = 0;
    bool   isH264 = false, hwDecode = false, known = false;
    double Fps() const { return fpsNum && fpsDen ? (double)fpsNum / fpsDen : 0; }
    bool   WeakPC() const { return threads <= 4 || ramGB < 7.0; }
};
static PerfInfo g_perf;
static bool     g_tipsBalloon = false; // the last balloon was the "may be heavy" notice (a click opens the tips)

// Background "lighter copy" conversion
static HANDLE            g_convThread = nullptr;
static std::atomic<bool> g_convCancel{false};
static int               g_convPct = 0;
static std::wstring      g_convSource;   // the video the copy is being made from

static void UpdatePlayState();
static void SaveConfig();
static void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);

// ---------------------------------------------------------------------------------------------
// Config (ini in %APPDATA%\kumowall)
// ---------------------------------------------------------------------------------------------
static void LoadConfig() {
    wchar_t appdata[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    std::wstring dir = (n && n < MAX_PATH) ? std::wstring(appdata) + L"\\kumowall" : L".";
    CreateDirectoryW(dir.c_str(), nullptr);
    g_ini = dir + L"\\kumowall.ini";

    wchar_t buf[2048];
    GetPrivateProfileStringW(L"kumowall", L"Video", L"", buf, 2048, g_ini.c_str());
    g_cfg.video          = buf;
    g_cfg.pauseOnBattery = GetPrivateProfileIntW(L"kumowall", L"PauseOnBattery", 1, g_ini.c_str()) != 0;
    g_cfg.allMonitors    = GetPrivateProfileIntW(L"kumowall", L"AllMonitors", 1, g_ini.c_str()) != 0;
    g_cfg.desktopOnly    = GetPrivateProfileIntW(L"kumowall", L"DesktopOnly", 0, g_ini.c_str()) != 0;
    GetPrivateProfileStringW(L"kumowall", L"TipsShownFor", L"", buf, 2048, g_ini.c_str());
    g_cfg.tipsShownFor   = buf;

    // WritePrivateProfileStringW writes ANSI unless the file already starts with a UTF-16 BOM, which
    // turns any character outside the system code page in a video path into '?'. Make sure the file
    // is UTF-16 (rewriting an old ANSI one with the values just read) before anything is saved.
    bool unicode = false;
    HANDLE f = CreateFileW(g_ini.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        BYTE bom[2] = {};
        DWORD got = 0;
        unicode = ReadFile(f, bom, 2, &got, nullptr) && got == 2 && bom[0] == 0xFF && bom[1] == 0xFE;
        CloseHandle(f);
    }
    if (!unicode) {
        f = CreateFileW(g_ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            const BYTE bom[2] = {0xFF, 0xFE};
            DWORD wrote = 0;
            WriteFile(f, bom, 2, &wrote, nullptr);
            CloseHandle(f);
            SaveConfig();
        }
    }
}

static void SaveConfig() {
    auto w = [](const wchar_t* k, const std::wstring& v) { WritePrivateProfileStringW(L"kumowall", k, v.c_str(), g_ini.c_str()); };
    w(L"Video", g_cfg.video);
    w(L"PauseOnBattery", g_cfg.pauseOnBattery ? L"1" : L"0");
    w(L"AllMonitors", g_cfg.allMonitors ? L"1" : L"0");
    w(L"DesktopOnly", g_cfg.desktopOnly ? L"1" : L"0");
    w(L"TipsShownFor", g_cfg.tipsShownFor);
}

static bool IsStartup() {
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kAppName, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

static void SetStartup(bool on) {
    if (on) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
        RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kAppName, REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kAppName);
    }
}

static void TrimMemory() { SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1); }

// ---------------------------------------------------------------------------------------------
// Tray
// ---------------------------------------------------------------------------------------------
static void Tray(DWORD op, const wchar_t* balloon = nullptr) {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_main;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = g_icon;
    const wchar_t* state = g_loadFailed ? L"couldn't play the video - right-click to choose another"
                         : !g_ready ? (!g_source.empty() ? L"loading"
                                       : g_cfg.video.empty() ? L"no video - right-click to choose"
                                       : L"waiting for the video file")
                         : g_manualPause ? L"paused"
                         : g_playing ? L"playing"
                         // Automatic pauses say why, so a still wallpaper never looks like a bug.
                         : g_locked ? L"idle - PC locked"
                         : g_displayOff ? L"idle - screen off"
                         : (g_cfg.pauseOnBattery && g_onBattery) ? L"idle - on battery"
                         : g_appInFront ? L"idle - an app is in front"
                         : L"idle - desktop covered";
    if (g_convThread) swprintf_s(nid.szTip, L"kumowall - making a lighter copy, %d%%", g_convPct);
    else swprintf_s(nid.szTip, L"kumowall - %s", state);
    // This runs on every occlusion tick: only bother Explorer when something actually changed.
    static wchar_t lastTip[ARRAYSIZE(nid.szTip)] = {};
    if (op == NIM_MODIFY && !balloon && !wcscmp(lastTip, nid.szTip)) return;
    wcscpy_s(lastTip, nid.szTip);
    SetWindowTextW(g_main, nid.szTip); // lets scripts/tools query state via the hidden window title
    if (balloon) {
        nid.uFlags |= NIF_INFO;
        wcscpy_s(nid.szInfoTitle, kAppName);
        wcsncpy_s(nid.szInfo, balloon, _TRUNCATE);
        nid.dwInfoFlags = NIIF_NONE;
    }
    Shell_NotifyIconW(op, &nid);
    if (op == NIM_ADD) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
}

// ---------------------------------------------------------------------------------------------
// D3D / Media Foundation
// ---------------------------------------------------------------------------------------------
class EngineNotify final : public IMFMediaEngineNotify {
    LONG ref_ = 1;
    WORD gen_;
public:
    explicit EngineNotify(WORD gen) : gen_(gen) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return r;
    }
    STDMETHODIMP EventNotify(DWORD ev, DWORD_PTR, DWORD p2) override {
        // Called on an MF worker thread: marshal the few events we care about to the UI thread, tagged
        // with this engine's generation so a late event from a replaced engine can't touch the new one.
        if (ev == MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA || ev == MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY ||
            ev == MF_MEDIA_ENGINE_EVENT_ERROR)
            PostMessageW(g_main, WM_APP_MEDIA, MAKEWPARAM((WORD)ev, gen_), (LPARAM)p2);
        return S_OK;
    }
};

static bool InitD3D() {
    const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, fls, ARRAYSIZE(fls),
                                   D3D11_SDK_VERSION, &g_dev, nullptr, nullptr);
    if (FAILED(hr)) // no video-capable hardware device: let MF fall back to software decode
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls,
                               ARRAYSIZE(fls), D3D11_SDK_VERSION, &g_dev, nullptr, nullptr);
    if (FAILED(hr)) return false;

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(g_dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice1> dxgiDev;
    if (FAILED(g_dev.As(&dxgiDev))) return false;
    dxgiDev->SetGPUThreadPriority(-7); // yield the GPU to games/apps under contention
    if (FAILED(DCompositionCreateDevice(dxgiDev.Get(), IID_PPV_ARGS(&g_dcomp)))) return false;

    if (FAILED(MFCreateDXGIDeviceManager(&g_mgrToken, &g_mgr))) return false;
    return SUCCEEDED(g_mgr->ResetDevice(g_dev.Get(), g_mgrToken));
}

static void ShutdownEngine() {
    g_playing = g_ready = false;
    g_videoSurface.Reset();
    if (g_engine) {
        g_engine->Shutdown();
        g_engine.Reset();
    }
}

static void LoadVideo() {
    ShutdownEngine();
    ++g_engineGen;
    g_loadFailed = false;
    g_perf.known = false; // describes the previous video until DetectVideo runs for this one
    Tray(NIM_MODIFY);
    if (g_source.empty() || !g_mgr) return;

    auto fail = [] {
        if (g_engine) {
            g_engine->Shutdown();
            g_engine.Reset();
        }
        g_loadFailed = true;
        Tray(NIM_MODIFY);
    };
    ComPtr<IMFMediaEngineClassFactory> factory;
    ComPtr<IMFAttributes> attr;
    if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(MFCreateAttributes(&attr, 3))) {
        fail();
        return;
    }
    auto* notify = new EngineNotify(g_engineGen);
    attr->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify);
    notify->Release();
    attr->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, g_mgr.Get());
    attr->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    ComPtr<IMFMediaEngineEx> ex;
    if (FAILED(factory->CreateInstance(MF_MEDIA_ENGINE_FORCEMUTE, attr.Get(), &g_engine)) || FAILED(g_engine.As(&ex)) ||
        FAILED(ex->EnableWindowlessSwapchainMode(TRUE))) {
        fail();
        return;
    }

    g_engine->SetMuted(TRUE);
    g_engine->SetLoop(TRUE);
    g_engine->SetAutoPlay(FALSE);
    BSTR url = SysAllocString(g_source.c_str());
    g_engine->SetSource(url);
    SysFreeString(url);
}

// After metadata: drop audio streams entirely (no decode, no audio session).
static void OnMetadata() {
    g_engine->GetNativeVideoSize(&g_vw, &g_vh);
    ComPtr<IMFMediaEngineEx> ex;
    if (SUCCEEDED(g_engine.As(&ex))) {
        DWORD n = 0;
        ex->GetNumberOfStreams(&n);
        bool changed = false;
        for (DWORD i = 0; i < n; ++i) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(ex->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &pv)) && pv.vt == VT_CLSID &&
                *pv.puuid == MFMediaType_Audio) {
                ex->SetStreamSelection(i, FALSE);
                changed = true;
            }
            PropVariantClear(&pv);
        }
        if (changed) ex->ApplyStreamSelections();
    }
}

// ---------------------------------------------------------------------------------------------
// Desktop attachment & surfaces
// ---------------------------------------------------------------------------------------------
static HWND FindDesktopParent(HWND* insertAfter) {
    *insertAfter = HWND_TOP;
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return nullptr;
    // Ask Explorer to spawn the WorkerW that sits between the wallpaper and the icons.
    DWORD_PTR res;
    SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &res);
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &res);

    // Windows 11 24H2+: WorkerW and SHELLDLL_DefView are children of Progman.
    HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView && FindWindowExW(progman, nullptr, L"WorkerW", nullptr)) {
        g_legacyDesktop = false;
        g_parentRetries = 0;
        *insertAfter = defView; // directly beneath the icons
        return progman;
    }
    // Older builds: a top-level WorkerW right after the one hosting SHELLDLL_DefView.
    HWND worker = nullptr;
    EnumWindows([](HWND top, LPARAM lp) -> BOOL {
        if (FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr)) {
            *(HWND*)lp = FindWindowExW(nullptr, top, L"WorkerW", nullptr);
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&worker);
    if (worker) {
        g_legacyDesktop = true;
        g_parentRetries = 0;
        return worker;
    }
    // Explorer hasn't finished building the desktop (common right after login), or it was too busy to
    // answer. Attaching to Progman now would put the video behind the wallpaper or over the icons, so
    // have the caller retry. Only after ~20s of that, fall back to Progman, beneath the icons if they're there.
    if (++g_parentRetries <= 10) return nullptr;
    g_legacyDesktop = false;
    g_parentRetries = 0;
    *insertAfter = defView ? defView : HWND_BOTTOM;
    return progman;
}

static void DestroySurfaces() {
    for (auto& s : g_surfaces) {
        s.visual.Reset();
        s.target.Reset();
        if (IsWindow(s.hwnd)) DestroyWindow(s.hwnd);
    }
    g_surfaces.clear();
    if (g_dcomp) g_dcomp->Commit();
}

// Monitors the wallpaper is shown on (all, or just the primary one).
static std::vector<MONITORINFO> Monitors(bool all) {
    std::vector<MONITORINFO> mons;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(m, &mi)) ((std::vector<MONITORINFO>*)lp)->push_back(mi);
        return TRUE;
    }, (LPARAM)&mons);
    if (!all)
        mons.erase(std::remove_if(mons.begin(), mons.end(), [](const MONITORINFO& mi) { return !(mi.dwFlags & MONITORINFOF_PRIMARY); }), mons.end());
    return mons;
}

// Scale at which a vw x vh frame just covers the monitor.
static double CoverScale(const MONITORINFO& mi, UINT vw, UINT vh) {
    return std::max((double)(mi.rcMonitor.right - mi.rcMonitor.left) / vw, (double)(mi.rcMonitor.bottom - mi.rcMonitor.top) / vh);
}

static void BuildSurfaces() {
    DestroySurfaces();
    if (!g_ready || !g_vw || !g_vh) return;
    HWND after;
    HWND parent = FindDesktopParent(&after);
    if (!parent) {
        SetTimer(g_main, TIMER_REBUILD, 2000, nullptr); // Explorer not up yet
        return;
    }

    std::vector<MONITORINFO> mons = Monitors(g_cfg.allMonitors);
    if (mons.empty()) return;

    // The engine renders into one swap chain, sized to the largest screen's need (never above the
    // video's native size). Every monitor shows that same surface through a scaled DComp visual,
    // so the video is decoded and colour-converted exactly once no matter how many screens.
    auto coverScale = [](const MONITORINFO& mi) { return CoverScale(mi, g_vw, g_vh); };
    double frameScale = 0;
    for (auto& mi : mons) frameScale = std::max(frameScale, coverScale(mi));
    frameScale = std::min(frameScale, 1.0);
    UINT fw = std::max(2u, (UINT)std::lround(g_vw * frameScale)), fh = std::max(2u, (UINT)std::lround(g_vh * frameScale));
    ComPtr<IMFMediaEngineEx> ex;
    g_engine.As(&ex);
    RECT dst{0, 0, (LONG)fw, (LONG)fh};
    MFARGB black{0, 0, 0, 255};
    HANDLE sh = nullptr;
    g_videoSurface.Reset();
    if (FAILED(ex->UpdateVideoStream(nullptr, &dst, &black)) || FAILED(ex->GetVideoSwapchainHandle(&sh)) || !sh ||
        FAILED(g_dcomp->CreateSurfaceFromHandle(sh, &g_videoSurface)))
        return;

    for (auto& mi : mons) {
        Surface s;
        s.work = mi.rcWork;
        int mw = mi.rcMonitor.right - mi.rcMonitor.left, mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
        POINT p{mi.rcMonitor.left, mi.rcMonitor.top};
        ScreenToClient(parent, &p);
        s.hwnd = CreateWindowExW(WS_EX_NOACTIVATE, kSurfaceClass, L"", WS_CHILD | WS_VISIBLE | WS_DISABLED,
                                 p.x, p.y, mw, mh, parent, nullptr, g_inst, nullptr);
        if (!s.hwnd) continue;
        SetWindowPos(s.hwnd, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

        // "Cover" fit: scale the frame to fill the monitor, centred; the window clips the overflow.
        double scale = coverScale(mi) / frameScale;
        D2D_MATRIX_3X2_F m{};
        m._11 = m._22 = (FLOAT)scale;
        m._31 = (FLOAT)((mw - fw * scale) / 2);
        m._32 = (FLOAT)((mh - fh * scale) / 2);
        if (FAILED(g_dcomp->CreateTargetForHwnd(s.hwnd, TRUE, &s.target)) || FAILED(g_dcomp->CreateVisual(&s.visual))) {
            DestroyWindow(s.hwnd);
            continue;
        }
        s.visual->SetContent(g_videoSurface.Get());
        s.visual->SetTransform(m);
        s.visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
        s.target->SetRoot(s.visual.Get());
        g_surfaces.push_back(std::move(s));
    }
    g_dcomp->Commit();
}

// ---------------------------------------------------------------------------------------------
// Performance check: is this an older/lighter PC, and is the video harder than it needs to be?
// ---------------------------------------------------------------------------------------------
static std::wstring Widen(const char* s) {
    std::wstring w;
    for (; *s; ++s) w += (wchar_t)(unsigned char)*s;
    return w;
}

static std::wstring Trim(std::wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && iswspace(s[i])) ++i;
    return s.substr(i);
}

// The PC side: processor, memory, graphics, battery. Cheap; run at startup and after a GPU reset.
static void DetectPC() {
    int r[4];
    char name[49] = {};
    __cpuid(r, 0x80000000);
    if ((unsigned)r[0] >= 0x80000004)
        for (int i = 0; i < 3; ++i) { __cpuid(r, 0x80000002 + i); memcpy(name + i * 16, r, 16); }
    g_perf.cpu = Trim(Widen(name));
    if (g_perf.cpu.empty()) g_perf.cpu = L"unknown processor";
    g_perf.threads = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);

    MEMORYSTATUSEX ms{sizeof(ms)};
    GlobalMemoryStatusEx(&ms);
    g_perf.ramGB = ms.ullTotalPhys / (1024.0 * 1024 * 1024);

    g_perf.gpu = L"unknown graphics";
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> ad;
    DXGI_ADAPTER_DESC ad_desc{};
    if (g_dev && SUCCEEDED(g_dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&ad_desc))) {
        g_perf.gpu = Trim(ad_desc.Description);
        g_perf.gpuMemMB = (UINT)(ad_desc.DedicatedVideoMemory / (1024 * 1024));
    }

    SYSTEM_POWER_STATUS sps;
    g_perf.hasBattery = GetSystemPowerStatus(&sps) && sps.BatteryFlag != 128 && sps.BatteryFlag != 255;

    // For testing the advice without an old PC: KUMOWALL_SIMULATE_OLD_PC=1 pretends to be a
    // 4-thread, 4 GB machine whose graphics chip can't decode the video.
    wchar_t sim[8];
    g_perf.simulated = GetEnvironmentVariableW(L"KUMOWALL_SIMULATE_OLD_PC", sim, 8) && sim[0] == L'1';
    if (g_perf.simulated) {
        g_perf.threads = 4;
        g_perf.ramGB = 4;
    }
}

// Can this GPU's fixed-function decoder handle this codec at this size?
static bool GpuDecodes(const GUID& sub, UINT w, UINT h) {
    ComPtr<ID3D11VideoDevice> vd;
    if (!g_dev || FAILED(g_dev.As(&vd))) return false;
    struct P { GUID profile; DXGI_FORMAT fmt; };
    std::vector<P> want;
    if (sub == MFVideoFormat_H264) want = {{D3D11_DECODER_PROFILE_H264_VLD_NOFGT, DXGI_FORMAT_NV12}};
    else if (sub == MFVideoFormat_HEVC) want = {{D3D11_DECODER_PROFILE_HEVC_VLD_MAIN, DXGI_FORMAT_NV12}, {D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10, DXGI_FORMAT_P010}};
    else if (sub == MFVideoFormat_VP90) want = {{D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0, DXGI_FORMAT_NV12}, {D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2, DXGI_FORMAT_P010}};
    else if (sub == MFVideoFormat_AV1) want = {{D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0, DXGI_FORMAT_NV12}, {D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0, DXGI_FORMAT_P010}};
    else if (sub == MFVideoFormat_WVC1) want = {{D3D11_DECODER_PROFILE_VC1_D2010, DXGI_FORMAT_NV12}};
    else if (sub == MFVideoFormat_MPEG2) want = {{D3D11_DECODER_PROFILE_MPEG2and1_VLD, DXGI_FORMAT_NV12}};
    for (auto& p : want) {
        D3D11_VIDEO_DECODER_DESC d{p.profile, w, h, p.fmt};
        UINT n = 0;
        if (SUCCEEDED(vd->GetVideoDecoderConfigCount(&d, &n)) && n) return true;
    }
    return false;
}

static const wchar_t* CodecName(const GUID& sub) {
    if (sub == MFVideoFormat_H264) return L"H.264";
    if (sub == MFVideoFormat_HEVC) return L"HEVC";
    if (sub == MFVideoFormat_VP90) return L"VP9";
    if (sub == MFVideoFormat_AV1)  return L"AV1";
    if (sub == MFVideoFormat_WVC1 || sub == MFVideoFormat_WMV3) return L"WMV";
    if (sub == MFVideoFormat_MPEG2) return L"MPEG-2";
    return L"an older format";
}

// The video side: read the file's own header (not the engine), so it works the same for any video.
static void DetectVideo(const std::wstring& path) {
    g_perf.known = false;
    ComPtr<IMFSourceReader> rd;
    ComPtr<IMFMediaType> mt;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &rd)) ||
        FAILED(rd->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &mt)))
        return;
    GUID sub{};
    mt->GetGUID(MF_MT_SUBTYPE, &sub);
    MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &g_perf.vw, &g_perf.vh);
    // Coded size is padded to the codec's block size (1080 -> 1088); the visible picture is the aperture.
    MFVideoArea area{};
    UINT32 got = 0;
    if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), &got)) && got == sizeof(area) &&
        area.Area.cx > 0 && area.Area.cy > 0) {
        g_perf.vw = (UINT)area.Area.cx;
        g_perf.vh = (UINT)area.Area.cy;
    }
    if (FAILED(MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &g_perf.fpsNum, &g_perf.fpsDen)) || !g_perf.fpsDen) {
        g_perf.fpsNum = 30;
        g_perf.fpsDen = 1;
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    g_perf.durationSec = 0;
    if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv)) && pv.vt == VT_UI8)
        g_perf.durationSec = pv.uhVal.QuadPart / 1e7;
    PropVariantClear(&pv);
    g_perf.codec = CodecName(sub);
    g_perf.isH264 = sub == MFVideoFormat_H264;
    g_perf.hwDecode = !g_perf.simulated && GpuDecodes(sub, g_perf.vw, g_perf.vh);
    g_perf.known = g_perf.vw && g_perf.vh;
}

// A lighter copy: H.264 (decodable by every graphics chip since ~2011), no bigger than the screens
// need, at most ~30 fps. Only worth suggesting when it would actually change something.
struct CopyPlan {
    bool   offer = false;
    UINT   w = 0, h = 0, keepEvery = 1;
    double fpsOut = 0, needScale = 0, scale = 1, sizeMB = 0;
    UINT   bitrate = 0;
};

static CopyPlan PlanLighterCopy() {
    CopyPlan p;
    const PerfInfo& v = g_perf;
    if (!v.known) return p;
    for (auto& mi : Monitors(g_cfg.allMonitors)) p.needScale = std::max(p.needScale, CoverScale(mi, v.vw, v.vh));
    if (p.needScale <= 0) p.needScale = 1;
    // Old PC that has to decode on the processor: 720p-class. Otherwise 1080p-class at most.
    double maxPixels = (v.WeakPC() && !v.hwDecode) ? 1280.0 * 720 : 1920.0 * 1080;
    p.scale = std::min({1.0, p.needScale, std::sqrt(maxPixels / ((double)v.vw * v.vh))});
    p.w = std::max(2u, (UINT)std::lround(v.vw * p.scale / 2) * 2);
    p.h = std::max(2u, (UINT)std::lround(v.vh * p.scale / 2) * 2);
    double fps = v.Fps();
    p.keepEvery = fps > 31 ? (UINT)std::ceil(fps / 30) : 1;
    p.fpsOut = fps / p.keepEvery;
    // ~0.11 bits per pixel: clean for slow wallpaper footage without wasting disk.
    p.bitrate = (UINT)std::clamp(p.w * (double)p.h * p.fpsOut * 0.11, 2e6, 12e6);
    p.sizeMB = p.bitrate / 8.0 * v.durationSec / 1e6;

    bool smaller = (double)p.w * p.h < 0.85 * v.vw * v.vh;
    bool changes = !v.isH264 || smaller || p.keepEvery > 1;
    // On a capable PC with hardware decoding, only bother for really heavy videos.
    bool worthIt = v.WeakPC() || !v.hwDecode || p.keepEvery > 1 || (double)v.vw * v.vh > 2560.0 * 1440;
    p.offer = changes && worthIt;
    return p;
}

// True when the PC or video is likely to struggle, i.e. worth a one-time heads-up.
static bool LooksHeavy() {
    return g_perf.known && (!g_perf.hwDecode || (g_perf.WeakPC() && PlanLighterCopy().offer));
}

// ---------------------------------------------------------------------------------------------
// Visibility / pause logic
// ---------------------------------------------------------------------------------------------
static BOOL CALLBACK OcclusionProc(HWND h, LPARAM) {
    if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId()) return TRUE;
    LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
    if (ex & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW)) return TRUE; // overlays, not real windows
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    wchar_t cls[64];
    GetClassNameW(h, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd") ||
        !wcscmp(cls, L"Shell_SecondaryTrayWnd"))
        return TRUE;
    RECT r;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) GetWindowRect(h, &r);
    // Cut this window out of each screen's still-visible area. Windows add up, so two snapped
    // halves or a pile of overlapping windows count as covering the screen, not just one big one.
    bool anyLeft = false;
    HRGN wr = nullptr;
    for (auto& s : g_surfaces) {
        if (!s.uncovered) continue;
        RECT x;
        if (IntersectRect(&x, &r, &s.work)) {
            if (!wr) wr = CreateRectRgnIndirect(&r);
            if (CombineRgn(s.uncovered, s.uncovered, wr, RGN_DIFF) == NULLREGION) {
                DeleteObject(s.uncovered);
                s.uncovered = nullptr;
                continue;
            }
        }
        anyLeft = true;
    }
    if (wr) DeleteObject(wr);
    return anyLeft; // every screen fully hidden: no need to look at the rest
}

// Area in pixels of what's still visible (a region is a list of rectangles).
static LONGLONG RegionArea(HRGN rgn) {
    DWORD size = GetRegionData(rgn, 0, nullptr);
    if (!size) return 0;
    std::vector<BYTE> buf(size);
    auto* rd = (RGNDATA*)buf.data();
    if (!GetRegionData(rgn, size, rd)) return 0;
    LONGLONG a = 0;
    const RECT* rc = (const RECT*)rd->Buffer;
    for (DWORD i = 0; i < rd->rdh.nCount; ++i) a += (LONGLONG)(rc[i].right - rc[i].left) * (rc[i].bottom - rc[i].top);
    return a;
}

static void CheckOcclusion() {
    for (auto& s : g_surfaces) {
        if (!IsWindow(s.hwnd)) { // Explorer restarted under us
            SetTimer(g_main, TIMER_REBUILD, 500, nullptr);
            return;
        }
    }
    for (auto& s : g_surfaces) s.uncovered = CreateRectRgnIndirect(&s.work);
    EnumWindows(OcclusionProc, 0);
    bool all = !g_surfaces.empty();
    for (auto& s : g_surfaces) {
        // Hidden if nothing is left, or only slivers (gaps between snapped windows): under 0.5% of the screen.
        LONGLONG total = (LONGLONG)(s.work.right - s.work.left) * (s.work.bottom - s.work.top);
        s.covered = !s.uncovered || RegionArea(s.uncovered) * 200 < total;
        if (s.uncovered) DeleteObject(s.uncovered);
        s.uncovered = nullptr;
        all = all && s.covered;
    }
    // Desktop-only mode: any app having the focus counts as covering the wallpaper.
    g_appInFront = false;
    if (g_cfg.desktopOnly && !g_surfaces.empty()) {
        HWND fg = GetForegroundWindow();
        DWORD pid = 0, cloaked = 0;
        if (fg) GetWindowThreadProcessId(fg, &pid);
        wchar_t cls[64] = {};
        if (fg) GetClassNameW(fg, cls, 64);
        bool shell = !fg || pid == GetCurrentProcessId() || !IsWindowVisible(fg) ||
                     (SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) ||
                     !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd") ||
                     !wcscmp(cls, L"Shell_SecondaryTrayWnd") || !wcscmp(cls, L"NotifyIconOverflowWindow") ||
                     !wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland");
        g_appInFront = !shell;
    }
    g_allCovered = all || g_appInFront;
    UpdatePlayState();
}

// Event-driven occlusion updates (foreground change, minimize/restore, move/size end, virtual desktops).
// Installed only while they could change anything: while locked, on battery, with the screen off or
// paused, no window event wakes kumowall at all.
static void SetHooks(bool on) {
    if (on == (g_hooks[0] != nullptr)) return;
    if (on) {
        g_hooks[0] = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND, nullptr, WinEventProc, 0, 0,
                                     WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        g_hooks[1] = SetWinEventHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr, WinEventProc, 0, 0,
                                     WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    } else {
        for (auto& hk : g_hooks) {
            if (hk) UnhookWinEvent(hk);
            hk = nullptr;
        }
        KillTimer(g_main, TIMER_OCC_DEBOUNCE);
    }
}

static void UpdatePlayState() {
    bool blocked = g_manualPause || g_locked || g_displayOff || (g_cfg.pauseOnBattery && g_onBattery) ||
                   g_convThread; // making a lighter copy: give it the whole PC, it's quicker that way
    // No surfaces (desktop not ready, rebuild pending or failed) means nothing would be visible.
    bool want = g_ready && g_engine && !blocked && !g_allCovered && !g_surfaces.empty();
    if (want && !g_playing) {
        g_engine->Play();
        g_playing = true;
    } else if (!want && g_playing) {
        g_engine->Pause();
        g_playing = false;
        TrimMemory();
    }
    // Watch for windows covering the desktop only while that could change anything.
    // While everything is covered, poll faster (EnumWindows costs microseconds) so un-maximizing or
    // closing a window, which fire no event we hook, resumes within a quarter second.
    const bool watch = g_ready && !blocked;
    SetHooks(watch);
    if (watch) SetTimer(g_main, TIMER_OCCLUSION, g_allCovered ? 250 : 1000, nullptr);
    else KillTimer(g_main, TIMER_OCCLUSION);
    Tray(NIM_MODIFY);
}

static void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD, HWND, LONG idObject, LONG, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW) return;
    // React right away (resuming shouldn't wait), then once more after window animations settle.
    CheckOcclusion();
    SetTimer(g_main, TIMER_OCC_DEBOUNCE, 200, nullptr);
}

// ---------------------------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------------------------
static void SetVideo(const std::wstring& path) {
    KillTimer(g_main, TIMER_SAVED_VIDEO); // a new choice replaces any wait for a missing saved video
    g_cfg.video = g_source = path;
    SaveConfig();
    LoadVideo();
}

static bool FileExists(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void ChooseVideo() {
    wchar_t buf[2048] = {};
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"Videos\0*.mp4;*.m4v;*.mov;*.mkv;*.webm;*.wmv;*.avi\0All files\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = ARRAYSIZE(buf);
    ofn.lpstrTitle = L"Choose a wallpaper video";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR;
    SetForegroundWindow(g_main);
    if (GetOpenFileNameW(&ofn)) SetVideo(buf);
    TrimMemory(); // the common dialog drags in a lot of shell code
}

// ---------------------------------------------------------------------------------------------
// Lighter copy: re-encode the current video on a background thread (Source Reader -> Sink Writer).
// ---------------------------------------------------------------------------------------------
struct CopyJob {
    std::wstring in, out, tmp;
    UINT w, h, keepEvery, fpsNum, fpsDen, bitrate;
    double durationSec;
};

static bool EncodeCopy(const CopyJob& j, bool hardware) {
    ComPtr<IMFAttributes> ra, wa;
    ComPtr<IMFSourceReader> rd;
    ComPtr<IMFSinkWriter> wr;
    ComPtr<IMFMediaType> rt, ot, it;
    // Advanced video processing lets the reader resize and convert to NV12 for us.
    if (FAILED(MFCreateAttributes(&ra, 1)) || FAILED(ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE)) ||
        FAILED(MFCreateSourceReaderFromURL(j.in.c_str(), ra.Get(), &rd)))
        return false;
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    MFCreateMediaType(&rt);
    rt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(rt.Get(), MF_MT_FRAME_SIZE, j.w, j.h);
    MFSetAttributeRatio(rt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    rt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, rt.Get()))) return false;

    // Output: H.264 in .mp4, no audio. The .part name keeps a half-written file from ever being picked.
    if (FAILED(MFCreateAttributes(&wa, 2))) return false;
    wa->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware);
    wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    if (FAILED(MFCreateSinkWriterFromURL(j.tmp.c_str(), nullptr, wa.Get(), &wr))) return false;
    UINT outDen = j.fpsDen * j.keepEvery;
    MFCreateMediaType(&ot);
    ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    ot->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    ot->SetUINT32(MF_MT_AVG_BITRATE, j.bitrate);
    ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    ot->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, j.w, j.h);
    MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, j.fpsNum, outDen);
    MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    DWORD si = 0;
    if (FAILED(wr->AddStream(ot.Get(), &si))) return false;
    MFCreateMediaType(&it);
    it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, j.w, j.h);
    MFSetAttributeRatio(it.Get(), MF_MT_FRAME_RATE, j.fpsNum, outDen);
    MFSetAttributeRatio(it.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(wr->SetInputMediaType(si, it.Get(), nullptr)) || FAILED(wr->BeginWriting())) return false;

    // Keep every Nth frame and give them evenly spaced timestamps, so the loop length is unchanged.
    const LONGLONG period = 10000000LL * outDen / j.fpsNum;
    UINT64 inIdx = 0, outIdx = 0;
    int lastPct = -1;
    for (;;) {
        if (g_convCancel) return false;
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (FAILED(rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &s)) ||
            (flags & MF_SOURCE_READERF_ERROR))
            return false;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!s || inIdx++ % j.keepEvery) continue;
        s->SetSampleTime((LONGLONG)outIdx++ * period);
        s->SetSampleDuration(period);
        if (FAILED(wr->WriteSample(si, s.Get()))) return false;
        int pct = j.durationSec > 0 ? (int)std::clamp(ts / 1e5 / j.durationSec, 0.0, 99.0) : 0;
        if (pct != lastPct) PostMessageW(g_main, WM_APP_CONVERT, 0, lastPct = pct);
    }
    return outIdx > 0 && SUCCEEDED(wr->Finalize());
}

// Name the encoding tool in the finished .mp4, as most encoders do (players show it as "encoder").
// The Media Foundation sink writes the movie header (moov) last, so a user-data box can be appended
// to it without moving the video data. Anything unexpected: leave the file as it is.
static void TagEncoder(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    auto be32 = [](const BYTE* p) { return (DWORD)p[0] << 24 | (DWORD)p[1] << 16 | (DWORD)p[2] << 8 | p[3]; };
    auto put32 = [](BYTE* p, DWORD v) { p[0] = (BYTE)(v >> 24); p[1] = (BYTE)(v >> 16); p[2] = (BYTE)(v >> 8); p[3] = (BYTE)v; };
    LARGE_INTEGER size{}, pos{};
    GetFileSizeEx(f, &size);
    LONGLONG at = 0, moov = -1;
    DWORD moovSize = 0, got = 0;
    BYTE hdr[8];
    while (at + 8 <= size.QuadPart) { // walk the top-level boxes
        pos.QuadPart = at;
        if (!SetFilePointerEx(f, pos, nullptr, FILE_BEGIN) || !ReadFile(f, hdr, 8, &got, nullptr) || got != 8) break;
        DWORD bs = be32(hdr);
        if (bs < 8) break; // 64-bit or to-end sizes: not what the sink writes, leave it
        if (!memcmp(hdr + 4, "moov", 4)) { moov = at; moovSize = bs; }
        at += bs;
    }
    if (moov >= 0 && moov + moovSize == size.QuadPart && at == size.QuadPart) {
        std::string text = "kumowall " KUMOWALL_VERSION_STR;
        // udta { (c)too: u16 length, u16 language ("und"), text }  - the classic QuickTime text form
        DWORD tooSize = 8 + 4 + (DWORD)text.size(), udtaSize = 8 + tooSize;
        std::vector<BYTE> box(udtaSize);
        put32(box.data(), udtaSize);
        memcpy(box.data() + 4, "udta", 4);
        put32(box.data() + 8, tooSize);
        const BYTE too[4] = {0xA9, 't', 'o', 'o'};
        memcpy(box.data() + 12, too, 4);
        box[16] = (BYTE)(text.size() >> 8); box[17] = (BYTE)text.size();
        box[18] = 0x55; box[19] = 0xC4;
        memcpy(box.data() + 20, text.data(), text.size());
        BYTE newSize[4];
        put32(newSize, moovSize + udtaSize);
        DWORD wrote = 0;
        pos.QuadPart = size.QuadPart;
        if (SetFilePointerEx(f, pos, nullptr, FILE_BEGIN) && WriteFile(f, box.data(), udtaSize, &wrote, nullptr) && wrote == udtaSize) {
            pos.QuadPart = moov;
            if (SetFilePointerEx(f, pos, nullptr, FILE_BEGIN)) WriteFile(f, newSize, 4, &wrote, nullptr);
        }
    }
    CloseHandle(f);
}

static DWORD WINAPI CopyThread(void* param) {
    std::unique_ptr<CopyJob> j((CopyJob*)param);
    bool ok = false;
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        // Hardware encoder first (fast); some drivers' encoders reject system-memory frames, so retry in software.
        ok = EncodeCopy(*j, true) || (!g_convCancel && EncodeCopy(*j, false));
        CoUninitialize();
    }
    if (ok) TagEncoder(j->tmp);
    ok = ok && MoveFileExW(j->tmp.c_str(), j->out.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(j->tmp.c_str());
    PostMessageW(g_main, WM_APP_CONVERT, ok ? 1 : g_convCancel ? 2 : 3, (LPARAM) new std::wstring(j->out));
    return 0;
}

static bool CanWriteTo(const std::wstring& file) {
    HANDLE f = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    CloseHandle(f);
    return true;
}

static void StartLighterCopy() {
    if (g_convThread || !g_perf.known || g_source.empty()) return;
    CopyPlan p = PlanLighterCopy();
    auto* j = new CopyJob{};
    j->in = g_source;
    j->w = p.w; j->h = p.h; j->keepEvery = p.keepEvery;
    j->fpsNum = g_perf.fpsNum; j->fpsDen = g_perf.fpsDen;
    j->bitrate = p.bitrate; j->durationSec = g_perf.durationSec;

    // "<name> (light 1080p 30fps).mp4" next to the original, or in %APPDATA%\kumowall if that folder is read-only.
    size_t slash = g_source.find_last_of(L"\\/");
    std::wstring dir = g_source.substr(0, slash + 1), name = g_source.substr(slash + 1);
    name = name.substr(0, name.find_last_of(L'.'));
    wchar_t tag[64];
    swprintf_s(tag, L" (light %up %.0ffps).mp4", p.h, p.fpsOut);
    j->out = dir + name + tag;
    j->tmp = j->out + L".part";
    if (!CanWriteTo(j->tmp)) {
        std::wstring appdir = g_ini.substr(0, g_ini.find_last_of(L'\\') + 1);
        j->out = appdir + name + tag;
        j->tmp = j->out + L".part";
    }
    g_convCancel = false;
    g_convPct = 0;
    g_convThread = CreateThread(nullptr, 0, CopyThread, j, 0, nullptr);
    if (!g_convThread) { delete j; return; }
    g_convSource = g_source;
    UpdatePlayState(); // pauses the wallpaper while the copy is made
    Tray(NIM_MODIFY);
}

// ---------------------------------------------------------------------------------------------
// Performance tips dialog. Every suggestion says what it saves and what it costs you.
// ---------------------------------------------------------------------------------------------
static void ShowTips() {
    static bool open = false;
    if (open) return;
    if (!g_perf.known && !g_source.empty()) DetectVideo(g_source);
    const PerfInfo& v = g_perf;
    const bool weak = v.WeakPC();
    CopyPlan p = PlanLighterCopy();
    auto mons = Monitors(true);

    // What we found, in plain words.
    std::wstring found;
    wchar_t line[512];
    if (v.simulated) found += L"(Pretending to be an older PC for testing.)\n\n";
    if (weak) {
        swprintf_s(line, L"This looks like an older or lighter PC (%u threads, %.0f GB of memory), so it's worth keeping the wallpaper light.\n\n",
                   v.threads, v.ramGB);
        found += line;
    }
    if (v.known) {
        if (!v.hwDecode) {
            swprintf_s(line, L"Your graphics chip can't decode this video (%s, %ux%u), so the processor has to. That's the biggest cost on older PCs.\n\n",
                       v.codec.c_str(), v.vw, v.vh);
            found += line;
        } else {
            found += L"Your graphics chip decodes this video, so the processor does very little.\n\n";
        }
        if (p.keepEvery > 1) {
            swprintf_s(line, L"The video runs at %.0f fps. For a wallpaper, %.0f fps looks almost the same and is less work.\n\n", v.Fps(), p.fpsOut);
            found += line;
        }
    }

    // The suggestions. Each one: what it does, then its downside.
    std::vector<std::wstring> texts;
    std::vector<int> ids;
    if (p.offer && !g_convThread) {
        std::wstring t = L"Make a lighter copy of this video\n";
        std::vector<std::wstring> what;
        if (!v.isH264) what.push_back(L"converts it to H.264, which every graphics chip from about 2011 on can decode");
        if ((double)p.w * p.h < 0.85 * v.vw * v.vh) {
            swprintf_s(line, L"shrinks it to %ux%u", p.w, p.h);
            what.push_back(line);
        }
        if (p.keepEvery > 1) {
            swprintf_s(line, L"lowers it to %.0f fps", p.fpsOut);
            what.push_back(line);
        }
        for (size_t i = 0; i < what.size(); ++i) t += (i ? (i + 1 == what.size() ? L" and " : L", ") : L"It ") + what[i];
        swprintf_s(line, L". The biggest saving.\nDownsides: takes a while once, a few minutes on an older PC (the wallpaper pauses meanwhile), uses about %.0f MB of disk, "
                         L"and re-encoding loses a little detail.", std::max(1.0, p.sizeMB));
        t += line;
        if (p.scale < p.needScale - 0.01) t += L" It will look a bit softer on your screen.";
        if (p.keepEvery > 1) t += L" Motion is a little less smooth.";
        t += L" Your original is kept.";
        texts.push_back(t);
        ids.push_back(ID_TIP_COPY);
    }
    if (!g_cfg.desktopOnly) {
        texts.push_back(L"Play only when the desktop is in front\n"
                        L"Stops the video whenever you're using any app, even a small window, so it never competes with what you're doing.\n"
                        L"Downside: the wallpaper only moves after you click the desktop or minimize everything (Win+D).");
        ids.push_back(ID_DESKTOPONLY);
    }
    if (v.hasBattery && !g_cfg.pauseOnBattery) {
        texts.push_back(L"Pause on battery\nSaves battery when you're unplugged.\nDownside: the wallpaper is a still picture until you plug in.");
        ids.push_back(ID_BATTERY);
    }
    if (weak && mons.size() > 1 && g_cfg.allMonitors) {
        texts.push_back(L"Show it on the main monitor only\n"
                        L"A small saving: the video is decoded once either way, but there's less to draw.\n"
                        L"Downside: your other screens show your normal Windows wallpaper.");
        ids.push_back(ID_ALLMON);
    }

    std::wstring heading;
    if (!v.known) heading = L"Couldn't read this video's details";
    else if (weak || !v.hwDecode) heading = L"This video may be heavy for this PC";
    else heading = L"This PC handles this video fine";
    if (texts.empty()) found += L"There's nothing left to change. kumowall is already as light as it gets here.";
    else if (!weak && v.hwDecode) found += L"If you want it even lighter:";
    else found += L"Ways to make it lighter:";
    while (!found.empty() && found.back() == L'\n') found.pop_back();

    std::wstring details;
    swprintf_s(line, L"Processor: %s (%u threads)\nMemory: %.1f GB\nGraphics: %s", v.cpu.c_str(), v.threads, v.ramGB, v.gpu.c_str());
    details += line;
    if (v.gpuMemMB >= 256) { swprintf_s(line, L" (%u MB of its own memory)", v.gpuMemMB); details += line; }
    else details += L" (built-in, shares system memory)";
    if (v.known) {
        swprintf_s(line, L"\nVideo: %ux%u, %.0f fps, %s, %.0f s\nHardware decoding: %s", v.vw, v.vh, v.Fps(), v.codec.c_str(),
                   v.durationSec, v.hwDecode ? L"yes" : L"no");
        details += line;
    }

    std::vector<TASKDIALOG_BUTTON> btns;
    for (size_t i = 0; i < texts.size(); ++i) btns.push_back({ids[i], texts[i].c_str()});
    TASKDIALOGCONFIG tc{sizeof(tc)};
    tc.hwndParent = g_main;
    tc.hInstance = g_inst;
    tc.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_EXPAND_FOOTER_AREA;
    tc.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    tc.pszWindowTitle = L"kumowall - performance tips";
    tc.pszMainInstruction = heading.c_str();
    tc.pszContent = found.c_str();
    tc.pButtons = btns.empty() ? nullptr : btns.data();
    tc.cButtons = (UINT)btns.size();
    tc.pszExpandedInformation = details.c_str();
    tc.pszCollapsedControlText = L"What kumowall found";
    tc.pszExpandedControlText = L"Hide details";
    int pressed = 0;
    open = true;
    SetForegroundWindow(g_main);
    HRESULT hr = TaskDialogIndirect(&tc, &pressed, nullptr, nullptr);
    open = false;
    TrimMemory();
    if (FAILED(hr)) return;
    if (pressed == ID_TIP_COPY) StartLighterCopy();
    else if (pressed == ID_DESKTOPONLY || pressed == ID_BATTERY || pressed == ID_ALLMON) SendMessageW(g_main, WM_COMMAND, pressed, 0);
}

// ---------------------------------------------------------------------------------------------
// About: the program's copyright and license notice (GPLv3 "Appropriate Legal Notices").
// ---------------------------------------------------------------------------------------------
static HRESULT CALLBACK AboutProc(HWND, UINT note, WPARAM, LPARAM lp, LONG_PTR) {
    if (note == TDN_HYPERLINK_CLICKED) ShellExecuteW(nullptr, L"open", (LPCWSTR)lp, nullptr, nullptr, SW_SHOWNORMAL);
    return S_OK;
}

static void ShowAbout() {
    static bool open = false;
    if (open) return;
    TASKDIALOGCONFIG tc{sizeof(tc)};
    tc.hwndParent = g_main;
    tc.hInstance = g_inst;
    tc.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION;
    tc.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    tc.pszWindowTitle = L"About kumowall";
    tc.pszMainInstruction = L"kumowall " KUMOWALL_VERSION_STR;
    tc.pszContent = L"Video wallpapers for Windows, made to use as little of your PC as possible.\n\n"
                    L"by " KUMOWALL_AUTHOR L"\n"
                    L"<a href=\"" KUMOWALL_URL L"\">" KUMOWALL_URL L"</a>";
    tc.pszFooter = KUMOWALL_COPYRIGHT L"\n"
                   L"kumowall is free software under the <a href=\"https://www.gnu.org/licenses/gpl-3.0.html\">GNU General Public "
                   L"License v3.0</a>. You can share and change it under that license. It comes with no warranty.";
    tc.pfCallback = AboutProc;
    open = true;
    SetForegroundWindow(g_main);
    TaskDialogIndirect(&tc, nullptr, nullptr, nullptr);
    open = false;
    TrimMemory();
}

static void ShowMenu(int x, int y) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_PAUSE, g_manualPause ? L"Resume" : L"Pause");
    AppendMenuW(m, MF_STRING, ID_OPEN, L"Choose video...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (g_convThread) AppendMenuW(m, MF_STRING, ID_CANCELCOPY, L"Stop making the lighter copy");
    else AppendMenuW(m, MF_STRING, ID_TIPS, L"Performance tips...");
    AppendMenuW(m, MF_STRING | (g_cfg.desktopOnly ? MF_CHECKED : 0), ID_DESKTOPONLY, L"Play only when the desktop is in front");
    AppendMenuW(m, MF_STRING | (g_cfg.pauseOnBattery ? MF_CHECKED : 0), ID_BATTERY, L"Pause on battery");
    AppendMenuW(m, MF_STRING | (g_cfg.allMonitors ? MF_CHECKED : 0), ID_ALLMON, L"All monitors");
    AppendMenuW(m, MF_STRING | (IsStartup() ? MF_CHECKED : 0), ID_STARTUP, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_ABOUT, L"About kumowall");
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");
    SetForegroundWindow(g_main);
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, 0, g_main, nullptr);
    PostMessageW(g_main, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static void FullReset() {
    KillTimer(g_main, TIMER_RESET);
    ShutdownEngine();
    DestroySurfaces();
    g_mgr.Reset();
    g_dcomp.Reset();
    g_dev.Reset();
    if (InitD3D()) { DetectPC(); LoadVideo(); }
    else SetTimer(g_main, TIMER_RESET, 3000, nullptr); // driver still coming back: try again shortly
}

// True when a media error is really the GPU going away (driver update, TDR, adapter change).
static bool IsDeviceLost(HRESULT hr) {
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
        hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)
        return true;
    return g_dev && FAILED(g_dev->GetDeviceRemovedReason());
}

static LRESULT CALLBACK SurfaceProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: ValidateRect(h, nullptr); return 0;
    case WM_NCHITTEST: return HTTRANSPARENT;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT CALLBACK MainProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_msgTaskbarCreated && msg) { // Explorer (re)started
        Tray(NIM_ADD);
        SetTimer(h, TIMER_REBUILD, 1000, nullptr);
        return 0;
    }
    switch (msg) {
    case WM_APP_TRAY:
        switch (LOWORD(lp)) {
        // With NOTIFYICON_VERSION_4 a right-click arrives as WM_RBUTTONUP *and* WM_CONTEXTMENU (which also
        // covers the keyboard), so only the latter opens the menu. wp holds the anchor point.
        case WM_CONTEXTMENU: ShowMenu((short)LOWORD(wp), (short)HIWORD(wp)); break;
        case NIN_SELECT: case NIN_KEYSELECT: SendMessageW(h, WM_COMMAND, ID_PAUSE, 0); break;
        case NIN_BALLOONUSERCLICK:
            if (g_tipsBalloon) { g_tipsBalloon = false; ShowTips(); }
            break;
        case NIN_BALLOONTIMEOUT: case NIN_BALLOONHIDE: g_tipsBalloon = false; break;
        }
        return 0;

    case WM_APP_MEDIA: {
        if (!g_engine || HIWORD(wp) != g_engineGen) return 0; // engine gone, or event from a replaced one
        const WORD ev = LOWORD(wp);
        if (ev == MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA) {
            OnMetadata();
            g_ready = true;
            BuildSurfaces();
            CheckOcclusion(); // starts playback if visible
            DetectVideo(g_source);
            if (LooksHeavy() && g_cfg.tipsShownFor != g_source) {
                // Once per video, never again for the same one.
                g_cfg.tipsShownFor = g_source;
                SaveConfig();
                Tray(NIM_MODIFY, L"This video may be heavy for this PC. Click here for ways to make it lighter.");
                g_tipsBalloon = true;
            }
        } else if (ev == MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY) {
            g_resetTries = 0;
            TrimMemory();
        } else if (ev == MF_MEDIA_ENGINE_EVENT_ERROR) {
            if (IsDeviceLost((HRESULT)(DWORD)lp) && g_resetTries < 3) {
                // Not a bad video: the GPU was reset. Rebuild everything instead of giving up.
                ++g_resetTries;
                PostMessageW(h, WM_APP_RESET, 0, 0);
                return 0;
            }
            ShutdownEngine();
            DestroySurfaces();
            g_loadFailed = true;
            UpdatePlayState(); // stops the occlusion timer and refreshes the tray
            g_tipsBalloon = false;
            Tray(NIM_MODIFY, L"Couldn't play that video. Try an H.264/HEVC .mp4.");
        }
        return 0;
    }

    case WM_APP_RESET: FullReset(); return 0;

    case WM_APP_CONVERT:
        if (wp == 0) { // progress
            g_convPct = (int)lp;
            Tray(NIM_MODIFY);
            return 0;
        } else {
            std::unique_ptr<std::wstring> out((std::wstring*)lp);
            if (g_convThread) {
                WaitForSingleObject(g_convThread, INFINITE);
                CloseHandle(g_convThread);
                g_convThread = nullptr;
            }
            g_tipsBalloon = false;
            if (wp == 1 && g_source != g_convSource) {
                // Another video was chosen while the copy was being made: keep it, just say where the copy is.
                UpdatePlayState();
                std::wstring note = L"Lighter copy saved (not in use):\n" + out->substr(out->find_last_of(L'\\') + 1);
                Tray(NIM_MODIFY, note.c_str());
            } else if (wp == 1) {
                g_cfg.tipsShownFor = *out; // the copy is the light version: don't warn about it
                SetVideo(*out);
                std::wstring note = L"Now using the lighter copy:\n" + out->substr(out->find_last_of(L'\\') + 1);
                Tray(NIM_MODIFY, note.c_str());
            } else {
                UpdatePlayState();
                if (wp == 3) Tray(NIM_MODIFY, L"Couldn't make a lighter copy of this video.");
            }
            TrimMemory();
            if (!g_manualPause) CheckOcclusion();
        }
        return 0;

    case WM_TIMER:
        if (wp == TIMER_OCCLUSION) {
            if (g_dev && FAILED(g_dev->GetDeviceRemovedReason())) { FullReset(); return 0; } // GPU reset/driver update
            CheckOcclusion();
        }
        else if (wp == TIMER_OCC_DEBOUNCE) { KillTimer(h, wp); CheckOcclusion(); }
        else if (wp == TIMER_REBUILD) { KillTimer(h, wp); BuildSurfaces(); CheckOcclusion(); }
        else if (wp == TIMER_RESET) FullReset();
        else if (wp == TIMER_SAVED_VIDEO) {
            // The saved video was missing at startup (e.g. a USB or network drive that mounts late).
            if (FileExists(g_cfg.video)) {
                KillTimer(h, wp);
                g_source = g_cfg.video;
                LoadVideo();
            } else if (++g_savedRetries >= 24) { // give up after ~2 minutes; the saved choice is kept
                KillTimer(h, wp);
            }
        }
        return 0;

    case WM_DISPLAYCHANGE: case WM_DPICHANGED:
        SetTimer(h, TIMER_REBUILD, 500, nullptr);
        return 0;
    case WM_SETTINGCHANGE:
        if (wp == SPI_SETWORKAREA) SetTimer(h, TIMER_REBUILD, 500, nullptr);
        return 0;

    case WM_WTSSESSION_CHANGE:
        if (wp == WTS_SESSION_LOCK) g_locked = true;
        else if (wp == WTS_SESSION_UNLOCK) g_locked = false;
        UpdatePlayState();
        return 0;

    case WM_POWERBROADCAST:
        if (wp == PBT_POWERSETTINGCHANGE) {
            auto* ps = (POWERBROADCAST_SETTING*)lp;
            DWORD v = ps->DataLength >= sizeof(DWORD) ? *(DWORD*)ps->Data : 0;
            if (ps->PowerSetting == GUID_ACDC_POWER_SOURCE) g_onBattery = v != 0;
            else if (ps->PowerSetting == GUID_CONSOLE_DISPLAY_STATE) g_displayOff = v == 0;
            UpdatePlayState();
        }
        return TRUE;

    case WM_COPYDATA: { // second instance passed a video path
        auto* cds = (COPYDATASTRUCT*)lp;
        if (cds->dwData != 1 || !cds->lpData || cds->cbData < sizeof(wchar_t)) return FALSE;
        // Any process can send this message: take the text only up to its first NUL and check
        // that it names a file before switching to it.
        const wchar_t* text = (const wchar_t*)cds->lpData;
        size_t len = wcsnlen(text, cds->cbData / sizeof(wchar_t));
        if (len == 0 || len >= 32768) return FALSE;
        std::wstring path(text, len);
        if (!FileExists(path)) return FALSE;
        SetVideo(path);
        return TRUE;
    }

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_PAUSE:
            g_manualPause = !g_manualPause;
            UpdatePlayState();
            if (!g_manualPause) CheckOcclusion();
            break;
        case ID_OPEN: ChooseVideo(); break;
        case ID_BATTERY: g_cfg.pauseOnBattery = !g_cfg.pauseOnBattery; SaveConfig(); UpdatePlayState(); break;
        case ID_ALLMON: g_cfg.allMonitors = !g_cfg.allMonitors; SaveConfig(); BuildSurfaces(); CheckOcclusion(); break;
        case ID_DESKTOPONLY: g_cfg.desktopOnly = !g_cfg.desktopOnly; SaveConfig(); CheckOcclusion(); break;
        case ID_TIPS: ShowTips(); break;
        case ID_ABOUT: ShowAbout(); break;
        case ID_CANCELCOPY: g_convCancel = true; break;
        case ID_STARTUP: SetStartup(!IsStartup()); break;
        case ID_EXIT: DestroyWindow(h); break;
        }
        return 0;

    case WM_DESTROY:
        Tray(NIM_DELETE);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---------------------------------------------------------------------------------------------
// Entry
// ---------------------------------------------------------------------------------------------
int WINAPI wWinMain(_In_ HINSTANCE inst, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int) {
    g_inst = inst;

    std::wstring argPath;
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv && argc > 1) {
            wchar_t full[2048];
            DWORD n = GetFullPathNameW(argv[1], 2048, full, nullptr);
            if (n && n < 2048 && FileExists(full))
                argPath = full;
        }
        LocalFree(argv);
    }

    // Single instance: hand the path to the running copy and leave.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\kumowall.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(kMainClass, nullptr);
        if (other && !argPath.empty()) {
            COPYDATASTRUCT cds{1, (DWORD)((argPath.size() + 1) * sizeof(wchar_t)), (void*)argPath.c_str()};
            SendMessageTimeoutW(other, WM_COPYDATA, 0, (LPARAM)&cds, SMTO_ABORTIFHUNG, 2000, nullptr);
        }
        return 0;
    }

    // Be a good citizen: efficiency mode (EcoQoS), below-normal priority, DPI-exact surfaces.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    PROCESS_POWER_THROTTLING_STATE pts{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                       PROCESS_POWER_THROTTLING_EXECUTION_SPEED, PROCESS_POWER_THROTTLING_EXECUTION_SPEED};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pts, sizeof(pts));
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return 1;

    LoadConfig();
    if (!argPath.empty()) { g_cfg.video = argPath; SaveConfig(); }

    WNDCLASSW wc{};
    wc.lpfnWndProc = SurfaceProc;
    wc.hInstance = inst;
    wc.lpszClassName = kSurfaceClass;
    RegisterClassW(&wc);
    wc.lpfnWndProc = MainProc;
    wc.lpszClassName = kMainClass;
    RegisterClassW(&wc);

    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_main = CreateWindowExW(WS_EX_TOOLWINDOW, kMainClass, kAppName, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    if (!g_main) return 1;
    g_icon = LoadIconW(nullptr, IDI_APPLICATION);
    Tray(NIM_ADD);

    WTSRegisterSessionNotification(g_main, NOTIFY_FOR_THIS_SESSION);
    HPOWERNOTIFY pn1 = RegisterPowerSettingNotification(g_main, &GUID_ACDC_POWER_SOURCE, DEVICE_NOTIFY_WINDOW_HANDLE);
    HPOWERNOTIFY pn2 = RegisterPowerSettingNotification(g_main, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    SYSTEM_POWER_STATUS sps;
    if (GetSystemPowerStatus(&sps)) g_onBattery = sps.ACLineStatus == 0;

    if (!InitD3D()) {
        MessageBoxW(nullptr, L"Direct3D 11 is not available.", kAppName, MB_ICONERROR);
        return 1;
    }
    DetectPC();
    if (!g_cfg.video.empty() && FileExists(g_cfg.video)) {
        g_source = g_cfg.video;
        LoadVideo();
    } else {
        // Bundled cloud loop next to the exe.
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring def(exe);
        def = def.substr(0, def.find_last_of(L'\\') + 1) + L"clouds.mp4";
        bool haveDef = FileExists(def);
        if (g_cfg.video.empty()) {
            // First run: start with the clouds, else ask for a video.
            if (haveDef) SetVideo(def);
            else ChooseVideo();
        } else {
            // A saved video that's missing right now may just be on a drive that isn't mounted yet.
            // Show the clouds meanwhile without saving them over the user's choice, and keep checking.
            if (haveDef) {
                g_source = def;
                LoadVideo();
            }
            SetTimer(g_main, TIMER_SAVED_VIDEO, 5000, nullptr);
        }
    }
    TrimMemory();

    // Plain message loop: the thread sleeps in the kernel; frames never pass through it.
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    // A lighter copy in progress stops at its next frame. If it's stuck (say, reading from a network
    // drive that went away), don't pull Media Foundation out from under it: skip the MF/COM shutdown
    // below and let process exit end the thread.
    bool convStuck = false;
    if (g_convThread) {
        g_convCancel = true;
        convStuck = WaitForSingleObject(g_convThread, 10000) != WAIT_OBJECT_0;
        CloseHandle(g_convThread);
    }
    SetHooks(false);
    UnregisterPowerSettingNotification(pn1);
    UnregisterPowerSettingNotification(pn2);
    WTSUnRegisterSessionNotification(g_main);
    ShutdownEngine();
    DestroySurfaces();
    if (g_legacyDesktop) { // older Explorer won't repaint its WorkerW on its own
        wchar_t wp[MAX_PATH] = {};
        if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, wp, 0))
            SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, wp, SPIF_SENDCHANGE);
    }
    g_mgr.Reset();
    g_dcomp.Reset();
    g_dev.Reset();
    if (!convStuck) {
        MFShutdown();
        CoUninitialize();
    }
    CloseHandle(mutex);
    return (int)m.wParam;
}
