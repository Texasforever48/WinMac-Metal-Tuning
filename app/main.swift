// SPDX-License-Identifier: GPL-3.0-or-later
// V24 Portable, 2026-12-27
import AppKit
import Foundation

// Read-only checks and disposable offline staging. No gameplay entry point here.
func offline(_ args: [String]) throws {
    let usage = Issue("用法为 --check --game 路径 [--engine 路径] 或 --check-inputs --silvex 路径 [--engine 路径]。",
                      "Use --check --game PATH [--engine PATH] or --check-inputs --silvex PATH [--engine PATH].")
    guard let mode = args.first, args.count % 2 == 1 else { throw usage }
    if mode == "--hardware", args.count == 1 {
        guard let gpu = Hardware.detect(), let url = Bundle.main.resourceURL else {
            throw Issue("无法读取 Metal 设备。", "Cannot inspect Metal device.")
        }
        let data = try Data(contentsOf: url.child("profile.json"))
        let base = try JSONDecoder().decode(Profile.self, from: data)
        let report: [String: Any] = ["device": try JSONSerialization.jsonObject(with: JSONEncoder().encode(gpu)),
                                      "mode": gpu.mode, "settings": gpu.resolve(base)]
        FileHandle.standardOutput.write(try JSONSerialization.data(withJSONObject: report, options: [.sortedKeys]))
        print("")
        return
    }
    var paths = [String: URL]()
    for i in stride(from: 1, to: args.count, by: 2) {
        let key = args[i], value = args[i + 1]
        guard ["--engine", "--game", "--support", "--silvex"].contains(key), paths[key] == nil, !value.isEmpty else { throw usage }
        paths[key] = URL(fileURLWithPath: value).standardizedFileURL
    }
    let tmp = fm.temporaryDirectory.physical
    let selectedRoot = paths["--support"] ?? defaultSupport
    try validate(selectedRoot, folder: true)
    let root = selectedRoot.physical
    let installed = mode == "--check" && fm.fileExists(atPath: privateEngine.path)
    let engine = paths["--engine"]?.physical ?? (installed ? privateEngine : defaultEngine)
    func requireScratch(_ url: URL) throws {
        guard url.physical.inside(tmp), url.physical.pathComponents.count > tmp.pathComponents.count,
              !url.physical.inside(defaultSupport), !url.physical.inside(defaultEngine),
              !url.physical.inside(privateEngine), !url.physical.inside(Bundle.main.bundleURL.physical)
              else { throw usage }
    }
    if mode == "--stage-runtime" || mode == "--check-inputs" {
        guard let app = paths["--silvex"], paths["--game"] == nil else { throw usage }
        let source = LocalImport(app: app.physical, engine: engine)
        if mode == "--stage-runtime" {
            guard paths["--support"] != nil else { throw usage }
            try requireScratch(root)
            try validate(root, folder: true)
            try source.install(to: root.physical)
            try verifyLocal(root.physical)
        } else { _ = try source.payload() }
        print("Silvex 1.2.3 (9) / WinMac 1.3-6 / V24 OK")
        return
    }
    guard let game = paths["--game"], paths["--silvex"] == nil else { throw usage }
    let run = try Runtime(root: root, engine: engine, game: game)
    if mode == "--check" {
        if engine.child(importLabel).regular { try verifyLocal(engine) } else { try checkPins(engine) }
    } else {
        guard paths["--support"] != nil else { throw usage }
        try requireScratch(root)
        guard mode == "--prepare" else { throw usage }
        try checkPins(engine)
        let lock = try LaunchLock(root)
        try withExtendedLifetime(lock) {
            try run.install()
            try run.preservePicture()
        }
    }
    FileHandle.standardOutput.write(try JSONSerialization.data(withJSONObject: run.environment(), options: [.sortedKeys]))
    print("")
}

func dialog(_ message: String, _ detail: String, _ buttons: [String]) -> Int {
    NSApp.activate(ignoringOtherApps: true)
    let a = NSAlert()
    a.messageText = message
    a.informativeText = detail
    buttons.forEach { a.addButton(withTitle: $0) }
    return a.runModal().rawValue - NSApplication.ModalResponse.alertFirstButtonReturn.rawValue
}

func folder(_ title: String, _ detail: String, _ prompt: String, _ start: URL?) -> URL? {
    let panel = NSOpenPanel()
    panel.title = title
    panel.message = detail
    panel.prompt = prompt
    panel.canChooseDirectories = true
    panel.canChooseFiles = false
    panel.allowsMultipleSelection = false
    panel.canCreateDirectories = false
    panel.directoryURL = start
    NSApp.activate(ignoringOtherApps: true)
    return panel.runModal() == .OK ? panel.url?.physical : nil
}

let cancel = tr("取消", "Cancel")
let choose = tr("选择文件夹", "Choose Folder")
func chooseGame(_ saved: Paths?, reset: Bool, gpu: Hardware) -> URL? {
    let previous = saved.flatMap { locateGame(URL(fileURLWithPath: $0.game)) }
    if let previous = previous, !reset { return previous }
    let message = tr("选择 Game 文件夹或它的上一级目录。V24 会记住位置，并使用独立存档。","Choose Game or its parent. V24 remembers the folder and uses separate saves.") + "\n" + gpu.label
    while let url = folder("WinMac V24", message, tr("选择并启动", "Choose & Play"), previous?.deletingLastPathComponent()) {
        if let game = locateGame(url) { return game }
        if dialog(tr("没有找到完整的游戏目录", "Game folder incomplete"), missingGame.localizedDescription,
                  [tr("重新选择", "Try Again"), cancel]) != 0 { break }
    }
    return nil
}

func idle() throws {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/pgrep")
    process.arguments = ["-fi", "[w]inmac[.]exe.*--execute|[g]ame_scarlett_master[.]exe|tools/macos/[r]epro-native[.]sh"]
    process.standardOutput = FileHandle.nullDevice
    try process.run()
    process.waitUntilExit()
    guard process.terminationReason == .exit && process.terminationStatus == 1 else {
        throw Issue("请先退出其他正在运行的 WinMac 游戏，再打开 V24。", "Quit any running WinMac game before opening V24.")
    }
}

func launch(_ run: Runtime, refresh: Bool, lock: LaunchLock) throws {
    try idle()
    try run.install()
    try run.preservePicture()
    try initializeWine(run)
    guard try run.prepareForPlay(showWindow: true, force: refresh) else { return }
    try idle()
    let stamp = DateFormatter()
    stamp.locale = Locale(identifier: "en_US_POSIX")
    stamp.dateFormat = "yyyy-MM-dd-HHmmss"
    let file = run.root.child("Logs/\(stamp.string(from: Date()))-\(UUID().uuidString.prefix(6)).log")
    let fd = open(file.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0o600)
    guard fd >= 0 else { throw Issue("无法创建本机日志。", "Could not create a local log.") }
    let log = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    if let hardware = run.hardware {
        try log.write(contentsOf: Data(("WinMac V24 " + hardware.mode + " | " + hardware.label + "\n").utf8))
    }
    let process = run.process(log)
    process.terminationHandler = { finished in
        DispatchQueue.main.async {
            let ok = finished.terminationReason == .exit && finished.terminationStatus == 0
            if !ok {
                let button = dialog(tr("游戏进程已退出", "Game process exited"),
                                    tr("退出码 \(finished.terminationStatus)。请检查 Silvex 初始化与游戏目录。日志仅保存在这台 Mac 上。",
                                       "Exit code \(finished.terminationStatus). Check Silvex setup and the game folder. Logs stay on this Mac."),
                                    [tr("查看日志位置", "Show Log"), tr("关闭", "Close")])
                if button == 0 { NSWorkspace.shared.activateFileViewerSelecting([file]) }
            }
            exit(ok ? 0 : 1)
        }
    }
    try process.run()
    let progress = NSPanel(contentRect: NSRect(x: 0, y: 0, width: 420, height: 102),
                           styleMask: [.titled, .nonactivatingPanel], backing: .buffered, defer: false)
    progress.title = "WinMac V24"
    progress.isReleasedWhenClosed = false
    let spinner = NSProgressIndicator(frame: NSRect(x: 22, y: 35, width: 32, height: 32))
    spinner.style = .spinning
    spinner.startAnimation(nil)
    let title = NSTextField(labelWithString: tr("正在启动游戏", "Starting the game"))
    title.font = .systemFont(ofSize: 15, weight: .semibold)
    title.frame = NSRect(x: 70, y: 54, width: 328, height: 23)
    let info = NSTextField(labelWithString: run.hardware?.label ?? "WinMac V24")
    info.textColor = .secondaryLabelColor
    info.font = .systemFont(ofSize: 11)
    info.frame = NSRect(x: 70, y: 27, width: 344, height: 22)
    for view in [spinner, title, info] { progress.contentView?.addSubview(view) }
    progress.center()
    progress.orderFrontRegardless()
    DispatchQueue.main.asyncAfter(deadline: .now() + 4) { progress.orderOut(nil) }
    withExtendedLifetime((lock, log, process)) { NSApp.run() }
}

func interactive() throws {
    let app = NSApplication.shared
    app.setActivationPolicy(.accessory)
    let modifiers = NSEvent.modifierFlags
    let reset = modifiers.contains(.option)
    let saved = Paths.load(defaultSupport)
    let gpu = try checkComputer()
    try idle()
    let lock = try LaunchLock(defaultSupport)
    if !gpu.fastBatch || !gpu.temporal || gpu.memoryGiB < 16 {
        let ack = defaultSupport.child("hardware.json")
        try validate(ack, folder: false)
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        let bytes = try encoder.encode(gpu)
        if reset || (try? Data(contentsOf: ack)) != bytes {
            var note = [gpu.label]
            if !gpu.fastBatch {
                note.append(tr("已跳过 Apple10 专用批处理，保留 1080p 和 24 FPS 目标。", "Apple10-specific batching disabled. The 1080p output and 24 FPS target are retained."))
            }
            if !gpu.usesRayQueries {
                note.append(tr("将使用估算光照。阴影和反射与光追版会有差异。", "Estimated lighting will change shadows and reflections."))
            }
            if !gpu.temporal { note.append(tr("此设备无法使用时域 MetalFX。","Temporal MetalFX is unavailable on this device.")) }
            if gpu.memoryGiB < 16 { note.append(tr("内存不足 16 GB。此配置尚未验证，可能会卡顿或退出。","Under 16 GB of memory. This unverified configuration may stutter or exit.")) }
            guard dialog(tr("V24 兼容设置", "V24 compatibility settings"), note.joined(separator: "\n\n"),
                         [tr("继续", "Continue"), cancel]) == 0 else { return }
            try bytes.write(to: ack, options: .atomic)
        }
    }
    guard let engine = try prepareEngine(force: modifiers.contains(.control)),
          let game = chooseGame(saved, reset: reset, gpu: gpu) else { return }
    try launch(Runtime(root: defaultSupport, engine: engine, game: game, hardware: gpu), refresh: modifiers.contains(.shift), lock: lock)
}

umask(0o077)
let arguments = Array(CommandLine.arguments.dropFirst()).filter { !$0.hasPrefix("-psn_") }
do {
    if arguments.isEmpty { try interactive() }
    else { try offline(arguments) }
} catch {
    if arguments.isEmpty {
        _ = dialog("WinMac V24", error.localizedDescription, [tr("好", "OK")])
    } else {
        FileHandle.standardError.write(Data((error.localizedDescription + "\n").utf8))
    }
    exit(1)
}
