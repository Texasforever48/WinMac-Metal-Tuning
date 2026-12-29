# Mac launcher

[Setup.swift](Setup.swift) checks Rosetta and GPU capabilities. [Provision.swift](Provision.swift) accepts Silvex 1.2.3 build 9 and a ready WinMac 1.3-6 installation. The importer checks the bundled engine archive, eleven engine files and five local helpers. It stages a clean private installation with a copy of the local Apple graphics overlay. It never imports a pre-existing Wine prefix. Only the interactive launch path initializes Wine.

[Hardware.swift](Hardware.swift) selects the runtime profile. Apple10-class devices with unified memory, Metal 4 and ray queries can use the optimized batching path. Apple9 retains supported rendering features. The Apple7 and Apple8 compatibility path uses a Metal 3 queue and estimated lighting. Memory size and MetalFX capabilities are checked independently. Settings are applied to both cache preparation and play. The display target stays at 1920 × 1080 and 24 FPS. Real performance varies.

[Runtime.swift](Runtime.swift) checks the signed app's preset, assembles seven bridge files and sets nine local paths. It keeps the V24 graphics defaults when the game menu has written conflicting settings, after backing up the settings file. Control preferences and saved games remain separate. [Warmup.swift](Warmup.swift) prepares shader containers and Metal pipelines in order using two requested workers. Each step checks the exit status, log and cache files before recording success. A completed first stage can be reused on retry.

## Locations

- `~/Library/Application Support/WinMac-V24-Engine/` contains the private WinMac runtime and its Wine prefix.
- `~/Library/Application Support/WinMac-V24/` contains paths, session, bridge, backups and logs. Each hardware and preset variant has separate caches. The save path is `session/Saves/`.
- Launch with Option to select a different game, Shift to refresh preparation or Control to import the local engine again. A reimport preserves the previous runtime in a sibling backup directory. Keep the original prerequisites available for repairs.

The CLI `--check` reports the portable baseline plus local paths. Use `--hardware` for the hardware-specific settings. Neither starts the game. The offline staging modes `--stage-runtime` and `--prepare` require a temporary destination. See [the verification script](../tests/verify_install.py).
