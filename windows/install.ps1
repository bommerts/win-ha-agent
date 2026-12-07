<#
.SYNOPSIS
    Installs the MC Home Assistant Agent Windows Service and optional tray companion.

.DESCRIPTION
    Builds (if needed) and installs mc-ha-agent.exe as a LocalSystem Windows Service
    with auto-start and failure recovery, locks down config.ini ACLs, configures a
    Windows Firewall rule restricted to Home Assistant's IP, and installs/launches
    the mc-ha-tray.exe notification-area companion.

.EXAMPLE
    .\install.ps1 -HomeAssistantIP 192.168.1.50
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$HomeAssistantIP,

    [Parameter(Mandatory = $false)]
    [ValidateRange(1, 65535)]
    [int]$Port = 8765,

    [Parameter(Mandatory = $false)]
    [string]$PlexUser = $env:USERNAME,

    [Parameter(Mandatory = $false)]
    [string]$PlexExe = "C:\Program Files\Plex\Plex Media Server\Plex Media Server.exe",

    [Parameter(Mandatory = $false)]
    [string]$AuthToken,

    [Parameter(Mandatory = $false)]
    [ValidateRange(0, 60)]
    [int]$RebootDelaySec = 3,

    [Parameter(Mandatory = $false)]
    [switch]$NoTray
)

$ErrorActionPreference = "Stop"

# Require Administrator
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Error "Please run this installer from an elevated (Administrator) PowerShell window."
    exit 1
}

if (-not $HomeAssistantIP) {
    $HomeAssistantIP = Read-Host "Enter your Home Assistant IPv4 address (e.g. 192.168.1.50)"
}
$HomeAssistantIP = $HomeAssistantIP.Trim()
if ($HomeAssistantIP -notmatch '^\d{1,3}(\.\d{1,3}){3}$') {
    Write-Error "Invalid IPv4 address: $HomeAssistantIP"
    exit 1
}

$scriptDir  = Split-Path -Parent $MyInvocation.MyCommand.Path
$binDir     = Join-Path $scriptDir "bin"
$agentSrc   = Join-Path $binDir "mc-ha-agent.exe"
$traySrc    = Join-Path $binDir "mc-ha-tray.exe"
$installDir = "C:\Program Files\MC-HA-Agent"
$dataDir    = "C:\ProgramData\MC-HA-Agent"
$configPath = Join-Path $dataDir "config.ini"

# Also check if binaries sit directly beside install.ps1 (e.g. flat release folder)
if (-not (Test-Path $agentSrc) -and (Test-Path (Join-Path $scriptDir "mc-ha-agent.exe"))) {
    $agentSrc = Join-Path $scriptDir "mc-ha-agent.exe"
    $traySrc  = Join-Path $scriptDir "mc-ha-tray.exe"
}

# Build from source if prebuilt binaries are missing
if (-not (Test-Path $agentSrc) -or ((-not $NoTray) -and (-not (Test-Path $traySrc)))) {
    $buildBat = Join-Path $scriptDir "build.bat"
    if (Test-Path $buildBat) {
        Write-Host "Prebuilt binaries not found; compiling from source via build.bat..."
        & cmd.exe /c "`"$buildBat`""
        if ($LASTEXITCODE -ne 0) {
            Write-Error "Build failed. Install Visual Studio C++ Build Tools or download a prebuilt Release zip."
            exit 1
        }
        $agentSrc = Join-Path $binDir "mc-ha-agent.exe"
        $traySrc  = Join-Path $binDir "mc-ha-tray.exe"
    } else {
        Write-Error "Could not find mc-ha-agent.exe or build.bat."
        exit 1
    }
}

# Generate a cryptographically random 256-bit hex token if not supplied
if (-not $AuthToken) {
    $bytes = New-Object byte[] 32
    $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
    $rng.GetBytes($bytes)
    $rng.Dispose()
    $AuthToken = -join ($bytes | ForEach-Object { $_.ToString("x2") })
} elseif ($AuthToken.Length -lt 16) {
    Write-Error "AuthToken must be at least 16 characters long."
    exit 1
}

Write-Host "Stopping existing service and tray app (if running)..."
if (Get-Service MCHAAgent -ErrorAction SilentlyContinue) {
    Stop-Service MCHAAgent -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 1
}
Get-Process "mc-ha-tray" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 400

Write-Host "Copying binaries to $installDir..."
New-Item -ItemType Directory -Path $installDir -Force | Out-Null
New-Item -ItemType Directory -Path $dataDir -Force | Out-Null
Copy-Item -Path $agentSrc -Destination (Join-Path $installDir "mc-ha-agent.exe") -Force
if (-not $NoTray -and (Test-Path $traySrc)) {
    Copy-Item -Path $traySrc -Destination (Join-Path $installDir "mc-ha-tray.exe") -Force
}

Write-Host "Writing $configPath and restricting permissions..."
$cfgLines = @(
    "# MC Home Assistant Agent configuration",
    "bind_ip=0.0.0.0",
    "port=$Port",
    "allowed_ip=$HomeAssistantIP",
    "auth_token=$AuthToken",
    "plex_exe=$PlexExe",
    "plex_user=$PlexUser",
    "reboot_delay_sec=$RebootDelaySec",
    "log_max_bytes=262144"
)
Set-Content -Path $configPath -Value $cfgLines -Encoding UTF8
& icacls.exe $configPath /inheritance:r /grant:r "SYSTEM:(F)" "Administrators:(F)" | Out-Null

Write-Host "Configuring Windows Firewall rule for TCP port $Port from $HomeAssistantIP..."
Remove-NetFirewallRule -DisplayName "MC Home Assistant Agent" -ErrorAction SilentlyContinue
New-NetFirewallRule `
    -DisplayName "MC Home Assistant Agent" `
    -Description "Allow Home Assistant ($HomeAssistantIP) to reach MC HA Agent HTTP API" `
    -Direction Inbound `
    -Protocol TCP `
    -LocalPort $Port `
    -RemoteAddress $HomeAssistantIP `
    -Action Allow `
    -Profile Domain,Private | Out-Null

Write-Host "Installing and starting MCHAAgent Windows Service..."
& (Join-Path $installDir "mc-ha-agent.exe") --install
if ($LASTEXITCODE -ne 0) {
    Write-Error "Failed to install MCHAAgent service."
    exit 1
}
Start-Service MCHAAgent
Start-Sleep -Seconds 2

$svc = Get-Service MCHAAgent
if ($svc.Status -ne "Running") {
    Write-Error "MCHAAgent service is not running (Status: $($svc.Status)). Check $dataDir\agent.log."
    exit 1
}

if (-not $NoTray) {
    $trayInstalled = Join-Path $installDir "mc-ha-tray.exe"
    Write-Host "Enabling auto-start and launching system tray companion..."
    Set-ItemProperty -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "MC-HA-Tray" -Value "`"$trayInstalled`""
    Start-Process -FilePath $trayInstalled
}

Write-Host "Verifying local HTTP /status endpoint..."
try {
    $resp = Invoke-WebRequest -Uri "http://127.0.0.1:$Port/status" -Headers @{ Authorization = "Bearer $AuthToken" } -UseBasicParsing -TimeoutSec 5
    Write-Host "Status OK ($($resp.StatusCode)): $($resp.Content)" -ForegroundColor Green
} catch {
    Write-Warning "Local /status verification failed: $($_.Exception.Message)"
}

# Detect best LAN IPv4 address to display for the Home Assistant installer command
$localIP = (Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
    Where-Object { $_.IPAddress -notlike '127.*' -and $_.IPAddress -notlike '169.254.*' -and $_.PrefixOrigin -ne 'WellKnown' } |
    Select-Object -First 1 -ExpandProperty IPAddress)
if (-not $localIP) { $localIP = "<THIS_WINDOWS_IP>" }

Write-Host ""
Write-Host "============================================================" -ForegroundColor Cyan
Write-Host " Installation complete!" -ForegroundColor Green
Write-Host "============================================================" -ForegroundColor Cyan
Write-Host "Bearer token (saved in $configPath):"
Write-Host "  $AuthToken" -ForegroundColor Yellow
Write-Host ""
Write-Host "Next step on Home Assistant (Terminal & SSH add-on):"
Write-Host "  bash homeassistant/install.sh --host $localIP --port $Port --token $AuthToken" -ForegroundColor White
Write-Host ""
