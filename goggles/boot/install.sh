#!/system/bin/sh
# One-time install of the G3 boot hook (run as root on the goggles; INSTALL.cmd does it for you).
#  1. /system/etc/init/dji_glasses.rc gets ONE line: setenv LD_PRELOAD /data/local/tmp/vst/vst_ui.so
#     (if that file is ever missing, the dynamic linker skips it with a warning and the UI starts normally)
#  2. /system/etc/init/g3boot.rc is added: when the DJI UI starts, it runs /data/local/tmp/g3/boot.sh,
#     which runs every script in /data/local/tmp/g3/boot.d/ (that is where your own apps hook in).
# The original dji_glasses.rc is saved first to /data/local/tmp/g3/backup/. Undo: sh rollback.sh, reboot.
G3=/data/local/tmp/g3
R=/system/etc/init/dji_glasses.rc
LINE="    setenv LD_PRELOAD /data/local/tmp/vst/vst_ui.so"
fail() { echo "INSTALL STOPPED: $*"; exit 1; }
[ "$(id -u)" = 0 ] || fail "needs root (adb root / a root shell)"
[ -f $R ] || fail "$R not found (different firmware?)"
grep -q "^service dji_glasses " $R || fail "$R does not look like the expected file"
[ -x $G3/g3btn ] && [ -f $G3/boot.sh ] && [ -f $G3/g3boot.rc ] || fail "boot files missing in $G3"
[ -f /data/local/tmp/vst/vst_ui.so ] || fail "/data/local/tmp/vst/vst_ui.so missing"
mkdir -p $G3/backup
[ -f $G3/backup/dji_glasses.rc.orig ] || cp -p $R $G3/backup/dji_glasses.rc.orig || fail "backup failed"
mount -o remount,rw /system || fail "cannot remount /system read-write"
if ! grep -q "setenv LD_PRELOAD" $R; then
  sed -i "s#^    user root\$#    user root\n$LINE#" $R
fi
cp $G3/g3boot.rc /system/etc/init/g3boot.rc
chmod 644 $R /system/etc/init/g3boot.rc
chown root:root /system/etc/init/g3boot.rc
chcon u:object_r:system_file:s0 $R /system/etc/init/g3boot.rc
sync
mount -o remount,ro /system
if ! grep -q "setenv LD_PRELOAD /data/local/tmp/vst/vst_ui.so" $R; then
  echo "preload line could not be added (rc layout differs); restoring the original"
  sh $G3/rollback.sh; exit 1
fi
echo "installed. Reboot the goggles; then triple-tap BACK starts the UVC player."
