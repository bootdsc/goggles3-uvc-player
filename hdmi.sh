#!/system/bin/sh
# hdmi.sh: HDMI input (USB capture card) on the Goggles 3 panel. Installed as
# /data/local/tmp/g3/hdmi.sh; the button daemon runs "toggle" on a triple-tap of BACK.
#
#   sh hdmi.sh on | off | toggle | status
#
# HDMI input is a standing mode. "on" starts a supervisor that keeps it going until "off":
# when the card leaves the bus (the goggles cut it when the screens sleep off your face, or
# it is unplugged) the player ends, the stock UI is shown again, and the supervisor waits;
# when the card is back it restarts the player. Only "off" (or a PC on the port) ends it.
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
VCTL=/data/local/tmp/vst/ctl
VSTCTL=/data/local/tmp/vst/vstctl
T=/sys/class/typec_usb_0/typec_usb
mkdir -p $R

alive() { [ -f $1 ] && kill -0 "$(cat $1)" 2>/dev/null; }
say() { echo "$(date '+%T') $*" >> $LOG; echo "$*"; }
pc_attached() { [ "$(cat $T/attach_state)" = "as_ufp" ] && [ "$(cat $T/vbus_state)" = "1" ]; }
have_card() {
  for f in /sys/bus/usb/devices/*/bInterfaceClass; do
    [ "$(cat $f 2>/dev/null)" = "0e" ] && return 0
  done
  return 1
}

# Supervisor loop (runs detached as "sh hdmi.sh run").
do_run() {
  echo $$ > $SUPF
  HOSTTRY=0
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
    i=0
    while [ -f $WANT ] && ! have_card && [ $i -lt 6 ]; do sleep 0.5; i=$((i + 1)); done
    have_card || continue
    [ -f $WANT ] || break
    if [ "$(cat $VCTL 2>/dev/null)" = "1" ]; then echo 0 > $VCTL; sleep 2; fi     # pass-through off first
    # The media server holds the left-eye video plane (vop0 plane 4) in workmode 1 (liveview).
    # In workmode 11 (DJI's wireless streaming mode) it is free. Switch; "off" switches back.
    WM=$($VSTCTL wm 2>&1 | grep -o 'wm=[0-9]*' | cut -d= -f2)
    if [ "$WM" = "1" ]; then $VSTCTL setwm 11 >/dev/null 2>&1; echo 1 > $R/wm_restore; fi
    echo 1 > $HIDE
    $BIN play $(cat $G/hdmi/opts 2>/dev/null) >> $LOG 2>&1 &
    echo $! > $PIDF
    wait $!
    RC=$?
    rm -f $PIDF
    echo 0 > $HIDE
    echo "$(date '+%T') player ended, code $RC" >> $LOG
    # 0 = stopped by "off", 6 = card left the bus, 3 = card not there: keep the mode.
    # Anything else is a real fault: stop, do not spin.
    case $RC in 0|3|6) ;; *) echo "$(date '+%T') ERROR: player fault $RC, HDMI mode ended" >> $LOG; break ;; esac
    sleep 1
  done
  rm -f $WANT $PIDF
  echo 0 > $HIDE
  pc_attached || echo 0 > $T/otg_state
  if [ -f $R/wm_restore ]; then rm -f $R/wm_restore; $VSTCTL setwm 1 >/dev/null 2>&1; fi
  rm -f $SUPF
}

do_on() {
  [ -f $WANT ] && alive $SUPF && { echo "already on"; return 0; }
  [ -f $LOG ] && [ "$(stat -c %s $LOG)" -gt 262144 ] && : > $LOG
  if pc_attached; then
    say "ERROR: a PC is on the USB-C port. Unplug it, plug in the capture card, try again."
    return 1
  fi
  : > $WANT
  setsid sh $G/hdmi.sh run </dev/null >/dev/null 2>&1 &
  i=0
  while ! alive $PIDF && [ $i -lt 24 ]; do sleep 0.5; i=$((i + 1)); done
  sleep 2
  if alive $PIDF; then say "HDMI input on"
  elif have_card; then say "ERROR: the player does not stay up: $(grep ERROR $LOG | tail -1)"
  else say "HDMI mode on, waiting for a capture card on the USB-C port"; fi
}

do_off() {
  [ -f $WANT ] || alive $SUPF || { echo "already off"; return 0; }
  rm -f $WANT
  alive $PIDF && kill -TERM "$(cat $PIDF)" 2>/dev/null
  i=0
  while alive $SUPF && [ $i -lt 20 ]; do sleep 0.3; i=$((i + 1)); done
  alive $PIDF && kill -KILL "$(cat $PIDF)" 2>/dev/null
  say "HDMI input off"
}

case "$1" in
  on) do_on ;;
  off) do_off ;;
  toggle) if [ -f $WANT ]; then do_off; else do_on; fi ;;
  run) do_run ;;
  *)
    if alive $PIDF; then echo "HDMI input: on, picture running (pid $(cat $PIDF))"
    elif [ -f $WANT ]; then echo "HDMI input: on, waiting for the card"
    else echo "HDMI input: off"; fi
    echo "port: $(cat $T/otg_state_str), attach $(cat $T/attach_state), card $(have_card && echo present || echo absent), UI hide $(cat $HIDE 2>/dev/null || echo 0)"
    grep -v -E 'plane4 get|recycle_fb' $LOG 2>/dev/null | tail -4
    ;;
esac
