<p align="center">
  <img src="docs/assets/logo.svg" width="72" alt="CastMirror">
</p>

<h1 align="center">CastMirror</h1>

<p align="center">
  Mirror your Windows PC to a Chromecast or Google TV.<br>
  Your whole screen or one window, with sound, and no Chrome.<br>
  <a href="https://github.com/vindeckyy/CastMirror/releases/tag/windows-v1.0.5">Download for Windows</a> ·
  <a href="https://github.com/vindeckyy/CastMirror/releases/tag/linux-v1.0.5">Download for Linux</a> ·
  <a href="https://vindeckyy.github.io/CastMirror/">Docs</a>
</p>

<p align="center">
  <a href="https://github.com/vindeckyy/CastMirror/actions/workflows/ci.yml"><img src="https://github.com/vindeckyy/CastMirror/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <img src="https://img.shields.io/badge/tests-288-2da44e" alt="288 tests">
  <img src="https://img.shields.io/badge/platform-Windows%2010%2B-0078d4" alt="Windows 10 and later">
  <img src="https://img.shields.io/badge/also-Linux-8c93a0" alt="Linux packages also available">
  <img src="https://img.shields.io/badge/license-Apache--2.0-8c93a0" alt="Apache-2.0">
</p>

<p align="center">
  <img src="docs/assets/screenshot-windows-main.png" width="760" alt="CastMirror on Windows: a navigation rail, two Cast devices as cards, and a casting panel with Start casting and the casting options">
</p>

## Install

1. Download `CastMirror-Setup-1.0.5-x64.exe` from the [Windows 1.0.5 release](https://github.com/vindeckyy/CastMirror/releases/tag/windows-v1.0.5) (or the [latest release](https://github.com/vindeckyy/CastMirror/releases/latest)).
2. Run it. The installer adds a Start menu entry and a Windows Firewall rule for private and domain networks, so Windows doesn't stop discovery with a prompt.
3. Turn your TV on, put it on the same Wi-Fi as the PC, and open CastMirror.

A portable `CastMirror-win-x64.zip` is also on the release page. If you use it, run `scripts\setup_firewall.ps1` once from an elevated PowerShell, or allow CastMirror when Windows asks.

CastMirror needs Windows 10 version 2004 or later, 64-bit. Checksums for every download are in `SHA256SUMS-windows.txt`.

## Use it

1. Pick your TV from the device cards on Home, or from the list in the casting panel. If it doesn't appear, press **Refresh** (F5) or use **Add by IP**. **Ctrl+K** searches the list.
2. Under **Casting options**, pick what to share: the entire screen, or one application window. For a window, choose it from the list that appears.
3. Choose a quality preset on the **Cast** page, then press **Start casting** (Ctrl+Enter) or **Cast** on a device card.

While casting you can freeze the picture, mute the TV, watch live FPS, bitrate, round-trip time and packet-loss sparklines, and change the bitrate without restarting. Closing the window keeps the cast running in the tray when the tray icon is enabled. Quit from the tray icon.

| Preset | Use it for | Buffer |
|---|---|---|
| Auto | Most things. Starts at 1080p and adapts to your Wi-Fi. | 200 ms (default) |
| High | A strong 5 GHz link and a TV that can take the bitrate. | 200 ms (default) |
| Balanced | Everyday use over average Wi-Fi. | 200 ms (default) |
| Smooth | Weak Wi-Fi. Drops to 720p. | 200 ms (default) |
| Game | Lowest delay. Keeps resolution fixed. | 150 ms |
| Cinema | Video. Highest bitrate, deepest buffer. | 400 ms |

### Keyboard shortcuts

In the window: **Ctrl+Enter** start or stop, **F5** refresh devices, **Ctrl+K** search devices, **Ctrl+,** settings, **Ctrl+L** logs.

Optional system-wide shortcuts (Settings, Desktop integration, Global shortcuts): **Ctrl+Alt+C** start or stop, **Ctrl+Alt+F** freeze, **Ctrl+Alt+M** mute the TV.

## What it does

- Discovers Cast devices over mDNS. If your router blocks mDNS, an opt-in subnet scan finds them directly.
- Captures a monitor with DXGI Desktop Duplication, or a single window through Windows.Graphics.Capture, at a steady 30 or 60 fps even when nothing on screen changes. Window capture shows the window's own content, so windows in front of it stay out of the picture. If a driver hands back HDR or 10-bit surfaces, they are converted to SDR.
- Captures system audio with WASAPI loopback, follows the default speakers when you switch to headphones, and folds 5.1 and 7.1 down to stereo. You can share one app's sound instead of everything (Settings, Audio, Share audio from), so notifications and other apps stay off the TV.
- Encodes H.264 on the GPU through Media Foundation and falls back to x264 on the CPU when the GPU encoder doesn't produce frames (the CLI also supports VP8 via `--codec vp8`). Audio is Opus.
- Sends the same encrypted Cast RTP stream Chrome's "Cast screen" uses. The control connection is TLS on port 8009, and each device proves its identity against the Cast root certificates.
- Adapts bitrate and resolution to packet loss and round-trip time, and reconnects after a dropped connection, a sleep or a Wi-Fi change. You choose how long it keeps trying.
- Runs a single instance. Starting it again brings the running window forward.
- Optional: system tray icon and close-to-tray, start hidden in the tray at sign-in, desktop notifications, Light, Dark or System theme, and a built-in capture/encoder/audio/network self-test (Settings, Diagnostics, Run self-test).
- Speaks English, Spanish, German and French, following your Windows display language. The translations are unreviewed machine translations, so corrections are welcome. To try one, set `CASTMIRROR_LANG=de` before starting the app.

## Privacy

CastMirror talks to your TV over your local network and to nothing else. It has no telemetry and no account. It contacts GitHub only when you press **Check for updates** in About. Logs and settings stay in `%APPDATA%\CastMirror` (or `CASTMIRROR_CONFIG_DIR`). **Logs, Copy for bug report** masks the last part of every IP address before it reaches your clipboard.

## When something goes wrong

- **No devices found.** Check the PC and TV are on the same network, and that the network isn't a guest or "client isolation" network. Then try **Settings, Device discovery, Scan the network for TVs**.
- **Windows asked about the firewall.** Choose **Allow** for private networks. The installer normally does this for you.
- **The picture glitches or stutters.** Lower the preset to Balanced or Smooth, or turn on **Force software encode**.
- **Check your hardware path.** Open **Settings, Diagnostics, Run self-test** to verify display capture, encoder, audio loopback and UDP sockets.
- **CastMirror crashed.** It saves a crash file in `%APPDATA%\CastMirror\crashes` and tells you next launch. The file holds a copy of the program's memory, so share it only if you're comfortable with that.
- **Anything else.** Open **Logs**, press **Copy for bug report**, and paste it into an [issue](https://github.com/vindeckyy/CastMirror/issues).

## Build from source

Windows build steps, including the MSYS2 packages and the .NET SDK, are in [docs/building.md](docs/building.md). In short:

```bat
build-all.bat                                  :: native core + WinUI app
dotnet test tests\winui\CastMirror.Tests.csproj :: .NET client unit tests
package.ps1                                    :: tests, self-contained publish, licence checks
```

Architecture notes are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), the Cast protocol details in [docs/protocol.md](docs/protocol.md), test results (<!-- testcount -->288<!-- /testcount --> cases) in [docs/TEST_REPORT.md](docs/TEST_REPORT.md), and device test results in [docs/DEVICE_MATRIX.md](docs/DEVICE_MATRIX.md). Contributions are welcome; see [CONTRIBUTING.md](CONTRIBUTING.md).

## What it isn't

- Not a Chrome or CEF wrapper.
- Not a game-streaming tool like Sunshine or Moonlight. Cast keeps a playout buffer, so expect about 150 to 400 ms of delay depending on the preset.
- Not affiliated with Google. Chromecast, Google Cast and Google TV are trademarks of Google LLC.

## Linux

The same `castcore` engine builds on Linux with a GTK 4 app (`castmirror-gui`) and an interactive/flag CLI (`castmirror`). It has its own release, [`linux-v1.0.5`](https://github.com/vindeckyy/CastMirror/releases/tag/linux-v1.0.5), with `.deb` and `.rpm` packages:

```bash
sudo apt install ./castmirror_1.0.5_x86_64.deb           # Ubuntu 24.04 and derivatives
sudo apt install ./castmirror_1.0.5_debian13_x86_64.deb  # Debian 13 (trixie)
castmirror-gui
```

An RPM (`castmirror_1.0.5_x86_64.rpm`) is also attached to the release on a best-effort basis, with checksums for all Linux packages in `SHA256SUMS`.

The two `.deb` files are not interchangeable: each is built on its own distro, because the binaries link that distro's FFmpeg sonames (FFmpeg 6 on Ubuntu 24.04, FFmpeg 7 on Debian 13). Installing the Ubuntu package on Debian 13 fails on `libavcodec60` / `libavutil58` / `libswscale7`, which do not exist there.

Capture works on X11 and, through the desktop portal, on Wayland. Video is VAAPI H.264 with an x264 fallback (or VP8 via `castmirror --codec vp8`), and sound comes from the PulseAudio or PipeWire default sink. The Windows app is the primary product and Linux gets fixes rather than features. The Wayland fixes in 1.0.5 were exercised on a GNOME desktop by @JoshGalland ([#6](https://github.com/vindeckyy/CastMirror/pull/6)). Build steps are in [docs/building.md](docs/building.md), and manpages are included as [`app/castmirror.1`](app/castmirror.1) and [`app/castmirror-gui.1`](app/castmirror-gui.1).

## Licence

CastMirror's source is Apache-2.0 (see [LICENSE](LICENSE)). The Windows binaries include FFmpeg and libx264, which are GPL, so the download as a whole is distributed under the GPL. The details and the source offer are in [THIRD-PARTY-LICENSES.txt](THIRD-PARTY-LICENSES.txt).
