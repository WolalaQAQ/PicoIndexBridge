#!/system/bin/sh
umask 077
MODDIR=${0%/*}
STATE_DIR=/data/adb/pico_index_bridge

uptime_seconds() {
    read -r uptime rest < /proc/uptime
    printf '%s\n' "${uptime%%.*}"
}

[ "$(cat "$STATE_DIR/tracking_staged" 2>/dev/null)" = \
  "$(cat /proc/sys/kernel/random/boot_id)" ] || exit 0

pid=
previous=
restarts=0
stable=0
accepted=0
deadline=$(($(uptime_seconds) + 60))
while [ "$(uptime_seconds)" -lt "$deadline" ]; do
    current=$(pidof pvrtrackingservice)
    if [ -n "$previous" ] && [ "$current" != "$previous" ] && [ "$accepted" = 1 ]; then
        break
    fi
    if [ -n "$current" ] && [ -n "$previous" ] && [ "$current" != "$previous" ]; then
        restarts=$((restarts + 1))
        [ "$restarts" -lt 2 ] || break
    fi
    [ -z "$current" ] || previous=$current
    if [ "$current" = "$pid" ] && [ -n "$current" ]; then
        stable=$((stable + 1))
    else
        pid=$current
        stable=0
    fi
    if [ "$accepted" = 0 ] && [ "$stable" -ge 10 ] &&
       [ "$(getprop sys.boot_completed)" = 1 ] &&
       [ "$(getprop init.svc.pvrtrackingservice)" = running ] &&
       timeout 2 service check pvrtracking | grep -q ': found$' &&
       grep -q '/dev/ashmem/pib_public_controller ' "/proc/$pid/maps" &&
       [ "$(pidof pvrtrackingservice)" = "$pid" ]; then
        printf '0\n' > "$STATE_DIR/boot_fail_count.new" &&
            mv "$STATE_DIR/boot_fail_count.new" "$STATE_DIR/boot_fail_count" || break
        accepted=1
        log -t pib-boot "tracking healthy pid=$pid (boot guard cleared)"
    fi
    sleep 1
done
[ "$accepted" = 1 ] && [ "$(pidof pvrtrackingservice)" = "$pid" ] && exit 0
touch "$STATE_DIR/tracking_killswitch"
rm -f "$MODDIR/system/lib64/libpvrtrackingservice.so" \
    "$MODDIR/system/lib64/libpvrtrackingservice_orig.so" "$STATE_DIR/tracking_staged"
log -t pib-boot "tracking health failed; stock library scheduled for next boot"
