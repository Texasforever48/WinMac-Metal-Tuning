// SPDX-License-Identifier: GPL-3.0-or-later
import AppKit
import Metal
import UniformTypeIdentifiers

func checkComputer() throws -> Hardware {
    let probe = Process()
    probe.executableURL = URL(fileURLWithPath: "/usr/bin/arch")
    probe.arguments = ["-x86_64", "/usr/bin/true"]
    probe.standardError = FileHandle.nullDevice
    try probe.run()
    probe.waitUntilExit()
    guard probe.terminationReason == .exit, probe.terminationStatus == 0 else {
        throw Issue("这版 Wine 需要 Rosetta。请在 Silvex 的设置中完成安装，再打开 V24。",
                    "This Wine build requires Rosetta. Complete setup in Silvex, then reopen V24.")
    }
    guard let gpu = Hardware.detect() else {
        throw Issue("找不到可用的 Metal 设备。", "No Metal device is available.")
    }
    return gpu
}

private func busy(_ headline: String, _ detail: String, work: @escaping () throws -> Void) throws {
    let panel = NSPanel(contentRect: NSRect(x: 0, y: 0, width: 464, height: 128),
                        styleMask: [.titled], backing: .buffered, defer: false)
    panel.title = "WinMac V24"
    panel.isReleasedWhenClosed = false
    panel.hidesOnDeactivate = false
    let spinner = NSProgressIndicator(frame: NSRect(x: 22, y: 50, width: 32, height: 32))
    spinner.style = .spinning
    spinner.startAnimation(nil)
    let header = NSTextField(labelWithString: headline)
    header.font = .systemFont(ofSize: 16, weight: .semibold)
    header.frame = NSRect(x: 75, y: 76, width: 370, height: 23)
    let body = NSTextField(wrappingLabelWithString: detail)
    body.frame = NSRect(x: 75, y: 18, width: 370, height: 50)
    body.textColor = .secondaryLabelColor
    for view in [spinner, header, body] { panel.contentView?.addSubview(view) }
    panel.center()
    NSApp.activate(ignoringOtherApps: true)
    panel.makeKeyAndOrderFront(nil)
    defer { panel.orderOut(nil) }
    // Modal event processing keeps the panel responsive, including during archive extraction.
    final class ResultBox { var error: Error? }
    let result = ResultBox()
    DispatchQueue.global(qos: .userInitiated).async {
        do { try work() } catch { result.error = error }
        DispatchQueue.main.async { NSApp.stopModal() }
    }
    NSApp.runModal(for: panel)
    if let error = result.error { throw error }
}

private func findSilvex() -> URL? {
    var candidates = [URL(fileURLWithPath: "/Applications/Silvex.app"), home.child("Applications/Silvex.app"),
                      Bundle.main.bundleURL.deletingLastPathComponent().child("Silvex.app")]
    if let url = NSWorkspace.shared.urlForApplication(withBundleIdentifier: silvexIdentifier) { candidates.append(url) }
    for file in candidates where (try? verifySilvex(file.physical)) != nil { return file.physical }
    while true {
        let pick = dialog(tr("需要 Silvex 1.2.3（构建 9）", "Silvex 1.2.3 (build 9) required"),
                          tr("请提供此版本的 Silvex.app 并完成 WinMac 1.3-6 设置。不同版本的运行文件不能混用。",
                             "Provide this build of Silvex.app and finish its WinMac 1.3-6 setup. Other builds cannot be mixed."),
                          [tr("选择 Silvex.app", "Locate Silvex.app"), tr("查看指定版本", "View Release"), cancel])
        if pick == 1 { NSWorkspace.shared.open(releaseURL); return nil }
        guard pick == 0 else { return nil }
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.applicationBundle]
        panel.directoryURL = URL(fileURLWithPath: "/Applications")
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        guard panel.runModal() == .OK, let selected = panel.url?.physical else { return nil }
        do { _ = try verifySilvex(selected); return selected }
        catch { _ = dialog("WinMac V24", error.localizedDescription, ["OK"]) }
    }
}

func prepareEngine(force: Bool) throws -> URL? {
    let exists = fm.fileExists(atPath: privateEngine.path)
    if exists && !force {
        do { try verifyLocal(privateEngine); return privateEngine }
        catch {
            if dialog(tr("V24 运行文件需要修复", "V24 runtime needs repair"), error.localizedDescription,
                      [tr("重新导入", "Reimport"), cancel]) != 0 { return nil }
        }
    }
    guard let app = findSilvex() else { return nil }
    var origin = defaultEngine.physical
    while true {
        do {
            try verifyEngine(origin)
            try checkPins(origin)
            break
        } catch {
            let button = dialog(tr("先在 Silvex 完成一次设置", "Complete Silvex setup once"),
                error.localizedDescription + "\n\n" +
                tr("在 Silvex 的 Setup 中按提示添加 Apple Game Porting Toolkit。若已安装在其他位置，可以手动选 WinMac-1.3。",
                   "Complete Setup with Apple's Game Porting Toolkit. If installed elsewhere, select your WinMac-1.3 folder."),
                [tr("打开 Silvex", "Open Silvex"), choose, cancel])
            if button == 0 {
                _ = try checked(verifySilvex(app), requiredArchive)
                NSWorkspace.shared.open(app)
                guard dialog("WinMac V24", tr("完成设置并退出 Silvex 后，点重新检查。", "Finish setup and quit Silvex, then check again."),
                             [tr("重新检查", "Check Again"), cancel]) == 0 else { return nil }
                origin = defaultEngine.physical
                continue
            }
            guard button == 1, let url = folder("WinMac 1.3-6", tr("请选择已完成安装的 WinMac-1.3 文件夹。",
                "Choose an initialized WinMac-1.3 folder."), choose, supportBase) else { return nil }
            origin = url
        }
    }
    let free = try? supportBase.resourceValues(forKeys: [.volumeAvailableCapacityKey]).volumeAvailableCapacity
    if let bytes = free, bytes < 2 * 1024 * 1024 * 1024 {
        throw Issue("请先为运行环境腾出至少 2 GB，另需缓存空间。", "Free at least 2 GB for setup plus room for caches.")
    }
    let headline = exists ? tr("重新导入独立运行环境", "Reimport private runtime") : tr("设置 WinMac V24", "Set up WinMac V24")
    let note = tr("Silvex 1.2.3  ·  WinMac 1.3-6\n\nV24 将从本机导入运行组件，在用户资源库中单独保存进度和缓存。建议预留 8 GB 可用空间。首次准备可能需要几分钟。",
                  "Silvex 1.2.3  ·  WinMac 1.3-6\n\nV24 will import local components and keep its own saves and caches in your Library. Allow around 8 GB of free space. First setup may take several minutes.")
    let more = exists ? tr("\n\n会保留旧运行目录，存档不变。", "\n\nThe previous runtime will be kept. Saves stay in place.") : ""
    guard dialog(headline, note + more, [tr("继续", "Continue"), cancel]) == 0 else { return nil }
    let plan = LocalImport(app: app, engine: origin)
    try busy(tr("正在建立独立运行环境", "Setting up a private engine"),
             tr("正在校验并解包本机组件。只需导入一次。", "Verifying and extracting local components. This import runs once.")) {
        try plan.install(to: privateEngine, replace: exists)
    }
    try verifyLocal(privateEngine)
    return privateEngine
}

func initializeWine(_ run: Runtime) throws {
    let prefix = run.engine.child("target/wineprefix-play")
    try validate(prefix, folder: true)
    let ready = run.engine.child(".v24-wine-ready")
    try validate(ready, folder: false)
    if ready.regular && prefix.child("system.reg").regular && prefix.child("user.reg").regular { return }
    let file = run.root.child("Logs/wine-\(UUID().uuidString).log")
    let fd = open(file.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0o600)
    guard fd >= 0 else { throw CocoaError(.fileWriteUnknown) }
    let log = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    defer { try? log.close() }
    let process = run.process(log)
    process.arguments = ["tools/macos/winmac.sh", "--version"]
    process.environment?["WINEMSYNC"] = "1"
    try busy(tr("正在初始化 Wine", "Initializing Wine"),
             tr("V24 正在创建自己的 Windows 目录。", "Creating V24's own Windows directory.")) {
        try process.run()
        process.waitUntilExit()
        if process.terminationReason == .exit && process.terminationStatus == 0 {
            for _ in 0..<48 {
                if prefix.child("system.reg").regular && prefix.child("user.reg").regular { break }
                Thread.sleep(forTimeInterval: 0.25)
            }
        }
        guard process.terminationReason == .exit && process.terminationStatus == 0,
              prefix.child("system.reg").regular && prefix.child("user.reg").regular else {
            throw Issue("Wine 初始化未完成，详情见\n\(file.path)", "Wine initialization failed. See\n\(file.path)")
        }
        try Data("ok".utf8).write(to: ready, options: .atomic)
    }
}
