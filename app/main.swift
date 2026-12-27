// SPDX-License-Identifier: GPL-3.0-or-later
// V23 Portable, 2026-12-27
import AppKit
import Foundation

// The command-line diagnostics never run the game, open panels or sample the GPU.
func offline(_ args: [String]) throws {
    let usage = Issue("用法为 --check 或 --warm 加 --game 路径 [--engine 路径] [--support 路径]。仅测试时可用 --prepare 并指定临时目录。",
                      "Use --check or --warm with --game PATH [--engine PATH] [--support PATH]. --prepare requires temporary --support.")
    guard let mode = args.first, ["--check", "--prepare", "--warm"].contains(mode), args.count % 2 == 1 else { throw usage }
    var paths = [String: URL]()
    for i in stride(from: 1, to: args.count, by: 2) {
        let key = args[i], value = args[i + 1]
        guard ["--engine", "--game", "--support"].contains(key), paths[key] == nil, !value.isEmpty else { throw usage }
        paths[key] = URL(fileURLWithPath: value)
    }
    guard let game = paths["--game"] else { throw usage }
    let root = paths["--support"] ?? defaultSupport
    let run = try Runtime(root: root, engine: paths["--engine"] ?? defaultEngine, game: game)
    if mode == "--warm" {
        if paths["--support"] != nil {
            let tmp = fm.temporaryDirectory.physical
            guard root.physical.inside(tmp), root.physical.pathComponents.count > tmp.pathComponents.count else { throw usage }
        }
        let lock = try LaunchLock(root)
        try withExtendedLifetime(lock) {
            try idle()
            try run.install()
            _ = try run.prepareForPlay(showWindow: false, force: false)
        }
        print("V23 cache ready. No game launched.")
        return
    }
    if mode == "--prepare" {
        let tmp = fm.temporaryDirectory.physical
        guard paths["--support"] != nil, root.physical.inside(tmp),
              root.physical.pathComponents.count > tmp.pathComponents.count else { throw usage }
        let lock = try LaunchLock(root)
        try withExtendedLifetime(lock) { try run.install() }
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
func chooseEngine(_ saved: Paths?) -> URL? {
    var engine = saved.map { URL(fileURLWithPath: $0.engine) } ?? defaultEngine
    while true {
        do {
            try verifyEngine(engine)
            return engine.physical
        } catch {
            let answer = dialog(tr("需要 Silvex · WinMac 1.3-6", "Silvex · WinMac 1.3-6 required"),
                                error.localizedDescription + "\n\n" + engine.path,
                                [choose, tr("打开 Silvex", "Open Silvex"), cancel])
            if answer == 1 {
                if let url = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "io.github.zidhuship.Silvex") {
                    NSWorkspace.shared.open(url)
                } else {
                    _ = dialog("WinMac V23", tr("未找到 Silvex。请先安装兼容版本并完成初始化。",
                              "Silvex was not found. Install a compatible version and finish setup."), ["OK"])
                }
                return nil
            }
            guard answer == 0, let selection = folder("WinMac V23", tr("选择已安装的 WinMac-1.3 引擎目录。",
                   "Select the installed WinMac-1.3 engine folder."), choose, supportBase) else { return nil }
            engine = selection
        }
    }
}

func chooseGame(_ saved: Paths?, reset: Bool) -> URL? {
    let previous = saved.flatMap { locateGame(URL(fileURLWithPath: $0.game)) }
    if let previous = previous, !reset { return previous }
    let message = tr("选择 Game 文件夹或它的上一级目录。V23 会记住位置，并使用独立存档。\n原生 1080p   ·   24 FPS 目标   ·   MetalFX   ·   光线追踪",
                     "Choose Game or its parent. V23 remembers the folder and uses separate saves.\nNative 1080p   ·   24 FPS target   ·   MetalFX   ·   Ray tracing")
    while let url = folder("WinMac V23", message, tr("选择并启动", "Choose & Play"), previous?.deletingLastPathComponent()) {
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
        throw Issue("请先退出其他正在运行的 WinMac 游戏，再打开 V23。", "Quit any running WinMac game before opening V23.")
    }
}

func launch(_ run: Runtime, refresh: Bool) throws {
    let lock = try LaunchLock(run.root)
    try idle()
    try run.install()
    guard try run.prepareForPlay(showWindow: true, force: refresh) else { return }
    try idle()
    let stamp = DateFormatter()
    stamp.locale = Locale(identifier: "en_US_POSIX")
    stamp.dateFormat = "yyyy-MM-dd-HHmmss"
    let file = run.root.child("Logs/\(stamp.string(from: Date()))-\(UUID().uuidString.prefix(6)).log")
    let fd = open(file.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0o600)
    guard fd >= 0 else { throw Issue("无法创建本机日志。", "Could not create a local log.") }
    let log = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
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
    progress.title = "WinMac V23"
    progress.isReleasedWhenClosed = false
    let spinner = NSProgressIndicator(frame: NSRect(x: 22, y: 35, width: 32, height: 32))
    spinner.style = .spinning
    spinner.startAnimation(nil)
    let title = NSTextField(labelWithString: tr("正在启动游戏", "Starting the game"))
    title.font = .systemFont(ofSize: 15, weight: .semibold)
    title.frame = NSRect(x: 70, y: 54, width: 328, height: 23)
    let info = NSTextField(labelWithString: tr("原生 1080p  ·  24 FPS 目标  ·  MetalFX", "Native 1080p  ·  24 FPS target  ·  MetalFX"))
    info.textColor = .secondaryLabelColor
    info.frame = NSRect(x: 70, y: 27, width: 338, height: 22)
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
    guard let engine = chooseEngine(saved), let game = chooseGame(saved, reset: reset) else { return }
    try launch(Runtime(root: defaultSupport, engine: engine, game: game), refresh: modifiers.contains(.shift))
}

umask(0o077)
let arguments = Array(CommandLine.arguments.dropFirst()).filter { !$0.hasPrefix("-psn_") }
do {
    if arguments.isEmpty { try interactive() }
    else { try offline(arguments) }
} catch {
    if arguments.isEmpty {
        _ = dialog("WinMac V23", error.localizedDescription, [tr("好", "OK")])
    } else {
        FileHandle.standardError.write(Data((error.localizedDescription + "\n").utf8))
    }
    exit(1)
}
