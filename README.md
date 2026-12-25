<!--
SPDX-FileCopyrightText: 2026 JoJo: Eyes of Heaven PC Port Contributors & shadPS4 Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

<div align="center">

# JoJo's Bizarre Adventure: Eyes of Heaven — Standalone PC Port
### Native 60 FPS NU2 Engine Unlock • 1v1 & 2v2 Steamworks P2P • Multi-Region Support • Custom Launcher

[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-blue.svg?logo=windows)](https://github.com/Huboui/JoJo-EoH-pc-port)
[![Graphics](https://img.shields.io/badge/Vulkan-1.3+-red.svg?logo=vulkan)](https://www.vulkan.org/)
[![Multiplayer](https://img.shields.io/badge/Online-Steamworks%20P2P%20%2F%20Offline-black.svg?logo=steam)](https://store.steampowered.com/)
[![License](https://img.shields.io/badge/License-GPL%20v2.0-green.svg)](LICENSE)

**A standalone PC compatibility and enhancement build for *JoJo's Bizarre Adventure: Eyes of Heaven* (`CUSA04909`, `CUSA03027`, `CUSA02631`, `CUSA04897`), built on shadPS4.**

</div>

---

## Key Features

* **True 60 FPS Engine Unlock & Online Lockstep Sync:**
  * Patches CyberConnect2's `NU2` engine VBlank divider and `target_fps` subsystem timing at runtime via region-independent AOB pattern scanning so battles run at a genuine **60 FPS at normal 1x game speed** (or optional native **30 FPS**).
  * Online P2P sessions automatically synchronize joiners to the lobby host's framerate mode (`30 FPS` or `60 FPS`) to prevent fighting-game simulation desync, and restore your local setting upon leaving the room.

* **Native 3D Resolution Scaling & Hor+ Ultrawide Camera:**
  * Patches internal `NU2` 3D render targets (`540p`, `720p`, `900p`, `1080p`, `1440p`, `4K`) and 3D camera aspect ratio (`16:9`, `21:9 Ultrawide`, `16:10`, `4:3`) directly in the engine without 2D UI stretching.
  * Persistent SPIR-V & Vulkan driver pipeline caching (`vk_driver_pipeline_cache.bin`), AMD FSR 1.0 + RCAS sharpening, and optional fast shader math / fetch shader inlining.

* **Steamworks P2P Multiplayer (1v1 & 2v2) + Full Offline Play:**
  * Dynamically loads `steam_api64.dll` at runtime when present — **no Steam requirement for offline Story Mode or Free Battle**, and zero compile-time dependency on proprietary SDK binaries.
  * Full `SceNpMatching2`, `SceNpSignaling`, and `SceNpWebApi` translation over Steam Lobbies and Steam Networking Messages (`10.244.0.0/16` deterministic 4-player virtual mesh with UDP port multiplexing).
  * Supports **1v1**, **2v2 (up to 4 players)**, **Worldwide Public Room Search** (`Search Session`), and **Steam Overlay Invites** (`Shift+Tab`).

* **Multi-Region Game & DLC Auto-Detection:**
  * Automatically detects US (`CUSA04909`), EU (`CUSA03027`), JP (`CUSA02631`), and Asia (`CUSA04897`) dumps in `game_data/` via `param.sfo` and `npbind.dat`, and mounts all installed DLC subdirectories automatically.

* **Full Gamepad, Keyboard, NumPad & Mouse Controls:**
  * Event-driven SDL3 Gamepad/XInput handling (Xbox, DualShock 4, DualSense) without guest-thread polling freezes.
  * Interactive launcher remapper for **Keyboard keys**, **NumPad keys (`kp0`–`kp9`)**, **Mouse buttons & scroll wheel**, **Mouse-to-Right-Stick camera** (`F7` live cursor lock toggle), and **Gamepad buttons/triggers**.
  * Hash-based custom HUD button prompt replacement (`user/custom_textures/{PlayStation,Xbox,Keyboard}/<XXH3_64>.png`) with real-time `Auto` input-device switching.

---

## Directory Layout

Place your legally dumped game folder (any region) inside `game_data/` next to the executable:

```text
JoJo EoH/
├── shadps4.exe                      <-- Pre-game Launcher & Emulator Executable
├── steam_api64.dll                  <-- Optional: enables Steamworks P2P Online Multiplayer
├── steam_appid.txt                  <-- Created automatically (480)
├── launcher_config.json             <-- Saved Launcher, Graphics & Control Settings
├── user/                            <-- Save Data, Shader/Pipeline Cache, Input Configs, Custom Prompts
│   └── custom_textures/             <-- Optional HUD prompt packs (PlayStation/, Xbox/, Keyboard/)
└── game_data/
    └── CUSA04909/                   <-- Or CUSA03027 (EU), CUSA02631 (JP), CUSA04897 (Asia)
        ├── eboot.bin
        ├── sce_sys/
        └── ...
```

> [!NOTE]
> No proprietary Sony cryptographic keys, firmware modules, or copyrighted game assets are included in this repository. Viewing encrypted `.trp` trophy archives before unlocking them in-game requires configuring your own `ReleaseTrophyKey` in `user/keys.json`.

---

## Playing Online Multiplayer

1. Place `steam_api64.dll` next to `shadps4.exe` and make sure your Steam client is running and logged in.
2. Launch the game and verify `[ONLINE READY]` in the **General & Multiplayer** tab.
3. **Host a Room:** `Online Battle` -> `Player Match` -> `Create Session` (1v1 or 2v2).
4. **Join a Public Room:** `Online Battle` -> `Player Match` -> `Search Session`.
5. **Invite Friends:** Press `Shift + Tab` to open the Steam Overlay and select **Invite to Game**.

---

## Building From Source

### Prerequisites
* Windows 10/11 (64-bit)
* Visual Studio 2022+ (C++ Desktop Development workload)
* CMake 3.24+ & Ninja
* LLVM / `clang-cl`

### Build Commands
```bat
git clone --recursive https://github.com/Huboui/JoJo-EoH-pc-port.git
cd JoJo-EoH-pc-port

cmake -B build -G "Ninja" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DSHADPS4_ENABLE_UPDATER=OFF
cmake --build build --config Release
```

---

## Legal Disclaimer & Credits

* *JoJo's Bizarre Adventure: Eyes of Heaven* is © **Bandai Namco Entertainment Inc.** and **CyberConnect2 Co., Ltd.**
* *JoJo's Bizarre Adventure* is © **Hirohiko Araki / SHUEISHA Inc.**
* Built upon the open-source [**shadPS4 Emulator Project**](https://github.com/shadps4-emu/shadPS4) under the **GPL-2.0-or-later** license.
