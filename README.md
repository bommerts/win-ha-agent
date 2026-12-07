# win-ha-agent

A lightweight, zero-dependency replacement for HASS.Agent on Windows media/Plex servers, written in **pure C17** and connected directly to Home Assistant over local HTTP (no MQTT broker required).

## Why this exists

Legacy Windows agents like LAB02 Research HASS.Agent are unmaintained, require an MQTT broker, and often run only as user-session tray apps (meaning Home Assistant cannot reboot the machine if it sits at the Windows login screen).

`win-ha-agent` splits the job cleanly into two tiny native C executables, packaged into a **single one-click Windows installer** (`win-ha-agent-setup.exe`):

1. **`mc-ha-agent.exe` (Windows Service, `LocalSystem`):** Starts automatically at boot before anyone logs in, exposes a locked-down LAN HTTP API, monitors system health and Plex Media Server, and can cleanly reboot Windows or restart Plex inside the desktop user's session.
2. **`mc-ha-tray.exe` (Windows Tray Companion):** Runs in the user's taskbar notification area with a live status icon (green/amber/red), hover tooltip, and quick menu to open Home Assistant, view logs, or restart the service/Plex. Closing the tray icon does not stop the background service.

## Features

- **One-click Windows installer (`win-ha-agent-setup.exe`):** Single self-contained native Windows exe (~370 KB). No PowerShell, no zip extraction, no external dependencies. Auto-detects `homeassistant.local`, sets up the service, firewall rule, config permissions, and tray icon, and registers in Windows Settings -> Apps.
- **Pure C17, zero external dependencies:** Statically linked native Win32 x64 binaries (~208 KB service, ~142 KB tray).
- **No MQTT broker needed:** Uses Home Assistant's built-in `rest`, `rest_command`, and `template` integrations via a single YAML package file.
- **Tight LAN security:**
  - Windows Firewall rule restricted to Home Assistant's IP.
  - Service-level IP allowlist (`allowed_ip`) plus constant-time 256-bit Bearer token auth on every endpoint.
  - `config.ini` NTFS permissions restricted to `SYSTEM` and `Administrators` only.
- **Bounded storage:** Log file automatically rotates at 256 KB with 1 backup (512 KB total cap).
- **Home Assistant entities created:**
  - `button.restart_media_center` (clean forced Windows reboot via `InitiateSystemShutdownExW`)
  - `button.restart_plex` (restarts Plex Media Server inside the configured Windows user session)
  - `binary_sensor.media_center_online` (connectivity)
  - `binary_sensor.media_center_plex_running` (running status)
  - `sensor.media_center_last_boot` (UTC timestamp)
  - `sensor.media_center_uptime` (seconds)
  - `sensor.media_center_cpu_load` (%)
  - `sensor.media_center_memory_usage` (%, with `memory_used_gb` and `memory_total_gb` attributes)

---

## Quick Start

### 1. Install on Windows (One-Click)

1. Download **`win-ha-agent-setup.exe`** from the [Releases](https://github.com/bommerts/win-ha-agent/releases/latest) page.
2. Double-click **`win-ha-agent-setup.exe`** and accept the Windows UAC prompt.
3. Confirm the auto-detected **Home Assistant IP** (resolved automatically from `homeassistant.local`) and click **Install**.
4. Click **Copy Home Assistant Command**.

That is it on Windows. The installer extracts the service and tray binaries to `C:\Program Files\MC-HA-Agent\`, generates a random 256-bit Bearer token in `C:\ProgramData\MC-HA-Agent\config.ini`, adds the Windows Firewall rule, starts the `MCHAAgent` Windows Service, launches the taskbar tray icon, and verifies the local `/status` endpoint.

*(Optional scripted install: `windows\install.ps1` is also included for automated/headless deployments.)*

### 2. Install on Home Assistant (One Line)

Open Home Assistant's **Terminal & SSH** add-on, paste the command copied from the Windows installer, and press Enter:

```bash
curl -fsSL https://raw.githubusercontent.com/bommerts/win-ha-agent/main/homeassistant/install.sh | bash -s -- --host <WINDOWS_IP> --port 8765 --token <TOKEN>
```

The script automatically:
1. Tests live HTTP connectivity and authentication against your Windows server.
2. Backs up `secrets.yaml` and saves `mc_agent_authorization`.
3. Writes `/config/packages/mc_control.yaml` with your Windows host IP and port.
4. Runs `ha core check` to validate your configuration.

Then restart Home Assistant Core (`ha core restart` or **Settings -> System -> Restart**).

---

## Uninstalling

**Windows:**
- Open **Settings -> Apps -> Installed apps -> MC Home Assistant Agent -> Uninstall** (or double-click `win-ha-agent-setup.exe` and click **Uninstall**).

**Home Assistant:**
```bash
curl -fsSL https://raw.githubusercontent.com/bommerts/win-ha-agent/main/homeassistant/uninstall.sh | bash
```

---

## HTTP API Reference

All endpoints require `Authorization: Bearer <token>` and a request from `allowed_ip` (or `127.0.0.1`).

| Method | Path | Description |
| :--- | :--- | :--- |
| `GET` | `/status` | Returns JSON with `status`, `hostname`, `plex_running`, `uptime_seconds`, `boot_time`, `cpu_percent`, `memory_percent`, `memory_used_gb`, `memory_total_gb`. |
| `POST` | `/reboot` | Returns `202 Accepted` and triggers a forced Windows reboot after `reboot_delay_sec` (default 3s). |
| `POST` | `/restart-plex` | Stops `Plex Media Server.exe` and `Plex Tuner Service.exe`, then relaunches Plex inside `plex_user`'s desktop session. |

## Building from Source

Requires Visual Studio (or Build Tools for Visual Studio) with the C/C++ x64 workload:

```bat
windows\build.bat
```

Outputs statically linked binaries to `windows\bin\`:
- `win-ha-agent-setup.exe` (one-click GUI installer with embedded binaries)
- `mc-ha-agent.exe` (Windows Service)
- `mc-ha-tray.exe` (Windows system tray companion)

All three compile cleanly in pure C17 with `/TC /std:c17 /MT /O2 /W4 /WX`.

## License

MIT
