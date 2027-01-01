param(
    [switch]$Uninstall
)
$driverDir = 'D:\PiCode\WiVRn\windows-streamer\driver'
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
    & $vrpathreg adddriver $driverDir
}
& $vrpathreg show
