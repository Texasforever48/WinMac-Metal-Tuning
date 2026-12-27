// SPDX-License-Identifier: GPL-3.0-or-later
// V23 Portable, 2026-12-27. The two bridges are loaded from the private
// metal tree next to the user's matching WinMac helpers.
import Foundation
import CryptoKit

let fm = FileManager.default
let home = fm.homeDirectoryForCurrentUser
let supportBase = home.appendingPathComponent("Library/Application Support").physical
let defaultSupport = supportBase.appendingPathComponent("WinMac-V23")
let defaultEngine = supportBase.appendingPathComponent("Silvex/Engines/WinMac-1.3")
let titleExe = "game_scarlett_master.exe"
let isChinese = Locale.preferredLanguages.first?.hasPrefix("zh") == true
func tr(_ zh: String, _ en: String) -> String { isChinese ? zh : en }

struct Issue: LocalizedError {
    let message: String
    init(_ zh: String, _ en: String) { message = tr(zh, en) }
    var errorDescription: String? { message }
}

typealias Profile = [String: String]
extension URL {
    func child(_ name: String) -> URL { appendingPathComponent(name) }
    // Foundation can spell the same directory as /var or /private/var depending
    // on whether the final component exists. Keep Wine and POSIX paths identical.
    var physical: URL {
        if let resolved = realpath(path, nil) {
            defer { free(resolved) }
            return URL(fileURLWithPath: String(cString: resolved))
        }
        let parent = deletingLastPathComponent()
        return parent.path == path ? self : parent.physical.child(lastPathComponent)
    }
    var regular: Bool {
        (try? resourceValues(forKeys: [.isRegularFileKey]).isRegularFile) == true
    }
    func inside(_ parent: URL) -> Bool { pathComponents.starts(with: parent.pathComponents) }
    var wine: String { "Z:" + path.replacingOccurrences(of: "/", with: "\\") }
}
func relativePath(_ destination: URL, from origin: URL) -> String {
    let src = origin.pathComponents, dst = destination.pathComponents
    let same = zip(src, dst).prefix(while: { $0 == $1 }).count
    return (Array(repeating: "..", count: src.count - same) + dst.dropFirst(same)).joined(separator: "/")
}
func checked(_ file: URL, _ hash: String) throws -> Data {
    guard file.regular, file.physical.path == file.path else {
        throw Issue("缺少文件或路径被重定向\n\(file.path)", "Missing or redirected file\n\(file.path)")
    }
    let data = try Data(contentsOf: file)
    let actual = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    guard hash == actual else {
        throw Issue("文件版本不匹配。请核对 V23 和 WinMac 1.3-6。\n\(file.path)",
                    "File mismatch. Check V23 and WinMac 1.3-6.\n\(file.path)")
    }
    return data
}

// A missing path is fine. A symlink (including a broken one) or a shared
// mutable file in the launcher-managed tree is not.
func validate(_ url: URL, folder: Bool) throws {
    var st = stat()
    if lstat(url.path, &st) == -1, errno == ENOENT { return }
    let type = st.st_mode & S_IFMT
    guard (folder ? type == S_IFDIR : (type == S_IFREG && st.st_nlink == 1)) else {
        throw Issue("无法使用此路径，请检查链接或文件类型。\n\(url.path)",
                    "Check links and file types at \(url.path).")
    }
}

func locateGame(_ selected: URL) -> URL? {
    var base = selected.physical
    if base.lastPathComponent.lowercased() == titleExe && base.regular { base.deleteLastPathComponent() }
    for folder in [base, base.child("Game").physical] {
        if [titleExe, "shaders.rpf", "appdata0.rpf"].allSatisfy({ folder.child($0).regular })
            && ["MicrosoftGame.Config", "MicrosoftGame.config"].contains(where: { folder.child($0).regular }) {
            return folder
        }
    }
    return nil
}

let missingGame = Issue("请选择含有游戏主程序、appdata0.rpf、shaders.rpf 和 MicrosoftGame.Config 的 Game 文件夹，或它的上一级目录。",
                        "Choose Game or its parent. The game executable, appdata0.rpf, shaders.rpf and MicrosoftGame.Config are required.")

func verifyEngine(_ engine: URL) throws {
    let version = try? String(contentsOf: engine.child(".silvex-prebuilt"), encoding: .utf8)
    guard version?.trimmingCharacters(in: .whitespacesAndNewlines) == "1.3-6" else {
        throw Issue("请先在 Silvex 完成 WinMac 1.3-6 初始化，或选择此版本的 WinMac-1.3 文件夹。",
                    "Finish setup of WinMac 1.3-6 in Silvex or choose its installed WinMac-1.3 folder.")
    }
    for name in ["tools/macos/repro-native.sh", "tools/macos/play-main-mac.sh",
                 "tools/macos/winmac.sh", "tools/macos/prewarm-metal.sh", "target/release/winmac", "tools/macos/rays.sh", "tools/macos/game-app.sh",
                 "target/x86_64-pc-windows-gnullvm/release/winmac.exe", "target/wine-cx/bin/wine",
                 "target/wine-cx/lib/external/D3DMetal.framework/Versions/A/Resources/libmetalirconverter.dylib"] {
        let file = engine.child(name)
        guard fm.fileExists(atPath: file.path) && (!(name == "tools/macos/winmac.sh" || name == "target/release/winmac" || name.hasSuffix("/wine"))
              || fm.isExecutableFile(atPath: file.path)) else {
            throw Issue("请在 Silvex 完成引擎和图形组件安装。缺少可用的 \(name)",
                        "Finish engine and graphics setup in Silvex. Missing or unusable \(name)")
        }
    }
}

struct Paths: Codable {
    let engine: String
    let game: String
    static func load(_ root: URL) -> Paths? {
        let file = root.child("paths.json")
        guard (try? validate(root, folder: true)) != nil, (try? validate(file, folder: false)) != nil,
              let data = try? Data(contentsOf: file), let p = try? JSONDecoder().decode(Self.self, from: data),
              p.engine.hasPrefix("/"), p.game.hasPrefix("/") else { return nil }
        return p
    }
}

let appLibraries = ["arm64-unix/winmac_metal.dylib", "x86_64-unix/winmac_metal.so"]
let helpers = ["gpu-family", "winmac-family.h", "x86_64-unix/dualsense-volume",
               "x86_64-unix/winmac-msc-worker", "x86_64-windows/winmac_metal.dll"]
let runtimeFiles = appLibraries + helpers
let folders = ["session", "session/Saves", "session/Saves/7952987A", "session/Saves/7952987A/saves",
               "session/Saves/7952987A/storage", "session/Saves/7952987A/temp", "session/Cache",
               "session/MetalCache", "Logs"]

struct Runtime {
    let root, engine, game: URL
    let hashes: Profile
    var session: URL { root.child("session") }
    var stage: URL { root.child("metal") }
    var settings: URL { session.child("Saves/7952987A/settings.ini") }
    let profile: Profile

    init(root: URL, engine: URL, game: URL) throws {
        self.root = root
        self.engine = engine.physical
        guard let found = locateGame(game) else { throw missingGame }
        self.game = found
        try verifyEngine(self.engine)
        for dir in [root, self.engine, found] where dir.path.rangeOfCharacter(from: CharacterSet(charactersIn: "\\:\n\r")) != nil {
            throw Issue("Wine 不支持此路径。\n\(dir.path)", "Wine cannot map this path.\n\(dir.path)")
        }
        for path in [self.engine, found] where root.inside(path) || path.inside(root) {
            throw Issue("V23 数据目录必须与游戏和引擎分开。", "Keep V23 data separate from the game and engine.")
        }
        guard let resources = Bundle.main.resourceURL else { throw CocoaError(.fileNoSuchFile) }
        hashes = try JSONDecoder().decode(Profile.self, from: Data(contentsOf: resources.child("manifest.json")))
        guard Set(hashes.keys) == Set(runtimeFiles + ["profile.json"]) else {
            throw Issue("请重新下载完整的 V23。", "Download a fresh copy of V23.")
        }
        profile = try JSONDecoder().decode(Profile.self, from: checked(resources.child("profile.json"), hashes["profile.json"]!))
        guard profile.count == 92, profile["WINMAC_FRAME_RATE"] == "24", profile["WINMAC_FRAME_HZ"] == "24",
              profile["WINMAC_RENDER_SIZE"] == "1920x1080" else {
            throw Issue("V23 预设不完整。", "The V23 preset is incomplete.")
        }
        try validateTree()
        for name in runtimeFiles { _ = try checked(source(name), hashes[name]!) }
    }

    func source(_ name: String) -> URL {
        if appLibraries.contains(name) {
            return Bundle.main.bundleURL.child("Contents/Frameworks").child((name as NSString).lastPathComponent)
        }
        return engine.child("target/metal").child(name)
    }

    func validateTree() throws {
        try validate(root, folder: true)
        for name in folders + ["session/Cache/pipelines", "session/Cache/shader-containers", "session/Cache/images", "session/Cache/shaders", "metal", "metal/arm64-unix", "metal/x86_64-unix", "metal/x86_64-windows"] {
            try validate(root.child(name), folder: true)
        }
        for name in ["launch.lock", "paths.json", "session/Saves/controls.ini", "session/Saves/7952987A/settings.ini"] {
            try validate(root.child(name), folder: false)
        }
        for name in runtimeFiles { try validate(stage.child(name), folder: false) }
    }

    func environment() -> Profile {
        var e = profile
        let saves = session.child("Saves")
        e["BRIDGE_DIR"] = relativePath(stage, from: engine.child("target"))
        e["WINMAC_METAL_DLL"] = stage.child("x86_64-windows/winmac_metal.dll").wine
        e["WINMAC_METAL_DYLIB"] = stage.child("arm64-unix/winmac_metal.dylib").path
        e["WINMAC_GAME_DIR"] = game.wine
        e["WINMAC_DATA_DIR"] = saves.wine
        e["WINMAC_CONTROLS_FILE"] = saves.child("controls.ini").wine
        e["WINMAC_SUPPORT_DIR"] = session.path
        e["WINMAC_CACHE_DIR"] = session.child("Cache").path
        e["WINMAC_METAL_CACHE"] = session.child("MetalCache").path
        return e
    }

    func install() throws {
        try validateTree()
        for folder in folders + ["metal", "metal/arm64-unix", "metal/x86_64-unix", "metal/x86_64-windows"] {
            try fm.createDirectory(at: root.child(folder), withIntermediateDirectories: true)
        }
        for name in runtimeFiles {
            let target = stage.child(name)
            if !fm.fileExists(atPath: target.path) {
                let bytes = try checked(source(name), hashes[name]!)
                try bytes.write(to: target, options: [.withoutOverwriting])
            }
            _ = try checked(target, hashes[name]!)
            if name != "winmac-family.h" && !fm.isExecutableFile(atPath: target.path) {
                try fm.setAttributes([.posixPermissions: 0o700], ofItemAtPath: target.path)
            }
        }
        let paths = Paths(engine: engine.path, game: game.path)
        try JSONEncoder().encode(paths).write(to: root.child("paths.json"), options: .atomic)
    }
}

final class LaunchLock {
    let fd: Int32
    init(_ root: URL) throws {
        try fm.createDirectory(at: root, withIntermediateDirectories: true)
        fd = open(root.child("launch.lock").path, O_WRONLY | O_NOFOLLOW | O_CREAT | O_NONBLOCK | O_EXLOCK | O_CLOEXEC, 0o600)
        guard fd >= 0 else { throw Issue("V23 已在运行或目录不可写。", "V23 is running or the folder is not writable.") }
    }
    deinit { close(fd) }
}
