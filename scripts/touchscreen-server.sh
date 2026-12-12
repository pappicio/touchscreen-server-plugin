#!/opt/bin/sh
# Loader: runs the compiled server (src/touchscreen_server.c).
set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
BIN="$SCRIPT_DIR/touchscreen-server"

# scp/unzip may drop the executable bit
[ -f "$BIN" ] && [ ! -x "$BIN" ] && chmod 755 "$BIN" 2>/dev/null

if [ ! -x "$BIN" ]; then
    echo "ERROR: $BIN not found. Build it first (make) and copy it into scripts/." >&2
    exit 1
fi

exec "$BIN" "$@"
