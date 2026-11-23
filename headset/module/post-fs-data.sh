#!/system/bin/sh
MODDIR=${0%/*}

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
    chmod -R u=rwX,go=rX "$ASSET_DST"
    chcon -R u:object_r:system_app_data_file:s0 /data/user_de/0/com.pico.xr.openxr_runtime/pib 2>/dev/null || true
fi
