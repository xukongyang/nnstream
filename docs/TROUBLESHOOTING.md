> **简体中文** | [简体中文版](zh-CN/TROUBLESHOOTING.md)

# nnStream Troubleshooting Notes

Known issues, root causes and diagnostics. Dates are confirmation/fix dates. See the Chinese
version for the full running notes; the entries below mirror its structure.

## Diagnostics

| Target | How |
|---|---|
| Client log | `%TEMP%\nnstream-client.log` (GUI-subsystem printf may vanish; headless reports land here too) |
| Host worker log | `host.log` in the **install directory** (default `C:\Program Files\nnStream\`) |
| Service log | `service.log` in the same directory |
| Headless probe | `nnstream-client.exe --headless --connect <addr> --tcp-media --codec <h264\|hevc|av1> --seconds 10 [--keep-active] --port N` |
| Port reachability | `powershell Test-NetConnection <addr> -Port 48990` |
| Parallel host instance | `nnstream-host.exe --console --port 48992` |

Always verify `dist\*.exe` timestamps when installing repeatedly — an outdated copy reproduces
already-fixed issues.

## Fixed (2026-11-30)

- **H.264 black screen, zero frames decoded** — wire codec tag hardcoded HEVC (fa74295).
- **Still-desktop first-frame white screen (up to ~60 s)** — capture timeout returns the cached
  frame (ebfff5d); cache survives across connections (598cbf3); idle warm-up thread (d138d0d).
- **Click result never shown** — the pacer dropped the final stable frame of an interaction;
  still-iteration now flushes it (d138d0d).
- **ServerError reconnect loop** — host-refused losses no longer auto-reconnect (b198967).
- **AV1 on unsupported GPUs** — clean ServerError with a reason instead of a black screen.
- **Empty GUI combo boxes** — dialog templates cannot carry items; filled in code.

## Known limitations / open

- **Alder Lake-N iGPU: ~10 Hz 4K desktop composition** (`did=0xB0A0`). All software stages are
  healthy; the bottleneck is DWM composition itself. Candidates (unverified): drop the host
  display to 1080p, or install the virtual display driver (full 0.2.4 setup) and stream the
  1080p virtual display. H.264 vs HEVC makes no perceptible difference on this hardware.
- **Test address 192.168.1.198 is a TCP-only port mapping of 192.168.1.128** — UDP 48991 is not
  mapped, so UDP media mode can never work against 198. TCP media is unaffected.
- **Parallel remote software** steals focus on the client side (forwarding auto-disabled; see
  `foreground taken by class='RustdeskMultiWindow'` in the log) and can trigger WTS session
  changes on the host side (worker restarts). Close other remote tools while streaming.
- **Service-mode injection startup timing** — when the service starts before user logon, input
  injection may silently fail (video fine, input dead); restarting `nnStreamService` fixes it.
  Root cause: the injection thread (TCP recv loop) never attaches to the interactive desktop,
  unlike the capture path. Not yet fixed.
- **Worker-restart first cache build** — the warm-up thread covers a running worker; the very
  first connection after a worker restart on a fully still desktop may still wait for the first
  desktop change. Candidate: synthesize a placeholder frame or GDI-capture fallback.

## Notes

- Headless PASS requires ≥10 fps; still-desktop probes fail by design, use `--keep-active`.
- `timing:` in the headless report separates encoder-side stalls (`host_encode_ms`) from
  link/desktop-update stalls (`p95_frame_interval_ms`).
- A wedged client process holds the exe (LNK1104) — taskkill before rebuilding.
