# Assassin's Creed II (PC) – Android port

The PC version of **Assassin's Creed II** as a native Android app (arm64), playable offline with
local savegames. Two editions are supported from the same codebase:

- **Lazy JIT Edition (Recommended — Direct APK, no PC build required):** Download the clean-room
  APK (~8 MB, **zero** copyrighted game code or assets, includes bundled MIT Mesa Turnip v26.0.0-R8
  for Adreno 6xx/7xx GPUs) from [Releases](https://github.com/zwaetschge/assassins-creed-2-android/releases)
  or build it with `./build.sh --lazy`. Import your legally owned **PC Steam Assassin's Creed II**
  folder or ZIP in the launcher; SteamStub 3.1 decrypts transparently in memory and an on-device
  Rust `iced-x86` + Cranelift ARM64 JIT compiles encountered x86 functions from
  `AssassinsCreedIIGame.exe` and `binkw32.dll` into a persistent ASLR-safe cache (`acjit-v1`).
- **Expert AOT Edition (Build it yourself):** Ahead-of-time static recompilation (`./build.sh
  "/path/to/Assassin's Creed 2"`) translates all 294,302+ x86 functions to C and compiles them
  natively for ARM64 with Clang `-O1`/`-O2` + register-ABI + ThinLTO for maximum performance.

In both modes a custom Win32 runtime replaces kernel32/user32/Winsock/DirectInput/XInput/DirectSound/
Orbit R2, Direct3D 9 runs on Vulkan through DXVK-Native, and audio goes through AAudio. No emulator,
no Wine, no Box64. *Assassin's Creed* is a trademark of Ubisoft; this project is not affiliated with
or endorsed by Ubisoft or Valve.

*Deutsche Version: [README.de.md](README.de.md)*

## Screenshots

<table>
  <tr>
    <td width="50%"><img src="docs/images/abstergo-lab.jpg" alt="Desmond and Lucy in the Abstergo laboratory on the AYN Odin 3"><br><sub>Abstergo laboratory on the AYN Odin 3 (real-time 3D gameplay)</sub></td>
    <td width="50%"><img src="docs/images/animus-console.jpg" alt="Desmond and Lucy at the Animus console"><br><sub>At the Animus console with Lucy</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="docs/images/subject16-wall.jpg" alt="Subject 16 Eagle Vision wall in Abstergo"><br><sub>Subject 16's glowing Eagle Vision wall</sub></td>
    <td width="50%"><img src="docs/images/title-screen.jpg" alt="Assassin's Creed II Animus 2.0 title screen"><br><sub>Animus 2.0 title screen (German UI)</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="docs/images/main-menu.jpg" alt="Main menu with DNA helix and controller glyphs"><br><sub>Main menu with DNA helix and controller glyphs</sub></td>
    <td width="50%"><img src="docs/images/intro-bink.jpg" alt="Intro recap cutscene decoded by statically recompiled binkw32.dll"><br><sub>Intro video via statically recompiled binkw32.dll</sub></td>
  </tr>
</table>

## Status

v0.1.3 (Lazy JIT + Vortex-style Mod Manager, Nexus Mods Hub & native `.CT` AutoAssembler for mods like [Definitive AC2 Parkour Mod #132](https://www.nexusmods.com/assassinscreedii/mods/132) + bundled Mesa Turnip for Adreno 6xx/7xx) & v0.1.1 (AOT). See [`port/RECOMP_STATUS.md`](port/RECOMP_STATUS.md) for current host and
device verification status.

## Quick Start (Lazy JIT APK — No PC Build Needed)

1. Download and install `AssassinsCreed2-Android-*-lazy.apk` from [Releases](https://github.com/zwaetschge/assassins-creed-2-android/releases) on your ARM64 Android device (Android 10+, Vulkan 1.1+).
2. Open **AC II Recomp → Import Game Data** and pick your legally owned **PC Steam Assassin's Creed II** folder or ZIP (~5.8 GB).
3. Tap **PLAY** (Boot #1 compiles encountered functions on-device into a persistent JIT cache; Boot #2+ starts directly from cache).

## What you need

- Your legally owned PC copy of **Assassin's Creed II**. In the `mod` branch, the Android
  importer no longer checks the EXE SHA-256 or pins the import to one reference executable.
  The runtime expects a 32-bit x86 PE image; SteamStub 3.1 is unpacked in memory when present.
  Different game revisions may still have incompatible code, assets, or runtime behavior.
- To build yourself: a machine with **Docker** (Linux, macOS, or Windows with WSL2); `--lazy` needs
  **~4 GB RAM / ~8 GB disk**, Expert AOT needs **≥ 32 GB RAM / ~40 GB disk**.
- To play: an Android device with 64-bit ARM, **Vulkan 1.1+**, Android 10+, and **~7 GB free
  storage** for the APK and imported game data.

## Build

The `mod` branch does not enforce the reference SHA-256 pins when preparing local AOT
build inputs. It still requires valid 32-bit x86 PE files; SteamStub 3.1 is unpacked when
present, while already-unpacked PE32 executables are accepted as-is. **The bundled AOT
function catalogs are still generated for the reference Steam executable.** Disabling
hash checks does not make a different game revision compatible: use a binary with a
matching code layout, or regenerate the function catalogs and lift output for that
revision before treating an AOT build as valid. The Lazy JIT APK does not use these
build-time game-file checks; it compiles the user's imported game files on-device.

```sh
./build.sh --lazy                               # Clean-room Lazy JIT APK (no game files needed)
./build.sh "/path/to/Assassin's Creed 2"        # Expert AOT APK from PC game folder
#  or: ./build.sh "/path/to/AssassinsCreed2.zip"
```

Result: `out/AssassinsCreed2-Android-<version>-lazy.apk` or `out/AssassinsCreed2-Android-<version>.apk`.

## License

Own code, tools and runtime in this repository are MIT-licensed (`LICENSE`). Third-party dependencies
(`third_party/`) keep their own licenses (`THIRD_PARTY_NOTICES.md`).
