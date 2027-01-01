<#
.SYNOPSIS
    WiVRn PyroWave VR — Windows 11 Steam Frame SSH Deploy & Management Tool
.DESCRIPTION
    Interactive & CLI wrapper around Windows 11 built-in OpenSSH (ssh/scp) to:
      1. Copy WiVRn-PyroWave-SteamFrame-Source.tar.gz to a Steam Frame and run ./build-on-frame.sh
      2. Open an interactive SSH shell to the Steam Frame
      3. Set up passwordless Ed25519 SSH key authentication
      4. Check WiVRn PyroWave install status on the Steam Frame
.EXAMPLE
    .\deploy_to_steamframe.ps1
    .\deploy_to_steamframe.ps1 deploy -HostAddr 192.168.1.142 -User deck
    .\deploy_to_steamframe.ps1 shell -HostAddr steamframe.local -User deck
#>
param(
    [Parameter(Position = 0)]
    [ValidateSet("menu", "deploy", "shell", "setup-key", "status")]
    [string]$Action = "menu",

    [string]$HostAddr = "",
    [string]$User = "",
    [string]$TarballPath = ""
)

$ErrorActionPreference = "Stop"
$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$AppDataDir = Join-Path $env:APPDATA "WiVRnPyroWave"
$StateFile = Join-Path $AppDataDir "steamframe_ssh.json"

function Assert-OpenSSH {
    if (-not (Get-Command ssh -ErrorAction SilentlyContinue) -or -not (Get-Command scp -ErrorAction SilentlyContinue)) {
        Write-Host "ERROR: Windows OpenSSH Client (ssh/scp) not found." -ForegroundColor Red
        Write-Host "Install via: Settings -> System -> Optional Features -> OpenSSH Client" -ForegroundColor Yellow
        exit 1
    }
}

function Load-Target {
    $savedHost = ""
    $savedUser = "deck"
    if (Test-Path $StateFile) {
        try {
            $j = Get-Content $StateFile -Raw | ConvertFrom-Json
            if ($j.host) { $savedHost = [string]$j.host }
            if ($j.user) { $savedUser = [string]$j.user }
        } catch {}
    }
    if (-not $script:HostAddr) { $script:HostAddr = $savedHost }
    if (-not $script:User) { $script:User = $savedUser }
}

function Save-Target {
    New-Item -ItemType Directory -Force -Path $AppDataDir | Out-Null
    [ordered]@{ host = $script:HostAddr; user = $script:User } |
        ConvertTo-Json | Set-Content -Path $StateFile -Encoding UTF8
}

function Prompt-Target([switch]$Force) {
    if ($Force -or -not $script:HostAddr) {
        Write-Host ""
        Write-Host "=== Steam Frame SSH Setup ===" -ForegroundColor Cyan
        Write-Host "On your Steam Frame (Desktop Mode -> Konsole), run once:" -ForegroundColor DarkGray
        Write-Host "  passwd && sudo systemctl enable --now sshd && whoami && hostname -I" -ForegroundColor Gray
        Write-Host ""
        $defHost = if ($script:HostAddr) { $script:HostAddr } else { "steamframe.local" }
        $inHost = Read-Host "Steam Frame IP or hostname [$defHost]"
        if ($inHost.Trim()) { $script:HostAddr = $inHost.Trim() } else { $script:HostAddr = $defHost }

        $defUser = if ($script:User) { $script:User } else { "deck" }
        $inUser = Read-Host "Steam Frame SSH username [$defUser]"
        if ($inUser.Trim()) { $script:User = $inUser.Trim() } else { $script:User = $defUser }

        Save-Target
    }
}

function Find-Tarball {
    if ($script:TarballPath -and (Test-Path $script:TarballPath)) { return $script:TarballPath }
    $candidates = @(
        (Join-Path $ScriptDir "WiVRn-PyroWave-SteamFrame-Source.tar.gz"),
        (Join-Path (Split-Path -Parent $ScriptDir) "dist\WiVRn-PyroWave-SteamFrame-Source.tar.gz"),
        (Join-Path $env:USERPROFILE "Downloads\WiVRn-PyroWave-SteamFrame-Source.tar.gz")
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    $manual = Read-Host "Path to WiVRn-PyroWave-SteamFrame-Source.tar.gz"
    $manual = $manual.Trim('"').Trim()
    if (-not (Test-Path $manual)) {
        Write-Host "ERROR: Tarball not found at: $manual" -ForegroundColor Red
        return $null
    }
    return $manual
}

function Invoke-Deploy {
    Prompt-Target
    $tgz = Find-Tarball
    if (-not $tgz) { return }
    $target = "$($script:User)@$($script:HostAddr)"

    Write-Host ""
    Write-Host "[1/2] Uploading $(Split-Path -Leaf $tgz) to ${target}:~/ ..." -ForegroundColor Cyan
    & scp "$tgz" "${target}:~/WiVRn-PyroWave-SteamFrame-Source.tar.gz"
    if ($LASTEXITCODE -ne 0) {
        Write-Host "ERROR: scp failed (exit $LASTEXITCODE). Check IP/username and that sshd is running." -ForegroundColor Red
        return
    }

    Write-Host ""
    Write-Host "[2/2] Extracting and running ./build-on-frame.sh on $target ..." -ForegroundColor Cyan
    $remoteCmd = "tar -xzf ~/WiVRn-PyroWave-SteamFrame-Source.tar.gz && cd ~/WiVRn-PyroWave-SteamFrame && chmod +x build-on-frame.sh steamframe-aio.sh && ./build-on-frame.sh"
    & ssh -t $target $remoteCmd
    if ($LASTEXITCODE -eq 0) {
        Write-Host ""
        Write-Host "Steam Frame build & install completed!" -ForegroundColor Green
    } else {
        Write-Host "Remote build exited with code $LASTEXITCODE." -ForegroundColor Yellow
    }
}

function Invoke-Shell {
    Prompt-Target
    $target = "$($script:User)@$($script:HostAddr)"
    Write-Host "Connecting to $target ..." -ForegroundColor Cyan
    & ssh $target
}

function Invoke-SetupKey {
    Prompt-Target
    $target = "$($script:User)@$($script:HostAddr)"
    $keyPath = Join-Path $env:USERPROFILE ".ssh\id_ed25519"
    $pubPath = "$keyPath.pub"
    if (-not (Test-Path $pubPath)) {
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $keyPath) | Out-Null
        Write-Host "Generating Ed25519 SSH key at $keyPath ..." -ForegroundColor Cyan
        & ssh-keygen -t ed25519 -N '""' -f "$keyPath"
    }
    Write-Host "Installing public key into ${target}:~/.ssh/authorized_keys ..." -ForegroundColor Cyan
    $pubKey = (Get-Content $pubPath -Raw).Trim()
    & ssh $target "mkdir -p ~/.ssh && chmod 700 ~/.ssh && grep -qxF '$pubKey' ~/.ssh/authorized_keys 2>/dev/null || echo '$pubKey' >> ~/.ssh/authorized_keys && chmod 600 ~/.ssh/authorized_keys"
    if ($LASTEXITCODE -eq 0) {
        Write-Host "Passwordless SSH key installed! Future connections will not ask for a password." -ForegroundColor Green
    }
}

function Invoke-RemoteStatus {
    Prompt-Target
    $target = "$($script:User)@$($script:HostAddr)"
    Write-Host "Checking WiVRn PyroWave status on $target ..." -ForegroundColor Cyan
    & ssh -t $target "if [ -x ~/WiVRn-PyroWave-SteamFrame/steamframe-aio.sh ]; then ~/WiVRn-PyroWave-SteamFrame/steamframe-aio.sh status; else ls -la ~/.local/bin/wivrn ~/.local/lib/libpyrowave-shared* 2>&1; fi"
}

function Show-Menu {
    while ($true) {
        Write-Host ""
        Write-Host "============================================================" -ForegroundColor Cyan
        Write-Host "   WiVRn PyroWave VR - Steam Frame SSH Deploy Tool" -ForegroundColor Cyan
        $cur = if ($script:HostAddr) { "$($script:User)@$($script:HostAddr)" } else { "(not configured yet)" }
        Write-Host "   Target: $cur" -ForegroundColor Gray
        Write-Host "============================================================" -ForegroundColor Cyan
        Write-Host "  1) Push tarball & build/install WiVRn PyroWave on Frame"
        Write-Host "  2) Open interactive SSH shell to Steam Frame"
        Write-Host "  3) Set up passwordless SSH key (Ed25519)"
        Write-Host "  4) Check WiVRn PyroWave status on Steam Frame"
        Write-Host "  5) Change Steam Frame IP / username"
        Write-Host "  0) Exit"
        Write-Host ""
        $choice = Read-Host "Select option [0-5]"
        switch ($choice) {
            "1" { Invoke-Deploy }
            "2" { Invoke-Shell }
            "3" { Invoke-SetupKey }
            "4" { Invoke-RemoteStatus }
            "5" { Prompt-Target -Force }
            "0" { return }
            default { Write-Host "Invalid choice." -ForegroundColor Yellow }
        }
    }
}

Assert-OpenSSH
Load-Target

switch ($Action) {
    "deploy"    { Invoke-Deploy }
    "shell"     { Invoke-Shell }
    "setup-key" { Invoke-SetupKey }
    "status"    { Invoke-RemoteStatus }
    default     { Show-Menu }
}
