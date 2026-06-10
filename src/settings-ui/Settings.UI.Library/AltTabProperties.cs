// Copyright (c) Microsoft Corporation
// The Microsoft Corporation licenses this file to you under the MIT license.
// See the LICENSE file in the project root for more information.

using System.Text.Json;
using System.Text.Json.Serialization;

namespace Microsoft.PowerToys.Settings.UI.Library
{
    // Needs to be kept in sync with src\modules\alttabswitcher\AltTabSwitcherModuleInterface\dllmain.cpp
    public class AltTabProperties
    {
        public const bool DefaultFilterWindowsByMonitor = false;
        public const int DefaultMonitorDetectionMode = 0; // 0 = foreground window monitor, 1 = cursor position
        public const bool DefaultShowWindowLabels = true;
        public const bool DefaultShowDesktopEntry = true;

        // Default activation shortcut: Alt + Tab (win, ctrl, alt, shift, code=VK_TAB 0x09).
        [JsonIgnore]
        public HotkeySettings DefaultActivationShortcut => new HotkeySettings(false, false, true, false, 0x09);

        public AltTabProperties()
        {
            FilterWindowsByMonitor = new BoolProperty(DefaultFilterWindowsByMonitor);
            MonitorDetectionMode = new IntProperty(DefaultMonitorDetectionMode);
            ShowWindowLabels = new BoolProperty(DefaultShowWindowLabels);
            ShowDesktopEntry = new BoolProperty(DefaultShowDesktopEntry);
            ActivationShortcut = DefaultActivationShortcut;
        }

        [JsonPropertyName("filter-windows-by-monitor")]
        public BoolProperty FilterWindowsByMonitor { get; set; }

        [JsonPropertyName("monitor-detection-mode")]
        public IntProperty MonitorDetectionMode { get; set; }

        [JsonPropertyName("show-window-labels")]
        public BoolProperty ShowWindowLabels { get; set; }

        [JsonPropertyName("show-desktop-entry")]
        public BoolProperty ShowDesktopEntry { get; set; }

        [JsonPropertyName("activation-shortcut")]
        public HotkeySettings ActivationShortcut { get; set; }

        public string ToJsonString()
        {
            return JsonSerializer.Serialize(this);
        }
    }
}
