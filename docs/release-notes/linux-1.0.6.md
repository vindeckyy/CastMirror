CastMirror 1.0.6 for Linux keeps picture and sound together on a long cast, and a stalled TV picture recovers in a couple of seconds instead of sitting frozen. This is a fix release. Nothing new was added.

## Download

| File | Use it for |
|---|---|
| `castmirror_1.0.6_x86_64.deb` | Ubuntu 24.04, Debian 12, and derivatives. Built on Ubuntu 24.04 against FFmpeg 6. |
| `castmirror_1.0.6_debian13_x86_64.deb` | Debian 13 (trixie) and derivatives. Built inside a Debian 13 container against FFmpeg 7. |
| `castmirror_1.0.6_x86_64.rpm` | Fedora and other RPM distributions. Built best-effort on an Ubuntu runner, so treat it as less tested than the .deb. |
| `SHA256SUMS` | Checksums for the packages. |

The two .debs are not interchangeable. Pick the one that matches your distro, or dpkg will refuse to install it for missing FFmpeg libraries.

```bash
sudo apt install ./castmirror_1.0.6_debian13_x86_64.deb   # Debian 13
castmirror-gui              # GTK 4 app
castmirror --device 192.168.0.164 --display 0 --preset High
```

Your TV and PC must be on the same subnet. Control traffic goes to TCP 8009 on the TV, and media goes over UDP to the port the TV returns. `scripts/setup_firewall.sh` opens what is needed.

## Fixes

- Linux audio stays with the picture when the sound card is not exactly 48 kHz. The PulseAudio timeline measures the delivered rate against the monotonic clock over a 25 second window that ignores stalls, and retunes its step without jumping the next timestamp. A gap in the monitor stream is sent as silence instead of being skipped, which used to pull the sound ahead of the picture. A Bluetooth or network sink with more than 250 ms of latency no longer anchors the first frame to "now". ([2689e07](https://github.com/vindeckyy/CastMirror/commit/2689e07b2fa040ee16064f5f7f8f663c7dba30b3))
- Switching the default sink during a cast, or a PulseAudio quantum boundary, no longer slips that clock or stalls capture. ([2188beb](https://github.com/vindeckyy/CastMirror/commit/2188bebecc076fd3f4d5f57c8365d67415fa7b39))
- A stalled or desynced picture recovers within two seconds. Encoders emit a recoverable frame every two seconds, and a NACK for a frame that has left the retransmit cache asks for a new keyframe. Previously one bad reference could freeze the TV for almost three minutes. The quality governor also stops reconfiguring the live stream on ordinary scheduler noise: it waits for three sustained overruns, and a resolution the machine cannot hold becomes a ceiling for that session. ([2689e07](https://github.com/vindeckyy/CastMirror/commit/2689e07b2fa040ee16064f5f7f8f663c7dba30b3))
- An adaptive drop to 30 fps now captures at 30 fps on X11. The pacer used to stay at 60 while the encoder claimed 30, and it used to spin on `yield()` for the rest of every frame period. It now sleeps until the next tick. ([2689e07](https://github.com/vindeckyy/CastMirror/commit/2689e07b2fa040ee16064f5f7f8f663c7dba30b3))
- The offer's `maxBitRate` is the session's real bitrate cap, not only the preset's starting rate. On Fedora, where the encoder is libopenh264, a bitrate change reopens the encoder so the new rate takes effect. ([2689e07](https://github.com/vindeckyy/CastMirror/commit/2689e07b2fa040ee16064f5f7f8f663c7dba30b3), [8832ba3](https://github.com/vindeckyy/CastMirror/commit/8832ba39d49f311ba5ea290ce2f7e559a0596b98))
- "Mute computer speakers while streaming" is disabled. The PulseAudio monitor is tapped after the sink volume, so muting the speakers would mute the TV as well. Use Mute TV on the Live tab. ([2188beb](https://github.com/vindeckyy/CastMirror/commit/2188bebecc076fd3f4d5f57c8365d67415fa7b39))
- A preset no longer overwrites a playout delay you set by hand, and `castmirror` cast-to-last keeps `--preset`, `--bitrate` and `--codec`. Starting a cast while the previous one is still stopping no longer opens a Wayland screen-share prompt. ([2689e07](https://github.com/vindeckyy/CastMirror/commit/2689e07b2fa040ee16064f5f7f8f663c7dba30b3))

## How it was tested

- CI on the fixes was green before this tag ([run 48835073151](https://github.com/vindeckyy/CastMirror/actions/runs/48835073151), 11 checks). The release workflow runs the same suite on Ubuntu, in the Debian 13 container, and on Windows before it publishes.
- Sample-clock, PulseAudio gap, sink-latency, keyframe-recovery and X11 pacer behaviour are covered by the native suite, including the live PulseAudio backend test.

## Known limits

- This .deb is built without the system tray icon. The tray needs the `ayatana-appindicator-glib` library, which Ubuntu 24.04, the build image, does not package. A build from source on a distribution that has the library gets the tray.
- Cast keeps a playout buffer, so expect about 150 to 400 ms of delay depending on the preset.

## Licence

CastMirror's own source is Apache-2.0. The binaries link FFmpeg with libx264, which is GPL, so the package as a whole is distributed under the GPL. The details and the source offer are in `NOTICE` and `THIRD-PARTY-LICENSES.txt`, installed under `/usr/share/doc/castmirror`.

CastMirror is not affiliated with Google. Chromecast, Google Cast and Google TV are trademarks of Google LLC.
