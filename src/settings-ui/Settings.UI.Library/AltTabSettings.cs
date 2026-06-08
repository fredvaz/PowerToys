// Copyright (c) Microsoft Corporation
// The Microsoft Corporation licenses this file to you under the MIT license.
// See the LICENSE file in the project root for more information.

using System.Text.Json.Serialization;
using ManagedCommon;
using Microsoft.PowerToys.Settings.UI.Library.Interfaces;

namespace Microsoft.PowerToys.Settings.UI.Library
{
    public class AltTabSettings : BasePTModuleSettings, ISettingsConfig
    {
        public const string ModuleName = "AltTabSwitcher";
        public const string ModuleVersion = "0.0.1";

        public AltTabSettings()
        {
            Name = ModuleName;
            Version = ModuleVersion;
            Properties = new AltTabProperties();
        }

        [JsonPropertyName("properties")]
        public AltTabProperties Properties { get; set; }

        public string GetModuleName()
        {
            return Name;
        }

        public ModuleType GetModuleType() => ModuleType.AltTabSwitcher;

        public bool UpgradeSettingsConfiguration()
        {
            return false;
        }
    }
}
