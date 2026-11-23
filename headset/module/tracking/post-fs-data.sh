#!/system/bin/sh
umask 022
MODDIR=${0%/*}
BRIDGE=/data/adb/modules/pico_index_bridge
STATE_DIR=/data/adb/pico_index_bridge
COUNT_FILE="$STATE_DIR/boot_fail_count"
OVERLAY="$MODDIR/system/lib64"
BOOT_STAGE="$STATE_DIR/tracking_staged"
TRACKING_SWITCH="$STATE_DIR/tracking_killswitch"
STOCK=/system/lib64/libpvrtrackingservice.so
# Pins the whole stock ELF, including Build ID 07a1ff0fb1a05268499a31200c84deea.
STOCK_SHA=88b34f8425bfac498c52daca4eb95ac872dd3fd0d62437399c240836b92d098e

mkdir -p "$STATE_DIR" && chmod 700 "$STATE_DIR" || exit 1

clear_tracking_overlay() {
    rm -f "$BOOT_STAGE" "$OVERLAY/libpvrtrackingservice.so" "$OVERLAY/libpvrtrackingservice_orig.so"
}

stage_tracking_proxy() (
    # No overlay survives a failed preflight. Magisk scans after this script
    # returns, so Magic Mount sees both final files or neither.
    clear_tracking_overlay || return 1
    [ ! -e "$MODDIR/disable" ] && [ ! -e "$MODDIR/killswitch" ] || return 1
    [ ! -e "$BRIDGE/disable" ] && [ ! -e "$BRIDGE/remove" ] &&
        [ ! -e "$BRIDGE/killswitch" ] && [ -r "$BRIDGE/payload/libpib_tracking_proxy.so" ] || return 1
    [ ! -e "$TRACKING_SWITCH" ] || return 1
    count=$(cat "$COUNT_FILE" 2>/dev/null)
    case "$count" in
        ""|0) ;;
        *)
            # A previous attempt already counted as 1. Attempt 2 must boot stock.
            printf '2\n' > "$COUNT_FILE.new" && mv "$COUNT_FILE.new" "$COUNT_FILE"
            touch "$TRACKING_SWITCH"
            return 1 ;;
    esac

    digest=$(sha256sum "$STOCK") || return 1
    [ "${digest%% *}" = "$STOCK_SHA" ] || return 1
    dir=/data/misc/pib_pose
    pose="$dir/live_poses.bin"
    [ ! -L "$dir" ] && [ ! -L "$pose" ] || return 1
    [ ! -e "$pose" ] || [ -f "$pose" ] || return 1
    mkdir -p "$dir" && chown 0:1000 "$dir" && chmod 0710 "$dir" &&
        chcon u:object_r:pib_pose_file:s0 "$dir" || return 1
    if [ "$(stat -c %s "$pose" 2>/dev/null)" != 320 ]; then
        dd if=/dev/zero of="$pose" bs=320 count=1 2>/dev/null || return 1
    else
        # Invalidate only the magic; BOOTTIME-based leases don't span a reboot.
        dd if=/dev/zero of="$pose" bs=4 seek=1 count=1 conv=notrunc 2>/dev/null || return 1
    fi
    [ -f "$pose" ] && chown 1000:0 "$pose" && chmod 0640 "$pose" &&
        chcon u:object_r:pib_pose_file:s0 "$pose" || return 1

    mkdir -p "$OVERLAY" || return 1
    stage=$(mktemp -d "$MODDIR/.tracking.XXXXXX") || return 1
    trap 'rm -f "$stage/libpvrtrackingservice.so" "$stage/libpvrtrackingservice_orig.so"; rmdir "$stage"' EXIT
    cp "$STOCK" "$stage/libpvrtrackingservice_orig.so" &&
        cp "$BRIDGE/payload/libpib_tracking_proxy.so" "$stage/libpvrtrackingservice.so" &&
        chown 0:0 "$stage"/*.so && chmod 0644 "$stage"/*.so &&
        chcon u:object_r:system_lib_file:s0 "$stage"/*.so || return 1
    printf '1\n' > "$COUNT_FILE.new" && mv "$COUNT_FILE.new" "$COUNT_FILE" &&
        mv "$stage/libpvrtrackingservice_orig.so" "$OVERLAY/" &&
        mv "$stage/libpvrtrackingservice.so" "$OVERLAY/" &&
        cat /proc/sys/kernel/random/boot_id > "$BOOT_STAGE" || return 1
)

if stage_tracking_proxy; then
    log -t pib-boot "staged tracking proxy and stock ELF"
else
    clear_tracking_overlay
    log -t pib-boot "tracking proxy skipped; using stock tracking service"
fi
