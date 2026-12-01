# Syphon Filter: The Omega Strain — native port (play-test build)

An unofficial native port of the PlayStation 2 game *Syphon Filter: The Omega Strain* (2004) for **Windows**,
**PS Vita** (vitaGL and native GXM), and **experimental PS5 homebrew**. It is **not an emulator**: the game's systems
are rebuilt in portable C++ from the original USA executable.

**This is a work-in-progress playtest, not a finished replacement for the PS2 release.** Mission coverage,
multiplayer reliability, console compatibility and performance are still being worked on.

**No disc-extracted game data is included.** You need your own 1:1 image of the USA disc (SCUS-97264); the port reads it at run
time and never modifies it. The required size and SHA-256 are in [docs/REQUIRED_DISC.md](docs/REQUIRED_DISC.md).

This repository contains the public source snapshot and builds. Each sync commit names the development commit it
was taken from. For controls, saves, settings and troubleshooting, start with the
[player guide](tools/package/README-PLAY.md).

## Downloading a playtest build

After a successful build of `main`, download the newest **prerelease** from this repository's
[Releases page](https://github.com/zm2283145/syphon-filter-omega-strain-playtest/releases). It provides three build downloads:

| File | Use |
| --- | --- |
| `OmegaStrain-windows.zip` | Extract the `OmegaStrain` folder, then start `OmegaStrain.exe` inside it. |
| `OmegaStrain-vita-GXM.vpk` | Install the GXM renderer build (title SFOS00004) with VitaShell. |
| `OmegaStrain-ps5-PPSA99720.zip` | Extract the `PPSA99720` folder title for PS5 homebrew. |

The Vita vitaGL package is available from a successful
[Build workflow run](https://github.com/zm2283145/syphon-filter-omega-strain-playtest/actions/workflows/build.yml),
not from the prerelease downloads. All four platform jobs must succeed before a prerelease is published.
Each prerelease links its source commit and Build run; GitHub's **Code > Download ZIP** downloads source, not a
ready-to-play package.

## Playtest status

The platforms share gameplay code, but a successful build or a recorded route on Windows does not prove that the
same mission works completely on every platform.

| Area | State |
| --- | --- |
| Front end | Boot movies, title, options, agent profiles and memory card, Command Center, loadout, loading screens and debriefs. Mission selection and the LAN browser use friendly in-game mission titles |
| Mission coverage | Recorded end-to-end routes exist for Carthage, Michigan (TORONTO1–3) and selected later missions. TOKYO, MYANMAR and unrecorded routes/objectives remain in progress; loading a mission does not prove completion |
| Widescreen | True 16:9 (and wider) in levels and menus: a wider view with the HUD, headers and button hints anchored to the screen edges. 4:3, pillarbox and stretch options |
| Controls | Gamepads and keyboard / mouse; D-pad Down opens the carried-weapon drop menu |
| Port Settings page | Display, control and port options inside the game's own Options menu |
| CPU co-op partners (port-only) | Up to three offline partners with follow, combat, climbing and task commands (D-pad Up). Enable **CPU PARTNER** under Title > Options > Control; not every co-op task is implemented |
| Mods (port-only) | Replace any disc file, texture (PNG / DDS, any resolution), character, gun or level model (glTF 2.0) without touching your disc ([docs/MODDING.md](docs/MODDING.md)) |
| LAN Play (port-only) | **Play LAN > Command Center > Create Game / Join Mission**, with the restored prototype browser and peer-to-peer gameplay. No account or server is needed; see [LAN setup](#lan-and-online-play) |
| Online (port-only server) | Separate Online menu through `omega_server`: accounts, matchmaking, lobby/chat and optional gameplay relay. The server does not run an authoritative game simulation |
| Windows | Direct3D 11 is the default/reference renderer; optional Vulkan 1.3. Gamepads, keyboard and mouse are supported |
| PS Vita | vitaGL and native GXM builds share the gameplay core. Hardware compatibility, in-level performance and memory use remain work in progress |
| PS5 | Experimental homebrew folder title `PPSA99720`, with a native platform layer and OpenGL renderer; not an official retail-console package |

## What does not work yet

- **Campaign and fidelity:** recorded routes do not cover every objective branch, restart, save transition or a full
  campaign. TOKYO and MYANMAR still have incomplete coverage; later missions may stop at an unimplemented feature.
- **CPU partners:** partners cannot follow jumps, and lift use, stealth behaviour and some team tasks remain
  incomplete. CPU partners are for offline play; LAN and online sessions use human teammates.
- **LAN and online gameplay:** expect synchronization bugs. Recent frontend-to-gameplay checks used two Windows
  processes on one machine in TORONTO1 and TORONTO2, not two physical PCs. Broadcast discovery, firewalls and reliable
  full-mission co-op still need real-network playtesting. Headset voice is not enabled.
- **Console builds:** sharing the PC gameplay core does not establish PC-level mission coverage or performance on
  Vita or PS5. The PS5 target requires a compatible homebrew environment.

## Playing on Windows

You need 64-bit Windows 10 or 11, a Direct3D 11 GPU and your disc image.

1. Download `OmegaStrain-windows.zip` and extract the whole `OmegaStrain` folder somewhere writable, such as
   `C:\Games\OmegaStrain`. Keep the supplied DLLs and `config` folder beside the executable.
2. Start `OmegaStrain.exe`. Select your own supported disc image if prompted. The launcher checks its size and
   SHA-256, derives the needed tables locally, and starts the game; it never modifies the image.
3. Keep your saves and settings in the play folder's `local\` directory. Back it up before replacing a playtest build.

Controls, settings (`local\port_settings.txt`), cheats, CPU partners, mods, saves and online hosting are in the player
guide, [tools/package/README-PLAY.md](tools/package/README-PLAY.md), which is copied into the play folder.

In windowed mode, use the standard title-bar **Minimize**, **Maximize / Restore** and **Close** buttons.
**F11** or **Alt+Enter** switches fullscreen/windowed mode. To pause the whole application, use **Esc**, **Pause/Break**
or **Alt+Space → Pause application**; repeat to resume. **F7** opens the port menu (Port Settings, Cheats). The game
starts as the PS2 version (4:3 picture, 30 fps, native resolution); its enhancements are in Port Settings. The title shows **[PAUSED]**. Switching focus,
minimizing or using Win+D does not automatically pause or resume it.

## Playing on PS Vita

You need a Vita (or PS TV) with HENkaku / Enso, VitaShell, and `libshacccg.suprx` in `ur0:data/`. That file is the
shader compiler: extract it from your own firmware, for example with the ShaRKBR33D homebrew (other vitaGL homebrew
needs it too).

1. Download `OmegaStrain-vita-GXM.vpk` from a prerelease, or build `omega_vita.vpk` (below), and install it with VitaShell.
2. Copy your disc image to `ux0:data/omega_strain/omega_strain.iso`.
3. Start **Omega Strain**. The first start compiles the shaders (with a progress bar) and prepares data from the
   disc, which can take a minute or more on black screens. Later starts are quicker.

**Controls:** the buttons are as on the PS2, and L / R are L1 / R1. The touch panels stand in for L2 / R2 / L3 / R3:
on each panel, top-left is L2, top-right R2, bottom-left L3 and bottom-right R3. Either panel can be turned off in
`ux0:data/omega_strain/vita_input.ini`. START + SELECT quits, and SELECT with R held shows the frame-rate overlay.
Settings use the PC's format in `ux0:data/omega_strain/port_settings.txt` (for example `aspect=pillarbox`).

## Playing on PS5 (experimental homebrew)

This download is a **folder title**, not a retail/PSN package or an installer for an unmodified PS5.
In a compatible homebrew environment, place the extracted `PPSA99720` folder under `/data/homebrew/` and use that
environment's folder-title loader.

Supply your own supported disc image as `/data/omega_strain/omega_strain.iso` or
`/mnt/usb0/omega_strain.iso` (`/mnt/usb1/omega_strain.iso` is also checked). The game verifies the image before
starting. Settings, saves and derived data normally live under `/data/omega_strain/`, with `/download0` as the
fallback when that directory cannot be written.

## LAN and online play

**LAN is opt-in and needs no server, account or relay.** On each Windows PC, set `lan_play=1` in
`local\port_settings.txt`, or launch `OmegaStrain.exe --lan-play`. After loading your agent, choose **Play LAN**
to enter **Command Center**.

1. **Host:** choose a multiplayer mission, open its panel, select **Create Game**, configure the mission, and begin.
2. **Join:** open a multiplayer mission's panel and choose **Join Mission**. The restored prototype browser lists
   discovered games across missions, with friendly mission titles, host names and player counts. Up/Down selects a
   game and Cross joins; joining adopts the host's mission even if you selected a different mission earlier.
3. **Back/cancel:** Triangle opens the browser's original Create/Join choice; Triangle again returns to Command
   Center. While connecting, Triangle cancels the pending join.

Use the **same build and compatible mods** on every PC. Allow the game on your private network:
UDP **47524** for discovery and UDP **47525** for gameplay. Physical-PC discovery/firewall testing remains open.
This LAN mode is **not compatible with PS2/PCSX2 LAN clients**.

**Online is a separate menu choice.** Set `online_server=<host>:<port>` in `local\port_settings.txt` to use an
`omega_server` instance; the default `127.0.0.1:10075` points to your own PC, not a public service. The server handles
accounts, matchmaking and lobby/chat, with an optional gameplay relay. Gameplay remains peer to peer; relaying
traffic does not make it server-authoritative. See the [server deployment guide](docs/ONLINE_DEPLOY.md) for hosting.

## Building from source

Players can use the downloads above without installing a compiler. This public snapshot omits development tests
and research tools; its build scripts disable tests when those files are absent.

### Windows

Needs Visual Studio 2022 or later with **Desktop development with C++** (it includes MSVC x64, CMake and Ninja).

```powershell
.\tools\build_native.ps1 -Configuration Release
.\tools\package_release.ps1 -Out C:\Games\OmegaStrain
```

The game is `local\build-native\Release\OmegaStrain.exe`. The build also makes:
- `omega_play.exe`: the same game with diagnostic options;
- `omega_mod_tool.exe`: exports textures and models from your disc for modding;
- `omega_server.exe`: the online server. It also builds on Linux; see [docs/ONLINE_DEPLOY.md](docs/ONLINE_DEPLOY.md).

### PS Vita

Needs, on Windows:
- [VitaSDK](https://vitasdk.org/), Windows-native (default `C:\vitasdk`, or set `VITASDK`), with **vitaGL**,
  **mathneon** and **vitashark** installed into it (for example with `vdpm`);
- Python 3, which draws the LiveArea images during the build;
- CMake and Ninja (the Visual Studio ones are found automatically, or put them on `PATH`).

```powershell
.\tools\build_vita.ps1 -Jobs 4
```

The package is `local\build-vita\omega_vita.vpk`. Add `-Reconfigure` after a toolchain change.

The native GXM renderer is a second package (title SFOS00004, installs beside the first): configure
`local\build-vita-gxm` with `-DOMEGA_VITA_RENDERER=gxm -DOMEGA_VITA_TITLE_ID=SFOS00004 -DBUILD_TESTING=OFF` and the
VitaSDK toolchain file, then build its `omega_vita.vpk` target.

### PS5 (homebrew)

Needs Linux or WSL (Ubuntu 24.04) with clang 18, lld 18, LLVM 18 and compiler-rt (`libclang-rt-18-dev`), CMake,
Ninja, make, Python 3, git, unzip and rsync. `tools/ps5/fetch_toolchain.sh` fetches the PS5 toolchain from its public
releases, pinned by version and sha256, into `~/ps5-app-toolchain`: the
[ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) v0.45 and
[cybervisi0n/ps5-app-sdk](https://github.com/cybervisi0n/ps5-app-sdk) with its OpenGL runtime (ps5-mesa,
ps5-opengnm-psbc, ps5-gl-runtime). Then, from Windows (it runs the fetch itself):

```powershell
.\tools\build_ps5.ps1
```

or on Linux `bash tools/ps5/fetch_toolchain.sh`, `cmake -S . -B local/build-ps5 -G Ninja
-DCMAKE_TOOLCHAIN_FILE=cmake/ps5/ps5.toolchain.cmake -DCMAKE_BUILD_TYPE=Release` and
`cmake --build local/build-ps5 --target omega_ps5_package`. The folder title is `local/build-ps5/PPSA99720`.

### Automatic builds

Every push builds the Windows package, both Vita packages and the PS5 folder title (with the pinned toolchain above)
on GitHub Actions (`.github/workflows/build.yml`). A successful build of `main` publishes a prerelease with the
Windows zip, Vita GXM VPK and PS5 zip. All four build artifacts remain available under the run's **Artifacts** for
30 days; vitaGL is available there, but not in the prerelease.

## Reporting problems

Open an issue saying what you did and what happened, with the log:
- **Windows:** `local\omega_strain.log` in the play folder, plus both files in `local\crashes\` if it crashed or
  stopped with an error;
- **Vita:** `ux0:data/omega_strain/omega_vita.log`, plus the newest `ux0:data/psp2core-*.psp2dmp` after a crash.
- **PS5:** `/data/omega_strain/omega_ps5.log` and `gl-stdout.log` (or the copies under `/download0` when using
  that fallback directory).

Include the release/source commit, platform, mission and where it failed, whether mods or CPU partners were enabled,
and whether this was offline, LAN or online play. For networking problems, include logs from both players.
Never attach disc images, extracted game files, BIOS files or memory-card images.

## Legal

This repository contains the port's own code and documents plus explicitly supplied
shell artwork and selection music under `config/windows` and `config/ps5`. Disc images,
extracted game assets and original executables must not be added. *Syphon Filter* is a trademark of Sony Interactive Entertainment. This is an
unofficial fan project, not affiliated with or endorsed by Sony or Bend Studio.

## License

The port's source code is licensed under the GNU General Public License v3.0 (see LICENSE). The supplied shell artwork/music remains the property of its respective rights holders and is not covered by the code license; see the READMEs in `config/windows` and `config/ps5`. Syphon Filter: The Omega Strain belongs to its rights holders, and you need your own copy of the game disc to play.
