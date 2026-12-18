# AnotherLetsGoRecomp

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

> [!NOTE]
> **This is a hard fork of [Let's Go Recomp](https://github.com/raulzrrs/letsgo-recomp) by raulzrrs.** The original
> author appears to be inactive and the project no longer maintained, so development continues here, with the full
> history of the original. All credit for the work up to version 0.7.8 goes to raulzrrs and the contributors listed
> below.

A native Windows and Linux port of **Pokémon: Let's Go, Eevee!** and **Let's Go, Pikachu!** (Nintendo Switch), made by
**static recompilation**: the game's ARM64 code is translated into C and compiled for your PC, and a runtime stands in
for the Switch (system services, NVN graphics on Vulkan, audio, controllers). **It is not an emulator.** Built on
**[LAS Recomp](https://github.com/peiikai/LASRecomp)** by Peiikai.

> [!IMPORTANT]
> **No game files are included.** You need your own legally obtained copy of *Let's Go, Eevee!* or *Pikachu!*,
> extracted (the `exefs` and `romfs` folders). A fan project, not affiliated with Nintendo, The Pokémon Company, Game
> Freak or Creatures.

> [!NOTE]
> **Work in progress.** The game hasn't been played from start to finish on this port yet. Bug reports, fixes and
> improvements are very welcome: open an issue or a pull request ([CONTRIBUTING.md](CONTRIBUTING.md)).

![Original settings vs. Let's Go Recomp 0.5.0 in Pewter City Gym](https://github.com/raulzrrs/letsgo-recomp/releases/download/v0.5.0/screenshot-compare-gym.jpg)

![Original settings vs. Let's Go Recomp 0.5.0 on a route](https://github.com/raulzrrs/letsgo-recomp/releases/download/v0.5.0/screenshot-compare-route.jpg)

*The same frame rendered by this port with the game's original settings (left) and 0.5.0's (right); below, the marked
area at 2x. Not Switch captures.* ▶ [Showcase video](https://youtu.be/mGk-wBu1wCk)

## Features

- Native code, up to **4K** internal resolution, any window size, fullscreen
- Anti-aliasing **SMAA**, **TAA** or **AMD FSR 3.1** (also upscales); **FSR 1** for a lower resolution
- **Ambient occlusion (SSAO**, with contact shadows at Ultra**)** and **indirect light (GI)**, smooth shadows, 16x anisotropic filtering
- The game's **30 fps**, or **60 / 120 fps** in the overworld (experimental), plus **frame generation** (2x / 3x / 4x, any GPU)
- **2x interface** images and sharper text
- **Mods**: fan translations and other LayeredFS mods, several at once
- Keyboard and mouse (aim Poké Balls, touch screen) and any controller, with the Nintendo or Xbox button layout (or Nintendo with only A and B swapped); every key rebindable
- Experimental **wild battles** (a classic battle, then the capture) and **skip controller selection**
- Shaders cached on disk

## Launcher

<table>
<tr>
<td><img src="docs/images/launcher-game.png" alt="Game page"></td>
<td><img src="docs/images/launcher-graphics.png" alt="Graphics page"></td>
<td><img src="docs/images/launcher-mods.png" alt="Mods page"></td>
</tr>
</table>

In the game, **F12** opens the same settings, applied at once:

![The F12 settings in the game](docs/images/f12-menu.png)

## Requirements

| | |
|---|---|
| OS | Windows 10 or 11, 64-bit; or Linux x86-64 (AppImage, a recent distribution) |
| CPU | x86-64 with SSE4.2 (Intel Nehalem / AMD Bulldozer or newer); AVX2 (Intel Haswell / AMD Zen or newer) recommended: without it the game code is built for older CPUs and runs slower |
| GPU | Vulkan 1.3 |
| RAM | about 4 GB while playing (5.2 GB during the one-time setup) |
| Disk | about 6 GB free |

## Supported games

- *Let's Go, Eevee!* and *Let's Go, Pikachu!*, any region, from your own dump (cartridge or eShop)
- **1.0.0** (the base game) of either, and *Eevee* **1.0.2** (the update), for every option; the other updates are
  accepted, less tested, without the frame rate, wild battles and controller options
- `.xci` / `.nsp` files must be extracted first

Most tested with *Eevee* 1.0.0; *Pikachu* 1.0.0 less.

## How to play

1. Download `AnotherLetsGoRecomp-<version>-Windows-x64.zip` from [Releases](../../releases) and unzip it into a folder you can
   write to.
2. Open **`AnotherLetsGoRecomp.exe`** (if Windows warns, **More info** → **Run anyway**).
3. On the **Game** page, click **Select game folder...** and pick the folder with `exefs` and `romfs`.
4. Wait while it copies the files and recompiles the game for your PC (only once: 22 minutes measured on a 20-thread CPU, longer with fewer threads).
5. Click **Play**.

Everything stays in that folder (settings, saves, mods). To update, unzip a new release over it. For both games, use
one folder each.

### Linux (AppImage)

1. Download `AnotherLetsGoRecomp-<version>-Linux-x86_64.AppImage` from [Releases](../../releases), make it executable
   (`chmod +x AnotherLetsGoRecomp-*.AppImage`) and start it.
2. Steps 3 to 5 as above. The AppImage is read-only, so game files, saves, settings, mods and the recompiled game
   code go to `~/.local/share/lasrecomp/` (`$XDG_DATA_HOME/lasrecomp`); the log is `lasrecomp.log` there.

FSR 3.1 is Windows-only (AMD ships it as a DLL); on Linux the upscaler is FSR 1. Building the AppImage yourself:

```sh
python -m venv .venv && .venv/bin/pip install capstone unicorn lz4 pyinstaller
tools/fetch_zig.sh            # the compiler the launcher builds the game code with
make gen-helper               # the game code generator (its last step, pe_no_cfg.py, is Windows-only: ignore it)
tools/build_deps_linux.sh     # an LGPL FFmpeg with just the game's codecs (needs clang, nasm)
tools/build_appimage.sh       # -> build/dist/AnotherLetsGoRecomp-<version>-Linux-x86_64.AppImage
```

Needs clang, lld, SDL3, shaderc, the Vulkan headers and loader, patchelf.

### RecompLauncher

[RecompLauncher](https://recomplauncher.com) installs and updates AnotherLetsGoRecomp from the releases and sets it up for
you: point it at your extracted game folder, it checks the game, copies the files and builds the game code (the same
setup as the start screen, run as `AnotherLetsGoRecomp --prepare --game=<folder>`), then Play starts straight into the game.
The main settings are on the game's page. Under the launcher everything (game files, saves, settings, mods, cache, the
log) goes into the game's `recompdata` folder, which the launcher backs up and moves with the game.

## Multiplayer

Link Trade and Single / Double Battles work with other players of this port, both locally and over the internet:

- **Local (Nearby player):** players in the same network find each other on their own (LAN, Wi-Fi). Players
  elsewhere can play this way too over a **VPN** that puts them into one network (WireGuard, Tailscale, ZeroTier,
  ...); addresses that aren't found on their own can be typed in **F12 → Multiplayer → Connect by IP address**. Works without internet.
- **Online (Faraway player):** works out of the box: choose *Faraway player* and the same link code. Players meet through public WebTorrent trackers (same game mode and link code) and then play directly with each
  other, no server in between. **This needs IPv6**: both players need a working public IPv6 connection. Without IPv6,
  play as a local game over a VPN instead (see above). While searching, your IPv6 address is shared with the trackers
  and the other player; to play only locally, turn off **Find players online** in the launcher or under
  **F12 → Multiplayer**.

Details, ports and troubleshooting: [docs/MULTIPLAYER.md](docs/MULTIPLAYER.md).

## Cheats

**F12 → Cheats** has cheats you can turn on one at a time, for Let's Go Pikachu and Let's Go Eevee:

- **Pokémon:** all Pokémon shiny, shiny while holding B, pause when a shiny is rolled (A to continue), always 6 perfect IVs
- **Battle:** infinite HP and infinite PP for your own Pokémon
- **Money and bag:** max money, 999 of every medicine, power-up, catching and battle item and candy, all TMs
- **World:** catch combo (100 / 200 / 999), play as Pikachu or Eevee

The code cheats are found in the game by their instructions, not by fixed addresses, so they work on every version;
a cheat the game version doesn't have is greyed out. The money and bag cheats wait until your save is loaded.
**While any cheat is on, online play is off** and can't be turned on, so online battles and trades stay fair; turn
all cheats off to play online again. Local play (LAN / VPN) is not affected. Cheats change your save once you save,
so back it up first.

## Mods

On the **Mods** page, **Install a mod...** takes the `.zip` / `.rar` / `.7z` as downloaded (Atmosphere LayeredFS
packs: translations, textures, models). Tick the ones to use; where two change the same file, the higher one wins.
Mods of the game's code (exefs, IPS, cheats) don't work. Tested with the Brazilian Portuguese fan translation by
**Pokémon Switch Brasil** (not included; distributed by its authors).

## Known issues

- 60 / 120 fps and frame generation are experimental; battles and captures stay at 30 fps
- Wild battles don't split experience yet
- Switching to TAA while playing shows one or two black frames
- The 2x interface shows a few frames of thin stripes during an area change
- Mystery Gift, the Poké Ball Plus and the second player aren't supported (multiplayer: see
  [Multiplayer](#multiplayer))

Crashes: please open an issue with `lasrecomp.log` ([CONTRIBUTING.md](CONTRIBUTING.md)). What changed in each
release: [CHANGELOG.md](CHANGELOG.md).

## Credits

- **[LAS Recomp](https://github.com/peiikai/LASRecomp)** by **Peiikai**: the recompiler and runtime this port is built on
- **Iván Serrano ([@Vancete](https://github.com/Vancete))**: the F12 menu, TAA and FSR 3.1, the 2x interface and sharper
  text, frame generation (FSR 3.1's, then the in-house 2x / 3x / 4x), 120 fps and the walking fix, skipping the
  controller screen, the menus' look, the Xbox controller layout, SSAO Ultra
- **Pokémon Switch Brasil**: the Brazilian Portuguese fan translation used in testing
- Libraries: SDL 3, FFmpeg (LGPL), Dear ImGui, Vulkan Memory Allocator, shaderc, SMAA, AMD FidelityFX (FSR 1, FSR 3.1),
  bcdec, stb, waifu2x-ncnn-vulkan, the Baloo 2 font (OFL), Capstone, Unicorn, PyInstaller, Zig

## License

The code in this repository is under the [MIT license](LICENSE), like LAS Recomp; third-party components keep their
own licenses. It grants no rights to the game. *Pokémon* and *Let's Go* are trademarks of their respective owners.
