#!/system/bin/sh
# net.sh: show a picture streamed from a PC (tools/stream.py) on the Goggles 3 panel.
# Installed as /data/local/tmp/g3/net.sh.
#
#   sh net.sh on [PORT] | off | status
#
# "on" starts a supervisor: pass-through off, media server to workmode 11 (frees the left-eye
# video plane), UI layers hidden, then "hdmiin net -p PORT" waits for the PC and decodes its
# H.264 on the hardware decoder. When the PC disconnects the player keeps listening; exit 7
# (an eye's timing changed, or 3D SPLIT changed in the menu) restarts it at once. "off" puts
# the timings, the UI and workmode 1 back. State and log live in RAM (/tmp/net).
G=/data/local/tmp/g3
BIN=$G/hdmi/hdmiin
R=/tmp/net
WANT=$R/want
PIDF=$R/pid
SUPF=$R/sup
LOG=$R/net.log
HIDE=/tmp/vst_hide
VCTL=/data/local/tmp/vst/ctl
VSTCTL=/data/local/tmp/vst/vstctl
mkdir -p $R

ui_planes() {   # ui_planes 0 | P : left-eye UI planes hidden / back to per-pixel alpha
  echo "setparam,vop=0,plane=5,blend=1-$1-2-0-0-0" > /proc/display/testcmd 2>/dev/null
  echo "setparam,vop=0,plane=6,blend=1-$1-1-0-0-0" > /proc/display/testcmd 2>/dev/null
}
alive() { [ -f $1 ] && kill -0 "$(cat $1)" 2>/dev/null; }
say() { echo "$(date '+%T') $*" >> $LOG; echo "$*"; }

do_run() {
  echo $$ > $SUPF
  PORT=$(cat $R/port 2>/dev/null || echo 5600)
  STARTS=0
  if [ "$(cat $VCTL 2>/dev/null)" = "1" ]; then echo 0 > $VCTL; sleep 2; fi
  WM=$($VSTCTL wm 2>&1 | grep -o 'wm=[0-9]*' | cut -d= -f2)
  if [ "$WM" = "1" ]; then $VSTCTL setwm 11 >/dev/null 2>&1; echo 1 > $R/wm_restore; fi
  echo 1 > $HIDE
  # The UI planes on the left eye (gfx0 = dji_glasses, gfx1 = dji_arhome) carry DJI's date and
  # uptime readout; at the 1080p 100 Hz timing the kernel still shows them. Global alpha 0 hides
  # them (display driver test command); "P" (per-pixel alpha) on the way out puts them back.
  ui_planes 0
  while [ -f $WANT ]; do
    SPL=""; [ $STARTS -gt 0 ] && SPL="-S 0"
    STARTS=$((STARTS + 1))
    # Default: zero copy, left controller only; the Iris 6 drives both eyes from it at 1080p 100 Hz.
    OPTS=$(cat $G/hdmi/netopts 2>/dev/null || echo "-Z 1 -e 0")
    $BIN net -p $PORT $OPTS $SPL >> $LOG 2>&1 &
    echo $! > $PIDF
    wait $!
    RC=$?
    rm -f $PIDF
    echo "$(date '+%T') player ended, code $RC" >> $LOG
    [ $RC = 7 ] && continue
    [ $RC = 0 ] && break
    echo "$(date '+%T') ERROR: player fault $RC" >> $LOG
    [ $STARTS -ge 5 ] && break        # keeps failing: stop instead of looping
    sleep 1
  done
  rm -f $WANT $PIDF
  # A head tracking stream left on (both its processes killed) floods DJI's /blackbox: stop it.
  [ -f /tmp/headtrack_on ] && [ -x $G/hdmi/headtrack ] && $G/hdmi/headtrack stop >> $LOG 2>&1
  $BIN timing restore >> $LOG 2>&1
  ui_planes P
  echo 0 > $HIDE
  if [ -f $R/wm_restore ]; then rm -f $R/wm_restore; $VSTCTL setwm 1 >/dev/null 2>&1; fi
  if [ "$(cat $R/ctl_before 2>/dev/null)" = "0" ] && [ "$(cat $VCTL 2>/dev/null)" = "1" ]; then echo 0 > $VCTL; fi
  rm -f $SUPF
}

do_on() {
  [ -f $WANT ] && alive $SUPF && { echo "already on"; return 0; }
  if [ -f /tmp/hdmi/want ]; then say "ERROR: HDMI input is on. Turn it off first."; return 1; fi
  [ -f $LOG ] && [ "$(stat -c %s $LOG)" -gt 262144 ] && : > $LOG
  echo "${1:-5600}" > $R/port
  # USB link (RNDIS, the PC gets no DHCP there): a fixed link-local address, in RAM only.
  ip -4 addr show rndis0 2>/dev/null | grep -q 169.254.60.2/ || ip addr add 169.254.60.2/16 dev rndis0 2>/dev/null
  cat $VCTL > $R/ctl_before 2>/dev/null
  : > $WANT
  setsid sh $G/net.sh run </dev/null >/dev/null 2>&1 &
  i=0
  while ! alive $PIDF && [ $i -lt 20 ]; do sleep 0.5; i=$((i + 1)); done
  sleep 1
  if alive $PIDF; then say "net input on, port $(cat $R/port)"
  else say "ERROR: the player does not stay up: $(grep -i error $LOG | tail -1)"; fi
}

do_off() {
  [ -f $WANT ] || alive $SUPF || { echo "already off"; return 0; }
  rm -f $WANT
  alive $PIDF && kill -TERM "$(cat $PIDF)" 2>/dev/null
  i=0
  while alive $SUPF && [ $i -lt 20 ]; do sleep 0.3; i=$((i + 1)); done
  alive $PIDF && kill -KILL "$(cat $PIDF)" 2>/dev/null
  [ -f /tmp/hdmi/want ] || ui_planes P
  say "net input off"
}

case "$1" in
  on) do_on "$2" ;;
  off) do_off ;;
  run) do_run ;;
  *)
    if alive $PIDF; then echo "net input: on (pid $(cat $PIDF), port $(cat $R/port))"
    else echo "net input: off"; fi
    tail -4 $LOG 2>/dev/null
    ;;
esac
