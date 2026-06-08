#include "pch.h"

#include <interface/powertoy_module_interface.h>

#include <common/logger/logger.h>
#include <common/utils/winapi_error.h>
#include <common/SettingsAPI/settings_objects.h>
#include <common/utils/gpo.h>

#include <winreg.h>

EXTERN_C IMAGE_DOS_HEADER __ImageBase;

namespace NonLocalizable
{
    const wchar_t ModuleKey[] = L"AltTabSwitcher";
}

namespace SettingsKeys
{
    const wchar_t FilterWindowsByMonitor[] = L"filter-windows-by-monitor";
    const wchar_t MonitorDetectionMode[] = L"monitor-detection-mode";
    const wchar_t ShowWindowLabels[] = L"show-window-labels";
    const wchar_t ShowDesktopEntry[] = L"show-desktop-entry";
}

// Registry key path for Windows 11 Alt+Tab appearance settings
namespace RegKeys
{
    const wchar_t AltTabGridPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MultiTaskingView\\AllUpView\\Grid";
    const wchar_t ShowWindowLabels[] = L"ShowWindowLabels";
    const wchar_t ShowDesktopApp[] = L"ShowDesktopApp";
}

// PKEY_AppUserModel_IsAltTabOff = {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 8
static const PROPERTYKEY PKEY_AppUserModel_IsAltTabOff = {
    { 0x9F4C2855, 0x9F79, 0x4B39, { 0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3 } }, 8
};

struct AltTabSwitcherSettings
{
    bool filterWindowsByMonitor = false;
    int monitorDetectionMode = 0; // 0 = foreground window, 1 = cursor position
    bool showWindowLabels = true;
    bool showDesktopEntry = true;
};

static void ApplyRegistrySettings(const AltTabSwitcherSettings& settings)
{
    HKEY hKey = nullptr;
    LONG result = RegCreateKeyExW(HKEY_CURRENT_USER, RegKeys::AltTabGridPath, 0, nullptr,
                                   REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
    if (result != ERROR_SUCCESS || !hKey)
    {
        return;
    }

    DWORD showLabels = settings.showWindowLabels ? 1 : 0;
    RegSetValueExW(hKey, RegKeys::ShowWindowLabels, 0, REG_DWORD,
                   reinterpret_cast<const BYTE*>(&showLabels), sizeof(DWORD));

    DWORD showDesktop = settings.showDesktopEntry ? 1 : 0;
    RegSetValueExW(hKey, RegKeys::ShowDesktopApp, 0, REG_DWORD,
                   reinterpret_cast<const BYTE*>(&showDesktop), sizeof(DWORD));

    RegCloseKey(hKey);

    // Notify the system of the settings change so Explorer picks them up
    SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
}

// Temporarily hide a window from Alt+Tab by setting PKEY_AppUserModel_IsAltTabOff
static bool SetWindowAltTabVisibility(HWND hwnd, bool hideFromAltTab)
{
    IPropertyStore* pps = nullptr;
    HRESULT hr = SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&pps));
    if (FAILED(hr) || !pps)
    {
        return false;
    }

    PROPVARIANT pv{};
    InitPropVariantFromBoolean(hideFromAltTab ? TRUE : FALSE, &pv);
    hr = pps->SetValue(PKEY_AppUserModel_IsAltTabOff, pv);
    if (SUCCEEDED(hr))
    {
        pps->Commit();
    }
    PropVariantClear(&pv);
    pps->Release();
    return SUCCEEDED(hr);
}

// Returns true if the window should be visible in Alt+Tab under normal circumstances
static bool IsAltTabCandidateWindow(HWND hwnd)
{
    if (!IsWindowVisible(hwnd))
    {
        return false;
    }

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW)
    {
        // Has tool window style and no app window override — skip
        if (!(exStyle & WS_EX_APPWINDOW))
        {
            return false;
        }
    }

    HWND owner = GetWindow(hwnd, GW_OWNER);
    if (owner != nullptr)
    {
        return false;
    }

    return true;
}

struct EnumWindowsContext
{
    HMONITOR targetMonitor;
    std::vector<HWND> windowsToHide;
};

static BOOL CALLBACK EnumWindowsForMonitorFilter(HWND hwnd, LPARAM lParam)
{
    auto* ctx = reinterpret_cast<EnumWindowsContext*>(lParam);

    if (!IsAltTabCandidateWindow(hwnd))
    {
        return TRUE;
    }

    HMONITOR windowMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (windowMonitor != ctx->targetMonitor)
    {
        ctx->windowsToHide.push_back(hwnd);
    }

    return TRUE;
}

class AltTabSwitcherModule : public PowertoyModuleIface
{
public:
    virtual PCWSTR get_name() override
    {
        return m_appName.c_str();
    }

    virtual const wchar_t* get_key() override
    {
        return NonLocalizable::ModuleKey;
    }

    virtual powertoys_gpo::gpo_rule_configured_t gpo_policy_enabled_configuration() override
    {
        return powertoys_gpo::gpo_rule_configured_unavailable; // No GPO policy defined for this module
    }

    virtual bool get_config(wchar_t* buffer, int* buffer_size) override
    {
        HINSTANCE hinstance = reinterpret_cast<HINSTANCE>(&__ImageBase);
        PowerToysSettings::Settings settings(hinstance, get_name());
        return settings.serialize_to_buffer(buffer, buffer_size);
    }

    virtual void set_config(const wchar_t* config) override
    {
        try
        {
            PowerToysSettings::PowerToyValues values =
                PowerToysSettings::PowerToyValues::from_json_string(config, get_key());
            ParseAndApplySettings(values);
            values.save_to_settings_file();
        }
        catch (const std::exception&)
        {
        }
    }

    virtual void enable() override
    {
        Logger::info(L"AltTabSwitcher enabling");
        m_enabled = true;
        InstallHook();
        ApplyRegistrySettings(m_settings);
    }

    virtual void disable() override
    {
        Logger::info(L"AltTabSwitcher disabling");
        m_enabled = false;
        UninstallHook();
        RestoreAllHiddenWindows();
    }

    virtual bool is_enabled() override
    {
        return m_enabled;
    }

    virtual void destroy() override
    {
        disable();
        delete this;
    }

    AltTabSwitcherModule()
    {
        m_appName = NonLocalizable::ModuleKey;
        s_instance = this;
        LoadSettings();
    }

    ~AltTabSwitcherModule()
    {
        if (s_instance == this)
        {
            s_instance = nullptr;
        }
        UninstallHook();
    }

private:
    void InstallHook()
    {
        if (m_hook)
        {
            return;
        }

        m_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, nullptr, 0);
        if (!m_hook)
        {
            Logger::error(L"AltTabSwitcher: Failed to install keyboard hook");
        }
    }

    void UninstallHook()
    {
        if (m_hook)
        {
            UnhookWindowsHookEx(m_hook);
            m_hook = nullptr;
        }
    }

    HMONITOR GetTargetMonitor()
    {
        if (m_settings.monitorDetectionMode == 1)
        {
            // Use mouse cursor position
            POINT cursorPos{};
            GetCursorPos(&cursorPos);
            return MonitorFromPoint(cursorPos, MONITOR_DEFAULTTONEAREST);
        }
        else
        {
            // Use foreground window's monitor
            HWND fg = GetForegroundWindow();
            if (fg)
            {
                return MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
            }
            POINT cursorPos{};
            GetCursorPos(&cursorPos);
            return MonitorFromPoint(cursorPos, MONITOR_DEFAULTTONEAREST);
        }
    }

    void HideOffMonitorWindows()
    {
        std::lock_guard<std::mutex> lock(m_hiddenWindowsMutex);

        HMONITOR target = GetTargetMonitor();

        EnumWindowsContext ctx{ target, {} };
        EnumWindows(EnumWindowsForMonitorFilter, reinterpret_cast<LPARAM>(&ctx));

        for (HWND hwnd : ctx.windowsToHide)
        {
            if (SetWindowAltTabVisibility(hwnd, true))
            {
                m_hiddenWindows.push_back(hwnd);
            }
        }
    }

    void RestoreAllHiddenWindows()
    {
        std::lock_guard<std::mutex> lock(m_hiddenWindowsMutex);
        for (HWND hwnd : m_hiddenWindows)
        {
            if (IsWindow(hwnd))
            {
                SetWindowAltTabVisibility(hwnd, false);
            }
        }
        m_hiddenWindows.clear();
    }

    void OnAltTabActivated()
    {
        if (!m_settings.filterWindowsByMonitor)
        {
            return;
        }

        if (!m_hiddenWindows.empty())
        {
            return; // Already hiding windows from a previous Alt+Tab cycle not yet released
        }

        HideOffMonitorWindows();
    }

    void OnAltReleased()
    {
        RestoreAllHiddenWindows();
    }

    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
    {
        if (nCode == HC_ACTION && s_instance && s_instance->m_enabled)
        {
            auto* kbdHook = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);

            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)
            {
                if (kbdHook->vkCode == VK_TAB)
                {
                    // Tab pressed — check if Alt is also down
                    if (GetAsyncKeyState(VK_MENU) & 0x8000)
                    {
                        s_instance->OnAltTabActivated();
                    }
                }
            }
            else if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP)
            {
                if (kbdHook->vkCode == VK_MENU || kbdHook->vkCode == VK_LMENU || kbdHook->vkCode == VK_RMENU)
                {
                    s_instance->OnAltReleased();
                }
            }
        }

        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    void LoadSettings()
    {
        try
        {
            PowerToysSettings::PowerToyValues values =
                PowerToysSettings::PowerToyValues::load_from_settings_file(NonLocalizable::ModuleKey);
            ParseAndApplySettings(values);
        }
        catch (const std::exception&)
        {
            // Use defaults
        }
    }

    void ParseAndApplySettings(PowerToysSettings::PowerToyValues& values)
    {
        if (auto val = values.get_bool_value(SettingsKeys::FilterWindowsByMonitor))
        {
            m_settings.filterWindowsByMonitor = *val;
        }

        if (auto val = values.get_int_value(SettingsKeys::MonitorDetectionMode))
        {
            m_settings.monitorDetectionMode = *val;
        }

        if (auto val = values.get_bool_value(SettingsKeys::ShowWindowLabels))
        {
            m_settings.showWindowLabels = *val;
        }

        if (auto val = values.get_bool_value(SettingsKeys::ShowDesktopEntry))
        {
            m_settings.showDesktopEntry = *val;
        }

        if (m_enabled)
        {
            ApplyRegistrySettings(m_settings);
        }
    }

    std::wstring m_appName;
    bool m_enabled = false;
    HHOOK m_hook = nullptr;
    AltTabSwitcherSettings m_settings;
    std::vector<HWND> m_hiddenWindows;
    std::mutex m_hiddenWindowsMutex;

    static AltTabSwitcherModule* s_instance;
};

AltTabSwitcherModule* AltTabSwitcherModule::s_instance = nullptr;

BOOL APIENTRY DllMain(HMODULE /*hModule*/, DWORD ul_reason_for_call, LPVOID /*lpReserved*/)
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
