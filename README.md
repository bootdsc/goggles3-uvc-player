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

## What it does

- Auto-detects a UVC device on the USB-C port and shows it full-screen, scaled to the panel.
- Survives sleep/unplug: when the card leaves the bus the stock UI returns and the player
  waits; when it is back, the picture restarts. Only an explicit *off* (or a PC on the port)
  ends the mode.
- Decodes MJPEG in software (own baseline-JPEG decoder, no library), or converts YUY2.
- All state and logs stay in RAM. Nothing is written to flash while running.

### Button control (with the companion button daemon)

- **Triple-tap BACK** — toggle the UVC player on/off (exit to the stock background).
- **Double-tap BACK** — the analog/live view (unchanged; handled by the pass-through tool).

## How it works

- Finds the first UVC video-streaming interface from `/dev/bus/usb`, takes it from the
  built-in `uvcvideo` driver (`USBDEVFS_DISCONNECT`), negotiates a format, and reads the
  isochronous (or bulk) stream itself.
- Assembles UVC payloads into frames and decodes MJPEG to NV12 with `jpgdec.c` (Annex K
  default tables, restart markers, 4:2:2 / 4:2:0 / 4:4:4). Multi-threaded, frames kept in
  order, the oldest waiting frame dropped if decode falls behind.
- Scales to the panel and renders through `OMX.dji.iv_renderer.yuv.liveview` on the
  left-eye video plane (`-e 2` drives both eyes).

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
sh build.sh      # produces ./hdmiin (aarch64, Android API 28)
```

The OpenMAX IL headers are bundled under `include/` (Khronos, MIT-style; see NOTICE).

## Install and run

Push `hdmiin` and `hdmi.sh` to the goggles. The supervisor expects:

```
/data/local/tmp/g3/hdmi/hdmiin      the player
/data/local/tmp/g3/hdmi.sh          the on/off/toggle/status supervisor
/data/local/tmp/g3/hdmi/opts        optional: one line of hdmiin options
```

Always install over a copy, never on top of a running file:

```sh
adb push hdmiin /data/local/tmp/g3/hdmi/hdmiin.new
adb shell 'mv /data/local/tmp/g3/hdmi/hdmiin.new /data/local/tmp/g3/hdmi/hdmiin && chmod 755 /data/local/tmp/g3/hdmi/hdmiin'
```

Control:

```sh
sh hdmi.sh on | off | toggle | status
```

`on` sets the USB-C port to host, frees the video plane (media-server workmode 1 → 11),
hides the UI layers, and runs the player under a supervisor. `off` reverses all of it.

### The player directly

```
hdmiin list                     print the device's formats
hdmiin play  [opts]             show on the panel until SIGTERM / SIGINT
hdmiin grab  N DIR [opts]       save N raw frames to DIR (use a RAM dir), no display
hdmiin measure [N] [opts]       latency instrumentation (see below)
hdmiin bench FILE.jpg [N]       decode one frame N times, print the speed
```

Options: `-s WxH` (default 1280x720), `-r fps` (60), `-f mjpg|yuy2`, `-e 0|1|2` eye,
`-t N` decode threads (3), `-q N` queue depth (2), `-o WxH` panel size (1920x1080).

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

## Portability

Built and verified only on a rooted Goggles 3 development-firmware unit. The UVC-over-usbfs
capture and the MJPEG decoder are generic. The display path (`OMX.dji.iv_renderer`, the
workmode swap, the UI-layer hide) is DJI-specific and depends on the rooted shell and the
companion projects below. Consumer-firmware behaviour is untested.

Companion projects (not included here) provide the full button/UI integration:
`goggles-display` (renderer notes, gshd Wi-Fi shell, boot service) and
`goggles-camera-passthrough` (UI-layer hide, `vstctl` workmode control). The player itself
(`hdmiin play`) runs without them.

## License

MIT (see [LICENSE](LICENSE)). Bundled OpenMAX IL headers are Khronos-licensed; DJI runtime
libraries are proprietary and not distributed (see [NOTICE](NOTICE)).
