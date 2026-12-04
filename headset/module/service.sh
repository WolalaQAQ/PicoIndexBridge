#!/system/bin/sh
MODDIR=${0%/*}
STATE_DIR=/data/adb/pico_index_bridge
TOKEN_FILE="$STATE_DIR/token.txt"

# Start the companion after boot completes, including stock fallback boots.
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 1
done

mkdir -p "$STATE_DIR"
chmod 700 "$STATE_DIR"

# Ensure a shared 32-byte hex authentication token exists.
if [ ! -s "$TOKEN_FILE" ]; then
    if [ -s "$MODDIR/config/token.txt" ]; then
        cp "$MODDIR/config/token.txt" "$TOKEN_FILE"
    else
        od -An -tx1 -N32 /dev/urandom | tr -d ' \n' > "$TOKEN_FILE"
    fi
    chmod 600 "$TOKEN_FILE"
fi
if [ ! -s "$MODDIR/config/token.txt" ]; then
    mkdir -p "$MODDIR/config"
    cp "$TOKEN_FILE" "$MODDIR/config/token.txt"
    chmod 600 "$MODDIR/config/token.txt"
    chcon u:object_r:system_file:s0 "$MODDIR/config/token.txt" 2>/dev/null || true
fi

# Start root companion daemon (loopback 127.0.0.1:29756 hand-tracking lease controller).
if [ -x "$MODDIR/bin/pib_companion" ] && [ -f "$MODDIR/bin/tracking_control.jar" ]; then
    "$MODDIR/bin/pib_companion" \
        --jar "$MODDIR/bin/tracking_control.jar" \
        --token-file "$TOKEN_FILE" \
        --port 29756 >/dev/null 2>&1 &
fi
