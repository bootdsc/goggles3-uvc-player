# Goggles 3 HDMI input (USB capture card) — working notes

Goal (owner, 2026-12-11): plug a USB HDMI capture card into the goggles' USB-C port and see
the HDMI picture on the panel through our own video path. Triple-tap BACK turns it on and
off. Control over the Wi-Fi shell (gshd, port 5556) because the USB port is busy as a host.

Related companion projects (not in this repo): goggles-display (renderer, gshd Wi-Fi shell,
boot service) and goggles-camera-passthrough (vst_ui.so UI layers, vstctl workmode control).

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
| `hdmiin.c`, `jpgdec.c` | goggles, `/data/local/tmp/g3/hdmi/hdmiin` | UVC over usbfs, MJPEG/YUY2 to NV12, DJI renderer |
| `hdmi.sh` | goggles, `/data/local/tmp/g3/hdmi.sh` | on / off / toggle / status |
| `g3btn.c` (goggles-display\g3boot) | goggles | triple-tap BACK runs `hdmi.sh toggle` |
| `vst_ui.c` (goggles-camera-passthrough) | inside the UI | `/tmp/vst_hide` switch |
| `vstctl.c` (goggles-camera-passthrough) | goggles | `setwm N` |
| `tools/wait_shell.py`, `wait_port.py`, `check_decode.py` | PC | wait for shell / port; compare a grabbed frame's decode with Pillow |

Build: `sh build.sh` in Git Bash. Install: push to `name.new`, then `mv` (never over a
running file). `hdmiin list | grab N DIR | play | bench FILE` ; options `-s WxH -r fps
-f mjpg|yuy2 -e 0|1|2 -t threads -q queue`. Options line for the button path:
`/data/local/tmp/g3/hdmi/opts`.

## How it works

- `hdmiin`: descriptors from `/dev/bus/usb`, UVC probe/commit, alternate setting, 12
  isochronous URBs of 32 packets, payload headers split into frames (FID / EOF bits).
- MJPEG decode is our own baseline decoder (`jpgdec.c`): Annex K default tables for streams
  without DHT, restart markers, 4:2:2 / 4:2:0 / 4:4:4 to NV12. 2 threads, pictures kept in
  order, oldest waiting frame dropped when decode falls behind. Checked against Pillow on a
  grabbed frame (a black one: a real-content check is still owed).
- Display: one `OMX.dji.iv_renderer.yuv.liveview` on eye 0 (vop0 plane 4), 1280x720 NV12,
  stride 1280, 3 buffers. `-e 2` opens both vops. Stopping = leaving the process.
- `hdmi.sh on`: refuses while a PC is attached; port to host; waits 8 s for a video-class
  interface; pass-through off; workmode 1 -> 11; UI hide; player under a supervisor. When
  the player ends for any reason the supervisor shows the UI, sets the port idle and puts
  the workmode back.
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

## To do

- Owner's look: both eyes or one? If one, try `-e 2`.
- Triple-tap by hand, on and off; `off` tidy-up.
- 720p60 (needs 3 to 4 decode threads) and 1080p30; pick the default with the owner.
- Colour range (JPEG full range vs the renderer's conversion).
- Sound: the card's UAC audio to the goggles' audio output.

## Planned features (owner, 2026-12-14)

- **On-goggles menu for external video input** (first in-app menu in any of these projects),
  driven by the joystick. The MS2109's output is too contrasty and badly oversaturated, so:
  - **Brightness**: keep the goggles' normal brightness control reachable while on external input.
  - **Saturation** adjustment.
  - **White balance / colour temperature** with fast-cycle presets: **warm / neutral / cool**.
- **Boot / splash screen** on start-up: a "Cyberdeck Cafe" graphic that moves and shimmers,
  with a travelling sparkle that shoots across then collapses into the feed. Owner supplies the
  graphic (deep-fried and animated) from another session. **Short on screen on purpose** — long
  enough to be the owner's stamp, short enough that nobody wants to disable it.

## Known bugs to fix (owner saw these 2026-12-14, needs on-device debug)

1. **DJI date/uptime OSD shows over HDMI input.** The always-on DJI system OSD (date +
   uptime, right-hand side, vertically centred, DJI font) stays visible during HDMI input.
   It is suppressed only by the camera pass-through viewer, so pass-through does something
   beyond our `/tmp/vst_hide`. Find that and apply it in HDMI mode. (It sits mid-right, clear
   of the top timing strip, so it does NOT affect the latency measurement.)
2. **Double-tap BACK collides with HDMI mode.** With HDMI up, a double-tap brought the camera
   pass-through onto the RIGHT eye while the LEFT eye kept HDMI, with a resolution "swish",
   and for a moment a ~50% HDMI-over-camera composite. HDMI player (left plane) and the
   double-tap target fighting over planes/cameras. (Note: g3btn routes double-tap to
   sdrplay when `/data/local/tmp/vst/dtap_player` exists.)
3. **Squish after a face-off/on cycle.** After the screens sleep (face away) and wake, the
   card is cut off the bus and the player restarts; it comes back on the LEFT eye only, in a
   much smaller/"squished" resolution (still sharp), pass-through gone. Player renegotiation
   or plane/scale config on re-enumeration.
4. **Exit (triple-tap) lands on a bad home screen.** Exiting HDMI drops to the home screen
   running left-eye only with an interlaced glitch (seen repeatedly). Workmode/plane cleanup
   on exit is not fully restoring the stock display.
5. **Face-detection auto-sleep re-enables itself** a short while after being turned off. It is
   a needed function; want a test-time pause rather than a permanent disable. NB: during a
   latency capture the goggles must stay awake or the card drops off the bus mid-run.
6. **Camera pass-through zoom/crop wrong** (low priority, parked by owner). Pass-through looks
   very wide and zoomed ~1.7x, top and bottom cropped, like an early uncropped mode and at a
   lower-resolution crop than usual. Belongs to goggles-camera-passthrough, not this player.
