> **English** | [简体中文](zh-CN/USER_GUIDE.md)

# nnStream User Guide & FAQ

## 1. Windows Host Installation & Tray Controls

### Installation
Run `nnStream-Host-Setup-<version>-x64.exe` as Administrator:
- **Core (Required)**: Installs `nnstream-host.exe` to `C:\Program Files\nnStream\`, opens inbound Windows Firewall rules (`TCP 48990` / `UDP 48991`), and registers the auto-start `nnStreamService` and system tray app.
- **Virtual Display Driver (Recommended)**: Installs WHQL-signed **ZakoVDD** — ideal for headless PCs or running an independent 4K/5K 120Hz HDR display separate from your physical monitor.
- **Virtual Gamepad Driver (Optional)**: Installs WHQL-signed **ViGEmBus** for virtual Xbox 360 controller passthrough.

### System Tray Status Dot
The bottom-right status dot on the tray icon shows live host state:
- **Green**: Ready and waiting for a Mac client
- **Blue**: Actively streaming
- **Grey**: Host service stopped

Click the tray icon to **Copy Local IP**, **Restore Physical Display Now**, toggle **Start at Boot**, **Restart / Stop Service**, **Open Log File**, or switch **Language / 语言** (`Auto / English / 简体中文`).

### Uninstallation
Uninstall **nnStream Host** from Windows **Settings → Apps → Installed apps**. The uninstaller automatically stops and removes the service, firewall rules, and program files.

---

## 2. macOS Client Setup & Recommended Settings

### Installation & Permissions
1. Open `nnStream-<version>-arm64.dmg` and drag `nnStream.app` into **Applications**.
2. If macOS Gatekeeper blocks the unsigned build, run once in Terminal:
   ```bash
   xattr -cr /Applications/nnStream.app
   ```
3. Allow **Local Network** permission on first connect.
4. All client settings (resolution, FPS, bitrate, FEC, HDR, input toggles, and UI language) are saved automatically. You can switch languages anytime from the top-right globe menu.

### Recommended Settings

| Network Environment | Resolution / FPS | Bitrate | FEC Redundancy |
| :--- | :--- | :--- | :--- |
| Wired 1GbE / 2.5GbE / 10GbE LAN | 4K or 5K @ 120Hz | 150 – 250 Mbps | Light (10%) or Off (0%) |
| Strong Wi-Fi 6E / Wi-Fi 7 | 2K or 4K @ 60–120Hz | 60 – 120 Mbps | Light (10%) – Enhanced (15%) |
| Congested / Noisy Wi-Fi | 1080p or 2K @ 60Hz | 30 – 60 Mbps | Strong (20%) |

---

## 3. Windows Client (Windows → Windows)

Stream a Windows host to another Windows 10/11 PC from a native, dependency-free client.

### Getting it
`nnstream-client.exe` is a standalone portable binary — build it from source on any Windows 10/11 machine with VS 2022: `client-win\build.bat` (see [BUILDING.md](BUILDING.md) → *Windows Client*). No installation required; double-click to launch.

### Connecting
1. Enter the host's LAN IP (click the host's tray icon → **Copy Local IP**).
2. Pick a display mode and stream parameters, then click **Connect**.
3. The stream opens in a maximized window; **Ctrl+Alt+Enter** toggles fullscreen, and the host's keyboard and mouse control the remote desktop right away.

### Display modes
- **Physical primary** (default): the host streams its current monitor; the resolution follows whatever the host's display is set to, and nothing on the host changes. Best for remote work.
- **Virtual display**: requires the host to have the ZakoVDD driver installed. While streaming, the virtual display *replaces* the host's own screens, and you can pick the resolution (1080p / 1440p / 4K) to save bandwidth. On disconnect the host keeps it warm for 5 minutes, then restores its original display.

### Hotkeys (in the stream window)
| Shortcut | Action |
| :--- | :--- |
| `Ctrl+Alt+Home` | Show / hide the overlay menu (resume, fullscreen toggle, disconnect, stats) |
| `Ctrl+Alt+Enter` | Toggle fullscreen / windowed |
| `Esc` | Sent to the **host** (closing remote dialogs, leaving remote fullscreen) |

### Security warning
`nnStream`'s streaming protocol is **not encrypted**. When connecting over the public internet, always go through an encrypted tunnel such as **Tailscale** or **WireGuard**; exposing the ports directly leaks everything on screen and every keystroke you send.

### Reaching a host through an SSH tunnel (TCP media mode)
SSH port forwarding only carries TCP, while nnStream puts video, audio and input on a UDP port by default — so forwarding `48990` alone shows no picture. Tick **TCP media** in the main window (on by default, or pass `--tcp-media`) and everything travels over the TCP control connection itself, so a single forwarded port is enough:

```bash
ssh -o ServerAliveInterval=15 -o ServerAliveCountMax=3 -N -L 48990:127.0.0.1:48990 user@home-host
```
Then connect the client to `127.0.0.1`. This also gives you SSH's encryption for free. The trade-off is TCP retransmission jitter: fine for work, less so for fast motion — keep the bitrate around 10–20 Mbps. The client adapts on its own: the bitrate steps down when frames are dropped and climbs back when the link is clean (never past your setting), and a dropped connection is retried automatically up to 3 times.

- `ServerAliveInterval` keeps the SSH session alive so NAT/firewall idle timeouts cannot cut it; keep it for long sessions.
- Over TCP media, `127.0.0.1` addresses the host on the far side of the tunnel, so keyboard/mouse forwarding stays on (in UDP mode a loopback address still disables forwarding to keep the self-loop test safe).
- FEC parity shards are disabled automatically in this mode (TCP retransmits anyway; FEC would just burn ~10% of the bandwidth), so the FEC selector has no effect.
- Both the host and the client must run a version that supports the mode; with an old host the client reports "host does not support TCP media" instead of connecting.
- The mode is negotiated at connect time and changes nothing when the box is unticked.

### Host firewall recommendation
For tunnel use, the host listens on all interfaces (`0.0.0.0:48990/48991`) while clients only reach it through `sshd`. Restrict `48990/48991` to `127.0.0.1` (or your home subnet) in the host firewall so no other LAN device can reach the unencrypted streaming protocol directly, and prefer key authentication for `sshd`.

### Known limitations
- While fullscreen, `Win` and `Alt+Tab` act on your local PC (taking them to the host is planned).
- HDR (10-bit) and gamepad passthrough are macOS-client-only for now.
- A host serves **one client at a time**; a second client sees a handshake timeout.
- When both machines are the same one (loopback IP), keyboard/mouse forwarding is switched off automatically to prevent an input loop.

### Troubleshooting
- **Handshake timeout**: the host isn't running, the address is wrong, the ports are blocked, or the host is already busy with another client.
- **"No HEVC decoder"**: install the **HEVC Video Extensions** (`Settings → Apps → Optional features → Add`), or your GPU vendor's package.
- **Self-test**: `nnstream-client.exe --headless --host <host-ip> --seconds 5 --keep-active` prints decoder / FPS / bitrate / RTT numbers and a `RESULT: PASS|FAIL` line without opening a window.

---

## 4. Troubleshooting (FAQ)

### Q1: Connection times out from macOS
1. Verify both machines are on the same LAN and the Windows tray icon shows a **green** dot.
2. Check that Windows Firewall (and any third-party security suite) allows `TCP 48990` and `UDP 48991`.
3. On macOS, verify `nnStream` is enabled under **System Settings → Privacy & Security → Local Network**.

### Q2: Port 48990 or 48991 is already in use
Run in an elevated Windows PowerShell to check active bindings or Hyper-V / WSL excluded port ranges:
```powershell
netstat -ano | findstr "48990 48991"
netsh int ipv4 show excludedportrange protocol=tcp
```

### Q3: Physical monitor doesn't wake up immediately after disconnecting
To avoid Windows 11 auto-hide taskbar glitches during quick reconnects, the virtual display stays warm for **5 minutes** before automatically restoring your original display layout. To restore immediately, click the tray icon and choose **Restore Physical Display Now**.

### Q4: Is nnStream safe for anti-cheat games?
Yes. `nnStream` exclusively uses Microsoft WHQL-signed drivers (ZakoVDD and ViGEmBus) and **never requires Windows Test Signing Mode**.

### Q5: Where are log files located?
- **Windows Host**: Click **Open Log File** in the tray menu (`C:\Program Files\nnStream\host.log` and `service.log`).
- **macOS Client**: Click **Stream → Open Log File** in the menu bar (`~/Library/Logs/nnStream/client.log`).

### Q6: My Mac display doesn't support HDR (or colors look washed out)
Simply uncheck **Enable 10-bit HDR** in the macOS client before connecting to switch to standard **SDR mode** — it supports full resolution and refresh rates with accurate colors. If Windows itself does not have HDR enabled (or the GPU only supports 8-bit encoding), the host also falls back to SDR automatically.
