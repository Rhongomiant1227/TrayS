[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$failures = New-Object 'System.Collections.Generic.List[string]'

function Assert-Condition([bool]$condition, [string]$message) {
    if (-not $condition) {
        [void]$failures.Add($message)
    }
}

foreach ($project in @('OpenHardwareMonitorApi/OpenHardwareMonitorApi.vcxproj', 'TrayS/TrayS.vcxproj')) {
    $path = Join-Path $repoRoot $project
    try {
        [xml](Get-Content -LiteralPath $path -Raw) | Out-Null
    } catch {
        [void]$failures.Add("Invalid MSBuild XML: $project")
    }
}

# Source files contain Chinese UI text. Do not let MSVC infer the decoding from
# the machine's active code page, and keep the C++ headers in the same UTF-8
# encoding so builds behave consistently across locales.
$strictUtf8 = New-Object System.Text.UTF8Encoding($false, $true)
foreach ($project in @('OpenHardwareMonitorApi/OpenHardwareMonitorApi.vcxproj', 'TrayS/TrayS.vcxproj')) {
    $projectPath = Join-Path $repoRoot $project
    try {
        [xml]$projectXml = Get-Content -LiteralPath $projectPath -Raw
        $compileGroups = @($projectXml.Project.ItemDefinitionGroup)
        Assert-Condition ($compileGroups.Count -eq 2) "Expected only Debug/Release x64 configurations in $project"
        Assert-Condition ($projectXml.OuterXml -notmatch '\|Win32|\|x86') "Unsupported 32-bit build configuration remains in $project"
        foreach ($group in $compileGroups) {
            Assert-Condition ($group.ClCompile.AdditionalOptions -match '(?i)(^|\s)/utf-8(?:\s|$)') "MSVC UTF-8 source mode is missing in $project"
            if ($project -eq 'TrayS/TrayS.vcxproj') {
                Assert-Condition ($group.Link.AdditionalDependencies -match '(?i)(^|;)comctl32\.lib(;|$)') "Common controls library is missing in $project $($group.Condition)"
            }
        }

        $projectDirectory = Split-Path -Parent $projectPath
        foreach ($itemGroup in $projectXml.Project.ItemGroup) {
            foreach ($source in @($itemGroup.ClCompile) + @($itemGroup.ClInclude)) {
                if (-not $source.Include -or [IO.Path]::GetExtension($source.Include) -notin @('.cpp', '.h')) {
                    continue
                }
                $sourcePath = Join-Path $projectDirectory $source.Include
                if (-not (Test-Path -LiteralPath $sourcePath -PathType Leaf)) {
                    continue
                }
                try {
                    $sourceText = $strictUtf8.GetString([IO.File]::ReadAllBytes($sourcePath))
                    Assert-Condition (-not $sourceText.Contains([char]0xFFFD)) "Replacement character found in source: $sourcePath"
                } catch [System.Text.DecoderFallbackException] {
                    [void]$failures.Add("C++ source is not valid UTF-8: $sourcePath")
                }
            }
        }
    } catch {
        [void]$failures.Add("Unable to validate source encoding settings: $project")
    }
}

$resourceBytes = [IO.File]::ReadAllBytes((Join-Path $repoRoot 'TrayS/TrayS.rc'))
Assert-Condition ($resourceBytes.Length -ge 2 -and $resourceBytes[0] -eq 0xff -and $resourceBytes[1] -eq 0xfe) 'TrayS.rc must remain UTF-16LE so localized resource text is decoded consistently'

$ohmaProject = [xml](Get-Content -LiteralPath (Join-Path $repoRoot 'OpenHardwareMonitorApi/OpenHardwareMonitorApi.vcxproj') -Raw)
$targetFramework = $ohmaProject.Project.PropertyGroup | Where-Object { $_.Label -eq 'Globals' } | Select-Object -ExpandProperty TargetFrameworkVersion
Assert-Condition ($targetFramework -eq 'v4.7.2') 'TargetFrameworkVersion must be v4.7.2'

$solutionText = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS.sln') -Raw
Assert-Condition ($solutionText -notmatch '\|ARM(?:64)?\s*=') 'Unsupported ARM/ARM64 solution configuration found'
Assert-Condition ($solutionText -notmatch 'Any CPU') 'Unsupported Any CPU solution configuration found'
Assert-Condition ($solutionText -notmatch '\|(?:x86|Win32)') 'Unsupported 32-bit solution configuration found'
Assert-Condition ($solutionText -match 'ProjectSection\(ProjectDependencies\)') 'TrayS project dependency is missing'

$lhmRoot = Join-Path $repoRoot 'OpenHardwareMonitorApi/ThirdParty/LibreHardwareMonitor-0.9.6'
$assemblyPath = Join-Path $lhmRoot 'x64/LibreHardwareMonitorLib.dll'
Assert-Condition (Test-Path -LiteralPath $assemblyPath) 'x64 LibreHardwareMonitorLib.dll 0.9.6 is missing'
foreach ($architecture in @(
    [pscustomobject]@{ Name = 'x64'; Machine = 0x8664 }
)) {
    $architecturePath = Join-Path $lhmRoot (Join-Path $architecture.Name 'LibreHardwareMonitorLib.dll')
    Assert-Condition (Test-Path -LiteralPath $architecturePath) "$($architecture.Name) LibreHardwareMonitorLib.dll is missing"
    if (Test-Path -LiteralPath $architecturePath) {
        $architectureBytes = [IO.File]::ReadAllBytes($architecturePath)
        $architecturePeOffset = [BitConverter]::ToInt32($architectureBytes, 0x3c)
        $architectureMachine = [BitConverter]::ToUInt16($architectureBytes, $architecturePeOffset + 4)
        Assert-Condition ($architectureMachine -eq $architecture.Machine) ("Unexpected {0} LHM PE machine: 0x{1:x4}" -f $architecture.Name, $architectureMachine)
        $architectureVersion = [Diagnostics.FileVersionInfo]::GetVersionInfo($architecturePath).FileVersion
        Assert-Condition ($architectureVersion -eq '0.9.6.0') "$($architecture.Name) LibreHardwareMonitorLib is not version 0.9.6: $architectureVersion"
    }
}
if (Test-Path -LiteralPath $assemblyPath) {
    $version = [Diagnostics.FileVersionInfo]::GetVersionInfo($assemblyPath).FileVersion
    Assert-Condition ($version -eq '0.9.6.0') "LibreHardwareMonitorLib must be version 0.9.6: $version"
    $bytes = [IO.File]::ReadAllBytes($assemblyPath)
    $peOffset = [BitConverter]::ToInt32($bytes, 0x3c)
    $machine = [BitConverter]::ToUInt16($bytes, $peOffset + 4)
    Assert-Condition ($machine -eq 0x8664) ('Unexpected x64 LHM PE machine: 0x{0:x4}' -f $machine)

    $assembly = [Reflection.Assembly]::LoadFrom($assemblyPath)
    $required = @{
        'LibreHardwareMonitor.Hardware.Computer' = @('Hardware', 'IsCpuEnabled', 'IsGpuEnabled', 'IsStorageEnabled', 'IsMotherboardEnabled', 'Open', 'Close', 'Accept')
        'LibreHardwareMonitor.Hardware.IComputer' = @('Hardware', 'IsCpuEnabled', 'IsGpuEnabled', 'IsStorageEnabled', 'IsMotherboardEnabled')
        'LibreHardwareMonitor.Hardware.IHardware' = @('HardwareType', 'Sensors', 'SubHardware', 'Name', 'Update')
        'LibreHardwareMonitor.Hardware.ISensor' = @('Value', 'Name', 'SensorType')
        'LibreHardwareMonitor.PawnIo.PawnIo' = @('IsInstalled', 'Version')
    }
    foreach ($typeName in $required.Keys) {
        $type = $assembly.GetType($typeName, $false)
        Assert-Condition ($null -ne $type) "Missing type: $typeName"
        if ($null -ne $type) {
            $memberNames = @($type.GetMembers([Reflection.BindingFlags]'Public,Instance,Static') | ForEach-Object Name)
            foreach ($member in $required[$typeName]) {
                Assert-Condition ($memberNames -contains $member) "Missing member: $typeName.$member"
            }
        }
    }
    $hardwareType = $assembly.GetType('LibreHardwareMonitor.Hardware.HardwareType', $false)
    Assert-Condition ($null -ne $hardwareType -and [Enum]::GetNames($hardwareType) -contains 'GpuIntel') 'LibreHardwareMonitorLib has no Intel GPU type'
}

$hidSharpPath = Join-Path $lhmRoot 'HidSharp.dll'
Assert-Condition (Test-Path -LiteralPath $hidSharpPath) 'HidSharp.dll is missing (required by LibreHardwareMonitorLib 0.9.6)'
if (Test-Path -LiteralPath $hidSharpPath) {
    $hidVersion = [Diagnostics.FileVersionInfo]::GetVersionInfo($hidSharpPath).FileVersion
    Assert-Condition ([version]$hidVersion -ge [version]'2.6.4.0') "HidSharp is too old: $hidVersion"
    $hidBytes = [IO.File]::ReadAllBytes($hidSharpPath)
    $hidPeOffset = [BitConverter]::ToInt32($hidBytes, 0x3c)
    $hidMachine = [BitConverter]::ToUInt16($hidBytes, $hidPeOffset + 4)
    Assert-Condition ($hidMachine -eq 0x014c) ('Unexpected HidSharp PE machine: 0x{0:x4}' -f $hidMachine)
}

$apiHeader = Get-Content -LiteralPath (Join-Path $repoRoot 'OpenHardwareMonitorApi/OpenHardwareMonitorApi.h') -Raw
$monitorImplementation = Get-Content -LiteralPath (Join-Path $repoRoot 'OpenHardwareMonitorApi/OpenHardwareMonitorImp.cpp') -Raw
$visitorSource = Get-Content -LiteralPath (Join-Path $repoRoot 'OpenHardwareMonitorApi/UpdateVisitor.cpp') -Raw
$trayHeader = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS/TrayS.h') -Raw
$traySource = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS/TrayS.cpp') -Raw -Encoding UTF8
$updateHeaderPath = Join-Path $repoRoot 'TrayS/Update.h'
$updateSourcePath = Join-Path $repoRoot 'TrayS/Update.cpp'
$updateHeader = if (Test-Path -LiteralPath $updateHeaderPath) { Get-Content -LiteralPath $updateHeaderPath -Raw } else { '' }
$updateSource = if (Test-Path -LiteralPath $updateSourcePath) { Get-Content -LiteralPath $updateSourcePath -Raw -Encoding UTF8 } else { '' }
$pawnIoSource = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS/PawnIoSetup.cpp') -Raw -Encoding UTF8
$pawnIoHeader = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS/PawnIoSetup.h') -Raw -Encoding UTF8
$resourceSource = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS/TrayS.rc') -Raw
$functionSource = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS/Function.cpp') -Raw
$trayProject = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS/TrayS.vcxproj') -Raw
$trayFilters = Get-Content -LiteralPath (Join-Path $repoRoot 'TrayS/TrayS.vcxproj.filters') -Raw
$portableBuildPath = Join-Path $repoRoot 'tools/build-portable-compat-exe.ps1'
$portableBuild = if (Test-Path -LiteralPath $portableBuildPath) { Get-Content -LiteralPath $portableBuildPath -Raw } else { '' }
$portablePackagePath = Join-Path $repoRoot 'tools/package-portable-release.ps1'
$portablePackage = if (Test-Path -LiteralPath $portablePackagePath) { Get-Content -LiteralPath $portablePackagePath -Raw } else { '' }
$readmePath = Join-Path $repoRoot 'README.md'
$readmeSource = if (Test-Path -LiteralPath $readmePath) { Get-Content -LiteralPath $readmePath -Raw } else { '' }
Assert-Condition ($apiHeader -match '\*fCpu\s*=\s*-1\.0f') 'GetTemperature does not initialize CPU output'
Assert-Condition ($apiHeader -match 'cpu\s*=\s*m_pMonitor->CpuTemperature\(\)') 'C ABI does not use the selected CPU/package temperature'
Assert-Condition ($apiHeader -match 'static_cast<size_t>\(iHDD\)\s*<\s*temperatures\.size\(\)') 'HDD index is not bounds checked'
Assert-Condition ($apiHeader -match 'try\s*\{[\s\S]*m_pMonitor->GetHardwareInfo\(\)') 'GetTemperature does not contain the managed update boundary'
Assert-Condition ($apiHeader -match 'catch\s*\(\.\.\.\)') 'GetTemperature does not contain a C ABI catch-all'
Assert-Condition ($monitorImplementation -match 'static bool TryGetLoadValue') 'Load sensor values are not validated independently'
Assert-Condition ($monitorImplementation -match 'case HardwareType::GpuIntel:' -and $monitorImplementation -match 'return m_gpu_intel_temperature;' -and $monitorImplementation -match 'return m_gpu_intel_usage;') 'Intel GPU sensor fallback is missing'
Assert-Condition ($monitorImplementation -match 'value < 0\.0f \|\| value > 100\.0f') 'Load sensor range is not limited to 0..100'
Assert-Condition ($monitorImplementation -match 'std::isfinite\(sum\).*std::isfinite\(average\)' -or $monitorImplementation -match 'std::isfinite\(preferredTemperature\)') 'Temperature aggregation is not checked for finite output'
Assert-Condition ($monitorImplementation -match 'catch \(System::Exception\^ e\)') 'Individual managed hardware nodes are not exception-isolated'
Assert-Condition ($visitorSource -match 'auto subHardwareList = hardware->SubHardware') 'SubHardware is not captured within a protected boundary'
Assert-Condition ($visitorSource -match 'subHardware->Accept\(this\)') 'SubHardware visitor traversal is missing'
Assert-Condition ($visitorSource -match 'computer->Traverse\(this\)') 'Computer traversal is missing'
Assert-Condition ($traySource -match 'static void ClosePDH') 'PDH cleanup helper is missing'
Assert-Condition ($traySource -match 'SelectObject\(g_argbTextSurface.maskDC, g_argbTextSurface.maskOldBitmap\)') 'ARGB text bitmap is not deselected before cleanup'
Assert-Condition ($traySource -match 'Thermal Zone Information\(\*\).*High Precision Temperature') 'ACPI high-precision thermal-zone query is missing'
Assert-Condition ($traySource -match 'static BOOL EnsureThermalQueryUnlocked') 'ACPI thermal query initialization helper is missing'
Assert-Condition ($traySource -match 'static void CloseThermalQueryUnlocked') 'ACPI thermal query cleanup helper is missing'
Assert-Condition ($traySource -match 'static int GetAcpiCpuTemperature') 'ACPI CPU temperature reader is missing'
Assert-Condition ($traySource -match 'thermalProbeAttempted') 'ACPI unsupported-state probe cache is missing'
Assert-Condition ($traySource -match 'HasAcpiTemperaturePath') 'ACPI availability is not read through a lock-protected helper'
Assert-Condition ($traySource -match 'offset \+ 1\s*<\s*pathChars') 'ACPI wildcard path walk is not bounded'
Assert-Condition ($traySource -match 'GetAcpiCpuTemperature\(\)') 'GetCpuTemp is missing its ACPI fallback'
Assert-Condition ($traySource -match 'allowAcpiFallback\s*\?\s*GetAcpiCpuTemperature\(\)\s*:\s*0') 'CPU sensor broker cannot disable the ACPI fallback'
Assert-Condition ($traySource -match 'GetCpuTemp\(1, NULL, NULL, FALSE\)') 'CPU sensor broker still publishes ACPI fallback values'
Assert-Condition ($traySource -match 'g_cpuSensorBrokerTaskInstalled' -and $traySource -match 'if \(g_cpuSensorBrokerTaskInstalled\)\s*return 0') 'Tray UI can fall back to ACPI while the broker task is installed'
Assert-Condition ($traySource -match 'IsCpuSensorBrokerSampleUsable\(brokerTemperature, brokerError\)' -and $traySource -match 'lastError == ERROR_SUCCESS') 'Tray UI accepts stale broker fallback values with provider errors'
Assert-Condition ($traySource -match 'sampledCpuTemperature\s*=\s*static_cast<DWORD>\(GetCpuTemp\(1,') 'Monitoring loop does not sample CPU temperature without LHM'
Assert-Condition ($traySource -match 'bRing0\s*') 'Managed temperature availability flag is missing'
Assert-Condition ($traySource -match 'IsPawnIoDeviceAvailable') 'PawnIO availability probe is missing'
Assert-Condition ($traySource -match 'CreateFileW\(L"[^\r\n]*PawnIO",\s*FILE_READ_DATA\s*\|\s*FILE_WRITE_DATA') 'PawnIO probe must match the data-access rights requested by LHM'
Assert-Condition ($traySource -match 'bLhmDisabled\s*=\s*!IsPawnIoDeviceAvailable') 'LHM is not gated on an already-accessible PawnIO device'
Assert-Condition ($traySource -match 'g_pawnIoProbeError == ERROR_ACCESS_DENIED' -and $traySource -match 'UpdateCpuTemperatureStatus') 'CPU temperature permission failures have no settings status'
Assert-Condition ($traySource -match 'TryAutoLaunchCpuSensorBrokerSetup\(hMain\)' -and $traySource -match 'TryAutoLaunchCpuSensorBrokerSetup\(hDlg\)') 'CPU sensor authorization is not requested automatically at startup and when monitoring is enabled'
Assert-Condition ($traySource -match 'AutoAuthorizationPromptAttempted' -and $traySource -match 'MarkCpuSensorBrokerAutoPromptAttempted') 'One-time CPU sensor authorization prompt state is not persisted'
Assert-Condition ($traySource -match 'static void PublishTemperatureSample' -and $traySource -match 'PublishTemperatureSample\(sampledCpuTemperature, sampledSecondaryTemperature') 'Temperature readings are not published after sampling completes'
Assert-Condition ($traySource -notmatch 'TrayData->iTemperature1\s*=\s*0;\s*TrayData->iTemperature2\s*=\s*0;\s*TrayData->iHddTemperature\s*=\s*0;') 'Temperature fields are cleared before sensor sampling and can flash unavailable markers'
Assert-Condition ($resourceSource -match 'IDC_LABEL_CPU_TEMPERATURE_STATUS' -and $resourceSource -match 'IDC_BUTTON_CPU_TEMPERATURE_HELP' -and $resourceSource -match 'IDC_BUTTON_CPU_TEMPERATURE_ENABLE') 'CPU temperature settings status/setup/help controls are missing'
Assert-Condition ($traySource -match 'LaunchCpuSensorBrokerSetup' -and $traySource -match 'lpVerb = L"runas"') 'CPU sensor setup does not request an explicit one-time authorization'
Assert-Condition ($traySource -match 'if \(g_cpuSensorBrokerSetupInProgress\)\s*return TRUE' -and $traySource -match 'g_cpuSensorBrokerSetupProcess = execute\.hProcess') 'CPU sensor setup can issue duplicate UAC prompts while the first setup is running'
Assert-Condition ($traySource -match 'RunCpuSensorBrokerMode' -and $traySource -match 'if \(!IsProcessElevated\(\)\)') 'CPU sensor broker can run without an elevated token'
Assert-Condition ($traySource -match 'TrayS-CpuSensor' -and $traySource -match 'ProgramW6432') 'CPU sensor broker is not installed under Program Files'
Assert-Condition ($traySource -match 'HasCpuTemperatureDisplayRow\(hasAcpiTemperaturePath,[\s\S]*hasCpuSensorBrokerTask\)') 'Installed CPU sensor broker does not enable the CPU temperature display row'
Assert-Condition ($traySource -match '/SC ONLOGON' -and $traySource -match '/RL HIGHEST' -and $traySource -match '/IT') 'CPU sensor broker logon task is not configured for the current interactive user'
Assert-Condition ($traySource -match 'TASK_DONT_ADD_PRINCIPAL_ACE' -and $traySource -match 'SetSecurityDescriptor') 'CPU sensor task permissions are not restricted after registration'
Assert-Condition ($traySource -match 'SetProtectedCpuSensorPathSecurity' -and $traySource -match 'O:BAD:P') 'CPU sensor binaries are not protected from user modification'
Assert-Condition ($traySource -match 'g_runningCpuSensorBroker' -and $traySource -match 'CreateFileMappingW\(INVALID_HANDLE_VALUE') 'CPU sensor broker does not publish readings through its per-user mapping'
Assert-Condition ($traySource -match 'ReadCpuSensorStateAcquire' -and $traySource -match 'FILE_MAP_READ') 'CPU sensor broker mapping is not consumed through a read-only, non-writing load path'
Assert-Condition ($traySource -match 'DisallowStartIfOnBatteries' -and $traySource -match 'StopIfGoingOnBatteries' -and $traySource -match 'BatteryPolicyRepairPromptAttempted') 'CPU sensor broker task battery policy is not repaired with a one-time migration prompt'
Assert-Condition ($traySource -match 'StartCpuSensorBrokerTaskIfInstalled' -and $traySource -match '/Run /TN') 'An installed CPU sensor broker task is not restarted when its logon trigger was missed'
Assert-Condition ($traySource -match 'L"--%s"' -and $traySource -match 'lstrcpyW\(sz, L"--"\)') 'Unavailable CPU temperature is displayed as a numeric zero'
Assert-Condition ($monitorImplementation -match 'computer->IsCpuEnabled\s*=\s*true[\s\S]*computer->Open\(\)') 'LHM CPU hardware group is not enabled before Computer::Open'
Assert-Condition ($monitorImplementation -match 'Core \(Tctl/Tdie\)' -and $monitorImplementation -match 'Core \(Tdie\)') 'AMD package temperature sensor preference is missing'
Assert-Condition ($traySource -match 'InitializeSupportedWindowsVersion') 'Windows 10+ startup gate is missing'
Assert-Condition ($traySource -match 'dwMajorVersion\s*>=\s*10') 'Windows 10+ version comparison is missing'
Assert-Condition ($traySource -match 'FindDescendantByClass') 'Shell descendant window discovery helper is missing'
Assert-Condition ($traySource -match 'EnumChildWindows\(root') 'Shell discovery does not enumerate descendant windows'
Assert-Condition ($traySource -match 'BOOL GetShellAllWnd\(BOOL waitForShell = TRUE\)[\s\S]*if \(!IsWindow\(discoveredTray\)\)\s*return FALSE') 'Shell rediscovery cannot fail fast while Explorer is rebuilding'
Assert-Condition ($traySource -match 'static BOOL RefreshMonitorLayout\(BOOL rediscoverShell, UINT dpi\)[\s\S]*SetWH\(\)[\s\S]*AdjustWindowPos\(\)') 'Monitor layout changes do not recalculate and reapply the overlay position'
Assert-Condition ($traySource -match 'case WM_DISPLAYCHANGE:[\s\S]*RefreshMonitorLayout\(TRUE, 0\)') 'Display topology changes do not rediscover shell windows and restore the monitor overlay'
Assert-Condition ($traySource -match 'case WM_DISPLAYCHANGE:[\s\S]*case WM_DEVICECHANGE:[\s\S]*RefreshMonitorLayout\(TRUE, 0\)') 'Display device notifications do not use the monitor layout recovery path'
Assert-Condition ($traySource -match 'case WM_DPICHANGED:[\s\S]*RefreshMonitorLayout\(FALSE, dpi\)[\s\S]*return TRUE' -and $traySource -notmatch 'case WM_DPICHANGED:[\s\S]*DestroyWindow\(hTaskBar\)[\s\S]*Sleep\(1000\)') 'DPI changes destroy or block the monitor overlay instead of refreshing it in place'
Assert-Condition ($traySource -match 'static BOOL ShouldHideMonitorForFullscreen\(\)[\s\S]*return !TraySave\.bMonitorTopmost\s*&&\s*\(bFullScreen \|\| g_borderlessFullscreenWindow \|\| FindBorderlessFullscreenWindow\(\)\)') 'Fullscreen overlay visibility does not respect the explicit topmost preference'
Assert-Condition ($traySource -match 'static BOOL IsWin11ArgbTaskBar\(\)[\s\S]*return hWin11UI != NULL && !TraySave\.bMonitorFloat;') 'Win11 ARGB rendering is incorrectly coupled to fullscreen visibility'
Assert-Condition ($traySource -match 'GdiFlush\(\)[\s\S]*UpdateLayeredWindow') 'ARGB DIB writes are submitted without flushing pending GDI operations'
Assert-Condition ($traySource -match 'WM_APP_TRAYS_MONITOR_REFRESH[\s\S]*IsWindowVisible\(hTaskBar\)') 'Hidden monitor windows still receive background repaint requests'
Assert-Condition ($traySource -match 'static BOOL ShouldEmbedMonitorInLegacyTaskbar\(\)[\s\S]*!TraySave\.bMonitorFloat && !TraySave\.bMonitorTopmost[\s\S]*!bFullScreen && !g_borderlessFullscreenWindow' -and $traySource -match 'embedInLegacyTaskbar = ShouldEmbedMonitorInLegacyTaskbar\(\)') 'Topmost/fullscreen state does not detach the monitor from the legacy taskbar'
Assert-Condition ($traySource -match 'static HWND FindBorderlessFullscreenWindow\(\)[\s\S]*GetMonitorOverlayDisplay\(\)[\s\S]*GetForegroundWindow\(\)[\s\S]*GetMonitorInfoW\(overlayDisplay[\s\S]*GetWindowRect\(candidate[\s\S]*IsWindowRectCoveringMonitor\(bounds, monitorInfo\.rcMonitor\)') 'Borderless fullscreen is not detected from the monitor overlay display and app window bounds'
Assert-Condition ($traySource -match 'static BOOL IsWindowRectCoveringMonitor\(const RECT& windowRect, const RECT& monitorRect\)[\s\S]*monitorRect\.right[\s\S]*monitorRect\.bottom') 'Fullscreen window bounds are not compared against the full monitor rectangle'
$adjustWindowPosBody = [regex]::Match($traySource, '(?s)void AdjustWindowPos\(\).*?\n}\s*void GetTrafficStr').Value
Assert-Condition ($adjustWindowPosBody -match 'RefreshBorderlessFullscreenState\(\)[\s\S]*ShouldHideMonitorForFullscreen\(\)[\s\S]*ShowWindow\(hTaskBar, SW_HIDE\)[\s\S]*return;[\s\S]*if \(IsWindow\(hTaskBar\) == FALSE\)\s*OpenTaskBar\(\)') 'Fullscreen positioning can recreate or re-show the monitor overlay'
$appbarFullscreenBody = [regex]::Match($traySource, '(?s)case MSG_APPBAR_MSGID:.*?case WM_INITDIALOG:').Value
Assert-Condition ($appbarFullscreenBody -match 'ABN_FULLSCREENAPP[\s\S]*bFullScreen && !TraySave\.bMonitorTopmost[\s\S]*ShowWindow\(hTaskBar, SW_HIDE\)' -and $appbarFullscreenBody -match 'TraySave\.bMonitorTopmost[\s\S]*AdjustWindowPos\(\)') 'AppBar fullscreen handling does not preserve the explicit topmost preference'
$topmostHandler = [regex]::Match($traySource, '(?s)else if \(LOWORD\(wParam\) == IDC_CHECK_TOPMOST\).*?(?=else if|return FALSE;)').Value
Assert-Condition ($topmostHandler -match 'WriteReg\(\)[\s\S]*AdjustWindowPos\(\)') 'Changing the topmost preference does not apply immediately'
Assert-Condition ($traySource -notmatch 'else\s+if\s*\(bFullScreen\)\s*\r?\n\s*SetWindowPos\([^;]*SWP_SHOWWINDOW') 'A fullscreen positioning branch still forces the monitor overlay visible'
Assert-Condition ($resourceSource -match 'TrayS 1\.7') 'Maintained UI version label is missing'
Assert-Condition ($resourceSource -match 'FILEVERSION 1,7,14,0' -and $resourceSource -match 'PRODUCTVERSION 1,7,14,0') 'Resource version is not 1.7.14'
Assert-Condition ($traySource -match 'IsCpuSensorBrokerSampleUsable' -and $traySource -match 'lastError == ERROR_SUCCESS') 'Broker temperature acceptance does not require a successful sensor read'
Assert-Condition ($traySource -match 'GetCpuSensorBrokerStatusText' -and $traySource -match 'ERROR_FILE_NOT_FOUND') 'Broker status can misreport an old ACPI fallback as a hardware reading'
Assert-Condition ($traySource -match 'IsCpuSensorBrokerBinaryCurrent' -and $traySource -match 'GetFileVersionInfoW') 'An outdated protected CPU broker is not detected for repair'
Assert-Condition ($traySource -match 'stopping the existing broker before protected-file update' -and $traySource -match 'L"/End /TN "') 'Broker repair does not stop the old task before replacing its executable'
Assert-Condition ($resourceSource -match 'IDC_SYSLINK_COMPAT') 'Compatibility documentation link is missing'
Assert-Condition ($resourceSource -match 'Windows 10/11') 'Windows 10/11 UI support note is missing'
Assert-Condition ($resourceSource -notmatch '52[Pp]o[Jj]ie|52破解|Win8只能|Win7只能|Ver 1\.3\.9') 'Obsolete UI compatibility text remains'
Assert-Condition ($traySource -notmatch '52pojie|52PoJie|cgbsmy/TrayS') 'Obsolete project/forum links remain'
Assert-Condition ($traySource -notmatch '\bInitOpenLibSys\b|\bm_hOpenLibSys\b|\bRdmsr\b|\bReadPciConfigDwordEx\b') 'Legacy WinRing0 temperature path is still referenced by TrayS'
Assert-Condition ($trayHeader -match 'typedef void\*\s+NvPhysicalGpuHandle') 'NVAPI handles are not opaque pointer-sized values'
Assert-Condition ($traySource -match 'ADL_Adapter_NumberOfAdapters_Get' -and $traySource -match 'ADL_Adapter_Active_Get') 'AMD adapter enumeration/active filtering is missing'
Assert-Condition ($traySource -match 'for\s*\(int GpuIndex\s*=\s*0;\s*GpuIndex\s*<\s*NVAPI_MAX_PHYSICAL_GPUS') 'NVIDIA physical GPU enumeration is not bounded across all adapters'
foreach ($legacyPath in @('TrayS/OlsApiInit.h', 'TrayS/OlsApiInitDef.h', 'TrayS/OlsDef.h', 'TrayS/WinRing0x32.sys', 'TrayS/WinRing0x64.sys', 'TrayS/OpenHardwareMonitorApi.lib')) {
    Assert-Condition (-not (Test-Path -LiteralPath (Join-Path $repoRoot $legacyPath))) "Legacy driver artifact remains: $legacyPath"
}
Assert-Condition ($traySource -notmatch 'while\s*\(nleft\s*!=') 'Taskbar movement still uses a per-pixel loop'
Assert-Condition ($trayHeader -match 'NvPhysicalGpuHandle hPhysicalGpu\[NVAPI_MAX_PHYSICAL_GPUS\]') 'NVAPI physical GPU handle buffer is not sized for the API maximum'
Assert-Condition ($trayProject -match '<UACExecutionLevel>asInvoker</UACExecutionLevel>') 'Default UAC execution level is not asInvoker'
Assert-Condition (Test-Path -LiteralPath $portableBuildPath -PathType Leaf) 'Portable compatibility build script is missing'
Assert-Condition ($portableBuild -match 'llvm-mingw') 'Portable compatibility build does not use the repository toolchain'
Assert-Condition ($portableBuild -match "'x86_64-w64-windows-gnu'") 'Portable compatibility build target is not x64 MinGW'
Assert-Condition ($portableBuild -match "'-static'") 'Portable compatibility build does not statically link its C++ runtime'
Assert-Condition ($portableBuild -match 'TrayS-compat-win11-x64\.exe' -or $portableBuild -match 'TrayS-compat-win11-\{0\}\.exe') 'Portable compatibility output name is missing'
Assert-Condition ($portablePackage -match 'TrayS_1\.7\.14_compat_' -and $portablePackage -match 'FileMinorPart -ne 7' -and $portablePackage -match 'FileBuildPart -ne 14') 'Portable compatibility package version does not match the application version'
Assert-Condition ($functionSource -match 'LoadLibraryExW\(L"winhttp\.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32\)') 'WinHTTP is not loaded from System32'
Assert-Condition ($functionSource -match 'kPriceHttpTimeoutMs\s*=\s*5000' -and $functionSource -match 'winHttpSetTimeouts\(') 'WinHTTP timeout is not bounded to 5000 ms'
Assert-Condition ($functionSource -notmatch '(?m)^\s*(?!//).*\bLoadLibrary\s*\(') 'Function.cpp contains an unqualified LoadLibrary call'
Assert-Condition ($functionSource -match '#if defined\(TRAYS_ENABLE_LEGACY_SERVICE\)') 'Legacy service code is not compile-time gated'
Assert-Condition ($updateHeader -match 'TRAYS_VERSION_STRING L"1\.7\.14"') 'Updater version identity is missing'
Assert-Condition ($updateHeader -match 'TRAYS_VERSION_PATCH 14') 'Updater patch component does not match the application version'
Assert-Condition ($updateHeader -match 'TRAYS_UPDATE_API_PATH') 'Updater GitHub API path is missing'
Assert-Condition ($updateSource -match 'LoadLibraryExW\(L"winhttp\.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32\)') 'Updater WinHTTP is not loaded from System32'
Assert-Condition ($updateSource -match 'WINHTTP_FLAG_SECURE') 'Updater request is not HTTPS-only'
Assert-Condition ($updateSource -match 'TrayS_%s_%s\.zip') 'Updater does not require the versioned architecture-specific TrayS asset name'
Assert-Condition ($updateSource -match 'CreatePowerShellScriptPath\(tempPath, script, ARRAYSIZE\(script\)\)' -and $updateSource -match 'lstrcpyW\(extension, L"\.ps1"\)' -and $updateSource -match 'MoveFileW\(temporary, script\)') 'Updater helper must have a .ps1 extension before PowerShell -File starts it'
Assert-Condition ($updateSource -match 'HashFileSha256') 'Updater SHA-256 verification is missing'
Assert-Condition ($updateSource -match 'Get-FileHash') 'Updater applier does not re-check SHA-256'
Assert-Condition ($updateSource -match 'Expand-Archive') 'Updater extraction step is missing'
Assert-Condition ($updateSource -match '\.WaitForExit\(120000\)') 'Updater does not wait for the old process before replacing its executable'
$extractDirectoryIndex = $updateSource.IndexOf('New-Item -ItemType Directory -Path $extract', [StringComparison]::Ordinal)
$expandArchiveIndex = $updateSource.IndexOf('Expand-Archive -LiteralPath $zip', [StringComparison]::Ordinal)
Assert-Condition ($extractDirectoryIndex -ge 0 -and $expandArchiveIndex -gt $extractDirectoryIndex) 'Updater must create the extraction directory before expanding the package'
Assert-Condition ($updateSource -match '\$replacementAttempted=\$true; foreach \(\$name in \$payloadNames\)' -and $updateSource -match 'Copy-Item -LiteralPath \$backup -Destination \$installed -Force') 'Updater replacement does not stage and roll back the complete runtime payload'
Assert-Condition ($updateSource -match 'Installed update file failed verification' -and $updateSource -match 'rollback failed for') 'Updater does not verify every installed file and report rollback failures'
Assert-Condition ($updateSource -match 'TraySUpdateNative.*MessageBox' -and $updateSource -match '\$failureState' -and $updateSource -match 'rollback failed for') 'Updater failure path does not explain the recovery state to the user'
Assert-Condition ($updateSource -match 'GrantUpdateHelperReadAccess' -and $updateSource -match 'PROTECTED_DACL_SECURITY_INFORMATION') 'Elevated updater cannot safely read temporary files created by another user account'
Assert-Condition ($updateSource -notmatch 'TryRunTraySUpdateCommandLine|--trays-apply-update' -and $traySource -notmatch 'TryRunTraySUpdateCommandLine') 'Updater must not relaunch the executable that it is about to replace'
$updaterScriptBuilder = New-Object Text.StringBuilder
foreach ($scriptLiteral in [regex]::Matches($updateSource, '(?m)^\s*ps \+= L("(?:\\.|[^"\\])*");')) {
    [void]$updaterScriptBuilder.Append((ConvertFrom-Json -InputObject $scriptLiteral.Groups[1].Value))
}
$embeddedUpdaterScript = $updaterScriptBuilder.ToString()
$scriptTokens = $null
$scriptParseErrors = $null
[void][System.Management.Automation.Language.Parser]::ParseInput($embeddedUpdaterScript, [ref]$scriptTokens, [ref]$scriptParseErrors)
Assert-Condition ($embeddedUpdaterScript.Length -gt 0 -and $scriptParseErrors.Count -eq 0) 'Embedded PowerShell updater script has syntax errors'
Assert-Condition ($updateSource -match 'TRAYS_UPDATE_EVENT_READY') 'Updater ready event is missing'
Assert-Condition ($traySource -match 'StartTraySUpdateCheck\(hMain, FALSE\)') 'Manual update check button is not wired'
Assert-Condition ($traySource -match 'TRAYS_UPDATE_START_TIMER') 'Automatic update timer is not wired'
Assert-Condition ($resourceSource -match 'IDC_BUTTON_CHECK_UPDATE' -and $resourceSource -match 'IDC_CHECK_AUTO_UPDATE') 'Update settings controls are missing'
Assert-Condition ($trayProject -match '<ClCompile Include="Update\.cpp"' -and $trayProject -match '<ClInclude Include="Update\.h"') 'Updater files are not in the project'
Assert-Condition ($trayFilters -match 'Update\.cpp' -and $trayFilters -match 'Update\.h') 'Updater files are not in project filters'
Assert-Condition ($traySource -notmatch 'ShellExecuteW.*download|start.*https://') 'Updater must not launch a browser or external downloader'
Assert-Condition ($readmeSource -match 'cgbsmy/TrayS') 'README does not identify the upstream project'
Assert-Condition ($readmeSource -match 'TrayS_<版本>_<架构>\.zip') 'README does not document the named release package format'
Assert-Condition ($pawnIoSource -match '/namazso/PawnIO\.Setup/releases/download/2\.2\.0/PawnIO_setup\.exe' -and $pawnIoSource -match '1f519a22e47187f70a1379a48ca604981c4fcf694f4e65b734aaa74a9fba3032') 'PawnIO download does not pin the official version and digest'
Assert-Condition ($pawnIoSource -match 'WINHTTP_FLAG_SECURE' -and $pawnIoSource -match 'DISALLOW_HTTPS_TO_HTTP' -and $pawnIoSource -match 'status != 200') 'PawnIO download lacks HTTPS/redirect/HTTP status validation'
Assert-Condition ($pawnIoSource -match 'WinVerifyTrust' -and $pawnIoSource -match 'VerifyLockedInstaller\(source.value' -and $pawnIoSource -match 'VerifyLockedInstaller\(verified.value') 'PawnIO installer is not revalidated in its elevated protected staging path'
Assert-Condition ($pawnIoSource -match 'D:P\(A;OICI;FA;;;SY\)\(A;OICI;FA;;;BA\)' -and $pawnIoSource -match 'FILE_FLAG_OPEN_REPARSE_POINT' -and $pawnIoSource -match 'CREATE_NEW') 'PawnIO staging is not protected against user file substitution'
Assert-Condition ($pawnIoSource -match 'kDownloadDeadlineMs = 120000' -and $pawnIoSource -match 'kPawnIoInstallerBytes = 3410960') 'PawnIO download lacks time/size bounds'
Assert-Condition ($pawnIoHeader -match '#error TrayS 1\.7\.9 and later support x64 builds only') 'A 32-bit application build is not explicitly rejected'
Assert-Condition ($traySource -match 'PawnIo220InstallOffered' -and $traySource -match 'TryOfferPawnIoSetup' -and $traySource -match 'LaunchPawnIoSetup') 'Missing PawnIO has no one-time in-app installation offer'
Assert-Condition ($traySource -match 'PawnIoSetupThreadProc' -and $traySource -match 'WM_APP_TRAYS_PAWNIO_SETUP' -and $traySource -match 'ReapPawnIoSetupWorker') 'PawnIO background setup completion/cleanup is not connected to the tray UI'
Assert-Condition ($trayProject -match 'ClCompile Include="PawnIoSetup\.cpp"' -and $trayFilters -match 'PawnIoSetup\.cpp') 'PawnIO setup source is not included in the release project'

if ($failures.Count -gt 0) {
    $failures | ForEach-Object { Write-Error $_ }
    exit 1
}

Write-Output 'TrayS compatibility static checks passed.'
