#include "pch.h"

#include <interface/powertoy_module_interface.h>
#include <common/logger/logger.h>
#include <common/utils/winapi_error.h>
#include <common/SettingsAPI/settings_objects.h>
#include <common/utils/gpo.h>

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
    const wchar_t UseCustomSwitcher[]      = L"use-custom-switcher";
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
    bool useCustomSwitcher      = true; // show our overlay instead of native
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
static constexpr int HDR_H   = 36;   // header strip height

// ─── colour palette ──────────────────────────────────────────────────────────

static constexpr COLORREF COL_BG       = RGB( 28,  28,  28);
static constexpr COLORREF COL_SEL_BG   = RGB(  0,  80, 160);
static constexpr COLORREF COL_SEL_BRD  = RGB(  0, 120, 215);
static constexpr COLORREF COL_TXT      = RGB(220, 220, 220);
static constexpr COLORREF COL_TXT_DIM  = RGB(150, 150, 150);
static constexpr COLORREF COL_DIVIDER  = RGB( 55,  55,  55);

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

// ITaskList_Deleted – native Alt+Tab fallback (when useCustomSwitcher == false)
static const wchar_t ITASKLIST_DELETED[] = L"ITaskList_Deleted";

static bool HideWindowFromAltTab(HWND hwnd)
{
    if (GetPropW(hwnd, ITASKLIST_DELETED) != nullptr) return false;
    return SetPropW(hwnd, ITASKLIST_DELETED, reinterpret_cast<HANDLE>(1)) != FALSE;
}

static void ShowWindowInAltTab(HWND hwnd)
{
    RemovePropW(hwnd, ITASKLIST_DELETED);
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
                // "Show Desktop" – send Win+D
                keybd_event(VK_LWIN, 0, 0, 0);
                keybd_event('D', 0, 0, 0);
                keybd_event('D', 0, KEYEVENTF_KEYUP, 0);
                keybd_event(VK_LWIN, 0, KEYEVENTF_KEYUP, 0);
            }
            else if (IsWindow(item.hwnd))
            {
                if (IsIconic(item.hwnd))
                {
                    // Minimized: restore first. ShowWindow(SW_RESTORE) goes through
                    // the Shell's path and brings the window to the front on its own.
                    ShowWindow(item.hwnd, SW_RESTORE);
                }
                else
                {
                    // Not minimized: SetForegroundWindow is blocked by the foreground
                    // lock when the runner is not the current foreground process.
                    // SwitchToThisWindow(hwnd, TRUE) is the same internal API that
                    // the native Windows Alt+Tab uses — it bypasses the lock.
                    SwitchToThisWindow(item.hwnd, TRUE);
                }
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

        // ── header ────────────────────────────────────────────────────────
        HGDIOBJ ofont = SelectObject(mem, s_fontHdr);
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, COL_TXT);
        RECT hdrRc{ 0, 0, W, HDR_H };
        DrawTextW(mem, L"Alt-Tab Switcher", -1, &hdrRc,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        // Divider
        HPEN pen = CreatePen(PS_SOLID, 1, COL_DIVIDER);
        HGDIOBJ open = SelectObject(mem, pen);
        MoveToEx(mem, PAD_H, HDR_H, nullptr);
        LineTo(mem, W - PAD_H, HDR_H);
        SelectObject(mem, open);
        DeleteObject(pen);

        // ── items ─────────────────────────────────────────────────────────
        SelectObject(mem, s_font);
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

        case WM_MOUSEMOVE:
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
                    if (s_selIdx != i) { s_selIdx = i; Redraw(); }
                    return 0;
                }
            }
            return 0;
        }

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
    static HFONT                   s_font;
    static HFONT                   s_fontHdr;
};

HWND                      AltTabOverlay::s_hwnd    = nullptr;
std::vector<SwitcherItem> AltTabOverlay::s_items;
int                       AltTabOverlay::s_selIdx  = 0;
HFONT                     AltTabOverlay::s_font     = nullptr;
HFONT                     AltTabOverlay::s_fontHdr  = nullptr;

// ─── EnumWindows helper for native filter mode ───────────────────────────────

struct FilterCtx
{
    HMONITOR         targetMonitor;
    std::vector<HWND> windowsToHide;
};

static BOOL CALLBACK EnumForNativeFilter(HWND hwnd, LPARAM lp)
{
    auto* ctx = reinterpret_cast<FilterCtx*>(lp);
    if (!IsAltTabCandidateWindow(hwnd)) return TRUE;
    if (MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != ctx->targetMonitor)
        ctx->windowsToHide.push_back(hwnd);
    return TRUE;
}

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
        RestoreAllHiddenWindows();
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

    // ── event handlers ────────────────────────────────────────────────────

    // Called on Alt+Tab keydown.
    // Returns true when the keystroke should be swallowed.
    bool OnAltTabDown(bool shiftHeld)
    {
        if (m_settings.useCustomSwitcher)
        {
            if (!AltTabOverlay::IsVisible())
            {
                AltTabOverlay::Show(GetTargetMonitor(),
                                    m_settings.filterWindowsByMonitor,
                                    m_settings.showDesktopEntry,
                                    shiftHeld);
            }
            else
            {
                shiftHeld ? AltTabOverlay::SelectPrev()
                           : AltTabOverlay::SelectNext();
            }
            return true; // swallow → native overlay never opens
        }
        else
        {
            // Native filter mode
            if (!m_settings.filterWindowsByMonitor) return false;
            {
                std::lock_guard<std::mutex> lk(m_hiddenMtx);
                if (!m_hiddenWindows.empty()) return false;
            }
            HideOffMonitorWindows();
            return false; // let the native Alt+Tab open
        }
    }

    void OnAltReleased()
    {
        if (m_settings.useCustomSwitcher)
        {
            if (AltTabOverlay::IsVisible())
                AltTabOverlay::ActivateSelected();
        }
        else
        {
            RestoreAllHiddenWindows();
        }
    }

    // ── native filter helpers ─────────────────────────────────────────────

    void HideOffMonitorWindows()
    {
        std::lock_guard<std::mutex> lk(m_hiddenMtx);
        FilterCtx ctx{ GetTargetMonitor(), {} };
        EnumWindows(EnumForNativeFilter, reinterpret_cast<LPARAM>(&ctx));
        for (HWND hw : ctx.windowsToHide)
            if (HideWindowFromAltTab(hw)) m_hiddenWindows.push_back(hw);
    }

    void RestoreAllHiddenWindows()
    {
        std::lock_guard<std::mutex> lk(m_hiddenMtx);
        for (HWND hw : m_hiddenWindows)
            if (IsWindow(hw)) ShowWindowInAltTab(hw);
        m_hiddenWindows.clear();
    }

    // ── keyboard hook ─────────────────────────────────────────────────────

    static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp)
    {
        if (code == HC_ACTION && s_instance && s_instance->m_enabled)
        {
            auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);

            if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)
            {
                // Alt+Tab (or Shift+Alt+Tab)
                if (k->vkCode == VK_TAB && (GetAsyncKeyState(VK_MENU) & 0x8000))
                {
                    bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (s_instance->OnAltTabDown(shift))
                        return 1; // swallow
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
                if (k->vkCode == VK_MENU ||
                    k->vkCode == VK_LMENU ||
                    k->vkCode == VK_RMENU)
                {
                    s_instance->OnAltReleased();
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
        if (auto x = v.get_bool_value(SettingsKeys::UseCustomSwitcher))
            m_settings.useCustomSwitcher = *x;

        if (m_enabled) ApplyRegistrySettings(m_settings);
    }

    // ── data ──────────────────────────────────────────────────────────────

    std::wstring              m_appName;
    bool                      m_enabled  = false;
    HHOOK                     m_hook     = nullptr;
    AltTabSwitcherSettings    m_settings;
    std::vector<HWND>         m_hiddenWindows;
    std::mutex                m_hiddenMtx;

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
