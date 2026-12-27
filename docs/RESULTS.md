# V20 test results

[简体中文](zh-CN/RESULTS.md) · [Installation](../README.md) · [Rendering changes](RENDERING.md) · [Build instructions](BUILD.md)

**The opening scene rendered correctly after shader and pipeline preparation.** In separate gameplay tests, V20 had fewer long frames than V19. The two runs covered different scenes, and their average frame rates were nearly identical when we compared similar workloads.

We tested on an Apple M5 Pro with 48 GB of unified memory, macOS 27.3, Silvex 1.2.3 and WinMac 1.3-6.

## First launch with the packaged app

An early launcher skipped preparation because the development machine already had a populated cache. With an empty cache, subtitles appeared over a largely missing scene. WinMac can skip a draw or compute dispatch if its pipeline takes longer to compile than the frame allows.

The [release launcher](../app/Warmup.swift) runs two preparation steps using the same graphics preset and cache locations as the game. WinMac’s `only` mode translates shaders and builds standalone compute pipelines. Its `pipelines` mode prebuilds graphics and compute pipelines from the local shader pack. The launcher checks exit codes, log summaries and cache files before starting the game. Later launches reuse the cache.

The queue measurements below cover the period after native anti-aliasing (AA) started.

| Opening scene | Empty cache | First run after preparation |
| --- | ---: | ---: |
| Metal cache shards loaded at startup | 0 | 58 |
| Pipelines queued at the first sample | 1,125 | 0 |
| Peak queue depth | 1,566 | 0 |
| Samples with an empty queue | 0 / 59 | 39 / 39 |

On a second run after preparation, the queue was empty in **114 of 115 samples** after native AA started. It peaked at 57 pipelines.

The two stages took about 177 and 164 seconds of processing time on a Mac that had already attempted one launch. WinMac resolved **28,142 of 28,164 pipelines**. It skipped 22 unsupported entries or entries with missing shader containers and reported zero archive write failures. The two caches occupied about 3.7 GiB. Time and space requirements may vary.

We extracted the release ZIP, let the app verify the cache and replayed the opening. Characters indoors, the street outside and the following shots were visible. We checked this sequence on one Mac. Other cutscenes, other chips and a clean macOS installation remain untested.

## Gameplay on V19 and V20

These development runs used native 1920 × 1080 output and a 24 FPS target. We excluded startup and shutdown and counted only valid, increasing display timestamps. The table covers gameplay separately from the launch tests above.

| Metric | V19 | V20 |
| --- | ---: | ---: |
| Time measured | 345.60 s | 433.68 s |
| Average displayed frame rate | 22.82 FPS | 23.61 FPS |
| 1% low, calculated from the slowest frame intervals | 15.91 FPS | 17.58 FPS |
| 99th percentile frame interval | 58.33 ms | 50.00 ms |
| Intervals over 50 ms | 93 / 7,886 (1.18%) | 25 / 10,237 (0.24%) |
| Longest interval | 116.67 ms | 125.00 ms |
| System-wide GPU samples at 100% utilization | 244 / 345 | 188 / 433 |

The V20 run averaged 42% fewer indirect draws and 21% fewer ray-tracing triangles per frame. To compare similar workloads, we matched 120-frame segments by indirect draws, ray-tracing triangles, indirect compute dispatches and geometry position copies. Nine pairs matched within 10% on all four counts. None matched within 5%.

| Nine matched pairs, 1,080 frames per version | V19 | V20 |
| --- | ---: | ---: |
| Average displayed frame rate | 22.68 FPS | 22.76 FPS |
| Intervals over 50 ms | 13 | 1 |
| GPU samples at 100% utilization, excluding zero readings | 24 / 33 (72.73%) | 41 / 46 (89.13%) |

We sampled system-wide GPU utilization roughly once a second. Both runs included unexplained zero readings. Matching workload counts did not control for camera position or lighting. These results suggest fewer long frames, but they do not establish lower GPU utilization in the same scene or a sustained 24 FPS.

## Offscreen rendering

We ran synthetic geometry, textures and parameters through the Metal bridge at 1080p across six draw-heavy workloads. Each round included 576 paired timings, with both library load orders represented. Negative values indicate less GPU time in V20.

| GPU timing for the measured work | First round | Repeat |
| --- | ---: | ---: |
| Median paired change | −1.826% | −1.540% |
| Median time saved | 51.228 µs | 41.875 µs |
| 95th percentile task time, V19 → V20 | 3.562 → 3.377 ms | 3.396 → 3.499 ms |

Median GPU time fell in both rounds. The 95th percentile improved in one and worsened in the other. With little parameter reuse, CPU submission took about 0.026 ms longer. These timings cover only part of a frame. They cannot be added together or converted into frame rate or system power savings.

Some mesh shaders still exceed Metal’s output limits, and fine lines can show gaps. We publish aggregate measurements only to keep private information and game data out of the repository.
