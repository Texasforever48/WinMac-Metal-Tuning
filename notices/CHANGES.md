# WinMac V23

Modified by Texasforever48 on 2026-12-27. Based on the WinMac 1.3-6 Metal bridge shipped with Silvex 1.2.3. Distributed under GPL-3.0-or-later without warranty. See LICENSE, NOTICE and NOTICE-Silvex in the app.

V23 adjusts the size of ray tracing workgroups, packs eligible indirect compute addresses into eight bytes and skips redundant rectangle and draw processing. The patch against WinMac changes seven source files and adds sixteen headers. The macOS launcher builds caches locally and stores V23 saves separately.

[Corresponding source and build scripts](https://github.com/Texasforever48/WinMac-Metal-Tuning/tree/v23) cover both bridge libraries, the launcher, preset and icon. The user supplies Silvex, five unmodified WinMac helpers and the game.
