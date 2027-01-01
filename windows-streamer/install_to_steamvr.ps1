param(
    [switch]$Uninstall,
    [string]$SteamVRPath = ""
)

$ErrorActionPreference = "Stop"
$scriptDir = $PSScriptRoot
$driverDir = Join-Path $scriptDir 'driver'
$binDir = Join-Path $driverDir 'bin\win64'
$manifestPath = Join-Path $binDir 'wivrn_pyrowave_settings.vrmanifest'

function Find-VRPathReg {
    if ($SteamVRPath -and (Test-Path (Join-Path $SteamVRPath 'bin\win64\vrpathreg.exe'))) {
        return (Join-Path $SteamVRPath 'bin\win64\vrpathreg.exe')
    }

    # 1. %LOCALAPPDATA%\openvr\openvrpaths.vrpath (works on any drive letter, e.g. S:\)
    $vrpathFile = Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath'
    if (Test-Path $vrpathFile) {
        try {
            $vp = Get-Content $vrpathFile -Raw | ConvertFrom-Json
            foreach ($rt in @($vp.runtime)) {
                $cand = Join-Path $rt 'bin\win64\vrpathreg.exe'
                if ($rt -and (Test-Path $cand)) { return $cand }
            }
        } catch {}
    }

    # 2. Steam Registry + libraryfolders.vdf
    foreach ($regPath in @('HKCU:\Software\Valve\Steam', 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam', 'HKLM:\SOFTWARE\Valve\Steam')) {
        try {
            $sp = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).SteamPath
            if (-not $sp) { $sp = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).InstallPath }
            if ($sp) {
                $sp = $sp -replace '/', '\'
                $libs = @($sp)
                $vdf = Join-Path $sp 'steamapps\libraryfolders.vdf'
                if (Test-Path $vdf) {
                    foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) {
                        $libs += ($m.Groups[1].Value -replace '\\\\', '\')
                    }
                }
                foreach ($lib in ($libs | Select-Object -Unique)) {
                    $cand = Join-Path $lib 'steamapps\common\SteamVR\bin\win64\vrpathreg.exe'
                    if (Test-Path $cand) { return $cand }
                }
            }
        } catch {}
    }

    # 3. Scan all mounted drives (C:\ .. Z:\, including S:\)
    foreach ($drv in (Get-PSDrive -PSProvider FileSystem -ErrorAction SilentlyContinue)) {
        foreach ($sub in @(
            'SteamVR',
            'Steam\steamapps\common\SteamVR',
            'SteamLibrary\steamapps\common\SteamVR',
            'Program Files (x86)\Steam\steamapps\common\SteamVR',
            'Program Files\Steam\steamapps\common\SteamVR',
            'Games\Steam\steamapps\common\SteamVR',
            'Games\SteamLibrary\steamapps\common\SteamVR'
        )) {
            $cand = Join-Path $drv.Root "$sub\bin\win64\vrpathreg.exe"
            if (Test-Path $cand) { return $cand }
        }
    }
    return $null
}

function Find-SteamConfigDir {
    $vrpathFile = Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath'
    if (Test-Path $vrpathFile) {
        try {
            $vp = Get-Content $vrpathFile -Raw | ConvertFrom-Json
            foreach ($cfgDir in @($vp.config)) {
                if ($cfgDir -and (Test-Path $cfgDir)) { return $cfgDir }
            }
        } catch {}
    }
    foreach ($regPath in @('HKCU:\Software\Valve\Steam', 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam', 'HKLM:\SOFTWARE\Valve\Steam')) {
        try {
            $sp = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).SteamPath
            if (-not $sp) { $sp = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).InstallPath }
            if ($sp) {
                $cand = Join-Path ($sp -replace '/', '\') 'config'
                if (Test-Path $cand) { return $cand }
            }
        } catch {}
    }
    return $null
}

$vrpathreg = Find-VRPathReg
if (-not $vrpathreg) {
    Write-Error "Could not locate SteamVR vrpathreg.exe. Re-run with: .\install_to_steamvr.ps1 -SteamVRPath 'S:\path\to\SteamVR'"
    exit 1
}
Write-Host "Using SteamVR: $vrpathreg"

if ($Uninstall) {
    & $vrpathreg removedriver $driverDir
} else {
    $builtDll = Join-Path $scriptDir 'build\driver_wivrn_pyrowave.dll'
    $builtOverlay = Join-Path $scriptDir 'build\wivrn_pyrowave_settings.exe'
    if (Test-Path $builtDll) { Copy-Item -Force $builtDll (Join-Path $binDir 'driver_wivrn_pyrowave.dll') }
    if (Test-Path $builtOverlay) { Copy-Item -Force $builtOverlay (Join-Path $binDir 'wivrn_pyrowave_settings.exe') }
    & $vrpathreg adddriver $driverDir

    # Register SteamVR Dashboard Overlay manifest in SteamVR appconfig.json if present
    $cfgDir = Find-SteamConfigDir
    if ($cfgDir) {
        $appConfigPath = Join-Path $cfgDir 'appconfig.json'
        if ((Test-Path $appConfigPath) -and (Test-Path $manifestPath)) {
            $cfg = Get-Content $appConfigPath -Raw | ConvertFrom-Json
            $list = @($cfg.manifest_paths)
            if ($list -notcontains $manifestPath) {
                $cfg.manifest_paths = $list + $manifestPath
                $cfg | ConvertTo-Json -Depth 6 | Set-Content -Path $appConfigPath -Encoding UTF8
                Write-Host "Registered dashboard overlay manifest: $manifestPath"
            }
        }
    }
}
& $vrpathreg show
