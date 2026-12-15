#!/system/bin/sh
# Button daemon: triple-tap BACK = UVC player on/off, double-tap BACK = camera pass-through.
[ -n "$(pidof g3btn)" ] || exec /data/local/tmp/g3/g3btn
