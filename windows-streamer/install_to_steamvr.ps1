param(
    [switch]$Uninstall
)
$driverDir = 'D:\PiCode\WiVRn\windows-streamer\driver'
$binDir = Join-Path $driverDir 'bin\win64'
$manifestPath = Join-Path $binDir 'wivrn_pyrowave_settings.vrmanifest'
$vrpathreg = @(
    'C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe',
    'D:\SteamLibrary\steamapps\common\SteamVR\bin\win64\vrpathreg.exe',
    'G:\Games\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe'
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $vrpathreg) {
    Write-Error 'Could not locate SteamVR vrpathreg.exe. Register manually: vrpathreg.exe adddriver D:\PiCode\WiVRn\windows-streamer\driver'
    exit 1
}

if ($Uninstall) {
    & $vrpathreg removedriver $driverDir
} else {
    $builtDll = 'D:\PiCode\WiVRn\windows-streamer\build\driver_wivrn_pyrowave.dll'
    $builtOverlay = 'D:\PiCode\WiVRn\windows-streamer\build\wivrn_pyrowave_settings.exe'
    if (Test-Path $builtDll) { Copy-Item -Force $builtDll (Join-Path $binDir 'driver_wivrn_pyrowave.dll') }
    if (Test-Path $builtOverlay) { Copy-Item -Force $builtOverlay (Join-Path $binDir 'wivrn_pyrowave_settings.exe') }
    & $vrpathreg adddriver $driverDir

    # Register SteamVR Dashboard Overlay manifest in SteamVR appconfig.json if present
    $appConfigPath = 'C:\Program Files (x86)\Steam\config\appconfig.json'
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
& $vrpathreg show
