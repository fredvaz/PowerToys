// Copyright (c) Microsoft Corporation
// The Microsoft Corporation licenses this file to you under the MIT license.
// See the LICENSE file in the project root for more information.

using System.Text.Json;
using System.Text.Json.Serialization;

namespace Microsoft.PowerToys.Settings.UI.Library
{
    // Needs to be kept in sync with src\modules\alttabswitcher\AltTabSwitcherModuleInterface\Settings.h
    public class AltTabProperties
    {
        public const bool DefaultFilterWindowsByMonitor = false;
        public const int DefaultMonitorDetectionMode = 0; // 0 = foreground window monitor, 1 = cursor position
        public const bool DefaultShowWindowLabels = true;
        public const bool DefaultShowDesktopEntry = true;
        public const bool DefaultUseCustomSwitcher = true; // custom Win32 overlay on by default

        public AltTabProperties()
        {
            FilterWindowsByMonitor = new BoolProperty(DefaultFilterWindowsByMonitor);
            MonitorDetectionMode = new IntProperty(DefaultMonitorDetectionMode);
            ShowWindowLabels = new BoolProperty(DefaultShowWindowLabels);
            ShowDesktopEntry = new BoolProperty(DefaultShowDesktopEntry);
            UseCustomSwitcher = new BoolProperty(DefaultUseCustomSwitcher);
        }

        [JsonPropertyName("filter-windows-by-monitor")]
        public BoolProperty FilterWindowsByMonitor { get; set; }

        [JsonPropertyName("monitor-detection-mode")]
        public IntProperty MonitorDetectionMode { get; set; }

        [JsonPropertyName("show-window-labels")]
        public BoolProperty ShowWindowLabels { get; set; }

        [JsonPropertyName("show-desktop-entry")]
        public BoolProperty ShowDesktopEntry { get; set; }

        [JsonPropertyName("use-custom-switcher")]
        public BoolProperty UseCustomSwitcher { get; set; }

        public string ToJsonString()
        {
            return JsonSerializer.Serialize(this);
        }
    }
}
