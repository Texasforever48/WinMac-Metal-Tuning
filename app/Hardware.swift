// SPDX-License-Identifier: GPL-3.0-or-later
import Foundation
import Metal
import MetalFX

// The renderer checks the same family at submission. Resolve once before starting
// any compiler or Wine process, so their environments cannot disagree.
struct Hardware: Codable {
    let name: String
    let family: Int
    let unified, metal4, rayQueries, temporal, spatial, fx4: Bool
    let memoryGiB, osMajor: Int

    static func detect() -> Self? {
        guard let d = MTLCreateSystemDefaultDevice() else { return nil }
        let tier = [(10, MTLGPUFamily.apple10), (9, .apple9), (8, .apple8), (7, .apple7)]
            .first(where: { d.supportsFamily($0.1) })?.0 ?? 0
        let temporal = MTLFXTemporalScalerDescriptor.supportsDevice(d)
        return Hardware(name: d.name, family: tier, unified: d.hasUnifiedMemory,
                        metal4: d.supportsFamily(.metal4), rayQueries: d.supportsRaytracing,
                        temporal: temporal, spatial: MTLFXSpatialScalerDescriptor.supportsDevice(d),
                        fx4: temporal && MTLFXTemporalScalerDescriptor.supportsMetal4FX(d),
                        memoryGiB: Int(ProcessInfo.processInfo.physicalMemory >> 30),
                        osMajor: ProcessInfo.processInfo.operatingSystemVersion.majorVersion)
    }

    var usesRayQueries: Bool { family >= 9 && rayQueries }
    var usesMetal4: Bool { family >= 9 && metal4 }
    var fastBatch: Bool { family >= 10 && unified && usesMetal4 && usesRayQueries }
    var mode: String { fastBatch ? "Apple10+" : (usesRayQueries ? "RT-compatible" : "compatibility") }
    var label: String {
        let queue = usesMetal4 ? "Metal 4" : "Metal 3"
        let lighting = usesRayQueries ? "RT" : "RT off"
        let fx = temporal ? "MetalFX" : (spatial ? "MetalFX Spatial" : "Native")
        return "\(name)  ·  \(memoryGiB) GB  ·  \(queue)  ·  \(lighting)  ·  \(fx)"
    }

    func resolve(_ base: [String:String]) -> [String:String] {
        var e = base
        func off(_ keys: [String]) { for key in keys { e["WINMAC_" + key] = "0" } }
        if !fastBatch {
            off(["NATIVE_RT_BATCH", "RT_PACK", "RT_FLOAT3", "DRAW_RUNS", "SHORT_STREAM",
                 "METAL_NATIVE_LOD_BIAS", "METALFX_FG_PROJECT", "METALFX_FG_SPACING", "METALFX_FG_SETTLE"])
            e["WINMAC_POSITION_FIT"] = "1"
            e["WINMAC_METAL_BOUNDS"] = "1"
            e["WINMAC_METAL_IR_YIELD"] = family >= 9 ? "1" : "0"
            e["WINMAC_MTL4_CLAMP_BARRIER"] = "1"
            // Allow the engine to pick ordinary RT settings instead of forcing the M5 tuning.
            for key in ["OVERLAP","FAST_TRACE","TOP_REFIT"] { e["WINMAC_METAL_RT_" + key] = nil }
            if family == 9 { e["WINMAC_WAIT_FOR_CULL"] = "1" }
        }
        if !unified { off(["CPU_BATCH"]) }
        if !usesMetal4 {
            off(["METAL4_CMD", "MTL4_BLIT_COALESCE", "MTL4_PRESENT_WHEN_DONE", "MTL4_RESET_AFTER_STALL",
                 "METAL_FWD_PROGRESS", "METAL_CONTENTION_RELIEF", "NATIVE_ATOMICS"])
        }
        if !usesMetal4 || !fx4 { off(["MTL4_FX"]) }
        if !usesMetal4 || osMajor == 26 { off(["METAL_MTL4_COMPILER"]) }
        if !usesRayQueries {
            // Unset the full V24 ray profile. Empty values would suppress WinMac's lighting defaults.
            for key in base.keys where key == "WINMAC_METAL_RT" || key.hasPrefix("WINMAC_METAL_RT_") { e[key] = nil }
            e["RAYS"] = "0"
            e["WINMAC_AMBIENT"] = "estimate"
            e["WINMAC_ALPHA_LIGHT"] = "0"
            e["WINMAC_RAY_SKIP"] = "activate,shadow"
            off(["RAY_QUERIES"])
        } else if memoryGiB < 24 {
            e["WINMAC_METAL_RT_POSITIONS_MB"] = "256"
        }
        if memoryGiB <= 16 {
            e["WINMAC_SET"] = "16gb"
            e["WINMAC_KEPT_MIPS_MB"] = "0"
        }
        if !temporal {
            e["WINMAC_FIDELITYFX_METALFX"] = spatial ? "spatial" : "0"
            if !spatial { e["WINMAC_UPSCALER"] = "own" }
            e["WINMAC_METALFX_PREWARM"] = nil
            off(["NATIVE_AA","MTL4_FX"])
        }
        return e
    }
}
