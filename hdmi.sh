#!/system/bin/sh
# hdmi.sh: HDMI input (USB capture card) on the Goggles 3 panel. Installed as
# /data/local/tmp/g3/hdmi.sh; the button daemon runs "toggle" on a triple-tap of BACK.
#
#   sh hdmi.sh on | off | toggle | status | awake [MIN]
#
# "on" (the triple-tap) starts a supervisor that runs the player. It is the only way in. With no
# card at start, a waiting screen shows ("NO CAMERA", the menu works) until one is plugged in,
# then the player starts; 5 min with none ends HDMI mode. When the card leaves the bus while
# playing (unplugged, or the screens sleep off your face), HDMI mode ends and the stock UI and
# workmode 1 come back, unless the card is back within 5 s (a short dropout): then the player
# restarts. Nothing else restarts it.
# The player leaves with 7 when an eye's display timing changed: restarted at once, so the
# picture matches the new timing. The splash plays on the first start of an "on" only.
#
# awake [MIN]: keep the screens on for MIN minutes (default 30) by holding the face sensor off
# (the UI layer vst_ui.so reads /tmp/prox_hold; RAM only, a reboot clears it; 0 ends it).
#
# Per start: USB-C port to host, wait for the card, pass-through off, media server to its
# streaming workmode (frees the left-eye video plane), UI layers hidden, player started.
# Options for hdmiin: one line in /data/local/tmp/g3/hdmi/opts (e.g. "-s 1920x1080 -r 30").
# State and log live in RAM (/tmp/hdmi); nothing is written to flash while running.
G=/data/local/tmp/g3
BIN=$G/hdmi/hdmiin
R=/tmp/hdmi
WANT=$R/want            # exists = HDMI mode wanted
PIDF=$R/pid             # player pid
SUPF=$R/sup             # supervisor pid
LOG=$R/hdmiin.log
HIDE=/tmp/vst_hide
HOLD=/tmp/prox_hold      # end time (epoch s) of the face-sensor hold, read by vst_ui.so
VCTL=/data/local/tmp/vst/ctl
VSTCTL=/data/local/tmp/vst/vstctl
T=/sys/class/typec_usb_0/typec_usb
mkdir -p $R

ui_planes() {   # ui_planes 0 | P : DJI's UI planes (clock, date) hidden / back to per-pixel alpha
  echo "setparam,vop=0,plane=5,blend=1-$1-2-0-0-0" > /proc/display/testcmd 2>/dev/null
  echo "setparam,vop=0,plane=6,blend=1-$1-1-0-0-0" > /proc/display/testcmd 2>/dev/null
}
alive() { [ -f $1 ] && kill -0 "$(cat $1)" 2>/dev/null; }
say() { echo "$(date '+%T') $*" >> $LOG; echo "$*"; }
pc_attached() { [ "$(cat $T/attach_state)" = "as_ufp" ] && [ "$(cat $T/vbus_state)" = "1" ]; }
have_card() {
  for f in /sys/bus/usb/devices/*/bInterfaceClass; do
    [ "$(cat $f 2>/dev/null)" = "0e" ] && return 0
  done
  return 1
}

disp_state() { grep -E "out mode|out port" /proc/display/status 2>/dev/null; }

# Before the player or the waiting screen: pass-through off, the media server to workmode 11 (the
# left-eye video plane is held in workmode 1, liveview; in 11, DJI's wireless streaming mode, it
# is free; the end of "run" switches back), the UI layers hidden. Safe to run twice.
prep_display() {
  if [ "$(cat $VCTL 2>/dev/null)" = "1" ]; then echo 0 > $VCTL; sleep 2; fi     # pass-through off first
  WM=$($VSTCTL wm 2>&1 | grep -o 'wm=[0-9]*' | cut -d= -f2)
  if [ "$WM" = "1" ]; then $VSTCTL setwm 11 >/dev/null 2>&1; echo 1 > $R/wm_restore; fi
  echo 1 > $HIDE
  ui_planes 0      # DJI's clock and date gone; one blender register, no cost per frame
}

# Supervisor loop (runs detached as "sh hdmi.sh run").
do_run() {
  echo $$ > $SUPF
  HOSTTRY=0
  STARTS=0
  WAITED=0
  RC=0
  while [ -f $WANT ]; do
    if pc_attached; then echo "$(date '+%T') a PC is on the port: HDMI mode ended" >> $LOG; break; fi
    if [ "$(cat $T/otg_state)" != "9" ]; then
      # writes are actions: 0 idle, 1 device, 2 host (reads give 3 device / 9 host)
      echo 0 > $T/otg_state; echo 2 > $T/otg_state
      HOSTTRY=$((HOSTTRY + 1))
      [ $HOSTTRY -gt 3 ] && sleep 3      # the port refuses host for now (asleep?): go easy
    else
      HOSTTRY=0
    fi
    # Only a triple-tap (or "on") starts the picture. No card within 3 s of the port going to
    # host: the waiting screen (once per "on"), which hands over to the player when a card comes.
    i=0
    while [ -f $WANT ] && ! have_card && [ $i -lt 6 ]; do sleep 0.5; i=$((i + 1)); done
    [ -f $WANT ] || break
    if ! have_card; then
      [ $HOSTTRY -gt 0 ] && [ $HOSTTRY -le 3 ] && continue     # port only just switched: once more
      if [ $WAITED = 1 ]; then echo "$(date '+%T') no capture card: HDMI mode ended" >> $LOG; break; fi
      WAITED=1
      prep_display
      SPL=""; [ $STARTS -gt 0 ] && SPL="-S 0"
      STARTS=$((STARTS + 1))
      $BIN wait $(cat $G/hdmi/opts 2>/dev/null) $SPL >> $LOG 2>&1 &
      echo $! > $PIDF
      wait $!
      RC=$?
      rm -f $PIDF
      echo "$(date '+%T') waiting screen ended, code $RC" >> $LOG
      # 8 = a card came: start the player. 7 = timing changed: wait again. 3 = 5 min, no card.
      [ $RC = 8 ] && [ -f $WANT ] && continue
      [ $RC = 7 ] && [ -f $WANT ] && { WAITED=0; continue; }
      [ $RC = 3 ] && echo "$(date '+%T') no capture card for 5 min: HDMI mode ended" >> $LOG
      break
    fi
    prep_display
    SPL=""; [ $STARTS -gt 0 ] && SPL="-S 0"        # the splash only on the first start of an "on"
    STARTS=$((STARTS + 1))
    $BIN play $(cat $G/hdmi/opts 2>/dev/null) $SPL >> $LOG 2>&1 &
    echo $! > $PIDF
    wait $!
    RC=$?
    rm -f $PIDF
    echo "$(date '+%T') player ended, code $RC" >> $LOG
    # 7 = an eye's display timing changed: restart at once, UI still hidden.
    [ $RC = 7 ] && [ -f $WANT ] && continue
    # 6 = the card left the bus. Back within 5 s (a wiggly plug, a short dropout): restart at
    # once, UI still hidden, no splash. Longer than that: HDMI mode ends.
    if [ $RC = 6 ] && [ -f $WANT ]; then
      i=0
      while [ -f $WANT ] && ! have_card && [ $i -lt 10 ]; do sleep 0.5; i=$((i + 1)); done
      if [ -f $WANT ] && have_card; then echo "$(date '+%T') card back within 5 s: restarting" >> $LOG; continue; fi
    fi
    # Anything else ends HDMI mode: 0 stopped by "off", 3 no card, 6 the card gone for more
    # than 5 s (unplugged, or the screens slept). It does not come back by itself: triple-tap.
    case $RC in
      0) ;;
      3|6) echo "$(date '+%T') card gone: HDMI mode ended" >> $LOG ;;
      *) echo "$(date '+%T') ERROR: player fault $RC, HDMI mode ended" >> $LOG ;;
    esac
    break
  done
  rm -f $WANT $PIDF
  $BIN timing restore >> $LOG 2>&1     # the eyes' own timings back, even after a player crash
  ui_planes P
  echo 0 > $HIDE
  pc_attached || echo 0 > $T/otg_state
  if [ -f $R/wm_restore ]; then rm -f $R/wm_restore; $VSTCTL setwm 1 >/dev/null 2>&1; fi
  # Pass-through was off at "on" but is on now (a double-tap got through): back off.
  if [ "$(cat $R/ctl_before 2>/dev/null)" = "0" ] && [ "$(cat $VCTL 2>/dev/null)" = "1" ]; then
    echo 0 > $VCTL; echo "$(date '+%T') pass-through was left on: set off" >> $LOG
  fi
  # Display state against the one before "on" (evidence for the bad home screen after exit).
  if [ -f $R/disp_before ]; then
    sleep 1
    disp_state > $R/disp_after
    if cmp -s $R/disp_before $R/disp_after; then echo "$(date '+%T') display state as before on" >> $LOG
    else
      echo "$(date '+%T') DISPLAY STATE DIFFERS from before on:" >> $LOG
      echo "  before: $(tr -s ' \t\n' ' ' < $R/disp_before)" >> $LOG
      echo "  after:  $(tr -s ' \t\n' ' ' < $R/disp_after)" >> $LOG
    fi
  fi
  rm -f $SUPF
}

do_awake() {
  MIN=${1:-30}
  case "$MIN" in ''|*[!0-9]*) echo "usage: sh hdmi.sh awake [MINUTES]"; return 2 ;; esac
  if [ "$MIN" = "0" ]; then rm -f $HOLD; echo "face sensor hold ended"; return 0; fi
  echo $(( $(date +%s) + MIN * 60 )) > $HOLD
  echo "face sensor held off for $MIN min (until $(date -d @$(cat $HOLD) '+%T' 2>/dev/null || cat $HOLD))"
  sleep 1
  tail -3 /data/local/tmp/vst/vst_ui.log 2>/dev/null | grep -q "face sensor hold on" \
    || echo "note: the UI did not confirm the hold (vst_ui.log). A new vst_ui.so loads at the next normal reboot."
}

do_on() {
  [ -f $WANT ] && alive $SUPF && { echo "already on"; return 0; }
  if [ -f /tmp/net/want ]; then say "ERROR: net input is on. Turn it off first (net.sh off)."; return 1; fi
  [ -f $LOG ] && [ "$(stat -c %s $LOG)" -gt 262144 ] && : > $LOG
  if pc_attached; then
    say "ERROR: a PC is on the USB-C port. Unplug it, plug in the capture card, try again."
    return 1
  fi
  disp_state > $R/disp_before
  cat $VCTL > $R/ctl_before 2>/dev/null
  : > $WANT
  setsid sh $G/hdmi.sh run </dev/null >/dev/null 2>&1 &
  i=0
  while ! alive $PIDF && [ $i -lt 24 ]; do sleep 0.5; i=$((i + 1)); done
  sleep 2
  if alive $PIDF; then say "HDMI input on"
  elif have_card; then say "ERROR: the player does not stay up: $(grep ERROR $LOG | tail -1)"
  else say "no capture card on the USB-C port: HDMI mode not started"; fi
}

do_off() {
  [ -f $WANT ] || alive $SUPF || { echo "already off"; return 0; }
  rm -f $WANT
  alive $PIDF && kill -TERM "$(cat $PIDF)" 2>/dev/null
  i=0
  while alive $SUPF && [ $i -lt 20 ]; do sleep 0.3; i=$((i + 1)); done
  alive $PIDF && kill -KILL "$(cat $PIDF)" 2>/dev/null
  [ -f /tmp/net/want ] || ui_planes P
  say "HDMI input off"
}

case "$1" in
  on) do_on ;;
  off) do_off ;;
  toggle) if [ -f $WANT ]; then do_off; else do_on; fi ;;
  run) do_run ;;
  awake) do_awake "$2" ;;
  *)
    if alive $PIDF; then echo "HDMI input: on, picture running (pid $(cat $PIDF))"
    elif [ -f $WANT ]; then echo "HDMI input: on, waiting for the card"
    else echo "HDMI input: off"; fi
    echo "port: $(cat $T/otg_state_str), attach $(cat $T/attach_state), card $(have_card && echo present || echo absent), UI hide $(cat $HIDE 2>/dev/null || echo 0)"
    [ -f $HOLD ] && [ "$(cat $HOLD)" -gt "$(date +%s)" ] && echo "face sensor held off for $(( ($(cat $HOLD) - $(date +%s) + 59) / 60 )) more min"
    grep -v -E 'plane4 get|recycle_fb' $LOG 2>/dev/null | tail -4
    ;;
esac
