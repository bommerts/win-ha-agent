# win-ha-agent

A lightweight, zero-dependency replacement for HASS.Agent on Windows media/Plex servers, written in **pure C17** and connected directly to Home Assistant over local HTTP (no MQTT broker required).

## Why this exists

Legacy Windows agents like LAB02 Research HASS.Agent are unmaintained, require an MQTT broker, and often run only as user-session tray apps (meaning Home Assistant cannot reboot the machine if it sits at the Windows login screen).

`win-ha-agent` splits the job cleanly into two tiny native C executables:

1. **`mc-ha-agent.exe` (Windows Service, `LocalSystem`):** Starts automatically at boot before anyone logs in, exposes a locked-down LAN HTTP API, monitors system health and Plex Media Server, and can cleanly reboot Windows or restart Plex inside the desktop user's session.
2. **`mc-ha-tray.exe` (Windows Tray Companion):** Runs in the user's taskbar notification area with a live status icon (green/amber/red), hover tooltip, and quick menu to open Home Assistant, view logs, or restart the service/Plex. Closing the tray icon does not stop the background service.

## Features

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

### 1. Install on Windows

Download the latest release zip from the **Releases** page (or clone this repo and run `windows\build.bat` with Visual Studio Build Tools installed).

Open an **Administrator PowerShell** in the extracted folder and run:

```powershell
.\windows\install.ps1 -HomeAssistantIP 192.168.1.50
```

Optional parameters:
- `-Port 8765` (default: `8765`)
- `-PlexUser admin` (default: current Windows user)
- `-PlexExe "C:\Program Files\Plex\Plex Media Server\Plex Media Server.exe"`
- `-AuthToken "<custom-token>"` (auto-generates a random 256-bit hex token if omitted)
- `-NoTray` (skip installing the system tray companion)

The installer will:
1. Build binaries if not already present in `windows\bin\`.
2. Copy binaries to `C:\Program Files\MC-HA-Agent\`.
3. Create `C:\ProgramData\MC-HA-Agent\config.ini` locked down to `SYSTEM` and `Administrators`.
4. Add an inbound Windows Firewall rule allowing TCP port `8765` only from your Home Assistant IP.
5. Install and start the `MCHAAgent` Windows Service (auto-start with failure recovery).
6. Register and launch the `mc-ha-tray.exe` taskbar icon.
7. Verify `GET /status` locally and print the generated Bearer token for Home Assistant.

### 2. Install on Home Assistant

In Home Assistant's **Terminal & SSH** add-on (or via SSH), copy the `homeassistant/` folder (or download `install.sh` and `packages/mc_control.yaml`) and run:

```bash
bash homeassistant/install.sh --host 192.168.1.100 --token "<TOKEN_FROM_WINDOWS_INSTALLER>"
```

(You can also run `bash homeassistant/install.sh` with no arguments for interactive prompts.)

The installer will:
1. Test live HTTP connectivity and authentication against your Windows machine.
2. Back up `secrets.yaml` and add `mc_agent_authorization`.
3. Write `/config/packages/mc_control.yaml` with your Windows host IP and port.
4. Ensure `packages: !include_dir_named packages` is enabled in `configuration.yaml`.
5. Run `ha core check` to verify the configuration.

Then restart Home Assistant Core (`ha core restart` or **Settings -> System -> Restart**).

---

## Uninstalling

**Windows (Administrator PowerShell):**
```powershell
.\windows\uninstall.ps1
# Add -PurgeData to also delete C:\ProgramData\MC-HA-Agent (config and logs)
```

**Home Assistant:**
```bash
bash homeassistant/uninstall.sh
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

Outputs statically linked binaries to `windows\bin\mc-ha-agent.exe` and `windows\bin\mc-ha-tray.exe`, compiled with `/TC /std:c17 /MT /O2 /W4 /WX`.

## License

MIT
