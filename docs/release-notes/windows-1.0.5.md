CastMirror 1.0.5 for Windows picks up the shared-engine fixes from [#6](https://github.com/vindeckyy/CastMirror/pull/6) (thanks @JoshGalland). A reconnect no longer ends the cast on its own, and a non-16:9 picture no longer shows a light stripe in the letterbox bar. The Wayland capture fixes in that change are Linux-only. The version shown in the app is now 1.0.5.

## Download

| File | Use it for |
|---|---|
| `CastMirror-Setup-1.0.5-x64.exe` | The installer. Adds a Start menu entry and Windows Firewall rules for private and domain networks. |
| `CastMirror-win-x64.zip` | Portable copy. Run `scripts\setup_firewall.ps1` once from an elevated PowerShell, or allow CastMirror when Windows asks. |
| `SHA256SUMS-windows.txt` | Checksums for both files. |

Needs Windows 10 version 2004 or later, 64-bit. The binaries are not code-signed yet, so SmartScreen will warn on first run: choose **More info**, then **Run anyway**. Compare the file against `SHA256SUMS-windows.txt` first if you want to be sure.

## Fixes

- A stall-triggered reconnect no longer ends the cast when the receiver closes the mirroring app. That CLOSE is ignored while a reconnect is in progress.
- A light stripe no longer appears in the right letterbox bar when the shared screen or window is not 16:9. The bar is repainted after every scale.
- The About dialog, the version footer and the update-check fallback all report 1.0.5.

## How it was tested

- CI on the fixes was green before this tag (run 47466724279, all 10 jobs). The release workflow runs the Windows native suite before packaging and publishes the installer and portable zip from that build.
- The letterbox fix is covered by `GpuProcessorTest.RightBarStaysBlackWhenFitWidthIsNotABlockMultiple`.

## Known limits

- **Not yet verified on a physical-device matrix.** The Windows app was not exercised on a live desktop for this release, so if you try it on a real TV, a report in an issue is welcome.
- Cast keeps a playout buffer, so expect about 150 to 400 ms of delay depending on the preset. This is not a game-streaming tool.
- Cast receivers accept H.264 and VP8 for mirroring, so there is no HEVC or VP9 option.

## Licence

CastMirror's own source is Apache-2.0. The Windows build includes FFmpeg and libx264, which are GPL, so the download as a whole is distributed under the GPL. The notice and the source offer are in `THIRD-PARTY-LICENSES.txt` inside the download.

CastMirror is not affiliated with Google. Chromecast, Google Cast and Google TV are trademarks of Google LLC.
