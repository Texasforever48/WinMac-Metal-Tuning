# WinMac V20 for Apple Silicon

[Download the Mac app](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/download/v20/WinMac-V20-macOS-arm64.zip) · [Release notes](https://github.com/Texasforever48/WinMac-Metal-Tuning/releases/tag/v20) · [中文](../README.md)

This community project tunes the WinMac Metal bridge for GTA 6 using the Series X profile. It targets native 1920×1080 at 24 FPS, with hardware ray tracing, same-resolution MetalFX temporal anti-aliasing and no frame generation. The download contains the launcher, two compiled bridge libraries, a preset and notices. It contains no game, game shaders, saves, caches, Silvex or Wine.

## Install and play

1. Use an Apple Silicon Mac with macOS 26.4 or newer. Set up [Silvex](https://github.com/zidhuship/silvex) with **WinMac 1.3-6**, Rosetta and its graphics dependencies. Quit other WinMac games. Have your own lawfully obtained game ready.
2. Unzip **WinMac-V20-macOS-arm64.zip**, drag **WinMac V20.app** to Applications and open it. If asked, select your installed `WinMac-1.3` folder. The app is ad hoc signed and has no Apple Developer ID signature or notarization. Check the [SHA-256 digest](../release/WinMac-V20-macOS-arm64.zip.sha256) and origin before following [Apple’s guidance](https://support.apple.com/guide/mac-help/mh40616/mac). Stop if macOS reports malware or damage.
3. Select your `Game` folder or its parent and click **Choose & Play**. Leave several GB free for local caches. The first run prepares shaders and pipelines, then launches automatically. At the Player prompt, press Return.

Open the app again to reuse the selected folder. Hold **Option** when opening to change it or **Shift** to recheck the caches. The app shares the installed Wine environment. It uses its own `~/Library/Application Support/WinMac-V20/` folder for `session/Saves/`, `session/Cache/`, `session/MetalCache/` and logs. New installations start with empty saves. Back up your V20 saves before removing its data. Keep path records and logs private.

## What changed

V20 reuses small read-only uniform blocks, combines compatible depth and stencil readbacks, compacts Metal 4 descriptors, shares index headers between adjacent triangles and skips unnecessary finishing work. Earlier changes include CPU batch validation, ray tracing geometry work, water and reflection synchronization, color, highlights, fine lines and frame pacing.

We checked the opening on an M5 Pro with 48 GB, macOS 27.3 and Silvex 1.2.3. Warm-up took roughly six minutes on this machine, with 28,142 of 28,164 pipelines processed. The missing opening scene rendered after warm-up. Some effects may still be incomplete. A separate development run averaged 23.61 FPS. Performance varies with scene and hardware.

[Rendering notes (Chinese)](RENDERING.md) · [Test details (Chinese)](RESULTS.md) · [Build instructions](BUILD.md) · [GPL-3.0-or-later](../LICENSE) · [Modifications and attribution](../CHANGES.md)

An independent project with no endorsement by the game publisher, Apple, Silvex or WinMac. No warranty.
