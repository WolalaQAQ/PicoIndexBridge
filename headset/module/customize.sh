#!/system/bin/sh
ui_print "- Installing PicoIndexBridge (PICO 4 Pro / OS 5.13.7)"
set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/post-fs-data.sh" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
[ -f "$MODPATH/bin/pib_companion" ] && set_perm "$MODPATH/bin/pib_companion" 0 0 0755
[ -f "$MODPATH/payload/libpib_hook.so" ] && set_perm "$MODPATH/payload/libpib_hook.so" 0 0 0644
[ -f "$MODPATH/payload/libpib_xrshell.so" ] && set_perm "$MODPATH/payload/libpib_xrshell.so" 0 0 0644
[ -f "$MODPATH/payload/libpib_settings.so" ] && set_perm "$MODPATH/payload/libpib_settings.so" 0 0 0644
[ -f "$MODPATH/payload/libpib_vrshell.so" ] && set_perm "$MODPATH/payload/libpib_vrshell.so" 0 0 0644
[ -f "$MODPATH/payload/pib_settings_ui.dex" ] && set_perm "$MODPATH/payload/pib_settings_ui.dex" 0 0 0644
[ -f "$MODPATH/zygisk/arm64-v8a.so" ] && set_perm "$MODPATH/zygisk/arm64-v8a.so" 0 0 0644

STATE_DIR=/data/adb/pico_index_bridge
mkdir -p "$STATE_DIR"
chmod 700 "$STATE_DIR"
if [ ! -s "$STATE_DIR/token.txt" ]; then
    od -An -tx1 -N32 /dev/urandom | tr -d ' \n' > "$STATE_DIR/token.txt"
    chmod 600 "$STATE_DIR/token.txt"
fi
mkdir -p "$MODPATH/config"
cp "$STATE_DIR/token.txt" "$MODPATH/config/token.txt"
chmod 600 "$MODPATH/config/token.txt"
chcon u:object_r:system_file:s0 "$MODPATH/config/token.txt" 2>/dev/null || true
ui_print "- Shared auth token ready at $STATE_DIR/token.txt"
ui_print "- Copy this 64-hex token into PC pib_config.json before live testing."
