<div align="center">

<a href="https://tinkerglass.org">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/logo-dark.svg">
    <img alt="tinkerglass" src="docs/images/logo-light.svg" width="400">
  </picture>
</a>

### Mods for the DJI Goggles 3, installed from the browser

[![Latest release](https://img.shields.io/github/v/release/tinkerglass-org/tinkerglass?color=0a7266&label=release)](https://github.com/tinkerglass-org/tinkerglass/releases/latest)
[![CI](https://img.shields.io/github/actions/workflow/status/tinkerglass-org/tinkerglass/ci.yml?branch=main&label=CI)](https://github.com/tinkerglass-org/tinkerglass/actions/workflows/ci.yml)
[![Firmware](https://img.shields.io/badge/dynamic/json?url=https%3A%2F%2Fraw.githubusercontent.com%2Ftinkerglass-org%2Ftinkerglass%2Fmain%2Fcontract%2Ffirmware.json&query=%24.latest&color=0b64a0&label=Goggles%203%20firmware)](contract/firmware.json)
[![License: AGPL-3.0-or-later](https://img.shields.io/badge/license-AGPL--3.0--or--later-informational)](LICENSE)
[![Discord](https://img.shields.io/badge/Discord-join%20us-5865F2?logo=discord&logoColor=white)](https://discord.gg/AVrSBjYd9y)

**[Website](https://tinkerglass.org)** &nbsp;·&nbsp;
**[Open the app](https://tinkerglass.org/app/)** &nbsp;·&nbsp;
**[Discord](https://discord.gg/AVrSBjYd9y)** &nbsp;·&nbsp;
**[Write a mod](docs/mods.md)**

</div>

---

tinkerglass installs, configures and runs mods on the DJI Goggles 3 over USB. Open the web
app in Chrome or Edge (desktop or Android), click **Install**, and the mods show up in the
goggles' own menu. There is nothing to download and no account, the stock system partitions
are never modified, and one click puts the goggles back the way they were.

> [!WARNING]
> **Experimental software.** tinkerglass is in early development and is not affiliated with, authorized, or endorsed by DJI. Validated on firmware `01.00.1600`; use at your own risk. See [docs/safety.md](docs/safety.md) for hardware validation status.

<p align="center">
  <img src="docs/images/settings-on-goggles.png" alt="The tinkerglass settings on the goggles, over the stock home screen with the Aurora background" width="720">
  <br>
  <sub><i>More → tinkerglass: mod settings rendered over the stock menu (captured with <code>./tg dev snap</code>).</i></sub>
</p>

## Highlights

- **Non-destructive on-device runtime:** A 50 KB launcher/supervisor (`tgd`), preload loader, and isolated mod directories. `/system` is never written and stock files remain untouched. On any startup or health-check failure, tinkerglass rolls back to the previous version or falls back cleanly to the stock menu.
- **Zero-install web app:** Connect via WebUSB, install in one click, and manage mods from an overview. Advanced tools (terminal, remote screen, raw status) live behind Developer mode. Works offline as an installable PWA.
- **Scriptable CLI (`./tg`):** Build, push RAM-only tries, stream unified logs, inspect status, and test pull requests from the terminal. Every command supports `--json`.

## Included mods

| Mod | Description |
|---|---|
| [PC Display](mods/pcdisplay) | Stream a PC monitor to the goggles over USB with hardware decoding and head tracking (pairs with [eyepiece-pc](https://github.com/tinkerglass-org/eyepiece-pc)). |
| [Background](mods/background) | Replace the home screen background with bundled presets (`tinkerglass`, `Aurora`, `Stars`, `Contours`) or a custom image. |
| [OSD Fonts](mods/osd_fonts) | Choose the typeface and the symbols of a Betaflight or INAV OSD overlay, and the typeface of the goggles' own readouts (voltage, battery, timer, bitrate; spacing and icons stay DJI's): INAV's and Betaflight's own sets, Atkinson Hyperlegible, or your own font converted in the app. |
| [Sounds](mods/sounds) | Customize the button clicks (soft clicks, chimes, bubbles, wood, tick, or off) and the buzzer volume, for the clicks only or for every sound including warnings *(experimental)*. |
| [Aircraft List](mods/aircraft_list) | Hide aircraft you don't fly from the goggles' Select Aircraft list; pairing and switching stay as they are. |
| [Analog FPV](mods/analog) | Analog 5.8 GHz video, received by the goggles' own radio: no receiver module, no PC *(experimental)*. |
| [Flight Path Vector](mods/flight_path_vector) | A HUD flight-path vector (circle, wings and tail) placed from the FC's OSD GPS speed, vertical speed and pitch, with O4/O4 Pro FOV presets and camera uptilt *(experimental)*. |
| [template](mods/template) | Minimal starter template for authoring new mods. |
| Core ([display](device/core/display), [menu](device/core/menu)) | Always installed: *More* menu integration, the console on joystick left from the home screen, UI-hide lease, and health monitoring. |

## Quick start

1. Power on the goggles (firmware `01.00.1600`) and connect them over USB.
2. Open the [web app](https://tinkerglass.org/app/) (or run `./tg web` locally).
3. Click **Connect**, then **Install** (or **Try** for a RAM-only session that resets on reboot).

On Windows, the goggles' *BULK Interface (Interface 4)* needs the WinUSB driver once ([Zadig](https://zadig.akeo.ie)).
iPhone and iPad can't connect: iOS has no WebUSB.

## Community and support

- **[Discord](https://discord.gg/AVrSBjYd9y):** questions, ideas for mods, and showing what you built.
- **[Issues](https://github.com/tinkerglass-org/tinkerglass/issues):** bugs and feature requests. `./tg logs` output and your firmware version help a lot.
- **[Discussions](https://github.com/tinkerglass-org/tinkerglass/discussions):** longer-form questions and proposals.

## Development

```sh
pnpm install          # Requires Node.js >= 24
./tg doctor           # Check local tools (adb, Android NDK, gh); Windows: .\tg or pnpm tg
./tg web              # Build mods and start the dev app at http://localhost:5173/app/
./tg dev push         # Build and push the working tree to RAM on the goggles
./tg logs -f          # Follow unified device, bridge, and kernel logs
./tg dev test         # Run host test suite (tgd safety, install flow, planner, DUML)
```

Documentation: [Development & releases](docs/dev.md) · [Writing a mod](docs/mods.md) · [Architecture](docs/architecture.md) · [Safety & hardware status](docs/safety.md) · [Agent instructions](AGENTS.md)

Pull requests are welcome. Every PR is built by CI, and `./tg dev push --pr=<n>` tries its
bundle on your goggles without installing anything.

<details>
<summary><b>Repository layout</b></summary>

```text
contract/        Single source of truth for device paths, labels, limits, and firmware matrix
device/sdk/      Mod SDK (tg.h) and shared hardware hub interface (tg_hub.h)
device/runtime/  tgd (launcher, supervisor, installer), preload loader, init .rc
device/core/     core.display, core.menu, core.settings, core.hub
mods/<id>/       Mod manifest (mod.json), C sources, assets, and optional web/Panel.svelte
host/core/       Shared TypeScript core used by both the web app and CLI
host/cli/        ./tg CLI
host/web/        SvelteKit static web app
```

</details>

## License

AGPL-3.0-or-later. Based on [toolya](https://toolya.dev) and [natartos](https://github.com/grom-labs/natartos) by grom-labs; see [NOTICE](NOTICE). Not affiliated with, authorized, or endorsed by DJI.
