# WinMac Metal Tuning · V20

**Modified 2026-12-27 by Texasforever48.** This is an independent modification of the WinMac Metal bridge as shipped in Silvex 1.2.3, engine build 1.3-6. The launcher, build scripts, profile and modified bridge are provided under GPL-3.0-or-later, without warranty.

The V20 source patch modifies seven files and adds fifteen headers. It covers command submission, CPU batch validation, native-resolution MetalFX, presentation timing, tone and highlight processing, hardware ray tracing geometry, depth/stencil transfers and a compact HUD. V20 adds small uniform reuse, paired depth reads, compact descriptors, shared compressed-index headers and early exits in the finishing pass.

This distribution includes two locally compiled Mach-O bridge libraries and an independent macOS launcher. Five unmodified helper files are read from the user's installed WinMac at setup. Silvex, Wine, Apple's tools, the game, user data and game shaders are not distributed here. The notices describe the upstream distributions. They also cover components that are absent from this package.

Full source for this release, including both bridge targets, the Swift launcher, icon generator and packaging scripts, is available alongside the release at [Texasforever48/WinMac-Metal-Tuning, tag v20](https://github.com/Texasforever48/WinMac-Metal-Tuning/tree/v20). See LICENSE, NOTICE and NOTICE-Silvex.
