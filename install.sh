
#!/opt/bin/sh
set -eu

# Other side (SoC / SBC), mDNS, API Server and Mode Monitor: asks, and installs only what is missing. Never fatal.
sh "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/scripts/oc-peer.sh" soc "${1:-}" || true

# opencreator-mdns provides opencreatorsoc.local / opencreatorsbc.local.
# New install: required. Update of an installed plugin: only a warning.
PLUGINS_DIR="$(dirname -- "${OC_PLUGIN_DIR:-/usr/data/opencreator/plugins/this}")"
if [ ! -f "$PLUGINS_DIR/opencreator-mdns/opencreator-plugin.json" ]; then
    if [ "${1:-}" = "--update" ]; then
        echo "WARNING: opencreator-mdns is not installed. Install it with:"
        echo "  oc-plugin install https://github.com/pappicio/opencreator-mdns"
    else
        echo "ERROR: opencreator-mdns is required. Install it first, then retry:"
        echo "  oc-plugin install https://github.com/pappicio/opencreator-mdns"
        exit 1
    fi
fi

PLUGIN_DIR="${OC_PLUGIN_DIR:-$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)}"

SOURCE="$PLUGIN_DIR/scripts/touchscreen-server"
LAUNCHER="$PLUGIN_DIR/scripts/touchscreen-server.sh"

echo "[Touchscreen Server] Checking native plugin..."

if [ ! -f "$SOURCE" ]; then
    echo "[Touchscreen Server] ERROR: compiled server not found: $SOURCE"
    echo "Build it with 'make' (see README) and copy it into scripts/."
    exit 1
fi

if [ ! -f "$LAUNCHER" ]; then
    echo "[Touchscreen Server] ERROR: touchscreen-server.sh not found."
    exit 1
fi

chmod 755 "$SOURCE" "$LAUNCHER"

# Remove only the legacy Script Runner copy.
rm -f /usr/data/opencreator/scripts/touchscreen-server.py

"/usr/data/python-hf/bin/python3" -I "$PLUGIN_DIR/scripts/oc_navi.py" add "Touchscreen Server" 8085 "" "M21,16H3V4H21M21,2H3C1.89,2 1,2.89 1,4V16A2,2 0 0,0 3,18H10V20H8V22H16V20H14V18H21A2,2 0 0,0 23,16V4C23,2.89 22.1,2 21,2Z" 92 ||
    echo "WARNING: Mainsail menu not changed."

echo
echo "[Touchscreen Server] Installation completed."
echo
echo "Connect to the touchscreen server at:"
echo "http://opencreatorsoc.local:8085"

exit 0
