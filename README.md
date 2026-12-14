# m1ddc-wrapper (`m1ddc-gui.app`)

An ultra-lightweight, pure-C macOS menu bar & global hotkey GUI wrapper around [`m1ddc`](https://github.com/waydabber/m1ddc), powered by a coalesced brightness engine modeled on [SmartTaskbarPlusPlus](https://github.com/anmolbyte/SmartTaskbarPlusPlus).

All GUI, hotkey management, DDC scheduling, `DisplayServices` integration, JSON settings persistence, and unit/concurrency tests live in a single C file ([`sources/m1ddc_gui.c`](sources/m1ddc_gui.c)) statically linked against `libm1ddc.a`.

---

## Highlights

- **Minimal Footprint (`0.0%` idle CPU)**: Built directly in C11 against AppKit/CoreGraphics/CoreText (`objc_msgSend`) and Carbon `RegisterEventHotKey`. Uses zero background polling timers and drops back to macOS Accessory mode (`LSUIElement`) when the Settings window closes.
- **No Accessibility or Input Monitoring Prompts**:
  - Global hotkeys use Carbon's `RegisterEventHotKey` with conflict detection.
  - Built-in / Apple display brightness updates when using macOS keyboard brightness keys (`F1`/`F2`), Control Center, or Auto-Brightness are driven by `DisplayServices` push notifications rather than keyloggers or timers.
- **Live Menu Bar Pill / Square Indicator**: Displays current brightness for connected monitors (in either `%` percentage or `pts` points) and opens per-monitor sliders on click.
- **Multiple & Persistent Shortcuts Across Unplugs**:
  - Bind one or many keyboard shortcuts per monitor, or target **All Displays**.
  - Same hotkey can trigger multiple rules simultaneously.
  - Monitors are tracked by persistent hardware ID (`vendor:model:serial`, upgraded from CG/EDID UUIDs), keeping shortcuts and external-monitor nicknames intact when tandem displays are unplugged, swapped between ports, or used in clamshell mode.
- **Full DDC/CI Feature Support**: Shortcuts can control **Brightness**, **Contrast**, **Red / Green / Blue Gain**, **Speaker Volume**, **Mute**, **Power Mode**, and **Input Source** (with preset codes or custom VCP values).
- **SmartTaskbar++ DDC Engine**: Optimistic UI coalescing, single dedicated worker thread, 30 ms per-monitor I2C bus pacing, 2-second hardware read cache for relative VCP adjustments, VCP max scaling, stale I2C handle reacquisition, wake/hotplug delayed retry, and direct `IOAVService` support for inactive inputs.
- **Built-in vs External Ergonomics**:
  - Built-in Apple displays automatically use native `DisplayServices` / `CoreDisplay` brightness with self-echo and rounding bounce suppression (no nickname clutter needed).
  - External displays support custom nicknames, offline card preservation, and per-display forget controls.

---

## Building, Testing & Launching

Requires Apple Command Line Tools (`clang`, `make`) on macOS 12+ (Apple Silicon).

```shell
# Build m1ddc CLI, libm1ddc.a static library, and m1ddc-gui.app
make

# Clean rebuild
make re

# Run ASan + UBSan unit & multithreaded concurrency test suite
make test

# Launch the GUI app (opens Settings; closing the window keeps it in the menu bar)
open m1ddc-gui.app

# Launch silently in the menu bar only
./m1ddc-gui.app/Contents/MacOS/m1ddc-gui --silent
```

### Runtime Options (`m1ddc-gui`)

| Flag | Effect |
| --- | --- |
| `--silent`, `--background` | Start as menu bar accessory without opening Settings. |
| `--settings` | Force opening Settings on launch (or bring the running single instance to front via IPC). |
| `--read-wait <ms>` | Override DDC/CI reply wait (`1`–`1000` ms; persisted value is also configurable in Settings → General & Backup). |

### Data & Architecture Layout

- **Source & Assets**:
  - [`sources/m1ddc_gui.c`](sources/m1ddc_gui.c) — complete GUI, hotkey, brightness engine, JSON DOM, and test suite.
  - [`sources/AppIcon.icns`](sources/AppIcon.icns) — transparent multi-resolution macOS app icon bundled into `m1ddc-gui.app/Contents/Resources/AppIcon.icns`.
  - [`sources/`](sources) & [`headers/`](headers) — upstream `m1ddc` CLI (`ioregistry`, `i2c`, `avservice`, `m1ddc`).
  - [`Makefile`](Makefile) — builds `m1ddc`, `library/libm1ddc.a`, `library/libm1ddc.h`, and `m1ddc-gui.app`.
- **User Config**: `~/Library/Application Support/m1ddc-wrapper/settings.json` (plus JSON export/import from Settings → General & Backup).
- **Login Item**: When **Start on Login** is enabled, writes `~/Library/LaunchAgents/com.anmolbyte.m1ddc-wrapper.plist` launching with `--silent`.

---

## Packaging as a Standalone App for Distribution

`m1ddc-gui.app` statically links `libm1ddc.a` and uses only built-in macOS frameworks, so it has zero Homebrew or `/usr/local/bin/m1ddc` runtime dependencies. Locally built bundles are ad-hoc signed and run directly on your machine; to distribute standalone `.app`/`.dmg` releases to other users cleanly:

1. **Developer ID Signing & Notarization**: Replace the ad-hoc `codesign --force --sign -` step in `Makefile` with a `Developer ID Application` certificate (`--options runtime --timestamp`) and submit a zip/dmg via `xcrun notarytool submit ... --wait`, then `xcrun stapler staple m1ddc-gui.app` (without this, Gatekeeper on other Macs quarantines/blocks downloaded builds). Note that direct `IOAVService` DDC/CI and `DisplayServices` require **non-sandboxed** distribution (outside the Mac App Store).
2. **Launch-at-Login Relocation (`SMAppService` or Path Refresh)**: The current `LaunchAgents` plist records the executable path active when toggled on; if a user enables Launch at Login from `~/Downloads` and later moves `m1ddc-gui.app` to `/Applications`, the plist path becomes stale unless updated on launch or migrated to `SMAppService.mainApp` (macOS 13+).
3. **DMG / ZIP Packaging & Auto-Update (Optional)**: Package into a compressed `.dmg` with an `/Applications` drop symlink (or distribute via Homebrew Cask), and optionally add an update checker (e.g. GitHub Releases / Sparkle) plus copyright/version metadata in `Info.plist`.
4. **Architecture Scope**: `IOAVService` DDC/CI targets Apple Silicon (`arm64`) only; `Makefile` sets `-mmacosx-version-min=12.0` (`arm64` Mach-O).

---

# `m1ddc` (Underlying CLI)

Controls external displays using DDC/CI on Apple Silicon Macs, including displays connected through USB-C/DisplayPort Alt Mode and supported built-in HDMI ports.

> [!WARNING]
> DDC/CI via `IOAVService` does not support Intel Macs. For free DDC control across all Macs and ports, see [BetterDisplay](https://github.com/waydabber/BetterDisplay#readme).

## CLI Installation

```shell
make binary
./m1ddc
```

Run `make install` after `make` to install the CLI to `/usr/local/bin`. Run `make lib` to build `library/libm1ddc.a` and `library/libm1ddc.h`.

## CLI Usage Examples

```shell
# Set contrast to 5 on the default display
m1ddc set contrast 5
# Read the current brightness
m1ddc get luminance
# Set red gain to 90
m1ddc set red 90
# Decrease volume by 10
m1ddc chg volume -10
# List displays, then set volume to 50 on display 1
m1ddc display list
m1ddc display 1 set volume 50
# Switch the display with this UUID to DisplayPort 1
m1ddc display 10ACB8A0-0000-0000-1419-0104A2435078 set input 15
# Allow 80 ms for a reply when reading the current input
m1ddc --read-wait 80 get input
```

## CLI Options

Put options before the command and any display selector:

| Option | Effect |
| --- | --- |
| `-v`, `--verbose` | Print which display is used. |
| `--read-wait ms` | Wait `1` to `1000` ms before reading a DDC reply (default `50` ms). |

## CLI Commands

```text
m1ddc [options] [display <selector>] <command> <control> [value]
m1ddc display list [all] [detailed]
m1ddc help
```

| Command | Result |
| --- | --- |
| `get <control>` | Print the current value. |
| `max <control>` | Print the maximum reported value. |
| `set <control> <value>` | Write `<value>` and print `Writing N` on success. |
| `chg <control> <delta>` | Read current + max, add signed `<delta>`, clamp `0..max`, and write. |

### Supported Controls

| Control | Alias | Values |
| --- | --- | --- |
| `luminance` | `l` | Brightness, usually `0`–`100`. |
| `contrast` | `c` | Contrast, usually `0`–`100`. |
| `red`, `green`, `blue` | `r`, `g`, `b` | Color channel gain, usually `0`–`100`. |
| `volume` | `v` | Speaker volume, usually `0`–`100`. |
| `mute` | `m` | `on` (`1`) mutes, `off` (`2`) unmutes. |
| `standby` | `s` | Numeric power mode (VCP `0xD6`). |
| `input` | `i` | DP 1 = `15`, DP 2 = `16`, HDMI 1 = `17`, HDMI 2 = `18`, USB-C = `27`. |
| `input-alt` | `I` | Alternate LG input codes (`208`, `209`, `144`, `145`, `210`). |
| `pbp` | `p` | Dell PIP/PBP layout (`0`, `33`, `34`, `36`, `43`, `44`, `65`). |
| `pbp-input` | `pi` | Secondary Dell PIP/PBP input (`15`, `16`, `17`, `18`, `15953`). |
| `kvm` | `k` | Dell KVM switch (`1728`, `65280`). |
| `asus-kvm` | | ASUS USB upstream (`2` = USB-B, `3` = USB-C). |

## Display Selection

`display list` scans macOS displays (`display N` starts at `1`). `display list all` scans up to 8 external DDC services directly (`display serial=<alphanumeric_serial>` selects displays currently showing another input). Supported selection methods: `id`, `uuid`, `edid`, `seid`, `basic`, `ext`, `full`, `serial`.

## Credits

- Original `m1ddc` by [@waydabber](https://github.com/waydabber) — thanks to [@tao-j](https://github.com/tao-j), [@alin23](https://github.com/alin23), and [@ybbond](https://github.com/ybbond).
- Wrapper brightness coalescing architecture inspired by [SmartTaskbarPlusPlus](https://github.com/anmolbyte/SmartTaskbarPlusPlus).
