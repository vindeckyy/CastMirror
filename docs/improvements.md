# Improvements

Known gaps found while running CastMirror on Linux, with what causes them and what a fix would take. These are improvements, not regressions: the app does what its code intends, but the result is not what a user expects.

## The cast does not fill the TV on a 3:2 or 16:10 screen

### What happens

Casting a laptop with a 3:2 panel (for example 2880×1920) to a 16:9 TV shows the picture with black bars on the left and right. A 16:10 screen (1920×1200, 2560×1600) gets thinner bars. There is no setting to make the picture fill the TV.

### Why

The encoder always produces a 16:9 stream (1920×1080 or 1280×720, the resolutions offered to the receiver in the OFFER). `GpuProcessor` (`core/include/castcore/gpu_processor.h`) fits the captured source inside that frame: it scales down to fit, never stretches, never upscales, and pads the rest with black. A 2880×1920 screen therefore becomes a 1620×1080 picture in the middle of a 1920×1080 frame, with 150 px of black on each side.

This is deliberate. Stretching distorts the picture, and cropping hides part of the desktop. But it is the only behaviour available.

### Workarounds today

- **Set the laptop to a 16:9 resolution while casting.** On GNOME, Settings → Displays offers 1920×1080 for a 2880×1920 panel. The TV is then filled with no distortion; the laptop panel shows bars instead. Switch back afterwards.
- **Share a single window sized to 16:9.** Window capture letterboxes the window, not the screen, so a browser or player window with a 16:9 shape fills the TV.

### Proposed improvement

Add a "Picture fit" setting with three modes:

| Mode | Behaviour | Trade-off |
|---|---|---|
| Fit (current default) | Scale to fit, pad with black | Bars on a non-16:9 source |
| Fill | Scale to cover, crop the overflow | Loses the top and bottom (3:2) or sides |
| Stretch | Scale each axis independently | Distorts shapes and text |

Where the change goes:

- `GpuProcessor::Initialize` computes the scaled size and the letterbox offsets. Fill and Stretch only change that geometry (and, for Fill, a source crop rectangle passed to `sws_scale`), so the conversion itself stays the same.
- A new config key needs the four places CONTRIBUTING.md lists for a setting: `config.h` and `config.cc` (load and save), `core/src/c_api.cc` (JSON get and set), and `CastMirrorSettings` in `Services/SettingsService.cs` on Windows.
- UI: a choice under the casting options in the GTK app (`app/gui/cast_tab.cc`) and the WinUI app, plus a translation row for each new string in `app/winui/Strings/translations.tsv`.
- The setting should apply mid-session like the bitrate does, by reinitialising `GpuProcessor` and requesting a key frame, not by restarting the cast.

A further option is to offer the receiver a resolution that matches the source shape (for example 1620×1080), so the TV letterboxes instead of the sender. Whether Chromecast and Google TV receivers accept non-16:9 resolutions in the OFFER is untested and would need checking on real devices (see `docs/DEVICE_MATRIX.md`).

## No way back to the picker after "Remember this selection"

### What happens

On Wayland, GNOME's share dialog has a "Remember this selection" switch. With it on, the next cast reuses the same screen or window without showing the dialog. CastMirror honours that, but it offers no way to pick a different screen or window afterwards: the dialog never shows again, so the switch can never be turned off from it.

### Workaround today

Delete `portal_restore_token` (and `portal_restore_token_kind`) from `~/.config/castmirror/config.json` while CastMirror is closed. The next cast shows the dialog.

### Proposed improvement

A "Choose a different screen or window" action next to the Screen | Window toggle in `app/gui/cast_tab.cc` that clears the stored token for the selected kind. It only needs to clear the two config fields; `display_capture_wayland.cc` already shows the dialog when no token of the requested kind is stored. Hide the action when nothing is remembered for that kind.
