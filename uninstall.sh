
#!/opt/bin/sh
set -eu

echo "[Touchscreen Server] Removing legacy Script Runner files..."

rm -f /usr/data/opencreator/scripts/touchscreen-server.py

PLUGIN_DIR="${OC_PLUGIN_DIR:-$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)}"
"/usr/data/python-hf/bin/python3" -I "$PLUGIN_DIR/scripts/oc_navi.py" remove "Touchscreen Server" 8085 "" "M21,16H3V4H21M21,2H3C1.89,2 1,2.89 1,4V16A2,2 0 0,0 3,18H10V20H8V22H16V20H14V18H21A2,2 0 0,0 23,16V4C23,2.89 22.1,2 21,2Z" 92 ||
    echo "WARNING: Mainsail menu not changed."

echo "[Touchscreen Server] Uninstallation completed."
