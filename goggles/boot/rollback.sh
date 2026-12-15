#!/system/bin/sh
# Undo the G3 boot hook: restore the original UI startup file and remove g3boot.rc. Reboot after.
B=/data/local/tmp/g3/backup/dji_glasses.rc.orig
[ -f $B ] || { echo "no backup at $B, nothing restored"; exit 1; }
mount -o remount,rw /system || exit 1
cp $B /system/etc/init/dji_glasses.rc
chmod 644 /system/etc/init/dji_glasses.rc
chcon u:object_r:system_file:s0 /system/etc/init/dji_glasses.rc
rm -f /system/etc/init/g3boot.rc
sync; mount -o remount,ro /system
echo "rolled back; reboot to apply"
