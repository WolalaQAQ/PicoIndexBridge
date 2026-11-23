#!/system/bin/sh
MODDIR=${0%/*}
STATE_DIR=/data/adb/pico_index_bridge
COUNT_FILE="$STATE_DIR/boot_fail_count"

mkdir -p "$STATE_DIR"
chmod 700 "$STATE_DIR"

# Boot-loop guard: increment counter before boot completes; service.sh resets it
# once sys.boot_completed=1. Two consecutive incomplete boots automatically
# disable the module so the headset always recovers cleanly.
COUNT=0
if [ -f "$COUNT_FILE" ]; then
    COUNT=$(cat "$COUNT_FILE" 2>/dev/null || echo 0)
fi
COUNT=$((COUNT + 1))
echo "$COUNT" > "$COUNT_FILE"
if [ "$COUNT" -ge 3 ]; then
    touch "$MODDIR/disable"
    touch "$MODDIR/killswitch"
    echo "boot-loop guard triggered (count=$COUNT)" > "$STATE_DIR/boot_guard.log"
    exit 0
fi

# Sync Knuckles 3D assets, UI icons, and settings DEX helper into system_app-readable
# DE storage before the system shells and Settings need them.
ASSET_DST=/data/user_de/0/com.pico.xr.openxr_runtime/pib/assets
if [ -d /data/user_de/0/com.pico.xr.openxr_runtime ]; then
    mkdir -p "$ASSET_DST"
    rm -rf "$ASSET_DST/xrshell_assets" "$ASSET_DST/vrshell_assets" "$ASSET_DST/settings_icons" "$ASSET_DST/pib_settings_ui.dex"
    [ -d "$MODDIR/payload/xrshell_assets" ] && cp -r "$MODDIR/payload/xrshell_assets" "$ASSET_DST/"
    [ -d "$MODDIR/payload/vrshell_assets" ] && cp -r "$MODDIR/payload/vrshell_assets" "$ASSET_DST/"
    [ -d "$MODDIR/payload/settings_icons" ] && cp -r "$MODDIR/payload/settings_icons" "$ASSET_DST/"
    [ -f "$MODDIR/payload/pib_settings_ui.dex" ] && cp "$MODDIR/payload/pib_settings_ui.dex" "$ASSET_DST/"
    chown -R 1000:1000 /data/user_de/0/com.pico.xr.openxr_runtime/pib
    chmod 700 /data/user_de/0/com.pico.xr.openxr_runtime/pib
    POSE_FILE=${ASSET_DST%/assets}/live_poses.bin
    [ -f "$POSE_FILE" ] && [ ! -L "$POSE_FILE" ] && chmod 600 "$POSE_FILE"
    chmod -R u=rwX,go=rX "$ASSET_DST"
    chcon -R u:object_r:system_app_data_file:s0 /data/user_de/0/com.pico.xr.openxr_runtime/pib 2>/dev/null || true
fi
