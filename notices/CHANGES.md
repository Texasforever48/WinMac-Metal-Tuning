# WinMac V24

Modified by Texasforever48 on 2026-12-27 and 2026-12-28. Based on the WinMac 1.3-6 Metal bridge distributed with Silvex 1.2.3. Distributed under GPL-3.0-or-later without warranty. See LICENSE, NOTICE and NOTICE-Silvex.

The patch changes seven source files and adds eighteen headers. V24 groups partially filled geometry tiles and batches short draws where the Metal device and draw inputs permit. The launcher imports a private local runtime, checks device capabilities and isolates cache variants, settings and saves.

Source.zip in Contents/Resources contains the corresponding launcher, icon, bridge sources, patch, preset and build scripts. The user supplies Silvex 1.2.3, its prepared WinMac 1.3-6 installation with the Apple graphics components, and compatible game files. No Wine runtime, Apple toolkit or game is distributed with this app.

## Upstream copyright and adaptations

Texasforever48 adapts the [Silvex launcher](https://github.com/zidhuship/silvex) and modifies selected rendering features of the [WinMac Metal bridge](https://github.com/sahib453/WinMac). Upstream authors retain copyright in their respective contributions.

- Silvex © 2026 Sidharth S (@zidhuship). See [NOTICE-Silvex](NOTICE-Silvex) for PixelRush and other upstream credits.
- WinMac © 2026 WinMac contributors. See [NOTICE](NOTICE) for the full attribution.
