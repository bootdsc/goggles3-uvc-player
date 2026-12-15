# Goggles 3 HDMI input (USB capture card) — working notes

Goal (owner, 2026-12-11): plug a USB HDMI capture card into the goggles' USB-C port and see
the HDMI picture on the panel through our own video path. Triple-tap BACK turns it on and
off. Control over the Wi-Fi shell (gshd, port 5556) because the USB port is busy as a host.

Everything needed on the goggles ships in this repo (`goggles/`, installed by INSTALL.cmd):
boot hook and button daemon, the UI layer vst_ui.so, vstctl. They are the newest versions of
the same pieces the Goggles 3 Video Passthrough APP repo uses, at the same paths.

## Status (2026-12-15 05:35): finished and published

Owner tested with the card: both eyes at the input's timing with the same unscaled picture,
smooth (60 in, 60 shown), no date/uptime readout, splash and jingle, triple-tap start only,
5 s reconnect window. README is the user guide; the sections below are history.

## Status (2026-12-15 00:30)

Bug fixes and the planned menu and splash are written, built and installed on the unit, and
checked over USB adb WITHOUT a capture card (`hdmiin demo`, see below). Not yet seen by the
owner, not yet run with the card. The bench checklist at the end of this file is what is left.

| Checked on the unit (2026-12-15, no card) | Result |
|---|---|
| Probe of each eye's display timing | left 1920x1080, right 1280x720 |
| Both renderers open at their own size | yes, display busy 0 |
| Colour + scaling + overlay per picture (one thread, 720p in) | 10.7 ms |
| Colour tables alone (NEON, 1280x720) | 4.2 ms, 0 mismatches against the scalar tables |
| Joystick menu (key events injected on omc_keys) | opens, rows move, values change, saved after 4 s idle |
| Splash file (640x360 test, 20 frames at 20/s) | played, fitted to both eyes |
| Workmode 1 to 11 to 1 around 4 demo runs | display state identical before and after, every time |
| `hdmi.sh awake 1` / `awake 0` / status | writes and clears `/tmp/prox_hold` (old vst_ui.so: no confirm yet) |

## Status (2026-12-11 13:20)

**Running on the unit**, started with `hdmi.sh on` over the Wi-Fi shell: MS2109 card,
MJPEG 1280x720 at 30, 30.0 fps in / 30.0 shown, 0 late drops, decode 11 to 21 ms per frame
(2 threads), player ~12 % CPU, vop0 plane 4 taking ~30 fps scaled to 1920x1080.
Not yet confirmed: what the owner sees in each eye; triple-tap by hand; `hdmi.sh off`
tidy-up (UI back, workmode back to 1, port idle); 720p60 and 1080p30; colour range; sound.

## Facts found today

- **Card**: MacroSilicon MS2109 `534d:2109`, USB 2 high speed, UVC 1.00. MJPEG 1920x1080
  at 30, 1280x720 at 60/50/30, down to 640x480; YUY2 only 5 to 30 fps. Isochronous
  endpoint 0x83, alt 1/2/3 = 800 / 2048 / 3072 B per microframe. Also UAC audio (bound by
  snd-usb-audio) and a HID interface. Its MJPEG is 4:2:2 (sampling 2x1).
- **uvcvideo IS in this kernel** (built in, no module file; the display notes said it was
  missing). It binds the card and makes /dev/video0 and /dev/video21. `hdmiin` takes the two
  video interfaces from it (USBDEVFS_DISCONNECT) and reads the card itself. A V4L2 version
  would also work and is the fallback if usbfs ever drops packets under load.
- **USB role**: `/sys/class/typec_usb_0/typec_usb/otg_state` WRITES are actions:
  **0 = idle, 1 = device, 2 = host**. READS give Linux otg states (3 device, 9 host).
  Writing 9 is refused ("user change otg state error"). Host needs the PC cable out first;
  DJI's own script puts the port to idle on unplug. Host mode powers the card (VBUS on).
- **Left-eye plane**: in media server workmode 1 (liveview, the boot default) the media
  server holds vop0 plane 4 and our renderer cannot get it. In **workmode 11 ("dmp", DJI's
  wireless streaming mode)** it is free. `vstctl setwm 11` switches (media server and UI
  stayed up); `vstctl setwm 1` goes back. hdmi.sh does both.
- **UI hide**: `echo 1 > /tmp/vst_hide` (vst_ui.so calls `VstManager::pushVstStateToEW`):
  UI layers off without the cameras; `0` restores. RAM file, so off after a reboot.
- One "USB disconnect" of the card 2 s into the first panel run (13:17:07), cause unknown
  (the HDMI source was being connected about then). Did not recur on the next run.

## Parts

| File | Where it runs | What |
|---|---|---|
| `hdmiin.c`, `jpgdec.c`, `picture.c` | goggles, `/data/local/tmp/g3/hdmi/hdmiin` | UVC over usbfs, MJPEG/YUY2 to NV12, colour tables, menu, splash, DJI renderer |
| `hdmi.sh` | goggles, `/data/local/tmp/g3/hdmi.sh` | on / off / toggle / status |
| `g3btn.c` (goggles-display\g3boot) | goggles | triple-tap BACK runs `hdmi.sh toggle` |
| `vst_ui.c` (goggles-camera-passthrough) | inside the UI | `/tmp/vst_hide` switch |
| `vstctl.c` (goggles-camera-passthrough) | goggles | `setwm N` |
| `tools/wait_shell.py`, `wait_port.py`, `check_decode.py` | PC | wait for shell / port; compare a grabbed frame's decode with Pillow |
| `tools/make_splash.py` | PC | picture or animation to `splash.bin` |

Build: `sh build.sh` in Git Bash. Install: push to `name.new`, then `mv` (never over a
running file). `hdmiin list | grab N DIR | play | demo [S] | bench FILE` ; options `-s WxH -r fps
-f mjpg|yuy2 -e 0|1|2 -t threads -q queue -o WxH -S 0 -R 0`. Options line for the button path:
`/data/local/tmp/g3/hdmi/opts`.

## How it works

- `hdmiin`: descriptors from `/dev/bus/usb`, UVC probe/commit, alternate setting, 12
  isochronous URBs of 32 packets, payload headers split into frames (FID / EOF bits).
- MJPEG decode is our own baseline decoder (`jpgdec.c`): Annex K default tables for streams
  without DHT, restart markers, 4:2:2 / 4:2:0 / 4:4:4 to NV12. 2 threads, pictures kept in
  order, oldest waiting frame dropped when decode falls behind. Checked against Pillow on a
  grabbed frame (a black one: a real-content check is still owed).
- Display (since 2026-12-15): a forked child opens the renderer(s) once to read each eye's
  timing, then `OMX.dji.iv_renderer.yuv.liveview` on both eyes (default `-e 2`), each at its
  own size: 720p in to the left eye's 1080p by the x1.5 scaler, to the right eye's 720p as it
  is. Colour tables at source size first, then scaling, then iris and menu per eye. Timing
  re-read every 1 s; a change exits with 7. Stopping = leaving the process.
- `hdmi.sh on`: refuses while a PC is attached; port to host; waits 8 s for a video-class
  interface; pass-through off; workmode 1 -> 11; UI hide; player under a supervisor. Player
  exit 7 (timing changed): restarted at once. Exit 6 (card gone): UI shown and workmode 1
  while waiting. At the end: UI shown, port idle, workmode back, pass-through back off if it
  was off at `on`, display state compared with the one at `on` (logged).
- Buttons: 2 taps = pass-through, 3 taps = HDMI. Because a third tap may follow, the
  double-tap now acts 450 ms after its second release.
- Logs and state in RAM only (`/tmp/hdmi`).

## The crash of 12:47 and what changed because of it

- 12:46:18 I restarted the UI with `setprop dji.glasses_service 0/1` to load the new
  vst_ui.so. Kernel panic ("SW AP Panic") about 45 to 60 s later, during or just after the
  boot hook's second `wifi.sh on` (init re-runs g3boot on every UI start). Exact trigger
  not found; the kernel log stops at 12:46:51. **Never restart the UI that way.** A new
  vst_ui.so is loaded by a normal reboot.
- `boot.sh` now runs once per boot (marker `/tmp/g3boot_done`).
- The crash left `/data/local/tmp/gshd/wlan_mac` empty (the keeper rewrote it every 5 s),
  and with no MAC the keeper never started Wi-Fi. Restored from DJI's system log;
  `wifikeep.sh` now writes it only when the value changes.
- **Wi-Fi boot delay stays 45 s.** It was cut to 15 s on 2026-12-11 without a test boot;
  the next power-on boot-looped the goggles (owner: about 5 minutes). Back to 45. Do not
  shorten it: Wi-Fi start-up this early in boot panics the unit, and the crash guard did
  not stop the loop. Any boot-timing change gets its own test boot with the owner watching.

## Findings 2026-12-14 (checked on the device or in DJI binaries)

### Display layout (`/proc/display/status`, `/proc/display/plane`)
| vop | eye | out mode | port | planes |
|---|---|---|---|---|
| vop0 | left | 1920x1080@100 | DSI2DSI | 4 video (media server in wm 1, ours in wm 11), 5 gfx0 = UI `dji_glasses` order 2, 6 gfx1 = `dji_arhome` order 1, 7 wrb |
| vop1 | right | 1280x720@59 | MIPI-DSI | all unused |

- gfx0 (UI) pushes about 1 frame/s even with layers hidden; gfx1 (`dji_arhome`, an Embedded
  Wizard GUI that calls `duss_osal_get_boot_time`) pushed 1 frame since boot. Our video plane
  is order 0, so both gfx planes sit above it, on the LEFT eye only. The right eye has none.
- A picture larger than an eye's timing is not shown, a smaller one is not scaled. So each
  eye needs a picture of its own timing's size; renderer OutputSize `0x0700001E`, read once
  the renderer is Executing, gives that timing.

### Colour: why the MS2109 picture looked too contrasty and oversaturated
| Register (`/proc/display/regcfg`, `video_y2r_0_reg_csc_*`) | Value | Meaning |
|---|---|---|
| matrix0 | 1192 | 1.164 x 1024, Y gain of limited range |
| offs_in0 | 256 | 16 << 4, Y offset 16 |
| offs_in1 | 2048 | 128 << 4, chroma centre |

The plane converts BT.601 LIMITED range; the card's JPEG is FULL range. Fixed in software
(`picture.c`): Y' = 16 + Y x 219/255, C' = 128 + (C - 128) x 224/255, in the same tables as
the menu's settings. Hardware alternative, not needed: renderer config `0x7F000022` is colour
space (OMX_CONFIG_VIDEOCOLORSPACETYPE), not "blend param".

### Renderer config indices (libOmxLiveDispSink setConfig jump tables)
| Index | Handler |
|---|---|
| 0x7F00001E | process area |
| 0x7F00001F | peaking |
| 0x7F000020 | zebra |
| 0x7F000021 | false colour |
| 0x7F000022 | colour space |
| 0x7F000023 | 3D LUT path |
| 0x7F000034 | enable hw |
| 0x07000005 | scale |
| 0x0700000D | output position |
| 0x0700000E | input crop |
| 0x0700001E | output size (after Executing = the eye's timing) |

### Inputs (`/proc/bus/input/devices`)
| Device | Node | Keys |
|---|---|---|
| gpio_keys | event0 | KEY_BACK (button by the joystick), KEY_ENTER (joystick press) |
| omc_keys | event1 | KEY_UP / DOWN / LEFT / RIGHT (joystick directions) |
| wheel_keys | event2 | not checked |

`hdmiin` grabs omc_keys only (EVIOCGRAB, ends with the process). gpio_keys is never grabbed:
the button daemon needs BACK for the triple-tap.

## Known bugs (owner saw these 2026-12-14)

| # | Bug | Cause | Status |
|---|---|---|---|
| 1 | DJI date/uptime readout over HDMI | the UI planes (gfx0 / gfx1) sit above our plane on the LEFT eye; pass-through hides them only because its 720p "3D timing" makes them mismatch ("pushframe size mismatch current timing") | open: with both eyes on, owner to say if it is left eye only; then 720p timing on vop0 during HDMI, at the bench |
| 2 | Double-tap during HDMI brings pass-through onto the right eye | double-tap ran `sdrplay.sh toggle`, which falls back to `ctl` 1 = pass-through | fixed, installed: `sdrplay.sh toggle` and `g3btn` ignore double-tap while `/tmp/hdmi/want` exists (g3btn from the next boot); `hdmi.sh` sets `ctl` back to 0 at the end if it was 0 at `on` |
| 3 | Squished, left eye only after face off/on | after bug 2, vop0 was in 720p timing but the player always sent 1920x1080; and the wake happened in workmode 11 | fixed, not bench tested: per-eye picture size from a timing probe, exit 7 and restart when a timing changes, workmode 1 while waiting for the card |
| 4 | Bad home screen after exit | likely the leftover 720p / pass-through state from bug 2 plus the wake in workmode 11 (a clean 1 to 11 to 1 round trip restores everything) | fixed by the above, not bench tested; `hdmi.sh` now logs any display-state difference against `on` |
| 5 | Face sensor turns itself back on | `vst_ui.so` applied `prox` only when the file changed | fixed, loads at the next normal reboot: re-checked every 2 s; `hdmi.sh awake [MIN]` holds it off (RAM) |
| 6 | Pass-through zoom / crop wrong | goggles-camera-passthrough | parked by owner |

## Planned features (owner, 2026-12-14): done, not yet seen by the owner

- **Menu** (joystick): UP / DOWN opens it and moves between rows, LEFT / RIGHT changes the
  value, closes after 4 s idle. Rows: brightness (software, Y offset; the panel backlight call
  `duss_hal_display_panel_set_brightness` is still unresolved), contrast, saturation, white
  balance (warm / neutral / cool, cycles). Drawn in both eyes, same place in proportion.
  Settings file `/data/local/tmp/g3/hdmi/picture` (one line, key=value), written only when
  the menu closes after a change.

| Row | Range | One step |
|---|---|---|
| Brightness | -10 .. +10 | 3 Y levels |
| Contrast | -10 .. +10 | 4 % |
| Saturation | -10 .. +10 | 5 % |
| White balance | warm, neutral, cool | 6 chroma levels on U and V |
| Boot tune | AUTO (default), OFF, CHIME, PINK, WOO | 1-bit two-voice player; AUTO: CHIME once per boot, then WOO; tuneN.txt replaces a slot |

- **Splash**: 2.2 s built in: "CYBERDECK CAFE" in amber dots with a white shimmer band, a
  sparkle shooting across, "HACK EVERYTHING" typed out underneath in a bold slanted line font
  (same amber, 0.3 to 0.75 s), the letters collapsing into a flare at the centre, then the feed
  opening as an iris from the centre (0.35 s). Plays on the first start of each `on` only.
  The owner's graphic replaces it: `tools/make_splash.py` (PNG / GIF to `splash.bin`), pushed
  to `/data/local/tmp/g3/hdmi/splash.bin`. Capped at 4 s. `-S 0` turns it off.

## To do

- Bench test with the owner (the card takes the USB-C port, so control over Wi-Fi, gshd TCP
  5556; Wi-Fi is off now because `wifi_crash_guard` is set). Checklist:
  - triple-tap on: picture in BOTH eyes, splash plays, colours no longer too contrasty;
  - joystick menu: each row changes the picture; settings survive an off/on;
  - double-tap while HDMI on: nothing happens (`g3btn.log` or sdrplay says ignored);
  - face off until dark, face on: picture comes back full size in both eyes;
  - triple-tap off: home screen normal in both eyes; `/tmp/hdmi/hdmiin.log` says "display
    state as before on";
  - `hdmi.sh awake 10`: screens stay on 10 min, then the sensor works again;
  - date/uptime readout: which eye, still there? (bug 1)
- 720p60 decode headroom with the colour tables added (3 workers); 1080p30.
- Sound: the card's UAC audio to the goggles' audio output.

## Latency test (2026-12-14): ABANDONED

The strip method times from the browser's compose and cannot give an absolute figure. See
`latency/HANDOFF.md`. Kept for reference:


- `hdmiin measure [N]` logs `M <v> <tarr> <tdec>`: `v` = low 16 bits of the source PC's epoch ms
  carried in a top-of-screen timing strip; `tarr`/`tdec` = goggles epoch ms at frame arrival and
  decode. Measure does not render (reads the strip from the raw decoded frame, no scaling).
- PC side: `latency/strip.html` (the strip, shown fullscreen on the HDMI source == the adb PC),
  `tools/clock_offset.py` (goggles-minus-PC wall-clock offset over adb), `tools/analyze_latency.py`.
  `latency/meas_arm.sh` runs the capture hands-free while the card holds the port.
- Owner found the source output runs clean at **70.07 Hz** (75.03 tears into 16 copies — card
  input-timing ceiling). Plan: run the test at ~70 Hz, then at 60 Hz, and compare.
