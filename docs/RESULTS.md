# V23 test results

[Setup](../README.md) · [Rendering changes](RENDERING.md) · [V20 results](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/7257341/docs/RESULTS.md) · [简体中文](zh-CN/RESULTS.md)

## Gameplay

We compared seconds 12–72 of two native 1080p development runs targeting 24 FPS, excluding startup and a later gap in V23’s display timestamps.

| Gameplay metric | V22 | V23 |
| --- | ---: | ---: |
| Average displayed FPS | 22.74 | 23.61 |
| Frame intervals over 55 ms | 7 | 3 |
| Longest frame interval | 75.00 ms | 91.67 ms |
| System-wide GPU samples at 100% | 55 / 60 | 34 / 60 |

Routes differed. Two pairs of draw-heavy segments matched within 10% on four workload counts. Averages were **22.84 FPS (V22) and 22.93 FPS (V23)**. Each version was faster in one pair. This sample cannot establish a consistent speedup.

## Synthetic tests

Across 96 draw-heavy pairs, median GPU time rose 0.496% and CPU submission time fell 2.024%. Isolated 16-bit ray-tracing index decoding (64 × 32 triangles) took 10.391% and 13.243% less GPU time across two rounds, saving under one microsecond per dispatch.
