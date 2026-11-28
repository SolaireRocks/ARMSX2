# ARMSX2 Nova — Custom Fork of ARMSX2
[![Android Custom APK](https://github.com/SolaireRocks/ARMSX2/actions/workflows/android_custom.yml/badge.svg?branch=custom)](https://github.com/SolaireRocks/ARMSX2/actions/workflows/android_custom.yml)

**ARMSX2 Nova** is a custom fork of [ARMSX2](https://github.com/ARMSX2/ARMSX2) (a free and open-source PlayStation 2 emulator based on [PCSX2](https://pcsx2.net) with native ARM64 JIT recompilers). This fork focuses on Android quality-of-life improvements, emulated-time gameplay recording and instant replay clips, expanded speed-control options, rolling save states, and a streamlined, silent UI.

## What's Changed in ARMSX2 Nova

- **Emulated-Time Gameplay Recording & Instant Replay (`Save Clip`)**:
  - Captures frames directly from the GS renderer (`GSRemotePlay`) and raw 48 kHz stereo SPU2 audio before output volume, mute, or time-stretching. Both video and audio are stamped on the emulated SPU2 audio clock, so recordings and clips always play back at 1x normal speed with full-volume game audio—even while fast-forwarding or muted.
  - Includes a live recording toggle and a rolling instant-replay buffer (`Save Clip` touch button or controller hotkey) with configurable clip length (5–120s, default 30s) and resolution (480p, 720p, 1080p default, 1440p, 4K, and Native, using HEVC above 1080p when supported) under **Settings → Overlay**, saving MP4s to `Movies/ARMSX2`.
- **Speed-Limit-Off Volume & Custom Speed Controls**:
  - Adds a dedicated **Speed Limit Off Volume** (`UnlimitedVolume`) under Audio settings so unthrottled mode has its own volume level, while fast-forward volume applies only when fast-forward is engaged.
  - Adds a **50–200% Speed Limit** slider in the in-game Performance menu alongside the presets.
  - Adds two extra opt-in fast-forward touch buttons (`FAST_FORWARD_2`, `FAST_FORWARD_3`), each with its own configurable speed, speed label, and active-state highlight.
- **Rolling Save States**:
  - Adds a **Rolling Saves** toggle and slot count (2–10) in the Save State picker. When enabled, the on-screen `SAVE` button writes to the oldest slot (empty slots first) and selects it so `LOAD` restores the newest state.
- **Streamlined, Silent Android UI**:
  - Removes the boot intro splash/animation so the app opens straight into the game library.
  - Removes the pause menu sound effect and all library/menu background music on Android.
  - Displays the underlying filename in the **Recently Played** section on the Home screen.
- **Side-by-Side Custom Android Builds**:
  - Includes a dedicated GitHub Actions workflow (`android_custom.yml`) that builds a dual-core (4k + 16k page) PGO APK as `com.armsx2.custom` (**ARMSX2 Custom**) with the in-app updater disabled, so it installs alongside official ARMSX2 builds and publishes to the `armsx2-custom-latest` pre-release as `ARMSX2-Custom.apk`.

---

## About Upstream ARMSX2

ARMSX2 is a free and open-source PlayStation 2 (PS2) emulator based on PCSX2. Its purpose is to emulate the PS2's hardware, using a combination of MIPS CPU [Interpreters](<https://en.wikipedia.org/wiki/Interpreter_(computing)>), [Recompilers](https://en.wikipedia.org/wiki/Dynamic_recompilation) and a [Virtual Machine](https://en.wikipedia.org/wiki/Virtual_machine) which manages hardware states and PS2 system memory. This allows you to play PS2 games on your phone, PC, or gaming handheld, with many additional features and benefits.

### Thank You

The ARMSX2 team is eternally indebted to the [PCSX2 project](https://pcsx2.net) it is based on. We are so fortunate to build on their 20 years of hardcore development.

## About This Fork

<img width="1920" height="1080" alt="ARMSX2" src="https://github.com/user-attachments/assets/c4170730-9fc0-4e75-9c66-bb605397a6b2" />

▶️ Watch: [PS2 Emulation on Android Has LEVELED UP](https://www.youtube.com/watch?v=noFBhUGmSYU) (Retro Game Corps)

The upstream PCSX2 project ships an ARM64 *interpreter* build for ARM, but its high-performance **JIT recompilers** (EE, IOP, VU0, VU1, and vtlb fast memory) are x86-64 only. 

**This fork exists to close that gap.** The goal is to preserve the correctness features of 20 years of PCSX2 development, while generating the fastest native ARM performance possible.

**Current status:**
- ✅ EE, VU (COP2, mVU, VU1), IOP jits fully complete with extensive unit test framework
- ✅ Enhanced interpreter with no known accuracy divergence tested against real ps2 hardware
- ✅ hardware-accurate floating point emulation in jit
- ✅ hardware-accurate software renderer
- ✅ Custom Adreno and Mali drivers with corresponding renderer backend

### Why LLMs / AI Were Used

Our development team has seasoned developers with previous compiler experience, credits on shipped PS2 games, and contributions to many emulators for other platforms.
However, we still use AI for development. Our goal is to produce the best emulator we can *by any means*. We are sensitive to the political issues surrounding AI, and we do not want our usage to be considered as a blanket endorsement of the technology.
Still, we're just too passionate about making a good emulator to not use every tool at our disposal, even if it makes us look worse in the eyes of some. This isn't about us, it's about the emulator.

## System Requirements

ARMSX2 targets ARM64 across desktop (macOS, Windows, Linux) and mobile (Android, iOS/iPadOS), all from the single shared core. See [System Requirements](https://armsx2.net/docs/system-requirements) for details, and the [ARMSX2 docs](https://armsx2.net/docs/) for setup guides.

Please note that a BIOS dump from a legitimately-owned PS2 console is required to use the emulator. See [Dumping your BIOS](https://armsx2.net/docs/dumping-bios) and [Importing your BIOS](https://armsx2.net/docs/importing-bios).

## Building

Check out our [github actions](https://github.com/ARMSX2/ARMSX2/actions/workflows/build-all.yml) for the latest build recipe
