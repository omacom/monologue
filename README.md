# Monologue

A simple webcam recorder for Omarchy. Choose your camera and microphone once, then press **Space** to record. Press again to pause or resume the same take. Stop the take and it opens right away in a built-in editor: trim either end, cut ranges out of the middle, then **Save**.

- Remembers camera and microphone by device ID; missing inputs never silently switch.
- Automatically selects the camera's maximum advertised video resolution, preferring 30 fps at that resolution. A mode slower than 15 fps is skipped when a smoother one exists, so a still-size listing cannot outrank the video mode. Preview preserves the whole frame.
- Live microphone meter with peak hold and clipping indication, including while paused. No microphone playback through your speakers.
- Explicit No audio option for silent recordings.
- Mirrors the live preview, the way Zoom and FaceTime do, so you move as in a mirror; the recording keeps the camera's true picture, so text reads correctly. The toggle sits at the bottom right (or press M) and is remembered.
- Live Omarchy accent syncing, including theme symlink switches. Controls and dialogs follow Hyprland's active corner rounding, including personal overrides. The chrome is light or dark with the theme, while the camera picture stays framed in black; a yellow fallback follows Omacut, and button foregrounds adapt for contrast.
- Follows the language picked under Omarchy's Setup > Language, live, including right-to-left layout. Every visible string goes through `qsTr()` or `tr()`; see [Translations](#translations).
- Built-in editing: split the take into clips on an Omacut-style filmstrip, trim each clip with its handles, see where you paused, and undo. Edits never touch the original.
- H.264 MP4 with AAC audio, retained originals, and atomic Save.

## Build and run

Install a C++17 compiler, `cmake`, `make`, `qt6-base`, `qt6-declarative`, `qt6-multimedia` (Qt 6.8 or newer) with its FFmpeg backend `qt6-multimedia-ffmpeg`, `libpulse`, `libjpeg-turbo`, and `ffmpeg`; omarchy-pkgs' PKGBUILD is the full list. Microphone capture requires a PulseAudio-compatible server, such as PipeWire-Pulse on Omarchy. Then:

```sh
./bin/build
./build/monologue
```

The save dialog requires `xdg-desktop-portal` and your desktop's portal backend. Monologue uses Qt's FFmpeg multimedia backend for timestamped capture; the binary selects it automatically.

Monologue is packaged in [omarchy-pkgs](https://github.com/omacom/omarchy-pkgs/tree/master/pkgbuilds/monologue), whose PKGBUILD is also the list of dependencies CI installs.

## Translations

Each of Omarchy's 49 other languages has a catalog, `src/i18n/<code>.json`, a flat JSON object from English text to its translation, compiled in through `src/resources.qrc`. A string a catalog lacks shows in English.

A pull request only touches English: wrap the text in `qsTr()` (QML), `tr()` (C++) or `QCoreApplication::translate("media", …)` (free functions), with `%1` placeholders rather than a sentence glued together, and add it to `src/i18n/en.json` as itself. A test keeps that list in step with the sources.

The `Sync translations` workflow (`.github/workflows/i18n-sync.yml`) fills in the rest, the way Folio's, Signed's and Hype's do: when `en.json` changes on `master`, daily, and on demand. It needs two Actions secrets, `MUSE_API_KEY` for the translation runners and `I18N_SYNC_TOKEN`, a fine-grained token with Contents and Pull requests write access here, for the pull request it opens and merges. The brief for translators, people too, is `BRIEF` in `scripts/i18n-sync.py`.

A dialog button's underlined letter, as in `<u>D</u>iscard`, is also its key, so a translation keeps that letter: inside the word if it is there, otherwise after it, as in `Kassér (<u>D</u>)`.

## Shortcuts

| Key | Action |
| --- | --- |
| Space | Record / pause / resume; play / pause while editing |
| Enter or Ctrl+Enter | Stop the take and edit it |
| Esc | Confirm discarding the clip and start over |
| M | Mirror the preview, or stop (the recording is never mirrored) |
| Q, Ctrl+Q, or Ctrl+W | Quit (asks first if the take is still recording or unsaved) |
| ? or F1 | Keyboard help |

Dialogs answer to their underlined letters, alone or with Alt. Tab and the arrow keys move between the choices, Enter picks one, and Esc cancels.

The shutter button records and stops; the round button beside it pauses and resumes.

While editing, the timeline shows your take as one or more clips, each framed with a handle at both ends. Whatever falls outside every clip is cut.

- **Double-click a clip** to split it there. Splits catch on pause marks.
- **Drag a handle** to trim that clip. Dragging the handles at a split apart removes the part between them.
- **Double-click a gap**, or the line between two touching clips, to join them again.
- **Hover a clip** and click its **×** to remove it.

Handles catch on pause marks, neighbouring clips, and the playhead. Playback plays the clips in order and skips the gaps.

| Key | Action |
| --- | --- |
| Left / Right | Move the playhead 1 second (Shift: 5 s, Alt: 0.2 s) |
| [ / ] | Jump to the previous / next pause or clip edge |
| S | Split the clip at the playhead |
| X, Delete | Remove the clip under the playhead; in a gap, restore it |
| Ctrl+Space / Ctrl+Shift+Space | Move the start / end of the clip under the playhead to the playhead |
| Ctrl+Z / Ctrl+Shift+Z | Undo / redo |
| Z | Zoom to the clip under the playhead; again to zoom out |
| Ctrl+S | Save |

## Storage and settings

Takes are recorded into the application's XDG data directory, normally `~/.local/share/omacom/monologue/recordings/`, one folder per take. Saving an unedited clip copies the original without re-encoding; an edited clip is re-encoded from its clips (H.264 CRF 18, AAC) into a hidden temporary file beside the destination, then renamed into place. Saving into Monologue's own recordings folder is refused.

A take lives only as long as you're working on it: starting a new recording or quitting deletes it. If you haven't saved it since your last change, Monologue asks first, and offers to save. If Monologue is killed or crashes with a take open, the next launch reopens that take in the editor if it was last written less than an hour ago (its edits and pause marks are not kept); an older one is deleted. A take that can't be played back is deleted. Each take holds a lock while in use, so a second Monologue window never mistakes it for an interrupted one.

Device IDs and the last save directory live in the application's Qt settings, normally `~/.config/omacom/monologue.conf`. The theme is read from `~/.local/state/omarchy/current/theme/colors.toml`, as in Omacut. No Omarchy config is changed.

A disconnected source or encoder error stops the take and preserves its files. An unfinalized MP4 after a crash or power loss may not be playable. Maximum resolution is never silently reduced: if the device or encoder cannot sustain it, Monologue reports the problem.

## Development and validation

```sh
./bin/test
```

Tests cover format ranking, pause timing, PCM levels, atomic saving, the edit model, undo, reopening an interrupted take, take deletion and locking, filmstrip generation, edited exports (duration and content on both sides of a cut), the first frame showing on entering the editor, theme file changes and symlink swaps, actual H.264/AAC encoding and decoding, and native QML keyboard/layout behavior with simulated sources. They run offscreen under ctest, so arguments go to ctest (`./bin/test -R ui` runs only the QML tests), and do not activate a camera or microphone. The capture-independent backend uses an injected file picker for save and recovery tests. The QML tests write inspection screenshots to `/tmp/monologue-ui-*.png`.

The recording engine forwards native camera frames and one shared microphone PCM stream to timestamped Qt inputs. Microphone timestamps account for the audio server's measured capture latency, including buffered samples. The writer removes paused intervals by capture time and accepts delayed samples from before Pause or Finish. Finish briefly waits for those samples before closing the recording. Qt's audio encoder counts samples, so the writer pads genuine capture gaps and trims overlaps to maintain the common timeline. Preview and metering remain live while paused. Finish remuxes the MP4 without re-encoding to normalize packet durations and put playback metadata at the front of the file.

A synchronization regression test encodes and decodes matching flashes and audio clicks with delayed delivery, including events just before Pause and Finish. It checks event alignment within 10 ms, rather than only comparing stream durations.

Run `./bin/test-camera` explicitly for a short real camera/microphone recording with a pause and resume. It uses separate `monologue-camera-check` settings and storage, and retains its output for inspection. It is never run by `bin/test`.

A real-camera check is still needed for each device/backend combination, particularly maximum-resolution throughput and synchronization over long takes. Short 1920 × 1080 and 3840 × 2160 hardware checks passed on this machine; they do not establish physical lip sync or sustained throughput.

## License

MIT. The portal file picker, theme-watching approach, and filmstrip trimming interface derive from [Omacut](https://github.com/omacom-io/omacut), copyright David Heinemeier Hansson; attribution is retained in [LICENSE](LICENSE).
