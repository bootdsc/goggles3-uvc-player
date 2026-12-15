#!/system/bin/sh
# G3 boot service (init service "g3boot", /system/etc/init/g3boot.rc, runs once when the DJI UI starts (dji.glasses_service=1; this firmware never sets sys.boot_completed)).
# Runs every script in /data/local/tmp/g3/boot.d/ in name order, each detached.
# Any app that must survive a restart adds a script there. Log: /data/local/tmp/g3/boot.log
G3=/data/local/tmp/g3
mkdir -p $G3
LOG=$G3/boot.log
[ -f $LOG ] && [ $(wc -c < $LOG) -gt 65536 ] && : > $LOG
# Once per boot only: init starts this again whenever the UI service restarts, and a second
# run (Wi-Fi start-up repeated on a running system) ended in a kernel panic on 2026-12-11.
# /tmp is RAM, so the marker is gone after a real reboot.
if [ -f /tmp/g3boot_done ]; then
  echo "$(date '+%F %T') boot: already ran this boot, skipping (UI restart)" >> $LOG
  exit 0
fi
: > /tmp/g3boot_done
echo "$(date '+%F %T') boot: start" >> $LOG
for s in $G3/boot.d/*.sh; do
  [ -f "$s" ] || continue
  echo "$(date '+%F %T') boot: $s" >> $LOG
  setsid sh "$s" </dev/null >> $LOG 2>&1 &
done
echo "$(date '+%F %T') boot: done" >> $LOG
