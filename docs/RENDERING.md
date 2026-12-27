# V23 rendering changes

[Setup](../README.md) · [Test results](RESULTS.md) · [V20 background](https://github.com/Texasforever48/WinMac-Metal-Tuning/blob/7257341/docs/RENDERING.md) · [简体中文](zh-CN/RENDERING.md)

V23 keeps the V22 development build’s native 1080p resolution, 24 FPS target, temporal anti-aliasing, ray tracing and reflections. Three changes reduce work in the Metal bridge.

- **Indirect compute.** The CPU checks command limits, alignment and layout as it scans a batch. When commands share a limit and meet the layout requirements, the GPU can read an 8-byte address per command in place of a 16-byte descriptor. The GPU still determines the dispatch dimensions.
- **Ray tracing.** The largest tile in each batch determines the threadgroup width for index decoding and position copies. Small batches can use as few as 32 threads per group. A single full tile still requires the original width for the whole batch.
- **Rectangles.** The CPU counts rectangle commands during the existing draw scan. Metal dispatches exactly the stream’s capacity, saving up to 63 padding threads per stream.

Experimental scheduling for mixed draws remains off. Under contention it could change which draws fit within the shared budget.
