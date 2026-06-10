#include "pch.h"

#include <interface/powertoy_module_interface.h>
#include <common/logger/logger.h>
#include <common/utils/winapi_error.h>
#include <common/SettingsAPI/settings_objects.h>
#include <common/utils/gpo.h>
#include <common/utils/json.h>

#include <winreg.h>

EXTERN_C IMAGE_DOS_HEADER __ImageBase;

// ─── identifiers ────────────────────────────────────────────────────────────

namespace NonLocalizable
{
    const wchar_t ModuleKey[]    = L"AltTabSwitcher";
    const wchar_t WndClassName[] = L"PowerToys_AltTabSwitcherOverlay";
}

namespace SettingsKeys
{
    const wchar_t FilterWindowsByMonitor[] = L"filter-windows-by-monitor";
    const wchar_t MonitorDetectionMode[]   = L"monitor-detection-mode";
    const wchar_t ShowWindowLabels[]       = L"show-window-labels";
    const wchar_t ShowDesktopEntry[]       = L"show-desktop-entry";
    const wchar_t ActivationShortcut[]     = L"activation-shortcut";
}

namespace RegKeys
{
    const wchar_t AltTabGridPath[]   = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MultiTaskingView\\AllUpView\\Grid";
    const wchar_t ShowWindowLabels[] = L"ShowWindowLabels";
    const wchar_t ShowDesktopApp[]   = L"ShowDesktopApp";
}

// ─── settings ───────────────────────────────────────────────────────────────

struct AltTabSwitcherSettings
{
    bool filterWindowsByMonitor = false;
    int  monitorDetectionMode   = 0;    // 0 = foreground window, 1 = cursor
    bool showWindowLabels       = true;
    bool showDesktopEntry       = true;

    // Activation hotkey — the chord that opens/cycles the switcher.
    // Default is Alt+Tab. The modifier(s) are held while cycling; releasing
    // them commits the selection.
    bool hkWin   = false;
    bool hkCtrl  = false;
    bool hkAlt   = true;
    bool hkShift = false;
    UINT hkCode  = VK_TAB;

    bool HasModifier() const { return hkWin || hkCtrl || hkAlt || hkShift; }
};

// ─── per-item data for the overlay ──────────────────────────────────────────

struct SwitcherItem
{
    HWND         hwnd  = nullptr; // nullptr = "Show Desktop" sentinel
    std::wstring title;
    HICON        icon  = nullptr; // borrowed handle, NOT owned – do not DestroyIcon
};

// ─── layout constants ────────────────────────────────────────────────────────

static constexpr int CELL_W  = 120;  // cell width including padding
static constexpr int CELL_H  = 130;  // cell height including padding
static constexpr int ICON_SZ = 52;   // icon drawing size
static constexpr int MAX_COL = 10;   // maximum items per row
static constexpr int PAD_H   = 24;   // horizontal outer padding
static constexpr int PAD_V   = 20;   // vertical outer padding
static constexpr int HDR_H   = 0;    // header strip height (no title)

// ─── colour palette ──────────────────────────────────────────────────────────

static constexpr COLORREF COL_BG       = RGB( 28,  28,  28);
static constexpr COLORREF COL_SEL_BG   = RGB(  0,  80, 160);
static constexpr COLORREF COL_SEL_BRD  = RGB(  0, 120, 215);
static constexpr COLORREF COL_TXT      = RGB(220, 220, 220);
static constexpr COLORREF COL_TXT_DIM  = RGB(150, 150, 150);
static constexpr COLORREF COL_HOVER_BG = RGB( 48,  48,  48); // subtle hover fill
static constexpr COLORREF COL_HOVER_BRD= RGB( 80,  80,  80);

// ─── registry helpers ────────────────────────────────────────────────────────

static void ApplyRegistrySettings(const AltTabSwitcherSettings& s)
{
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, RegKeys::AltTabGridPath, 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
        return;

    DWORD v = s.showWindowLabels ? 1u : 0u;
    RegSetValueExW(hKey, RegKeys::ShowWindowLabels, 0, REG_DWORD,
                   reinterpret_cast<const BYTE*>(&v), sizeof(DWORD));
    v = s.showDesktopEntry ? 1u : 0u;
    RegSetValueExW(hKey, RegKeys::ShowDesktopApp, 0, REG_DWORD,
                   reinterpret_cast<const BYTE*>(&v), sizeof(DWORD));
    RegCloseKey(hKey);

    SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                       reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
}

// ─── window filtering helpers ────────────────────────────────────────────────

static bool IsAltTabCandidateWindow(HWND hwnd)
{
    if (!IsWindowVisible(hwnd)) return false;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return false;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return false;
    int cloaked = 0;
    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked) return false;
    return true;
}

// ─── foreground activation ────────────────────────────────────────────────────

// Bring a window to the foreground reliably.
//
// SetForegroundWindow is normally refused when the caller is not the foreground
// process. Our overlay is WS_EX_NOACTIVATE, so the runner never becomes
// foreground — that is why a bare SwitchToThisWindow only flashed the taskbar for
// non-minimized windows while the minimized path (ShowWindow(SW_RESTORE), which
// the shell treats as an activation) worked.
//
// Windows Walker gets away with a plain SetForegroundWindow because PT Run *is*
// the foreground window when it activates a target (see
// src/modules/launcher/Plugins/Microsoft.Plugin.WindowWalker/Components/Window.cs
// SwitchToWindow). We mirror Walker's restore logic (ShowWindow(SW_RESTORE) with a
// WM_SYSCOMMAND/SC_RESTORE fallback for elevated targets) but additionally bypass
// the foreground lock via the AttachThreadInput trick so it works from our
// non-foreground context.
static void ForceForegroundWindow(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd)) return;

    if (IsIconic(hwnd))
    {
        if (!ShowWindow(hwnd, SW_RESTORE))
            SendMessageW(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
    }

    HWND  fg           = GetForegroundWindow();
    DWORD thisThread   = GetCurrentThreadId();
    DWORD fgThread     = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD targetThread = GetWindowThreadProcessId(hwnd, nullptr);

    // Temporarily clear the foreground lock timeout so the call is honored.
    DWORD lockTimeout = 0;
    SystemParametersInfoW(SPI_GETFOREGROUNDLOCKTIMEOUT, 0, &lockTimeout, 0);
    SystemParametersInfoW(SPI_SETFOREGROUNDLOCKTIMEOUT, 0, nullptr, SPIF_SENDCHANGE);

    bool attachedFg = fgThread && fgThread != thisThread &&
                      AttachThreadInput(thisThread, fgThread, TRUE);
    bool attachedTarget = targetThread && targetThread != thisThread &&
                          targetThread != fgThread &&
                          AttachThreadInput(thisThread, targetThread, TRUE);

    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);

    if (attachedTarget) AttachThreadInput(thisThread, targetThread, FALSE);
    if (attachedFg)     AttachThreadInput(thisThread, fgThread, FALSE);

    // Restore the previous foreground lock timeout.
    SystemParametersInfoW(SPI_SETFOREGROUNDLOCKTIMEOUT, 0,
                          reinterpret_cast<PVOID>(static_cast<UINT_PTR>(lockTimeout)),
                          SPIF_SENDCHANGE);
}

// ─── custom overlay window ───────────────────────────────────────────────────

class AltTabOverlay
{
public:
    // ── lifecycle ──────────────────────────────────────────────────────────

    static void Register()
    {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = WndProc;
        wc.hInstance     = reinterpret_cast<HINSTANCE>(&__ImageBase);
        wc.lpszClassName = NonLocalizable::WndClassName;
        wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        RegisterClassExW(&wc);

        s_font = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        s_fontHdr = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    }

    static void Unregister()
    {
        Destroy();
        if (s_font)    { DeleteObject(s_font);    s_font    = nullptr; }
        if (s_fontHdr) { DeleteObject(s_fontHdr); s_fontHdr = nullptr; }
        UnregisterClassW(NonLocalizable::WndClassName,
                         reinterpret_cast<HINSTANCE>(&__ImageBase));
    }

    // Show the overlay. selectPrev = true → start at last item (Shift+Tab).
    static void Show(HMONITOR monitor, bool filterByMonitor,
                     bool showDesktop, bool selectPrev)
    {
        BuildWindowList(monitor, filterByMonitor, showDesktop);
        if (s_items.empty()) return;

        s_hoverIdx = -1;

        // Initial selection: index 1 for forward (like native Alt+Tab),
        // last index for reverse.
        if (selectPrev)
            s_selIdx = static_cast<int>(s_items.size()) - 1;
        else
            s_selIdx = (s_items.size() > 1) ? 1 : 0;

        int cols = std::min<int>(static_cast<int>(s_items.size()), MAX_COL);
        int rows = (static_cast<int>(s_items.size()) + cols - 1) / cols;
        int wndW = cols * CELL_W + PAD_H * 2;
        int wndH = rows * CELL_H + PAD_V * 2 + HDR_H;

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(monitor, &mi);
        int x = mi.rcWork.left + (mi.rcWork.right  - mi.rcWork.left - wndW) / 2;
        int y = mi.rcWork.top  + (mi.rcWork.bottom - mi.rcWork.top  - wndH) / 2;
        x = max(x, mi.rcWork.left + 8);
        y = max(y, mi.rcWork.top  + 8);

        if (!s_hwnd)
        {
            s_hwnd = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                NonLocalizable::WndClassName, nullptr,
                WS_POPUP,
                x, y, wndW, wndH,
                nullptr, nullptr,
                reinterpret_cast<HINSTANCE>(&__ImageBase),
                nullptr);
            if (!s_hwnd) return;
            SetLayeredWindowAttributes(s_hwnd, 0, 240, LWA_ALPHA); // ~94 % opaque

            // Rounded corners (Win11 DWM compositor).
            DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
            DwmSetWindowAttribute(s_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE,
                                  &corner, sizeof(corner));
        }
        else
        {
            SetWindowPos(s_hwnd, HWND_TOPMOST, x, y, wndW, wndH,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }

        ShowWindow(s_hwnd, SW_SHOWNOACTIVATE);
        Redraw();
    }

    static void Hide()
    {
        if (s_hwnd) ShowWindow(s_hwnd, SW_HIDE);
        s_items.clear();
        s_hoverIdx = -1;
    }

    static void Destroy()
    {
        if (s_hwnd) { DestroyWindow(s_hwnd); s_hwnd = nullptr; }
        s_items.clear();
    }

    static bool IsVisible()
    {
        return s_hwnd && IsWindowVisible(s_hwnd);
    }

    // ── navigation ─────────────────────────────────────────────────────────

    static void SelectNext()
    {
        if (s_items.empty()) return;
        s_selIdx = (s_selIdx + 1) % static_cast<int>(s_items.size());
        Redraw();
    }

    static void SelectPrev()
    {
        if (s_items.empty()) return;
        s_selIdx = (s_selIdx - 1 + static_cast<int>(s_items.size()))
                   % static_cast<int>(s_items.size());
        Redraw();
    }

    static void ActivateSelected()
    {
        if (!s_items.empty() &&
            s_selIdx >= 0 && s_selIdx < static_cast<int>(s_items.size()))
        {
            const SwitcherItem& item = s_items[s_selIdx];
            if (item.hwnd == nullptr)
            {
                // "Show Desktop" – minimize all windows via the shell tray
                // (MIN_ALL == 419). Injecting Win+D with keybd_event was unreliable
                // here: the synthetic keys race the real modifier key-up that is
                // still being processed by our low-level hook, so the desktop never
                // showed. Posting the shell command sidesteps the keyboard entirely.
                if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr))
                    PostMessageW(tray, WM_COMMAND, static_cast<WPARAM>(419), 0);
            }
            else if (IsWindow(item.hwnd))
            {
                // Handles both minimized (restore) and background windows, and
                // bypasses the foreground lock from our non-foreground context.
                ForceForegroundWindow(item.hwnd);
            }
        }
        Hide();
    }

    static void Cancel()
    {
        Hide();
    }

private:
    // ── window list building ───────────────────────────────────────────────

    struct BuildCtx
    {
        HMONITOR              targetMonitor;
        bool                  filterByMonitor;
        std::vector<SwitcherItem>* out;
    };

    static HICON GetWindowIcon(HWND hwnd)
    {
        HICON ico = reinterpret_cast<HICON>(SendMessageW(hwnd, WM_GETICON, ICON_BIG, 0));
        if (!ico) ico = reinterpret_cast<HICON>(SendMessageW(hwnd, WM_GETICON, ICON_SMALL2, 0));
        if (!ico) ico = reinterpret_cast<HICON>(SendMessageW(hwnd, WM_GETICON, ICON_SMALL, 0));
        if (!ico) ico = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICON));
        if (!ico) ico = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
        return ico;
    }

    static BOOL CALLBACK EnumProc(HWND hwnd, LPARAM lp)
    {
        auto* ctx = reinterpret_cast<BuildCtx*>(lp);
        if (!IsAltTabCandidateWindow(hwnd)) return TRUE;
        if (ctx->filterByMonitor)
        {
            HMONITOR wm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            if (wm != ctx->targetMonitor) return TRUE;
        }
        wchar_t buf[256]{};
        GetWindowTextW(hwnd, buf, 256);
        if (buf[0] == L'\0') return TRUE; // skip untitled

        SwitcherItem item;
        item.hwnd  = hwnd;
        item.title = buf;
        item.icon  = GetWindowIcon(hwnd);
        ctx->out->push_back(std::move(item));
        return TRUE;
    }

    static void BuildWindowList(HMONITOR monitor, bool filterByMonitor,
                                bool showDesktop)
    {
        s_items.clear();
        BuildCtx ctx{ monitor, filterByMonitor, &s_items };
        EnumWindows(EnumProc, reinterpret_cast<LPARAM>(&ctx));

        if (showDesktop)
        {
            SwitcherItem desk;
            desk.hwnd  = nullptr;
            desk.title = L"Show Desktop";
            desk.icon  = LoadIcon(nullptr, IDI_APPLICATION);
            s_items.push_back(std::move(desk));
        }
    }

    // ── painting ───────────────────────────────────────────────────────────

    static void Redraw()
    {
        if (s_hwnd)
        {
            InvalidateRect(s_hwnd, nullptr, FALSE);
            UpdateWindow(s_hwnd);
        }
    }

    static void Paint(HWND hwnd)
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);

        RECT rc{};
        GetClientRect(hwnd, &rc);
        int W = rc.right, H = rc.bottom;

        HDC   mem  = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, W, H);
        HGDIOBJ obmp = SelectObject(mem, bmp);

        // ── background ────────────────────────────────────────────────────
        HBRUSH bgBr = CreateSolidBrush(COL_BG);
        FillRect(mem, &rc, bgBr);
        DeleteObject(bgBr);

        // ── items ─────────────────────────────────────────────────────────
        SetBkMode(mem, TRANSPARENT);
        HGDIOBJ ofont = SelectObject(mem, s_font);
        int cols = std::min<int>(static_cast<int>(s_items.size()), MAX_COL);

        for (int i = 0; i < static_cast<int>(s_items.size()); ++i)
        {
            int col  = i % cols;
            int row  = i / cols;
            int cx   = PAD_H + col * CELL_W;
            int cy   = HDR_H + PAD_V + row * CELL_H;

            // Selected highlight (rounded rect)
            if (i == s_selIdx)
            {
                HPEN   bp = CreatePen(PS_SOLID, 2, COL_SEL_BRD);
                HBRUSH bb = CreateSolidBrush(COL_SEL_BG);
                HGDIOBJ op = SelectObject(mem, bp);
                HGDIOBJ ob = SelectObject(mem, bb);
                RoundRect(mem, cx + 4, cy + 4,
                               cx + CELL_W - 4, cy + CELL_H - 4, 10, 10);
                SelectObject(mem, op); SelectObject(mem, ob);
                DeleteObject(bp); DeleteObject(bb);
            }
            // Subtle hover highlight (does not change the actual selection)
            else if (i == s_hoverIdx)
            {
                HPEN   bp = CreatePen(PS_SOLID, 1, COL_HOVER_BRD);
                HBRUSH bb = CreateSolidBrush(COL_HOVER_BG);
                HGDIOBJ op = SelectObject(mem, bp);
                HGDIOBJ ob = SelectObject(mem, bb);
                RoundRect(mem, cx + 4, cy + 4,
                               cx + CELL_W - 4, cy + CELL_H - 4, 10, 10);
                SelectObject(mem, op); SelectObject(mem, ob);
                DeleteObject(bp); DeleteObject(bb);
            }

            // Icon
            int iconX = cx + (CELL_W - ICON_SZ) / 2;
            int iconY = cy + 10;
            if (s_items[i].icon)
            {
                DrawIconEx(mem, iconX, iconY,
                           s_items[i].icon, ICON_SZ, ICON_SZ, 0, nullptr, DI_NORMAL);
            }
            else
            {
                HBRUSH pb = CreateSolidBrush(RGB(70, 70, 70));
                RECT   pr{ iconX, iconY, iconX + ICON_SZ, iconY + ICON_SZ };
                FillRect(mem, &pr, pb);
                DeleteObject(pb);
            }

            // Title (truncated, centred)
            const std::wstring& t = s_items[i].title;
            std::wstring disp = (t.size() > 14) ? t.substr(0, 13) + L"\x2026" : t;
            RECT tr{ cx + 4,  cy + 10 + ICON_SZ + 5,
                     cx + CELL_W - 4, cy + CELL_H - 6 };
            SetTextColor(mem, (i == s_selIdx) ? COL_TXT : COL_TXT_DIM);
            DrawTextW(mem, disp.c_str(), -1, &tr,
                      DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
        }

        SelectObject(mem, ofont);

        // Blit
        BitBlt(dc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
        SelectObject(mem, obmp);
        DeleteObject(bmp);
        DeleteDC(mem);

        EndPaint(hwnd, &ps);
    }

    // ── WndProc ────────────────────────────────────────────────────────────

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_PAINT:
            Paint(hwnd);
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_LBUTTONDOWN:
        {
            int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
            int cols = std::min<int>(static_cast<int>(s_items.size()), MAX_COL);
            for (int i = 0; i < static_cast<int>(s_items.size()); ++i)
            {
                int col = i % cols, row = i / cols;
                RECT r{ PAD_H + col * CELL_W,
                        HDR_H + PAD_V + row * CELL_H,
                        PAD_H + (col + 1) * CELL_W,
                        HDR_H + PAD_V + (row + 1) * CELL_H };
                if (mx >= r.left && mx < r.right && my >= r.top && my < r.bottom)
                {
                    s_selIdx = i;
                    ActivateSelected();
                    return 0;
                }
            }
            return 0;
        }

        // Hover only highlights a thumbnail for an interactive feel — it does NOT
        // change the selection. Only a left click selects and activates an item,
        // matching the native Windows task switcher.
        case WM_MOUSEMOVE:
        {
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);

            int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
            int cols = std::min<int>(static_cast<int>(s_items.size()), MAX_COL);
            int hov = -1;
            for (int i = 0; i < static_cast<int>(s_items.size()); ++i)
            {
                int col = i % cols, row = i / cols;
                RECT r{ PAD_H + col * CELL_W,
                        HDR_H + PAD_V + row * CELL_H,
                        PAD_H + (col + 1) * CELL_W,
                        HDR_H + PAD_V + (row + 1) * CELL_H };
                if (mx >= r.left && mx < r.right && my >= r.top && my < r.bottom)
                {
                    hov = i;
                    break;
                }
            }
            if (s_hoverIdx != hov) { s_hoverIdx = hov; Redraw(); }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (s_hoverIdx != -1) { s_hoverIdx = -1; Redraw(); }
            return 0;

        case WM_DESTROY:
            s_hwnd = nullptr;
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    // ── static data ────────────────────────────────────────────────────────
    static HWND                    s_hwnd;
    static std::vector<SwitcherItem> s_items;
    static int                     s_selIdx;
    static int                     s_hoverIdx;
    static HFONT                   s_font;
    static HFONT                   s_fontHdr;
};

HWND                      AltTabOverlay::s_hwnd     = nullptr;
std::vector<SwitcherItem> AltTabOverlay::s_items;
int                       AltTabOverlay::s_selIdx   = 0;
int                       AltTabOverlay::s_hoverIdx = -1;
HFONT                     AltTabOverlay::s_font     = nullptr;
HFONT                     AltTabOverlay::s_fontHdr  = nullptr;

// ─── PowerToys module ────────────────────────────────────────────────────────

class AltTabSwitcherModule : public PowertoyModuleIface
{
public:
    // ── PowertoyModuleIface ────────────────────────────────────────────────

    virtual PCWSTR get_name() override          { return m_appName.c_str(); }
    virtual const wchar_t* get_key() override   { return NonLocalizable::ModuleKey; }

    virtual powertoys_gpo::gpo_rule_configured_t gpo_policy_enabled_configuration() override
    {
        return powertoys_gpo::gpo_rule_configured_unavailable;
    }

    virtual bool get_config(wchar_t* buffer, int* sz) override
    {
        PowerToysSettings::Settings s(reinterpret_cast<HINSTANCE>(&__ImageBase), get_name());
        return s.serialize_to_buffer(buffer, sz);
    }

    virtual void set_config(const wchar_t* config) override
    {
        try
        {
            PowerToysSettings::PowerToyValues v =
                PowerToysSettings::PowerToyValues::from_json_string(config, get_key());
            ParseAndApplySettings(v);
            v.save_to_settings_file();
        }
        catch (const std::exception&) {}
    }

    virtual void enable() override
    {
        Logger::info(L"AltTabSwitcher enabling");
        m_enabled = true;
        AltTabOverlay::Register();
        InstallHook();
        ApplyRegistrySettings(m_settings);
    }

    virtual void disable() override
    {
        Logger::info(L"AltTabSwitcher disabling");
        m_enabled = false;
        UninstallHook();
        AltTabOverlay::Destroy();
        AltTabOverlay::Unregister();
    }

    virtual bool is_enabled() override { return m_enabled; }

    virtual void destroy() override { disable(); delete this; }

    // ── constructor / destructor ───────────────────────────────────────────

    AltTabSwitcherModule()
    {
        m_appName  = NonLocalizable::ModuleKey;
        s_instance = this;
        LoadSettings();
    }

    ~AltTabSwitcherModule()
    {
        if (s_instance == this) s_instance = nullptr;
        UninstallHook();
    }

private:
    // ── hook management ────────────────────────────────────────────────────

    void InstallHook()
    {
        if (m_hook) return;
        m_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, nullptr, 0);
        if (!m_hook)
            Logger::error(L"AltTabSwitcher: SetWindowsHookExW failed");
    }

    void UninstallHook()
    {
        if (m_hook) { UnhookWindowsHookEx(m_hook); m_hook = nullptr; }
    }

    // ── monitor detection ─────────────────────────────────────────────────

    HMONITOR GetTargetMonitor() const
    {
        if (m_settings.monitorDetectionMode == 1)
        {
            POINT pt{};
            GetCursorPos(&pt);
            return MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        }
        HWND fg = GetForegroundWindow();
        if (fg) return MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
        POINT pt{};
        GetCursorPos(&pt);
        return MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }

    // ── hotkey helpers ──────────────────────────────────────────────────────

    // Are all modifiers required by the configured hotkey currently held?
    bool RequiredModifiersHeld() const
    {
        if (m_settings.hkAlt   && !(GetAsyncKeyState(VK_MENU)    & 0x8000)) return false;
        if (m_settings.hkCtrl  && !(GetAsyncKeyState(VK_CONTROL) & 0x8000)) return false;
        if (m_settings.hkShift && !(GetAsyncKeyState(VK_SHIFT)   & 0x8000)) return false;
        if (m_settings.hkWin   && !((GetAsyncKeyState(VK_LWIN) & 0x8000) ||
                                    (GetAsyncKeyState(VK_RWIN) & 0x8000))) return false;
        return true;
    }

    // Does this released virtual-key belong to one of the hotkey's modifiers?
    bool IsRequiredModifierKey(DWORD vk) const
    {
        if (m_settings.hkAlt   && (vk == VK_MENU    || vk == VK_LMENU    || vk == VK_RMENU))    return true;
        if (m_settings.hkCtrl  && (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL)) return true;
        if (m_settings.hkShift && (vk == VK_SHIFT   || vk == VK_LSHIFT   || vk == VK_RSHIFT))   return true;
        if (m_settings.hkWin   && (vk == VK_LWIN    || vk == VK_RWIN))                          return true;
        return false;
    }

    // ── event handlers ────────────────────────────────────────────────────

    // Called when the activation key is pressed with the required modifiers held.
    // Opens the switcher, or cycles selection if already open. Always swallowed.
    bool OnActivationKey(bool reverse)
    {
        if (!AltTabOverlay::IsVisible())
        {
            AltTabOverlay::Show(GetTargetMonitor(),
                                m_settings.filterWindowsByMonitor,
                                m_settings.showDesktopEntry,
                                reverse);
        }
        else
        {
            reverse ? AltTabOverlay::SelectPrev()
                    : AltTabOverlay::SelectNext();
        }
        return true;
    }

    // Called when a modifier of the chord is released — commit the selection.
    void OnCommit()
    {
        if (AltTabOverlay::IsVisible())
            AltTabOverlay::ActivateSelected();
    }

    // ── keyboard hook ─────────────────────────────────────────────────────

    static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp)
    {
        if (code == HC_ACTION && s_instance && s_instance->m_enabled)
        {
            auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);

            const auto& cfg = s_instance->m_settings;

            if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)
            {
                // Activation key + required modifiers (default Alt+Tab).
                if (k->vkCode == cfg.hkCode && s_instance->RequiredModifiersHeld())
                {
                    // Shift reverses direction, but only when Shift is not itself
                    // part of the configured chord.
                    bool reverse = !cfg.hkShift && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
                    if (s_instance->OnActivationKey(reverse))
                        return 1; // swallow → native overlay never opens
                }
                // Escape dismisses our overlay
                else if (k->vkCode == VK_ESCAPE && AltTabOverlay::IsVisible())
                {
                    AltTabOverlay::Cancel();
                    return 1;
                }
            }
            else if (wp == WM_KEYUP || wp == WM_SYSKEYUP)
            {
                if (AltTabOverlay::IsVisible())
                {
                    // Commit when a chord modifier is released (the Alt-Tab idiom),
                    // or — for a modifier-less hotkey — when the trigger key is let go.
                    if (s_instance->IsRequiredModifierKey(k->vkCode) ||
                        (!cfg.HasModifier() && k->vkCode == cfg.hkCode))
                    {
                        s_instance->OnCommit();
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    // ── settings ──────────────────────────────────────────────────────────

    void LoadSettings()
    {
        try
        {
            PowerToysSettings::PowerToyValues v =
                PowerToysSettings::PowerToyValues::load_from_settings_file(
                    NonLocalizable::ModuleKey);
            ParseAndApplySettings(v);
        }
        catch (const std::exception&) {} // keep defaults
    }

    void ParseAndApplySettings(PowerToysSettings::PowerToyValues& v)
    {
        if (auto x = v.get_bool_value(SettingsKeys::FilterWindowsByMonitor))
            m_settings.filterWindowsByMonitor = *x;
        if (auto x = v.get_int_value(SettingsKeys::MonitorDetectionMode))
            m_settings.monitorDetectionMode = *x;
        if (auto x = v.get_bool_value(SettingsKeys::ShowWindowLabels))
            m_settings.showWindowLabels = *x;
        if (auto x = v.get_bool_value(SettingsKeys::ShowDesktopEntry))
            m_settings.showDesktopEntry = *x;

        // Activation hotkey. A HotkeySettings property is serialized as its own
        // object directly under "properties" (no "value" wrapper), so it is read
        // from the raw json rather than via get_*_value.
        try
        {
            auto raw = v.get_raw_json();
            if (raw.HasKey(L"properties"))
            {
                auto props = raw.GetNamedObject(L"properties");
                if (props.HasKey(SettingsKeys::ActivationShortcut))
                {
                    auto hk = PowerToysSettings::HotkeyObject::from_json(
                        props.GetNamedObject(SettingsKeys::ActivationShortcut));
                    if (hk.get_code() != 0) // ignore a cleared hotkey
                    {
                        m_settings.hkWin   = hk.win_pressed();
                        m_settings.hkCtrl  = hk.ctrl_pressed();
                        m_settings.hkAlt   = hk.alt_pressed();
                        m_settings.hkShift = hk.shift_pressed();
                        m_settings.hkCode  = hk.get_code();
                    }
                }
            }
        }
        catch (...) {}

        if (m_enabled) ApplyRegistrySettings(m_settings);
    }

    // ── data ──────────────────────────────────────────────────────────────

    std::wstring              m_appName;
    bool                      m_enabled  = false;
    HHOOK                     m_hook     = nullptr;
    AltTabSwitcherSettings    m_settings;

    static AltTabSwitcherModule* s_instance;
};

AltTabSwitcherModule* AltTabSwitcherModule::s_instance = nullptr;

// ─── DllMain + factory ───────────────────────────────────────────────────────

BOOL APIENTRY DllMain(HMODULE /*hModule*/, DWORD ul_reason_for_call,
                       LPVOID /*lpReserved*/)
{
    switch (ul_reason_for_call)
    {
    case DLL_PROCESS_ATTACH:
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}

extern "C" __declspec(dllexport) PowertoyModuleIface* __cdecl powertoy_create()
{
    return new AltTabSwitcherModule();
}
