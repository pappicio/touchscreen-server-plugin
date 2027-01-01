# Touchscreen Server

OpenCreator plugin for the FlashForge Creator 5.

> **Disclaimer**
>
> This plugin is provided "as is", without warranty of any kind, express or implied. Whoever installs or uses it does so entirely at
> their own risk and under their own full responsibility. To the maximum extent permitted by law, the author accepts no
> liability of any kind for any damage, loss or injury, direct or indirect, to the printer, to prints, to property, to data or
> to people, arising from installing it, using it or not being able to use it. By installing it you accept these terms.

The server is a small C program (`src/`, libc and the bundled zlib) started as a native OpenCreator service through the loader `scripts/touchscreen-server.sh`.

## Requirements

- OpenCreator
- Creator 5 framebuffer at `/dev/fb0`
- Touch input device at `/dev/input/event2`

## Usage

After installation the service starts with the plugin manager. Open:

`http://PRINTER_IP:8085/`

The page shows the screen live and the finger follows the pointer: tap, drag, hold (or right click) for a long press. Only the 64x64 tiles of the screen that changed are sent, compressed; nothing is read while no page is open or the page is hidden. Up to 4 browsers at once. When the screen sleeps (its light is off) the page says so: as on the printer, the first touch only wakes it.

The live view is standard VNC (RFB 3.8, no password) over a WebSocket at `ws://PRINTER_IP:8085/ws`, so other WebSocket VNC viewers can use it too. They must not come from another web site: a page of a different origin is refused.

For scripts, as before: `/s.bmp`, `/tap?x=&y=`, `/longpress?x=&y=&ms=`, `/swipe?x1=&y1=&x2=&y2=&ms=`.

## Where it comes from

`src/rfb.c` and `src/page.html` were written from public specifications and contain no code of any VNC program:

- [RFC 6143, The Remote Framebuffer Protocol](https://www.rfc-editor.org/rfc/rfc6143) (T. Richardson, J. Levine, RealVNC Ltd): the protocol of VNC and its ZRLE encoding
- [RFC 6455, The WebSocket Protocol](https://www.rfc-editor.org/rfc/rfc6455)
- [zlib](https://zlib.net) 1.3.2 by Jean-loup Gailly and Mark Adler, in `third_party/zlib` with its license

VNC is a trademark of RealVNC Ltd. This project is not affiliated with it.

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

## What it installs or checks

The OpenCreator plugins work together, so installing or updating any of them checks that these are present on both
machines, and installs the missing ones:

| Machine | Plugin | What it is for |
|---|---|---|
| Creator 5 (SoC) | [api-server](https://github.com/pappicio/api-server) | dashboard of the Creator, SoC / tunneled switch, sync with the SBC |
| SBC | [oc-plugin manager for SBC](https://github.com/pappicio/oc-plugin-manager-for-SBC-) | `oc-plugin` on the SBC: installs and starts its plugins |
| SBC | [oc-tunneled-mode-monitor](https://github.com/pappicio/oc-tunneled-mode-monitor) | dashboard of the SBC, SoC / tunneled switch, sync with the Creator |

The two machines find each other with OpenCreator's own link ([oc-plugin link](https://opencreatorcfw.github.io/cfw/rpi-klipper/link/)): mDNS is not needed any more. The plugins opencreator-mdns and oc-tunneled-mdns are removed when all the plugins on both machines are up to date.

For itself, this plugin also installs or checks:

- the Mainsail menu entry

- **At install** it asks if an SBC is connected. If yes, it asks IP address (suggested when the two are linked), user `[pi]`,
  SSH port `[22]` and password. Without an SBC, only the Creator side is installed.
- What is already there is updated only when its repository has a newer version; its settings stay. The password goes to `ssh` only and is not stored.
- **An update** asks for the other machine only if something is missing there or too old.
- If the other machine is off or the password is wrong, this plugin is installed all the same.
- During a print nothing of this is installed. To run the check later, from the plugin folder: `sh scripts/oc-peer.sh`
- **Uninstalling** removes only this plugin, never the ones in the table.
