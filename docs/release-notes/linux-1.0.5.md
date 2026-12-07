CastMirror 1.0.5 for Linux fixes casting from a GNOME Wayland desktop: no frames, idle stalls, reconnects that ended the cast, missing window sharing, and the app being killed mid-cast. Thanks to @JoshGalland in [#6](https://github.com/vindeckyy/CastMirror/pull/6).

## Download

| File | Use it for |
|---|---|
| `castmirror_1.0.5_x86_64.deb` | Ubuntu 24.04, Debian 12, and derivatives. Built on Ubuntu 24.04 against FFmpeg 6. |
| `castmirror_1.0.5_debian13_x86_64.deb` | Debian 13 (trixie) and derivatives. Built inside a Debian 13 container against FFmpeg 7. |
| `castmirror_1.0.5_x86_64.rpm` | Fedora and other RPM distributions. Built best-effort on an Ubuntu runner, so treat it as less tested than the .deb. |
| `SHA256SUMS` | Checksums for the packages. |

The two .debs are not interchangeable. Pick the one that matches your distro, or dpkg will refuse to install it for missing FFmpeg libraries.

```bash
sudo apt install ./castmirror_1.0.5_debian13_x86_64.deb   # Debian 13
castmirror-gui              # GTK 4 app
castmirror --device 192.168.0.164 --display 0 --preset High
```

Your TV and PC must be on the same subnet. Control traffic goes to TCP 8009 on the TV, and media goes over UDP to the port the TV returns. `scripts/setup_firewall.sh` opens what is needed.

## Fixes

- Wayland capture asks PipeWire for a frame-rate and size range, so GNOME's variable rate matches and frames arrive instead of the cast sitting on "Connecting".
- A still screen no longer ends the cast. The last frame is re-sent while the desktop is idle, and a dead PipeWire stream stops that re-send so the session can reconnect.
- A reconnect no longer treats the receiver's CLOSE as the user ending the cast. This also applies on Windows.
- Window sharing works on Wayland. The portal source-type probe reads the property, and a restore token is only reused for the kind it was issued for. GNOME's "Remember this selection" switch decides whether the next cast skips the picker.
- The app is no longer killed mid-cast. The PipeWire frame callback runs off the realtime thread, so a large software copy no longer trips the kernel's realtime CPU limit.
- A non-16:9 picture no longer gets a light stripe in the right letterbox bar. This also applies on Windows.

## How it was tested

- CI on the fixes was green before this tag (run 47466724279, all 10 jobs). The release workflow runs the same suite on Ubuntu, in the Debian 13 container, and on Windows before it publishes.
- @JoshGalland verified the Wayland fixes on Ubuntu 26.04 (GNOME, Wayland, 2880x1920) casting to a Chromecast, including window sharing and idle re-sends.

## Known limits

- **Not yet verified on a physical-device matrix.** The Wayland fixes were exercised on one GNOME desktop. KDE and wlroots were not, and there is still no recorded soak matrix.
- This .deb is built without the system tray icon. The tray needs the `ayatana-appindicator-glib` library, which Ubuntu 24.04, the build image, does not package. A build from source on a distribution that has the library gets the tray.
- Cast keeps a playout buffer, so expect about 150 to 400 ms of delay depending on the preset.

## Licence

CastMirror's own source is Apache-2.0. The binaries link FFmpeg with libx264, which is GPL, so the package as a whole is distributed under the GPL. The details and the source offer are in `NOTICE` and `THIRD-PARTY-LICENSES.txt`, installed under `/usr/share/doc/castmirror`.

CastMirror is not affiliated with Google. Chromecast, Google Cast and Google TV are trademarks of Google LLC.
