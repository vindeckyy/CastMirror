CastMirror 1.0.6 for Windows picks up the shared-engine sync fixes. Sound stays with the picture on a long cast, including from an endpoint that is not 48 kHz stereo, and a stalled TV picture recovers within two seconds. The Wayland capture fixes in 1.0.5 are Linux-only. The version shown in the app is now 1.0.6.

## Download

| File | Use it for |
|---|---|
| `CastMirror-Setup-1.0.6-x64.exe` | The installer. Adds a Start menu entry and Windows Firewall rules for private and domain networks. |
| `CastMirror-win-x64.zip` | Portable copy. Run `scripts\setup_firewall.ps1` once from an elevated PowerShell, or allow CastMirror when Windows asks. |
| `SHA256SUMS-windows.txt` | Checksums for both files. |

Needs Windows 10 version 2004 or later, 64-bit. The binaries are not code-signed yet, so SmartScreen will warn on first run: choose **More info**, then **Run anyway**. Compare the file against `SHA256SUMS-windows.txt` first if you want to be sure.

## Fixes

- Audio from a device that is not 48 kHz stereo stays locked to the video clock. The measured rate ignores outlier windows, and a performance-counter timestamp is scaled as a performance counter rather than as a 100 ns tick. Window capture reads `SystemRelativeTime` in the same units. ([2188beb](https://github.com/vindeckyy/CastMirror/commit/2188bebecc076fd3f4d5f57c8365d67415fa7b39))
- Opus timestamps advance by the samples actually encoded, and a video frame keeps the capture instant it was stamped with through the Media Foundation and FFmpeg encoders, so a clock retune cannot walk the sound away from the picture. ([2188beb](https://github.com/vindeckyy/CastMirror/commit/2188bebecc076fd3f4d5f57c8365d67415fa7b39))
- A stalled or desynced picture recovers within two seconds. Encoders emit a recoverable frame every two seconds, and a NACK for a frame that has already left the retransmit cache asks for a new keyframe. The quality governor no longer reconfigures a healthy stream because the scheduler was briefly late. ([2689e07](https://github.com/vindeckyy/CastMirror/commit/2689e07b2fa040ee16064f5f7f8f663c7dba30b3))
- A preset no longer overwrites a playout delay you set by hand. ([2689e07](https://github.com/vindeckyy/CastMirror/commit/2689e07b2fa040ee16064f5f7f8f663c7dba30b3))
- Check for updates understands a `windows-v` or `linux-v` tag. The About dialog, the version footer and the update-check fallback all report 1.0.6. ([df123b2](https://github.com/vindeckyy/CastMirror/commit/df123b2ef8dc069a4a4a155bb076958970bc0f14))

## How it was tested

- CI on the fixes was green before this tag ([run 48835073151](https://github.com/vindeckyy/CastMirror/actions/runs/48835073151), 11 checks, including both Windows jobs). The release workflow runs the Windows native suite before packaging and publishes the installer and portable zip from that build.

## Known limits

- Cast keeps a playout buffer, so expect about 150 to 400 ms of delay depending on the preset. This is not a game-streaming tool.
- Cast receivers accept H.264 and VP8 for mirroring, so there is no HEVC or VP9 option.

## Licence

CastMirror's own source is Apache-2.0. The Windows build includes FFmpeg and libx264, which are GPL, so the download as a whole is distributed under the GPL. The notice and the source offer are in `THIRD-PARTY-LICENSES.txt` inside the download.

CastMirror is not affiliated with Google. Chromecast, Google Cast and Google TV are trademarks of Google LLC.
