# Downstream changes

This fork is the upstream release tag plus the commits on `master` that are not
upstream.

## Changes

- **Pause video while the window is hidden or minimized.** The client sends a new
  control message (`SET_VIDEO_PAUSED`, type 23) on SDL window hidden/minimized and
  shown/restored events. The server then stops the capture and the encoder and
  waits; on resume it starts a new encoding session (about 0.16 s to a new picture
  over Wi-Fi, versus about 1 s for a new scrcpy session). Nothing is captured,
  encoded or sent while paused.

- **`--start-hidden`.** Keeps the window hidden after the first frame, with the
  video paused, until something shows it (a script calling ShowWindow). For a
  session kept ready in the background: no window flash and no focus theft.

- **Audio toggle.** `--audio-paused` starts with audio forwarding off (the device
  keeps playing its audio); MOD+a toggles it (control message `SET_AUDIO_PAUSED`,
  type 24). Audio also pauses while the window is hidden or minimized. While
  paused, the server stops the audio capture (`PausableAudioCapture`), so with the
  default "output" source the device plays normally.

- **Wake and unlock on show.** `--wake-on-show` wakes the device when the window
  is shown, restored or focused; `--unlock-pin-file=FILE` (implies it) also types
  the PIN if the keyguard is locked (control message `WAKE_AND_UNLOCK`, type 25).
  The server does it in-process: wake, `dismissKeyguard`, then it waits for
  SystemUI's "Show primary bouncer" log line (read with `logcat -T now`) plus
  150 ms before injecting the PIN and Enter. The PIN pad shows ~0.3 s after
  dismissKeyguard with the screen on but ~0.5 s or more when waking from doze, so
  a fixed delay typed the PIN too early (the keys were lost). About 0.5-0.8 s from
  show to unlocked. After a failed attempt it makes no other one in the session
  (wrong PINs count toward the lockout).

- **MOD+r holds the rotation.** Upstream re-enables auto-rotation right after
  rotating, so a phone held upright rotates straight back. On the main display,
  the new orientation is now held until the video is paused (window hidden or
  minimized) or the session ends (via `CleanUp`, even on disconnection), and
  auto-rotation is restored only if it was enabled.

- **`--pc-nav-keys`.** Home -> HOME, End -> screen off (locks), Shift+wheel ->
  volume, injected over the control channel (instant, versus ~0.3 s for an
  `adb shell input` per key).

- **`--clipboard-to-device=off|always|unlocked`.** Upstream sends the computer
  clipboard to the device only on Ctrl+v in the window. This sends every computer
  clipboard change (on Windows, the clipboard sequence number polled every
  300 ms, because SDL only reports clipboard changes while its window has the
  focus; changes scrcpy made itself are skipped, and so are contents marked for
  clipboard managers to ignore: `ExcludeClipboardContentFromMonitorProcessing`,
  `CanIncludeInClipboardHistory` or `CanUploadToCloudClipboard`, as set by
  dictation tools and password managers), text only, 0.5 s after the last change, never the same text twice, up
  to the control message limit (~256 KB). With "unlocked", the device keeps only
  the latest text (control message `SET_CLIPBOARD_WHEN_UNLOCKED`, type 26) and
  sets it once the device is unlocked, however it is unlocked (ITrustManager
  isDeviceLocked, as `dumpsys trust` reports it, checked every 500 ms while a
  text is pending; isKeyguardLocked reads false while the screen is dozing).

- **Keyboard follows the computer layout.** `--keyboard-languages=0409:<hash>,...`
  maps Windows language ids to device input method subtypes; on a keyboard
  layout change (SDL_EVENT_KEYMAP_CHANGED), focus or resume, the client sends
  `SET_IME_SUBTYPE` (type 27) and the server sets
  `selected_input_method_subtype`. With `--keyboard=uhid`, Android maps the keys
  with the physical layout chosen for that language (set once per language in
  the device's Physical keyboard settings). Sent 0.4 s after the change, so it
  wins over the device's own language shortcut (Left Alt+Shift).
- **UHID devices only while shown.** The server detaches UHID devices while the
  video is paused and recreates them on resume, so a session kept hidden does not
  look like a permanently attached hardware keyboard (which hides the on-screen
  keyboard). When an unlock is in progress on resume, they are
  recreated only after it ends: a keyboard plugged in at wake delays the PIN pad
  (unlock from sleep ~0.59 s before, ~0.47 s after).

- **Screen off while shown.** `--screen-off-while-shown` turns the device panel
  off when the window is shown (after the unlock, the device stays awake and
  mirrored) and back on when it is hidden, if the device is still awake.

- **Custom title bar (Windows).** `--custom-titlebar` replaces the caption with
  our own bar: minimize, maximize (Windows 11 snap layouts) and close, plus
  toggle buttons for audio, the device screen kept off while shown, and the
  device locked (screen off) when hidden (`--lock-on-hide`). The native frame
  is kept (resize borders, shadow, rounded corners, snapping, DPI changes);
  only the caption area becomes client area, drawn by the renderer. Toggles
  are sent to the server with SET_SHOW_OPTIONS (type 28) and remembered in
  `--toggles-file`.

- **Heartbeat.** The client sends HEARTBEAT (type 29) after 5 s without any
  other control message, and the server exits after 30 s without any message.
  A hidden (paused) session never writes, so it could not notice a dead
  connection; orphaned servers kept their UHID keyboard attached, the next
  session's keyboard then got another descriptor (wrong per-keyboard layout,
  "Physical keyboards configured" notification).

## Build (Windows)

From an MSYS2 UCRT64 shell, with `JAVA_HOME` and `ANDROID_HOME` set:

    OFFICIAL=<official release dir> downstream/build-windows.sh <output dir>

`OFFICIAL` reuses the official release's FFmpeg/SDL/libusb DLLs (same major
versions) instead of copying MSYS2's FFmpeg and its ~140 MB of dependencies.

## Updating to a new upstream release

    pwsh -File downstream\update-windows.ps1

It rebases `master` onto the latest upstream release tag and force-pushes it,
downloads the official Windows release (for its DLLs), builds hidden at
below-normal priority, and deploys into
`D:\Software\Portable\Android-tools\scrcpy\custom` (see the script header for
options). On a rebase conflict it stops: resolve, `git rebase --continue`, and
rerun with `-NoRebase`.
