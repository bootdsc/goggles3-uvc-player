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

## Findings 2026-12-15 evening: one source feeds both eyes (owner saw it)

- Kernel, when the player asked vop1 for res 2011: `vop 1: failed to get panel mode 2011`.
  vop1 knows only 1280x720 at 59.9 Hz (62.5 MHz, 2 lanes, dsi_host1 `lanes_num_max` 2).
- vop0 runs 1920x1080 at 100.08 Hz on 4 lanes (237.6 MHz, 1.68 Gbit/s per lane) into a
  Pixelworks Iris 6 (`soc:pxlw,iris`, input dsi_host0 only, PT mode). The Iris has four
  panel modes, all FHD: `pxlw,iris_cfg_seeya_fhd_{100,90,60,50}fps_video`, output on MIPI
  virtual channels 2 and 3. Panel node `seeya_049wd0x`: one node for both eyes (left and
  right supplies), CPLD with mode_2d / mode_3d, `trans_vic_3D` = 1901.
- Test, `-Z 1 -e 0` (left renderer only, no right eye copy), carpet 1080p100 120M, 60 s, three
  runs. Owner: both eyes show the picture. Player: 100 in, 99 to 100 shown, 5944 of 5970
  shown, decode 6.6 to 8 ms, copy 0.
- The info line's `L 100HZ R 59HZ` comes from `read_panel_hz()`: the two vops' modes from
  `/proc/display/status`, drawn into vop0's picture. The R value is vop1's setting, not
  what the right eye shows. Every earlier "right eye at 59" reading came from this text.
- Before (both renderers, right eye copy): 76 to 92 shown, copy 10 ms per frame.
- Motion test (`goggles-fractal/motion_shader.glsl`, `--pattern motion`), left only, 60 s and
  120 s: 98 to 100 shown, decode 4.5 to 5 ms. Owner, by eye, blinking and scanning: both eyes
  "flawlessly in sync". Refresh per eye not measured; light sensors on the lenses with an
  RP2350 or ESP32 would measure it (owner has sensors, see INVENTORY).

## Cameras on the capture path, 2026-12-15 evening (owner at the glass)

| Camera | Stream | In | Shown | Decode | Owner |
|---|---|---|---|---|---|
| Arducam OV9281 mono, 120 fps class | mjpg 1280x720 100 fps, bulk | 100.7 to 101.1 fps | 92 to 100 fps | 17 ms rising to 25.7 ms over the run | "the best I've ever seen this camera look", "definitely 100", LED trails visible |
| 8MP USB camera | mjpg 1280x720 30 fps, iso 2400 B | 23.8 to 24.6 fps | all | 28 to 29.7 ms | "smooth as silk", "looks perfect" |

- Both eyes ran at the 720p timing (1901, 59.91 Hz) in this path, so the glass refreshes 59.9
  times a second whatever the camera sends. Keeping 1080p 100 Hz with a 720p camera needs a
  x1.5 scale (CPU or the plane scaler `duss_hal_display_plane_scale_set`, untried).
- The OV9281 run shows the CPU JPEG decoder near its limit at 100 fps (late drops toward the end).
- Unplug during play: clean close (code 6, HDMI mode ended after 5 s). Quick unplug and replug:
  "card back within 5 s: restarting", picture back in 1.8 s by the owner's count.
- Info line "PANEL 59HZ": the kernel's status prints the whole number of 59.912 Hz.

## Staged, not live (2026-12-15 evening, built while the owner was away)

On the goggles as `hdmi/hdmiin.staged` (md5 12b18c1f) and `hdmi.sh.staged` (md5 a9ef5c16); the live
files are unchanged (`hdmiin` b4e5522a, `hdmi.sh` efaae73c). To switch: back up both live files,
`mv` the staged ones over them, then test with the owner at the glass.
- Menu row 8, CAMERA FPS 60 / 100 (saved as `cam=` in the picture file). Used by `play` when the
  options have no `-r`; a change restarts the player (exit 7, like 3D SPLIT).
- `hdmiin wait`: dark "NO CAMERA" screen with the menu; exit 8 when a USB video interface
  appears, 3 after 300 s. hdmi.sh runs it once per "on" when no card shows within 3 s
  (was: 10 s, then HDMI mode ended). Unplug during play still ends HDMI mode after 5 s.
- Info line panel rate rounded from `/proc/display/timing` (59.912 shows as 60, 100.079 as 100).
- The live `hdmi.sh` lacks the repo's "net input is on" guard in `on`; the staged one has it.
- Not run yet: nothing of this has been on the glass.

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
| Boot tune | OFF, PINK (default), WOO | 1-bit two-voice player; tuneN.txt replaces a slot; slot 1 is a hidden chime on the 3rd power-on while armed, re-armed by a boot-tune change |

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

The strip method times from the browser's compose and cannot give an absolute figure. The
player's `measure` and `flip` modes stay in; the PC-side scripts named below are not published.
Kept for reference:


- `hdmiin measure [N]` logs `M <v> <tarr> <tdec>`: `v` = low 16 bits of the source PC's epoch ms
  carried in a top-of-screen timing strip; `tarr`/`tdec` = goggles epoch ms at frame arrival and
  decode. Measure does not render (reads the strip from the raw decoded frame, no scaling).
- PC side: `latency/strip.html` (the strip, shown fullscreen on the HDMI source == the adb PC),
  `tools/clock_offset.py` (goggles-minus-PC wall-clock offset over adb), `tools/analyze_latency.py`.
  `latency/meas_arm.sh` runs the capture hands-free while the card holds the port.
- Owner found the source output runs clean at **70.07 Hz** (75.03 tears into 16 copies — card
  input-timing ceiling). Plan: run the test at ~70 Hz, then at 60 Hz, and compare.

## DJI clock and UI hidden during our modes, 2026-12-15

The clock, date and every other DJI UI element sit on VOP0's two graphics planes, plane 5
(gfx0, order 2) and plane 6 (gfx1, order 1), blended per pixel over our video plane (plane 4).
The display driver's test command sets a plane's blending:

| Command | Effect |
|---|---|
| `echo 'setparam,vop=0,plane=5,blend=1-0-2-0-0-0' > /proc/display/testcmd` | gfx0 fully transparent |
| `echo 'setparam,vop=0,plane=6,blend=1-0-1-0-0-0' > /proc/display/testcmd` | gfx1 fully transparent |
| same with `1-P-2-0-0-0` and `1-P-1-0-0-0` | back to DJI's per pixel alpha |

Format from `echo setparam,help > /proc/display/testcmd` (dmesg): `blend=$en-$alpha-$order-$pos-$x-$y`,
alpha 0 to 255 or P for per pixel. Read back in `/proc/display/plane`.
Cost: none per frame; it is one register setting in the blender. Frame rate unchanged:

| Run | Layers | Shown |
|---|---|---|
| carpet 120 Mbit/s, 5 min | hidden | 98.8 to 99.8 fps |
| planet 80 Mbit/s, 76 s | hidden | 88 to 97 fps (laptop limited, see below) |

Owner on glass: clock and calendar gone. Decision (owner): hidden in every one of our modes, restored
on every way out. Built 2026-12-15: `ui_planes 0` in net.sh's run and hdmi.sh's prep_display
(player and waiting screen), `ui_planes P` at each supervisor's exit and in each "off" (unless
the other mode is on, for a supervisor killed before its exit ran). Installed; net on/off
checked in /proc/display/plane (alpha 0, then pixel). Goggles backups `*.sh.before-clock`.

A clean Mandelbrot run (121 s, nothing else on the laptop) still fell from 100 to 89 fps at
10 to 15 s. The first local receiver test (91.3 fps) ran the committed sender with `-re`, before
today's pacing change, and shows the same fall.

Same help lists `convert=r2y:$type-y2r:$type` (types 709L, 709, 601L, 601, test, user) and
`scale=$en-$type-$w-$h`: leads for the colour vision options and for a hardware 720p to 1080p scale.

## Planet and obbe at about 90 fps: the laptop, not the goggles (2026-12-15)

The same streams into a receiver on the laptop itself (no goggles) gave 91.3 fps (planet, 40 s).
So the 90 fps plateau after about 10 s comes from the laptop's sender chain. Goggles at the time:
CPUs fixed at 1.2 GHz, PMIC temp 80, DDR MR4 temp code 3 (normal range).
ffmpeg alone with the sender's exact filter and encoder, flat out: 138.6 fps. Cause still open.

## Glitch seen 2026-12-15

DJI developer menu: turning auto backlight off no longer holds the panels on (they still go off
on the face sensor). Previously it kept them on for about 7 minutes. Not caused or looked into.

## Decision (owner, 2026-12-15): steady frame rate before quality, always

For FPV a dip in frame rate can crash the aircraft; a dip in quality costs nothing. Every path
holds the frame rate and lets quality give: lower bitrate, simpler encode, smaller staged file,
never a late or skipped frame.

Applied so far: the laptop's video sender decodes on the CPU and falls from 100 to 86 to 90 fps
after about 10 s (boost clock ends; 4 of 16 Ryzen 7 5800H cores busy on a 300 Mbit/s staged
file). Next: decode on the GPU (`h264_cuvid`, 682 fps measured on the AV1 source with `av1_cuvid`),
and stage files at a size the sender always keeps up with.
Done 2026-12-15: video_stream.py decodes with the named NVDEC decoder (`-c:v h264_cuvid` etc.;
the generic `-hwaccel cuda` failed to open and fell back to the CPU unnoticed). Mandelbrot into a
local receiver at 120 Mbit/s: 100.0 fps in every 5 s window from 10 to 45 s (CPU: 82 to 87). Unplugging the ultrawide changed nothing
(Mandelbrot 88 fps at 120 Mbit/s with it unplugged, 86 to 90 at 80 Mbit/s before).

Install note: `gsh.py push` writes files mode 600. After replacing net.sh or hdmi.sh, `chmod 755`
them, or net mode and the HDMI button fail with "Permission denied" (happened 2026-12-15).

## Milestone 2026-12-15: video files locked at 100 fps on both eyes

Mandelbrot (dense fractal zoom, staged at 100 fps), 121 s, 120 Mbit/s over USB, one source
(left controller) feeding both eyes at 1080p 100 Hz, DJI clock hidden, laptop decoding on NVDEC:

| | Value |
|---|---|
| Laptop sent, every 5 s window after the first | 100.0 fps |
| Goggles shown, every 5 s window | 99.0 to 100.4 fps |
| Frames in / shown | 12074 / 12059, 0 dropped |
| Bitrate | about 115 to 130 Mbit/s |

Owner on glass: locked at 100, smoothest fractal he has seen.
