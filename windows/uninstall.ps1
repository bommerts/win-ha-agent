<#
.SYNOPSIS
    Uninstalls the MC Home Assistant Agent Windows Service and tray companion.

.EXAMPLE
    .\uninstall.ps1
    .\uninstall.ps1 -PurgeData
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [switch]$PurgeData
)

$ErrorActionPreference = "Stop"

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Error "Please run this uninstaller from an elevated (Administrator) PowerShell window."
    exit 1
}

$installDir = "C:\Program Files\MC-HA-Agent"
$dataDir    = "C:\ProgramData\MC-HA-Agent"
$agentExe   = Join-Path $installDir "mc-ha-agent.exe"

Write-Host "Stopping tray icon and removing auto-start entry..."
Get-Process "mc-ha-tray" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Remove-ItemProperty -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "MC-HA-Tray" -ErrorAction SilentlyContinue

Write-Host "Stopping and uninstalling MCHAAgent service..."
if (Test-Path $agentExe) {
    & $agentExe --uninstall
} elseif (Get-Service MCHAAgent -ErrorAction SilentlyContinue) {
    Stop-Service MCHAAgent -Force -ErrorAction SilentlyContinue
    & sc.exe delete MCHAAgent | Out-Null
}
Start-Sleep -Seconds 1

Write-Host "Removing Windows Firewall rule..."
Remove-NetFirewallRule -DisplayName "MC Home Assistant Agent" -ErrorAction SilentlyContinue

if (Test-Path $installDir) {
    Write-Host "Removing $installDir..."
    Remove-Item -LiteralPath $installDir -Recurse -Force
}

if ($PurgeData -and (Test-Path $dataDir)) {
    Write-Host "Removing $dataDir..."
    Remove-Item -LiteralPath $dataDir -Recurse -Force
} elseif (Test-Path $dataDir) {
    Write-Host "Kept config and logs in $dataDir (pass -PurgeData to delete)."
}

Write-Host "Uninstall complete." -ForegroundColor Green
