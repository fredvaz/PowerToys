// Copyright (c) Microsoft Corporation
// The Microsoft Corporation licenses this file to you under the MIT license.
// See the LICENSE file in the project root for more information.

using System;
using System.Runtime.CompilerServices;
using System.Text.Json;
using Microsoft.PowerToys.Settings.UI.Helpers;
using Microsoft.PowerToys.Settings.UI.Library;
using Microsoft.PowerToys.Settings.UI.Library.Interfaces;
using Microsoft.PowerToys.Settings.UI.SerializationContext;

namespace Microsoft.PowerToys.Settings.UI.ViewModels
{
    public partial class AltTabViewModel : PageViewModelBase
    {
        protected override string ModuleName => AltTabSettings.ModuleName;

        private SettingsUtils SettingsUtils { get; set; }

        private GeneralSettings GeneralSettingsConfig { get; set; }

        private AltTabSettings Settings { get; set; }

        private Func<string, int> SendConfigMSG { get; }

        public AltTabViewModel(SettingsUtils settingsUtils, ISettingsRepository<GeneralSettings> settingsRepository, ISettingsRepository<AltTabSettings> moduleSettingsRepository, Func<string, int> ipcMSGCallBackFunc)
        {
            ArgumentNullException.ThrowIfNull(settingsUtils);
            SettingsUtils = settingsUtils;

            ArgumentNullException.ThrowIfNull(settingsRepository);
            GeneralSettingsConfig = settingsRepository.SettingsConfig;

            InitializeEnabledValue();

            ArgumentNullException.ThrowIfNull(moduleSettingsRepository);
            Settings = moduleSettingsRepository.SettingsConfig;

            _filterWindowsByMonitor = Settings.Properties.FilterWindowsByMonitor.Value;
            _monitorDetectionMode = Settings.Properties.MonitorDetectionMode.Value;
            _showWindowLabels = Settings.Properties.ShowWindowLabels.Value;
            _showDesktopEntry = Settings.Properties.ShowDesktopEntry.Value;
            _useCustomSwitcher = Settings.Properties.UseCustomSwitcher.Value;

            SendConfigMSG = ipcMSGCallBackFunc;
        }

        private void InitializeEnabledValue()
        {
            _enabledStateIsGPOConfigured = false;
            _isEnabled = GeneralSettingsConfig.Enabled.AltTabSwitcher;
        }

        public bool IsEnabled
        {
            get => _isEnabled;
            set
            {
                if (_enabledStateIsGPOConfigured)
                {
                    return;
                }

                if (value != _isEnabled)
                {
                    _isEnabled = value;
                    GeneralSettingsConfig.Enabled.AltTabSwitcher = value;
                    OutGoingGeneralSettings snd = new OutGoingGeneralSettings(GeneralSettingsConfig);
                    SendConfigMSG(snd.ToString());
                    OnPropertyChanged(nameof(IsEnabled));
                }
            }
        }

        public bool IsEnabledGpoConfigured
        {
            get => _enabledStateIsGPOConfigured;
        }

        public bool FilterWindowsByMonitor
        {
            get => _filterWindowsByMonitor;
            set
            {
                if (value != _filterWindowsByMonitor)
                {
                    _filterWindowsByMonitor = value;
                    Settings.Properties.FilterWindowsByMonitor.Value = value;
                    NotifyPropertyChanged();
                }
            }
        }

        public int MonitorDetectionMode
        {
            get => _monitorDetectionMode;
            set
            {
                if (value != _monitorDetectionMode)
                {
                    _monitorDetectionMode = value;
                    Settings.Properties.MonitorDetectionMode.Value = value;
                    NotifyPropertyChanged();
                }
            }
        }

        public bool ShowWindowLabels
        {
            get => _showWindowLabels;
            set
            {
                if (value != _showWindowLabels)
                {
                    _showWindowLabels = value;
                    Settings.Properties.ShowWindowLabels.Value = value;
                    NotifyPropertyChanged();
                }
            }
        }

        public bool ShowDesktopEntry
        {
            get => _showDesktopEntry;
            set
            {
                if (value != _showDesktopEntry)
                {
                    _showDesktopEntry = value;
                    Settings.Properties.ShowDesktopEntry.Value = value;
                    NotifyPropertyChanged();
                }
            }
        }

        public bool UseCustomSwitcher
        {
            get => _useCustomSwitcher;
            set
            {
                if (value != _useCustomSwitcher)
                {
                    _useCustomSwitcher = value;
                    Settings.Properties.UseCustomSwitcher.Value = value;
                    NotifyPropertyChanged();
                }
            }
        }

        public void NotifyPropertyChanged([CallerMemberName] string propertyName = null)
        {
            OnPropertyChanged(propertyName);
            SettingsUtils.SaveSettings(Settings.ToJsonString(), AltTabSettings.ModuleName);
            SendConfigMSG(
                string.Format(
                    System.Globalization.CultureInfo.InvariantCulture,
                    "{{ \"powertoys\": {{ \"{0}\": {1} }} }}",
                    AltTabSettings.ModuleName,
                    JsonSerializer.Serialize(Settings, SourceGenerationContextContext.Default.AltTabSettings)));
        }

        public void RefreshEnabledState()
        {
            InitializeEnabledValue();
            OnPropertyChanged(nameof(IsEnabled));
        }

        private bool _enabledStateIsGPOConfigured;
        private bool _isEnabled;
        private bool _filterWindowsByMonitor;
        private int _monitorDetectionMode;
        private bool _showWindowLabels;
        private bool _showDesktopEntry;
        private bool _useCustomSwitcher;
    }
}
