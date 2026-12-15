# Touchscreen Server

OpenCreator plugin for the FlashForge Creator 5.

The server is a small C program (`src/touchscreen_server.c`, libc only) started as a native OpenCreator service through the loader `scripts/touchscreen-server.sh`.

## Requirements

- OpenCreator
- Creator 5 framebuffer at `/dev/fb0`
- Touch input device at `/dev/input/event2`

## Usage

After installation the service starts with the plugin manager. Open:

`http://PRINTER_IP:8085/`

The server provides a live framebuffer image and forwards taps, long presses (right click, `/longpress?x=&y=&ms=`) and swipes to the touchscreen input device.

## Install / uninstall

The install hook checks the compiled binary, removes the legacy Script Runner copy and adds the Mainsail menu entry.

The uninstall hook removes the legacy Script Runner copy and the Mainsail menu entry.

## Network access

The HTTP server listens on `0.0.0.0:8085` and has no authentication. Use it only on a trusted network; do not expose this port to the internet.

## Build

```
make CROSS_COMPILE=/path/to/mips-xburst2-linux-gnu-
```

Produces `scripts/touchscreen-server`.
