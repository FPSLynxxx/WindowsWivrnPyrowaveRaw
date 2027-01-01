<#
.SYNOPSIS
    WiVRn PyroWave VR — Windows SteamVR AIO Installer, Uninstaller & Config Tool
.DESCRIPTION
    All-in-one interactive & CLI utility to install, uninstall, configure, and inspect
    the Windows SteamVR PyroWave + RAW 4:4:4 Fovea driver and Settings/Perf HUD overlay.
.EXAMPLE
    .\pyrowave_aio.ps1                  # Interactive menu
    .\pyrowave_aio.ps1 install          # Install driver, overlay manifest, firewall & config
    .\pyrowave_aio.ps1 uninstall        # Cleanly unregister driver, manifest & firewall
    .\pyrowave_aio.ps1 status           # Show registration, ports, processes & logs
    .\pyrowave_aio.ps1 config -Resolution 3520x2816 -Bitrate 250 -FoveaSize 256 -Rgb444 $true -Warp $true
    .\pyrowave_aio.ps1 gui              # Launch the desktop + VR settings GUI
#>
param(
    [Parameter(Position = 0)]
    [ValidateSet("menu", "install", "uninstall", "config", "status", "restart", "set-active")]
    [string]$Action = "menu",

    [string]$Resolution = "",
    [int]$Bitrate = -1,
    [int]$FoveaSize = -1,
    [int]$Feather = -1,
    [Nullable[bool]]$Rgb444 = $null,
    [Nullable[bool]]$Warp = $null,
    [Nullable[bool]]$DebugBox = $null,
    [Nullable[bool]]$PerfOverlay = $null,
    [Nullable[bool]]$TcpOnly = $null,
    [string]$SteamVRPath = "",
    [switch]$PurgeConfig
)

$ErrorActionPreference = "Stop"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$DriverDir = Join-Path $ScriptDir "driver"
$BinDir = Join-Path $DriverDir "bin\win64"
$OverlayExe = Join-Path $BinDir "wivrn_pyrowave_settings.exe"
$OverlayManifest = Join-Path $BinDir "wivrn_pyrowave_settings.vrmanifest"
$AppDataDir = Join-Path $env:APPDATA "WiVRnPyroWave"
$ConfigPath = Join-Path $AppDataDir "config.json"

function Find-SteamVRDir {
    # 0. Explicit -SteamVRPath override
    if ($SteamVRPath -and (Test-Path (Join-Path $SteamVRPath "bin\win64\vrpathreg.exe"))) {
        return $SteamVRPath
    }

    # 1. Authoritative OpenVR runtime path from %LOCALAPPDATA%\openvr\openvrpaths.vrpath
    $vrpathFile = Join-Path $env:LOCALAPPDATA "openvr\openvrpaths.vrpath"
    if (Test-Path $vrpathFile) {
        try {
            $vp = Get-Content $vrpathFile -Raw | ConvertFrom-Json
            foreach ($rt in @($vp.runtime)) {
                if ($rt -and (Test-Path (Join-Path $rt "bin\win64\vrpathreg.exe"))) {
                    return $rt
                }
            }
        } catch {}
    }

    # 2. Steam Registry + steamapps\libraryfolders.vdf (finds SteamVR on any drive like S:\)
    $steamRoots = @()
    foreach ($regPath in @("HKCU:\Software\Valve\Steam", "HKLM:\SOFTWARE\WOW6432Node\Valve\Steam", "HKLM:\SOFTWARE\Valve\Steam")) {
        try {
            $sp = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).SteamPath
            if (-not $sp) { $sp = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).InstallPath }
            if ($sp) { $steamRoots += ($sp -replace '/', '\') }
        } catch {}
    }

    $libRoots = [System.Collections.Generic.List[string]]::new()
    foreach ($sr in $steamRoots) {
        if ($sr -and (Test-Path $sr)) {
            $libRoots.Add($sr)
            $vdf = Join-Path $sr "steamapps\libraryfolders.vdf"
            if (Test-Path $vdf) {
                foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) {
                    $lp = $m.Groups[1].Value -replace '\\\\', '\'
                    if (Test-Path $lp) { $libRoots.Add($lp) }
                }
            }
        }
    }
    foreach ($lr in ($libRoots | Select-Object -Unique)) {
        $cand = Join-Path $lr "steamapps\common\SteamVR"
        if (Test-Path (Join-Path $cand "bin\win64\vrpathreg.exe")) { return $cand }
    }

    # 3. Scan all mounted drives (C:\ through Z:\, including S:\)
    foreach ($drv in (Get-PSDrive -PSProvider FileSystem -ErrorAction SilentlyContinue)) {
        $r = $drv.Root
        foreach ($sub in @(
            "SteamVR",
            "Steam\steamapps\common\SteamVR",
            "SteamLibrary\steamapps\common\SteamVR",
            "Program Files (x86)\Steam\steamapps\common\SteamVR",
            "Program Files\Steam\steamapps\common\SteamVR",
            "Games\Steam\steamapps\common\SteamVR",
            "Games\SteamLibrary\steamapps\common\SteamVR"
        )) {
            $cand = Join-Path $r $sub
            if (Test-Path (Join-Path $cand "bin\win64\vrpathreg.exe")) { return $cand }
        }
    }

    return $null
}

function Find-SteamConfigDir {
    # 1. Authoritative OpenVR config path from openvrpaths.vrpath
    $vrpathFile = Join-Path $env:LOCALAPPDATA "openvr\openvrpaths.vrpath"
    if (Test-Path $vrpathFile) {
        try {
            $vp = Get-Content $vrpathFile -Raw | ConvertFrom-Json
            foreach ($cfgDir in @($vp.config)) {
                if ($cfgDir -and (Test-Path $cfgDir)) { return $cfgDir }
            }
        } catch {}
    }

    # 2. Steam Registry
    foreach ($regPath in @("HKCU:\Software\Valve\Steam", "HKLM:\SOFTWARE\WOW6432Node\Valve\Steam", "HKLM:\SOFTWARE\Valve\Steam")) {
        try {
            $sp = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).SteamPath
            if (-not $sp) { $sp = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).InstallPath }
            if ($sp) {
                $cand = Join-Path ($sp -replace '/', '\') "config"
                if (Test-Path $cand) { return $cand }
            }
        } catch {}
    }

    # 3. Scan all drives
    foreach ($drv in (Get-PSDrive -PSProvider FileSystem -ErrorAction SilentlyContinue)) {
        foreach ($sub in @("Program Files (x86)\Steam\config", "Program Files\Steam\config", "Steam\config", "Games\Steam\config")) {
            $cand = Join-Path $drv.Root $sub
            if (Test-Path $cand) { return $cand }
        }
    }
    return $null
}

function Stop-SteamVRProcesses {
    Get-Process -Name "wivrn_pyrowave_settings","vrmonitor","vrserver","vrcompositor" -ErrorAction SilentlyContinue |
        Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 2
}

function Ensure-DefaultConfig {
    New-Item -ItemType Directory -Force -Path $AppDataDir | Out-Null
    if (-not (Test-Path $ConfigPath)) {
        $def = [ordered]@{
            port = 9757
            eye_width = 3520
            eye_height = 2816
            refresh_hz = 90.0
            bitrate_mbps = 150
            fovea_raw_size = 256
            fovea_feather = 16
            cpd_nyquist = 22.0
            chroma_cpd_scale = 1.25
            ipd_mm = 63.0
            fov_deg = 110.0
            universe_id = 30
            tcp_only = $false
            perf_overlay = $true
            fovea_rgb444 = $true
            fovea_debug_box = $false
            fovea_warp = $true
        }
        $def | ConvertTo-Json -Depth 4 | Set-Content -Path $ConfigPath -Encoding UTF8
    }
}

function Invoke-Install {
    Write-Host "=== Installing WiVRn PyroWave SteamVR Driver ===" -ForegroundColor Cyan

    $steamVR = Find-SteamVRDir
    if (-not $steamVR) {
        Write-Host "ERROR: SteamVR not found. Install SteamVR first." -ForegroundColor Red
        exit 1
    }
    $vrpathreg = Join-Path $steamVR "bin\win64\vrpathreg.exe"

    # Copy freshly built binaries if running inside source checkout
    $buildCandidates = @(
        (Join-Path $ScriptDir "build\Release"),
        (Join-Path $ScriptDir "build")
    )
    foreach ($bd in $buildCandidates) {
        if (Test-Path (Join-Path $bd "driver_wivrn_pyrowave.dll")) {
            New-Item -ItemType Directory -Force -Path $BinDir | Out-Null
            Copy-Item -Force (Join-Path $bd "driver_wivrn_pyrowave.dll") $BinDir
            if (Test-Path (Join-Path $bd "libpyrowave-shared-1.dll")) {
                Copy-Item -Force (Join-Path $bd "libpyrowave-shared-1.dll") $BinDir
            }
            break
        }
    }

    if (-not (Test-Path (Join-Path $BinDir "driver_wivrn_pyrowave.dll"))) {
        Write-Host "ERROR: driver_wivrn_pyrowave.dll not found in $BinDir" -ForegroundColor Red
        exit 1
    }

    # 1. Register SteamVR driver (native Settings tab loads automatically via settingsschema.vrsettings)
    & $vrpathreg adddriver $DriverDir
    if ($LASTEXITCODE -ne 0) { Write-Host "WARNING: vrpathreg returned $LASTEXITCODE" -ForegroundColor Yellow }

    # 2. Clean up deprecated standalone overlay manifest from appconfig.json if upgrading
    $steamCfg = Find-SteamConfigDir
    if ($steamCfg) {
        $appCfgPath = Join-Path $steamCfg "appconfig.json"
        if (Test-Path $appCfgPath) {
            try {
                $appCfg = Get-Content $appCfgPath -Raw | ConvertFrom-Json
                $filtered = @($appCfg.manifest_paths | Where-Object { $_ -notlike "*wivrn_pyrowave_settings.vrmanifest" })
                if ($filtered.Count -ne @($appCfg.manifest_paths).Count) {
                    $appCfg.manifest_paths = $filtered
                    $appCfg | ConvertTo-Json -Depth 6 | Set-Content -Path $appCfgPath -Encoding UTF8
                }
            } catch {}
        }
    }

    # 3. Ensure default config
    Ensure-DefaultConfig

    # 4. Add Windows Firewall rules for TCP/UDP 9757 (best-effort if elevated)
    try {
        if (-not (Get-NetFirewallRule -DisplayName "WiVRn PyroWave TCP 9757" -ErrorAction SilentlyContinue)) {
            New-NetFirewallRule -DisplayName "WiVRn PyroWave TCP 9757" -Direction Inbound -Protocol TCP -LocalPort 9757 -Action Allow -Profile Private | Out-Null
        }
        if (-not (Get-NetFirewallRule -DisplayName "WiVRn PyroWave UDP 9757" -ErrorAction SilentlyContinue)) {
            New-NetFirewallRule -DisplayName "WiVRn PyroWave UDP 9757" -Direction Inbound -Protocol UDP -LocalPort 9757 -Action Allow -Profile Private | Out-Null
        }
        # Babble-Frame-Runtime -> VRCFaceTracking (vrcft_link 6767, Babble OSC 8888, VRChat Native 9000, PyroWave Relay 9759)
        if (-not (Get-NetFirewallRule -DisplayName "WiVRn PyroWave Babble VRCFT UDP" -ErrorAction SilentlyContinue)) {
            New-NetFirewallRule -DisplayName "WiVRn PyroWave Babble VRCFT UDP" -Direction Inbound -Protocol UDP -LocalPort 6767,8888,9000,9759 -Action Allow -Profile Private | Out-Null
        }
        Write-Host "Firewall rules verified for TCP/UDP 9757 + Babble/VRCFT UDP 6767,8888,9000,9759 (Private)." -ForegroundColor Green
    } catch {
        Write-Host "Note: Run as Administrator once if Windows Firewall blocks port 9757." -ForegroundColor Yellow
    }

    Write-Host "Install complete! Configure live in SteamVR -> Settings -> PyroWave VR." -ForegroundColor Green
}

function Invoke-Uninstall {
    Write-Host "=== Uninstalling WiVRn PyroWave SteamVR Driver & Overlay ===" -ForegroundColor Yellow
    Stop-SteamVRProcesses

    $steamVR = Find-SteamVRDir
    if ($steamVR) {
        $vrpathreg = Join-Path $steamVR "bin\win64\vrpathreg.exe"
        & $vrpathreg removedriver $DriverDir | Out-Null
        Write-Host "Unregistered SteamVR driver: $DriverDir" -ForegroundColor Green
    }

    $steamCfg = Find-SteamConfigDir
    if ($steamCfg) {
        $appCfgPath = Join-Path $steamCfg "appconfig.json"
        if (Test-Path $appCfgPath) {
            $appCfg = Get-Content $appCfgPath -Raw | ConvertFrom-Json
            $filtered = @($appCfg.manifest_paths | Where-Object { $_ -ne $OverlayManifest })
            $appCfg.manifest_paths = $filtered
            $appCfg | ConvertTo-Json -Depth 6 | Set-Content -Path $appCfgPath -Encoding UTF8
            Write-Host "Removed overlay manifest from appconfig.json." -ForegroundColor Green
        }
    }

    try {
        Remove-NetFirewallRule -DisplayName "WiVRn PyroWave TCP 9757" -ErrorAction SilentlyContinue
        Remove-NetFirewallRule -DisplayName "WiVRn PyroWave UDP 9757" -ErrorAction SilentlyContinue
        Write-Host "Removed Windows Firewall rules." -ForegroundColor Green
    } catch {}

    if ($PurgeConfig -and (Test-Path $AppDataDir)) {
        Remove-Item -Recurse -Force $AppDataDir
        Write-Host "Purged $AppDataDir" -ForegroundColor Green
    } else {
        Write-Host "Kept config/logs at $AppDataDir (pass -PurgeConfig to remove)." -ForegroundColor Gray
    }
    Write-Host "Uninstall complete." -ForegroundColor Green
}

function Invoke-Config {
    Ensure-DefaultConfig
    $cfg = Get-Content $ConfigPath -Raw | ConvertFrom-Json

    $changed = $false
    if ($Resolution -match '^(\d+)x(\d+)$') {
        $cfg | Add-Member -NotePropertyName "eye_width" -NotePropertyValue ([int]$Matches[1]) -Force
        $cfg | Add-Member -NotePropertyName "eye_height" -NotePropertyValue ([int]$Matches[2]) -Force
        $changed = $true
    }
    if ($Bitrate -ge 20) { $cfg | Add-Member -NotePropertyName "bitrate_mbps" -NotePropertyValue $Bitrate -Force; $changed = $true }
    if ($FoveaSize -ge 0) { $cfg | Add-Member -NotePropertyName "fovea_raw_size" -NotePropertyValue $FoveaSize -Force; $changed = $true }
    if ($Feather -ge 0) { $cfg | Add-Member -NotePropertyName "fovea_feather" -NotePropertyValue $Feather -Force; $changed = $true }
    if ($null -ne $Rgb444) { $cfg | Add-Member -NotePropertyName "fovea_rgb444" -NotePropertyValue ([bool]$Rgb444) -Force; $changed = $true }
    if ($null -ne $Warp) { $cfg | Add-Member -NotePropertyName "fovea_warp" -NotePropertyValue ([bool]$Warp) -Force; $changed = $true }
    if ($null -ne $DebugBox) { $cfg | Add-Member -NotePropertyName "fovea_debug_box" -NotePropertyValue ([bool]$DebugBox) -Force; $changed = $true }
    if ($null -ne $PerfOverlay) { $cfg | Add-Member -NotePropertyName "perf_overlay" -NotePropertyValue ([bool]$PerfOverlay) -Force; $changed = $true }
    if ($null -ne $TcpOnly) { $cfg | Add-Member -NotePropertyName "tcp_only" -NotePropertyValue ([bool]$TcpOnly) -Force; $changed = $true }

    if ($changed) {
        $cfg | ConvertTo-Json -Depth 4 | Set-Content -Path $ConfigPath -Encoding UTF8
        # Sync to default.vrsettings so SteamVR picks up resolution changes cleanly
        $defVr = Join-Path $DriverDir "resources\settings\default.vrsettings"
        if (Test-Path $defVr) {
            $vrObj = [ordered]@{ driver_wivrn_pyrowave = $cfg }
            $vrObj | ConvertTo-Json -Depth 6 | Set-Content -Path $defVr -Encoding UTF8
        }
        Write-Host "Updated configuration saved to $ConfigPath" -ForegroundColor Green
    }

    Write-Host "=== Current PyroWave Configuration ===" -ForegroundColor Cyan
    Get-Content $ConfigPath
}

function Invoke-Status {
    Write-Host "=== WiVRn PyroWave Status ===" -ForegroundColor Cyan
    $steamVR = Find-SteamVRDir
    if ($steamVR) {
        & (Join-Path $steamVR "bin\win64\vrpathreg.exe") show
    }
    Write-Host "`n--- Running Processes ---" -ForegroundColor Cyan
    Get-Process -Name "vrserver","vrmonitor","vrcompositor","wivrn_pyrowave_settings" -ErrorAction SilentlyContinue |
        Select-Object Name, Id, MainWindowTitle | Format-Table -AutoSize
    Write-Host "--- Port 9757 Listeners ---" -ForegroundColor Cyan
    Get-NetTCPConnection -LocalPort 9757 -ErrorAction SilentlyContinue | Select-Object LocalAddress, LocalPort, State, OwningProcess | Format-Table -AutoSize
    $logPath = Join-Path $AppDataDir "driver.log"
    if (Test-Path $logPath) {
        Write-Host "--- Recent driver.log ---" -ForegroundColor Cyan
        Get-Content $logPath -Tail 8
    }
}

function Invoke-Restart {
    Stop-SteamVRProcesses
    $steamVR = Find-SteamVRDir
    if ($steamVR) {
        Start-Process -FilePath (Join-Path $steamVR "bin\win64\vrmonitor.exe")
    }
    Write-Host "SteamVR launched. Open SteamVR -> Settings -> PyroWave VR to adjust settings." -ForegroundColor Green
}

function Invoke-SetActiveHmd {
    Write-Host "=== Making WiVRn PyroWave the Active SteamVR HMD ===" -ForegroundColor Cyan
    $steamCfg = Find-SteamConfigDir
    if (-not $steamCfg) {
        Write-Host "ERROR: Steam config directory not found." -ForegroundColor Red
        return
    }
    $vrCfgPath = Join-Path $steamCfg "steamvr.vrsettings"
    if (-not (Test-Path $vrCfgPath)) {
        Write-Host "ERROR: $vrCfgPath not found." -ForegroundColor Red
        return
    }
    $json = Get-Content $vrCfgPath -Raw | ConvertFrom-Json
    $conflicts = @("driver_strandxr", "driver_alvr_server", "driver_virtualdesktop", "driver_null", "driver_ivry", "driver_riftcat")
    foreach ($c in $conflicts) {
        if ($json.PSObject.Properties.Name -contains $c) {
            $json.$c | Add-Member -NotePropertyName "enable" -NotePropertyValue $false -Force
            Write-Host "  Disabled conflicting virtual HMD driver: $c" -ForegroundColor Yellow
        }
    }
    if (-not ($json.PSObject.Properties.Name -contains "driver_wivrn_pyrowave")) {
        $json | Add-Member -NotePropertyName "driver_wivrn_pyrowave" -NotePropertyValue ([pscustomobject]@{})
    }
    $json.driver_wivrn_pyrowave | Add-Member -NotePropertyName "enable" -NotePropertyValue $true -Force
    $json.driver_wivrn_pyrowave | Add-Member -NotePropertyName "blocked_by_safemode" -NotePropertyValue $false -Force
    $json | ConvertTo-Json -Depth 10 | Set-Content -Path $vrCfgPath -Encoding UTF8
    Write-Host "Enabled driver_wivrn_pyrowave as primary HMD in steamvr.vrsettings. Restart SteamVR to apply." -ForegroundColor Green
}

function Show-Menu {
    while ($true) {
        Write-Host ""
        Write-Host "==============================================" -ForegroundColor Cyan
        Write-Host "   WiVRn PyroWave VR — Windows AIO Manager" -ForegroundColor Cyan
        Write-Host "==============================================" -ForegroundColor Cyan
        Write-Host "  1) Install Driver + Firewall (Native SteamVR Settings Tab)"
        Write-Host "  2) Uninstall Driver + Firewall"
        Write-Host "  3) View Current Config"
        Write-Host "  4) Quick Preset: Steam Frame 2160x2160 (NV12 RAW Fovea)"
        Write-Host "  5) Quick Preset: Vision Pro 3520x2816 (256px RGB 4:4:4 + FFR)"
        Write-Host "  6) Quick Preset: Vision Pro 4224x3392 (Ultra PPD + FFR)"
        Write-Host "  7) Restart SteamVR"
        Write-Host "  8) Status & Diagnostics"
        Write-Host "  9) Make PyroWave Active HMD (disable conflicting virtual HMDs)"
        Write-Host "  0) Exit"
        $choice = Read-Host "`nSelect option"
        switch ($choice) {
            "1" { Invoke-Install }
            "2" { Invoke-Uninstall }
            "3" { Invoke-Config }
            "4" { $script:Resolution = "2160x2160"; $script:Bitrate = 150; $script:FoveaSize = 256; $script:Rgb444 = $false; $script:Warp = $false; Invoke-Config }
            "5" { $script:Resolution = "3520x2816"; $script:Bitrate = 250; $script:FoveaSize = 256; $script:Rgb444 = $true; $script:Warp = $true; Invoke-Config }
            "6" { $script:Resolution = "4224x3392"; $script:Bitrate = 300; $script:FoveaSize = 256; $script:Rgb444 = $true; $script:Warp = $true; Invoke-Config }
            "7" { Invoke-Restart }
            "8" { Invoke-Status }
            "9" { Invoke-SetActiveHmd }
            "0" { return }
            default { Write-Host "Invalid choice." -ForegroundColor Yellow }
        }
    }
}

switch ($Action) {
    "install"    { Invoke-Install }
    "uninstall"  { Invoke-Uninstall }
    "config"     { Invoke-Config }
    "status"     { Invoke-Status }
    "restart"    { Invoke-Restart }
    "set-active" { Invoke-SetActiveHmd }
    "menu"       { Show-Menu }
}
