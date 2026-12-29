// SPDX-License-Identifier: GPL-3.0-or-later
// Local, one-time import. No code from the user's existing engine is run during import.
import Foundation
import CryptoKit

let silvexIdentifier = "io.github.zidhuship.Silvex"
let requiredArchive = "c1bca382eeb6fefe0105ede4b92e0100f9985320f4a14bb3b09dfc8fce501d31"
let releaseURL = URL(string: "https://github.com/zidhuship/silvex/releases/tag/v1.2.3")!
let importLabel = ".winmac-v24-import"
let wineLib = "target/wine-cx/lib"
let d3dFramework = "external/D3DMetal.framework"

func verifySilvex(_ app: URL) throws -> URL {
    let plist = app.child("Contents/Info.plist")
    let engine = app.child("Contents/Resources/Engine.tar.xz")
    guard let data = try? Data(contentsOf: plist),
          let info = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
          info["CFBundleIdentifier"] as? String == silvexIdentifier,
          info["CFBundleShortVersionString"] as? String == "1.2.3",
          info["CFBundleVersion"] as? String == "9", engine.regular, engine.physical.path == engine.path else {
        throw Issue("请选择 Silvex 1.2.3（构建 9）。V24 使用它自带的 WinMac 1.3-6。",
                    "Choose Silvex 1.2.3 (build 9) with the bundled WinMac 1.3-6 engine.")
    }
    return engine
}

func checkPins(_ engine: URL) throws {
    guard let resources = Bundle.main.resourceURL else { throw CocoaError(.fileNoSuchFile) }
    let pins = try JSONDecoder().decode(Profile.self, from: Data(contentsOf: resources.child("engine-pins.json")))
    guard pins.count == 11 else { throw CocoaError(.fileReadCorruptFile) }
    for (name, hash) in pins { _ = try checked(engine.child(name), hash) }
    let hashes = try JSONDecoder().decode(Profile.self, from: Data(contentsOf: resources.child("manifest.json")))
    for name in helpers { _ = try checked(engine.child("target/metal").child(name), hashes[name] ?? "") }
}

func verifyLocal(_ url: URL) throws {
    try validate(url, folder: true)
    try validate(url.child("target"), folder: true)
    try validate(url.child("target/wineprefix-play"), folder: true)
    let stamp = url.child(importLabel)
    try validate(stamp, folder: false)
    guard (try? String(contentsOf: stamp, encoding: .utf8)) == requiredArchive else {
        throw Issue("V24 私有运行目录缺少导入记录。请保留该目录并检查其来源。",
                    "Missing V24 import record. Keep the folder and check its origin.")
    }
    try verifyEngine(url)
    try checkPins(url)
    guard fm.isWritableFile(atPath: url.child("target").path) else {
        throw Issue("V24 运行目录不可写。", "The V24 runtime is not writable.")
    }
}

// Copy only the graphics overlay that Silvex obtains from the local toolkit.
// Wine prefixes, user config, saved sessions, logs and existing app wrappers stay behind.
private func copyGraphics(from engine: URL, to dest: URL) throws {
    let src = engine.child(wineLib), dst = dest.child(wineLib)
    let framework = src.child(d3dFramework)
    let invalid = Issue("本机图形组件不完整或链接异常。请用 Silvex 1.2.3 完成图形组件安装。",
                        "Incomplete or redirected graphics files. Finish graphics setup in Silvex 1.2.3.")
    guard src.physical.path == src.path, framework.physical.path == framework.path,
          dst.physical.path == dst.path else { throw invalid }
    func copy(_ name: String, allowLink: Bool = false) throws {
        let inFile = src.child(name), outFile = dst.child(name)
        guard outFile.deletingLastPathComponent().physical.path == outFile.deletingLastPathComponent().path,
              inFile.deletingLastPathComponent().physical.path == inFile.deletingLastPathComponent().path else { throw invalid }
        if let link = try? fm.destinationOfSymbolicLink(atPath: inFile.path) {
            guard allowLink, link == "../../external/libd3dshared.dylib",
                  inFile.physical.path == src.child("external/libd3dshared.dylib").path else { throw invalid }
        } else {
            guard inFile.regular, inFile.physical.path == inFile.path else { throw invalid }
        }
        if fm.fileExists(atPath: outFile.path) {
            // Only files in the verified, newly extracted staging tree can be replaced.
            guard outFile.regular && outFile.physical.path == outFile.path else { throw invalid }
            try fm.removeItem(at: outFile)
        }
        try fm.copyItem(at: inFile, to: outFile)
    }
    try fm.createDirectory(at: dst.child("external"), withIntermediateDirectories: true)
    try copy("external/libd3dshared.dylib")
    let links = ["D3DMetal": "Versions/Current/D3DMetal", "Resources": "Versions/Current/Resources", "Versions/Current": "A"]
    for (name, target) in links {
        guard (try? fm.destinationOfSymbolicLink(atPath: framework.child(name).path)) == target else { throw invalid }
    }
    // Preserve the framework structure and its signature. Reject external redirects.
    var walkError: Error?
    guard let walk = fm.enumerator(at: framework, includingPropertiesForKeys: [.isSymbolicLinkKey],
                                 errorHandler: { _, e in walkError = e; return false }) else { throw invalid }
    for case let file as URL in walk {
        if try file.resourceValues(forKeys: [.isSymbolicLinkKey]).isSymbolicLink == true {
            let rel = String(file.path.dropFirst(framework.path.count + 1))
            guard links[rel] != nil, file.physical.inside(framework) else { throw invalid }
        } else if !file.regular { try validate(file, folder: true) }
    }
    if let error = walkError { throw error }
    try fm.copyItem(at: framework, to: dst.child(d3dFramework))
    for key in ["d3d10","d3d11","d3d12","d3d12core","dxgi","nvapi64","nvngx-on-metalfx"] {
        for name in ["wine/x86_64-unix/\(key).so", "wine/x86_64-windows/\(key).dll"] {
            if fm.fileExists(atPath: src.child(name).path) { try copy(name, allowLink: name.hasSuffix(".so")) }
            else if key == "dxgi" || key == "d3d12" { throw invalid }
        }
    }
    try Data().write(to: dest.child("target/wine-cx/.apple-added"), options: .withoutOverwriting)
}

struct LocalImport {
    let app, engine: URL
    func payload() throws -> Data {
        let archive = try verifySilvex(app)
        guard engine.child(".silvex-ready").regular else {
            throw Issue("请先在 Silvex 里完成引擎设置。", "Finish engine setup in Silvex first.")
        }
        try verifyEngine(engine)
        try checkPins(engine)
        guard (try archive.resourceValues(forKeys: [.fileSizeKey]).fileSize ?? 0) < 64 * 1024 * 1024 else {
            throw Issue("Silvex 内的引擎大小不匹配。", "Unexpected bundled engine size.")
        }
        return try checked(archive, requiredArchive)
    }

    func install(to destination: URL, replace: Bool = false) throws {
        let parent = destination.deletingLastPathComponent()
        let old = fm.fileExists(atPath: destination.path)
        try validate(destination, folder: true)
        guard parent.physical.path == parent.path,
              !destination.inside(engine), !engine.inside(destination),
              !destination.inside(app), !app.inside(destination) else { throw CocoaError(.fileWriteInvalidFileName) }
        if old {
            guard replace, destination.path == privateEngine.path,
                  (try? String(contentsOf: destination.child(importLabel), encoding: .utf8)) == requiredArchive else {
                throw Issue("已有目录不会被覆盖。\n\(destination.path)", "Existing folder left untouched.\n\(destination.path)")
            }
        }
        let bytes = try payload()
        try fm.createDirectory(at: parent, withIntermediateDirectories: true)
        let staging = parent.child(".v24-stage-" + UUID().uuidString)
        try fm.createDirectory(at: staging, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        defer { try? fm.removeItem(at: staging) }
        let tarball = staging.child("Engine.tar.xz")
        let build = staging.child("Engine")
        try fm.createDirectory(at: build, withIntermediateDirectories: false)
        try bytes.write(to: tarball, options: .withoutOverwriting)
        let tar = Process()
        tar.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
        tar.environment = ["PATH":"/usr/bin:/bin:/usr/sbin:/sbin"]
        tar.arguments = ["-xJf", tarball.path, "-C", build.path]
        tar.standardInput = FileHandle.nullDevice
        try tar.run()
        tar.waitUntilExit()
        guard tar.terminationReason == .exit && tar.terminationStatus == 0 else {
            throw Issue("解包失败，请检查可用磁盘空间。", "Could not extract the local engine. Check disk space.")
        }
        try copyGraphics(from: engine, to: build)
        try Data("1.3-6\n".utf8).write(to: build.child(".silvex-prebuilt"), options: .withoutOverwriting)
        try Data(requiredArchive.utf8).write(to: build.child(importLabel), options: .withoutOverwriting)
        // A V24 import never pretends to have initialized someone else's Wine prefix.
        try verifyLocal(build)
        let backup = parent.child("WinMac-V24-Engine.backup-" + UUID().uuidString)
        if old { try fm.moveItem(at: destination, to: backup) }
        do {
            try fm.moveItem(at: build, to: destination)
        } catch {
            if old { try fm.moveItem(at: backup, to: destination) }
            throw error
        }
    }
}
