# Mac launcher

[main.swift](main.swift) handles the folder picker and the **Option** and **Shift** shortcuts. [Runtime.swift](Runtime.swift) resolves the selected directory and loads [profile.json](profile.json). The preset contains 92 fixed settings. Paths to the game, bridge, saves and caches are filled in on the Mac running the app.

## First launch

The launcher assembles a private copy of the bridge from two bundled libraries and five helpers supplied by the local WinMac installation. It starts WinMac three times on a fresh setup.

| Invocation | `WINMAC_PREWARM` | Result |
| --- | --- | --- |
| Prepare shaders | `only` | Translates shader containers and prepares compute pipelines. |
| Build pipelines | `pipelines` | Builds the available Metal pipelines and writes the index. |
| Play | `0` | Runs the game with both caches in place. |

[Warmup.swift](Warmup.swift) records each completed step separately. If the second step fails, the next launch can reuse the first. It checks the files on disk as well as the completion records. Holding Shift runs both checks again without clearing saves. Unchecking **Play when ready** skips the last invocation.

## Local files

Open `~/Library/Application Support/WinMac-V23/` in Finder.

| Path | Contents |
| --- | --- |
| `paths.json` | Selected engine and game folders |
| `metal/` | Bridge libraries and matching WinMac helpers |
| `session/Saves/` | Progress, controls and graphics preferences |
| `session/Cache/` and `session/MetalCache/` | Shader and pipeline caches |
| `Logs/` | Per-run launch and preparation logs |

Keep `paths.json`, raw logs and `--check` output private. They can reveal your account name and local folders. [Launcher tests](../tests/native_smoke.py) use temporary directories. [Warm-up tests](../tests/warmup_smoke.py) use a simulated engine.

## Troubleshooting

- **Engine not found.** Finish setup in Silvex or select the installed `WinMac-1.3` directory. V23 requires build 1.3-6.
- **Incomplete game folder.** Choose the folder that contains the original executable, configuration file and data archives, or its parent. The launcher checks for all four required files.
- **Missing scenery after launch.** Quit the game and hold **Shift** while opening V23. Wait for both preparation steps to finish.
- **Old progress missing.** V20 and Silvex have separate saves. Open the version you used to continue that session.
