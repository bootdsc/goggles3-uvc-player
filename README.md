# Goggles3 UVC Player

Put a USB video feed full-screen on the DJI Goggles 3 panels, through the goggles'
own display path. Plug in a USB HDMI capture card (or any UVC device), and its picture
fills both eyes. Unplug it, and the stock view comes back.

Any **UVC** device works, not only HDMI capture cards: a webcam, or the UVC output
that newer analog-video receiver modules (Walksnail, Caddx, HDZero) expose. The goggles'
kernel has no `uvcvideo` driver available to apps, so this player speaks UVC itself over
raw usbfs, decodes the stream, and feeds DJI's video renderer from an ordinary process.

> **Hardware.** This has been built and run only on a Goggles 3 **development-firmware**
> unit with root (the firmware that ships on retail *display* units). It uses DJI's own
> renderer and the rooted shell. Whether it runs unchanged on consumer firmware is not yet
> established. See [Portability](#portability).

## Tested devices

Three different UVC devices, none of which needed a code change:

| Device | Kind | VID:PID | Stream | Result |
|---|---|---|---|---|
| MacroSilicon MS2109 USB HDMI capture card | HDMI capture | `534d:2109` | MJPEG 1280x720 at 60 (also 1280x720 at 30) | the reference device; at 720p30: 30.0 fps in, 30.0 shown, 0 dropped |
| 8MP USB Camera (generic webcam) | webcam | `32e4:8430` | MJPEG 1280x720 | 24.6 fps in (what the camera sends), all shown, 0 dropped; clean picture, no flicker or glitches seen |
| Arducam B0592 (OV9281, mono global shutter) | camera | `0c45:6366` | MJPEG 1280x720 at 100 | 100.9 fps in, 97.1 shown; sharp picture |

Both cameras feel noticeably more immediate than the HDMI card path, and than the goggles'
own camera pass-through. That's by eye only, not a measurement. `hdmiin list` prints every
mode a device offers. If you try another device, a report with that output is welcome.

## What it does

- Once started, finds the UVC device on the USB-C port and shows it full-screen in both eyes:
  both eyes are switched to the input's resolution and get the same unscaled picture.
- Nothing starts on its own when a card is plugged in: you start it (triple-tap BACK, or
  `hdmi.sh on`), so it never takes over the screens when you do not want it.
- Corrects the colour range: capture cards send full-range JPEG, the goggles' video plane
  expects BT.601 limited range, so an uncorrected picture is too contrasty and oversaturated.
- A settings menu on the joystick: brightness, contrast, saturation, white balance
  (warm / neutral / cool), and the boot tune (AUTO, OFF, CHIME, PINK, WOO).
- A short start-up splash (built in, or your own: see [Splash](#splash)).
- Starts only from a triple-tap (or `hdmi.sh on`). If the card leaves the bus (unplugged, or the
  screens sleep when you take the goggles off) and is back within 5 seconds, the picture
  restarts by itself (a short dropout or a loose plug). Gone longer, HDMI mode ends and the
  stock UI returns; triple-tap again. To stop the screens sleeping, see `hdmi.sh awake`.
- Decodes MJPEG in software (own baseline-JPEG decoder, no library), or converts YUY2.
- All state and logs stay in RAM. The only write to flash is the picture settings file, and
  only when the menu closes after a change.

### Button control

- **Triple-tap BACK**: toggle the UVC player on/off (exit to the stock background).
  **Starting takes about 15 seconds** before the splash and picture appear, with nothing on
  screen to show it is working. Triple-tap once and wait; a second triple-tap turns it off.
- **Double-tap BACK**: the analog/live view (handled by the pass-through tool); ignored while
  the UVC player is on, so the two never fight over the video planes.
- **Known limitation:** you cannot go straight from the UVC player to the pass-through
  cameras, or from the camera view to the UVC player (it fails back to the home screen).
  Go back to the home screen first, then open the other one. Fixes welcome.
- **Both eyes, same picture, no scaling:** the player switches both eyes to the input's own
  timing (720p in: 1280x720 on both; 1080p in: 1920x1080 on both), the way the camera view
  does, and puts the goggles' own timings back when it stops. At 720p the goggles' date/uptime
  readout is not shown.
- **Joystick** (while the player runs): UP / DOWN opens the settings menu and moves between
  rows, LEFT / RIGHT changes the value. It closes after 4 s without a key.

## How it works

- Finds the first UVC video-streaming interface from `/dev/bus/usb`, takes it from the
  built-in `uvcvideo` driver (`USBDEVFS_DISCONNECT`), negotiates a format, and reads the
  isochronous (or bulk) stream itself.
- Assembles UVC payloads into frames and decodes MJPEG to NV12 with `jpgdec.c` (Annex K
  default tables, restart markers, 4:2:2 / 4:2:0 / 4:4:4). Multi-threaded, frames kept in
  order, the oldest waiting frame dropped if decode falls behind.
- Sets both eyes' display timing to the input's resolution (`duss_hal_display_timing_set`,
  res 1901 = 1280x720, 2011 = 1920x1080), keeps the originals in `/tmp/hdmi/timing_orig` and
  restores them on stop (`hdmiin timing restore` does it by hand). Then applies the colour
  tables and renders the same picture through `OMX.dji.iv_renderer.yuv.liveview` on both eyes. If an eye's timing changes while running,
  the player exits with code 7 and the supervisor restarts it at the new size.

See [NOTES.md](NOTES.md) for the detailed device findings (USB-C role control, media-server
workmode, UI-layer hide, the MS2109 mode list).

## Build

You need an Android NDK clang and the two DJI runtime libraries from your own goggles.
The DJI libraries are proprietary and are **not** distributed here.

```sh
# pull the two libs from your goggles once (paths may be /system/lib64 or /vendor/lib64)
adb pull /system/lib64/libOmxCore.so   ./djilibs/
adb pull /system/lib64/libduml_hal.so  ./djilibs/
```

Point the build at the NDK and that directory, either by environment variable or a local
`build.env` (gitignored):

```sh
# build.env
NDK_BIN=/path/to/ndk/toolchains/llvm/prebuilt/<host>/bin
DJI_LIBS=/path/to/djilibs
```

```sh
sh build.sh      # produces ./hdmiin (aarch64, Android API 28) from hdmiin.c jpgdec.c picture.c
```

The OpenMAX IL headers are bundled under `include/` (Khronos, MIT-style; see NOTICE).

## Install

Everything the player needs is in this repo, ready built; you do not need to build anything
or install any other project.

1. Goggles 3 on USB, with a root adb shell (`adb shell id -u` prints `0`).
2. Windows: run **`INSTALL.cmd`**. Linux/macOS: the same steps by hand, below.
3. Reboot the goggles once (the UI layer loads at boot).
4. Plug in the capture card, triple-tap BACK, wait about 15 seconds.

What it installs:

| From `goggles/` | To | What it is |
|---|---|---|
| `hdmi/hdmiin` | `/data/local/tmp/g3/hdmi/hdmiin` | the player |
| `../hdmi.sh` | `/data/local/tmp/g3/hdmi.sh` | on/off supervisor |
| `boot/g3btn` | `/data/local/tmp/g3/g3btn` | button daemon: triple-tap BACK = player, double-tap = camera pass-through |
| `boot/boot.sh`, `boot/boot.d/` | `/data/local/tmp/g3/` | boot service: starts the button daemon after every boot |
| `boot/g3boot.rc` | `/system/etc/init/g3boot.rc` | the boot hook (by `install.sh`) |
| `vst/vst_ui.so` | `/data/local/tmp/vst/vst_ui.so` | UI layer, preloaded into the DJI UI: hides its layers for the player, face-sensor hold, pass-through switch |
| `vst/vstctl` | `/data/local/tmp/vst/vstctl` | media-server workmode switch (frees the left eye's video plane) |

`install.sh` is the only step that writes to `/system`: it adds `g3boot.rc` and one
`setenv LD_PRELOAD /data/local/tmp/vst/vst_ui.so` line to `/system/etc/init/dji_glasses.rc`,
after saving the original to `/data/local/tmp/g3/backup/`. **Undo:** `adb shell sh
/data/local/tmp/g3/rollback.sh`, then reboot. You change `/system` on your own goggles at
your own risk.

The same boot hook, button daemon and UI layer are used by the
[Goggles 3 Video Passthrough APP](https://github.com/bootdsc/Goggles-3-Video-Passthrough-APP),
at the same paths. The copies here are newer (triple-tap, `setwm`, the UI-layer hide), so if
you use both, install that one first and this one last.

Sources of everything ready built here: `hdmiin.c` (+ `build.sh`), `goggles/boot/g3btn.c`,
`goggles/vst/vst_ui.c`, `goggles/vst/vstctl.c`.

### Install by hand (Linux / macOS)

Every file goes to a `.new` name first and is then renamed, so nothing running or loaded is
written over:

```sh
put() { adb push "$1" "$2.new" && adb shell "mv $2.new $2"; }
adb shell 'mkdir -p /data/local/tmp/vst /data/local/tmp/g3/boot.d /data/local/tmp/g3/hdmi'
put goggles/vst/vst_ui.so /data/local/tmp/vst/vst_ui.so
put goggles/vst/vstctl /data/local/tmp/vst/vstctl
for f in g3btn boot.sh g3boot.rc install.sh rollback.sh; do put goggles/boot/$f /data/local/tmp/g3/$f; done
for f in 10-defaults.sh 20-g3btn.sh; do put goggles/boot/boot.d/$f /data/local/tmp/g3/boot.d/$f; done
put goggles/hdmi/hdmiin /data/local/tmp/g3/hdmi/hdmiin
put hdmi.sh /data/local/tmp/g3/hdmi.sh
adb shell 'chmod 755 /data/local/tmp/vst/vstctl /data/local/tmp/g3/g3btn /data/local/tmp/g3/*.sh /data/local/tmp/g3/boot.d/*.sh /data/local/tmp/g3/hdmi/hdmiin; chmod 644 /data/local/tmp/vst/vst_ui.so; sh /data/local/tmp/g3/install.sh'
```

Then reboot the goggles.

## Run

The supervisor expects:

```
/data/local/tmp/g3/hdmi/hdmiin      the player
/data/local/tmp/g3/hdmi.sh          the on/off/toggle/status supervisor
/data/local/tmp/g3/hdmi/opts        optional: one line of hdmiin options
/data/local/tmp/g3/hdmi/picture     written by the menu: bright=N contrast=N sat=N wb=warm|neutral|cool tune=N
/data/local/tmp/g3/hdmi/tuneN.txt   optional: your own notes for boot tune N (1..3)
/data/local/tmp/g3/hdmi/splash.bin  optional: your own splash (tools/make_splash.py)
```

After a rebuild, replace the player the same way (`.new`, then `mv`), never on top of the
running file.

Control:

```sh
sh hdmi.sh on | off | toggle | status
sh hdmi.sh awake [MIN]      # keep the screens on for MIN minutes (default 30); awake 0 ends it
```

`on` sets the USB-C port to host, frees the video plane (media-server workmode 1 → 11),
hides the UI layers, and runs the player under a supervisor. `off` reverses all of it, and
logs whether the display state afterwards matches the one before `on`.

`awake` holds the face sensor off so the screens do not sleep (and the card does not drop off
the bus) while the goggles are not worn. It is a RAM file (`/tmp/prox_hold`), so a reboot
clears it; it needs the UI layer (`vst_ui.so`) installed by `INSTALL.cmd`.

### The player directly

```
hdmiin list                     print the device's formats
hdmiin play  [opts]             show on the panel until SIGTERM / SIGINT
hdmiin demo  [SECONDS] [opts]   no card needed: a test picture through the display path
hdmiin grab  N DIR [opts]       save N raw frames to DIR (use a RAM dir), no display
hdmiin measure [N] [opts]       latency instrumentation (see below)
hdmiin bench FILE.jpg [N]       decode one frame N times, print the speed
hdmiin jingle [FILE]            play the start-up tune (or FILE) on the buzzer
hdmiin timing restore           put the eyes' original display timings back by hand
```

Options: `-s WxH` (default 1280x720), `-r fps` (60), `-f mjpg|yuy2`, `-e 0|1|2` eye
(0 left, 1 right, 2 both: default), `-t N` decode threads (3), `-q N` queue depth (2),
`-o WxH` force one picture size for every eye (default: each eye's timing), `-S 0` no splash,
`-R 0` no colour range fix, `-T 0` leave the eyes' timings alone, `-J 0` no jingle.

Exit codes: 0 stopped, 2 usage, 3 no card, 4 format refused, 5 display failed, 6 card gone,
7 display timing changed.

## Settings menu

UP / DOWN opens the menu (HDMI SETTINGS) and moves between rows, LEFT / RIGHT changes the
value. It closes after 4 s without a key; settings are read at start and saved when the menu
closes after a change.

| Row | Range | One step |
|---|---|---|
| Brightness | -10 .. +10 | 3 Y levels |
| Contrast | -10 .. +10 | 4 % |
| Saturation | -10 .. +10 | 5 % |
| White balance | warm, neutral, cool | 6 chroma levels |
| Boot tune | OFF, CHIME, PINK, WOO, AUTO | plays a preview when changed |

Brightness here is the picture's own; the goggles' panel brightness is not reachable from the
player yet.

## Boot tune

A short chiptune on the goggles' piezo buzzer plays with the splash, chosen in the menu's last
row. The player is 1-bit, the way 1980s home computers and PC speakers made music: each tune is
two square-wave voices (the note and an octave below) mixed down to one bit, so the buzzer is
fully on only while both voices are high. The buzzer's PWM (channel 1) runs a 50 kHz carrier
switched between 0 and 100 % duty 16000 times a second, from a real-time thread that sleeps
between switches (about 15 % of one core while a tune plays). Two voices on one bit sound fuller
and louder than a plain tone.

| Tune | What |
|---|---|
| AUTO (default) | CHIME on the first start after each boot, WOO on every start after that |
| CHIME | a chiptune Easter egg, about 3.4 s |
| PINK | the Pink Panther theme's first phrase, to its final note, about 4.6 s |
| WOO | a short "uwu" voice glide, three times back to back, 1.8 s |
| OFF | silence |

AUTO keeps the Easter egg to once per boot: a marker in RAM (`/tmp/g3_tune_played`) remembers
it has played, and a reboot clears it. Picking a tune in the menu plays that one every time.

### Why is a classic playing in my goggles?

Yes, you got surprised by a piezo buzzer. Two things about that.

First, it is a great song. If you have only ever heard it as a meme, listen to the whole thing
at least once, start to finish, and watch the music video. It holds up.

Second, the real point: the demoscene is not dead. A single piezo buzzer, the kind that only
ever goes beep, can play real music when you treat it like the PC speakers and home computers
of the 1980s did. Go and look at how this works: the tune tables and the player are a few
hundred lines in `hdmiin.c` (search for `jingle`), and `tools/` has the converters. Then take
it, make it better, put better songs in it, and give your own apps a voice. Chiptunes live on
as long as someone keeps writing them.

Any slot can be replaced by your own notes: `/data/local/tmp/g3/hdmi/tuneN.txt` (N = 1..3;
`jingle.txt` also counts for tune 1; tune 1 CHIME, 2 PINK, 3 WOO), one `FREQ_HZ MS` pair per line (`0 MS` is a rest, `#`
starts a comment). `tools/rtttl2jingle.py` makes that file from an RTTTL ringtone: `--up 2`
moves a tune written around octave 5 into the buzzer's loud band (about 2 to 4 kHz), `--ff
1.35` plays it fast-forwarded like the built-in ones. `hdmiin jingle [1|2|3|FILE]` plays a
tune alone; `-J 0` turns the tune off whatever the menu says. `tools/buzz3.c` is a small
standalone tool that plays any raw 8-bit sample file on the buzzer, 1-bit or PCM, for trying
your own sounds.

## Splash

About 2.2 s at start: "CYBERDECK CAFE" in shimmering amber dots, a sparkle shooting across,
"HACK EVERYTHING" typed out underneath in bold slanted letters, the letters collapsing to the centre, where the feed opens as an iris. It plays on the first
start of each `on`, not on the restarts after sleep. To use your own picture or animation:

```sh
python tools/make_splash.py logo.gif splash.bin       # PNG, JPEG, GIF, animated PNG / WebP
adb push splash.bin /data/local/tmp/g3/hdmi/splash.bin
```

The file is NV12 frames (about 62 MB for 1.5 s at 1280x720 30 fps); it is capped at 4 s.
Delete it to get the built-in splash back. `-S 0` in the opts file turns the splash off.

## Resolution

The default is `1280x720 @ 60`. To change it, put a line in
`/data/local/tmp/g3/hdmi/opts`, e.g. `-s 1920x1080 -r 30`. Many HDMI capture cards (the
MS2109 included) pick their output resolution from the HDMI source, so set the resolution
at the source (your laptop/console) to match. `hdmiin list` prints every mode the device
offers. 720p60 is a good default: on this hardware 1080p caps at 30 fps, and 60 fps matters
more than resolution for a live feed.

## Latency

`hdmiin measure` reads a black/white timing strip out of each decoded frame and logs,
per frame, the encoded source-clock value and the goggles' wall-clock time at frame arrival
and after decode. Paired with a PC-side clock-offset measurement, this gives the added
latency of the UVC input path (card + USB + usbfs + decode), before DJI's renderer.

No absolute figure yet. In a side-by-side camera test with an MS2109 at 720p60, the goggles
ran about 11 ms behind the source laptop's own panel. An absolute end-to-end number needs an
electrical reference (for example a light sensor on the lens).

## PC tools (`tools/`)

Helpers for driving the goggles over the Wi-Fi shell (gshd, TCP 5556) while the USB-C port
is busy as a host. They resolve the goggles' address from `G3_HOST`, or a one-line
`.goggles_ip` file (gitignored) that `find_goggles.py --save` writes.

- `find_goggles.py [--save]` — scan this PC's networks for the goggles' shell.
- `wait_shell.py` / `wait_port.py` — wait for the shell / for the USB-C port to change.
- `check_decode.py` — compare a grabbed frame's decode against Pillow.
- `make_splash.py`: a picture or animation to the player's `splash.bin`.

## Portability

Built and verified only on a rooted Goggles 3 development-firmware unit. The UVC-over-usbfs
capture and the MJPEG decoder are generic. The display path (`OMX.dji.iv_renderer`, the
workmode swap, the UI-layer hide) is DJI-specific and depends on the rooted shell.
Consumer-firmware behaviour is untested.

## License

MIT (see [LICENSE](LICENSE)). Bundled OpenMAX IL headers are Khronos-licensed; DJI runtime
libraries are proprietary and not distributed (see [NOTICE](NOTICE)).
