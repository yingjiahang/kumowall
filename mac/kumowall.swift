// kumowall for macOS - a tiny, resource-efficient video live wallpaper.
//
// Design goals (in priority order), the same as the Windows version:
//   1. Next to no cost when the wallpaper can't be seen. Nothing is polled: the window server tells
//      us when the desktop is covered (occlusion), and the system tells us about lock, display sleep,
//      screen saver, battery, Low Power Mode and heat. Any of those pauses the player.
//   2. Minimal cost while visible: AVFoundation hardware-decodes (VideoToolbox) straight into
//      AVPlayerLayer, which the window server composites. Our thread never touches a frame.
//      One player feeds every display, so the video is decoded once however many screens there are.
//   3. Small footprint: one native binary, Swift runtime from the OS, audio tracks never loaded.
//
// Copyright (C) 2026 Jiahang Ying
//
// This program is free software: you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation, either version 3 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without
// even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
// General Public License for more details. You should have received a copy of the GNU General
// Public License along with this program. If not, see <https://www.gnu.org/licenses/>.
//
// Additional terms under GNU GPL version 3 section 7 (see NOTICE): the author attribution and
// project link shown in the About screen must be kept in all copies and modified versions, and
// modified versions must be marked as changed from the original.

import AppKit
import AVFoundation
import IOKit.ps
import ServiceManagement
import UniformTypeIdentifiers

private let kAuthor = "Jiahang Ying"
private let kURL = "https://github.com/yingjiahang/kumowall"
private let kPowerChanged = Notification.Name("kumowall.powerChanged")

/// Borderless windows at desktop level (above the wallpaper, below the icons). Each display gets a
/// main one over its visible area and thin strips under the menu bar and the Dock, all showing the
/// same picture lined up as one. Only the main one is watched for being covered: the menu bar and
/// the Dock are see-through, so a window over them would never count as hidden, and a maximized
/// window (which stops at them) would never pause the video.
private struct Wall {
    let window: NSWindow
    let layer: AVPlayerLayer
    let main: Bool
}

@MainActor
final class App: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private let defaults = UserDefaults.standard
    private var statusItem: NSStatusItem!
    private var launched = false

    private var player: AVQueuePlayer?
    private var looper: AVPlayerLooper?
    private var looperObs: NSKeyValueObservation?
    private var itemObs: NSKeyValueObservation?
    private var loadTask: Task<Void, Never>?
    private var loadGen = 0                 // bumped per load, so a late result from an old one is ignored
    private var walls: [Wall] = []

    private var source: String?             // video actually loaded; differs from the saved one while that's missing
    private var waitingForSaved = false     // the saved video was missing (e.g. a drive not mounted yet)
    private var ready = false, playing = false, loadFailed = false
    private var manualPause = false, locked = false, switchedOut = false, screensAsleep = false, screenSaver = false
    private var onBattery = false, lowPower = false, hot = false, appInFront = false, allCovered = false

    // MARK: Settings (~/Library/Preferences/io.github.yingjiahang.kumowall.plist)

    private var videoPath: String {
        get { defaults.string(forKey: "Video") ?? "" }
        set { defaults.set(newValue, forKey: "Video") }
    }
    private var pauseOnBattery: Bool {
        get { defaults.bool(forKey: "PauseOnBattery") }
        set { defaults.set(newValue, forKey: "PauseOnBattery") }
    }
    private var allDisplays: Bool {
        get { defaults.bool(forKey: "AllDisplays") }
        set { defaults.set(newValue, forKey: "AllDisplays") }
    }
    private var desktopOnly: Bool {
        get { defaults.bool(forKey: "DesktopOnly") }
        set { defaults.set(newValue, forKey: "DesktopOnly") }
    }

    // MARK: Launch

    func applicationWillFinishLaunching(_ notification: Notification) {
        defaults.register(defaults: ["PauseOnBattery": true, "AllDisplays": true, "DesktopOnly": false])
        // Run straight from a shell: `kumowall.app/Contents/MacOS/kumowall video.mp4`.
        // (Finder and `open` pass files through application(_:open:) instead.)
        let args = CommandLine.arguments.dropFirst().filter { !$0.hasPrefix("-") }
        if let arg = args.first {
            let path = URL(fileURLWithPath: arg).standardizedFileURL.path
            if Self.fileExists(path) { videoPath = path }
        }
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        if let b = statusItem.button {
            b.image = NSImage(systemSymbolName: "cloud.fill", accessibilityDescription: "kumowall")
            b.image?.isTemplate = true
        }
        let menu = NSMenu()
        menu.delegate = self
        statusItem.menu = menu

        observeSystem()
        readPower()
        updateAppInFront()

        let saved = videoPath
        let bundled = Bundle.main.path(forResource: "clouds", ofType: "mp4")
        if !saved.isEmpty && Self.fileExists(saved) {
            load(saved)
        } else if saved.isEmpty {
            // First run: start with the bundled clouds (not saved, so moving the app can't break it).
            if let bundled { load(bundled) } else { chooseVideo() }
        } else {
            // The saved video may be on a drive that isn't mounted yet: show the clouds meanwhile
            // without saving them over the user's choice, and load it as soon as a volume mounts.
            waitingForSaved = true
            if let bundled { load(bundled) }
        }
        launched = true
        updateStatus()
    }

    /// Files dropped on the app icon, `open -a kumowall video.mp4`, or "Open With".
    func application(_ sender: NSApplication, open urls: [URL]) {
        guard let url = urls.first(where: \.isFileURL) else { return }
        if launched { setVideo(url.path) } else { videoPath = url.path }
    }

    /// Opening the app again while it's running shows its menu, so it never seems to do nothing.
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        statusItem.button?.performClick(nil)
        return false
    }

    func applicationWillTerminate(_ notification: Notification) {
        teardownPlayer()
    }

    private static func fileExists(_ path: String) -> Bool {
        var dir: ObjCBool = false
        return FileManager.default.fileExists(atPath: path, isDirectory: &dir) && !dir.boolValue
    }

    // MARK: System events (all push-based: no timers anywhere)

    private func observeSystem() {
        let ws = NSWorkspace.shared.notificationCenter
        ws.addObserver(self, selector: #selector(screensSlept), name: NSWorkspace.screensDidSleepNotification, object: nil)
        ws.addObserver(self, selector: #selector(screensWoke), name: NSWorkspace.screensDidWakeNotification, object: nil)
        ws.addObserver(self, selector: #selector(sessionResigned), name: NSWorkspace.sessionDidResignActiveNotification, object: nil)
        ws.addObserver(self, selector: #selector(sessionActivated), name: NSWorkspace.sessionDidBecomeActiveNotification, object: nil)
        ws.addObserver(self, selector: #selector(frontAppChanged), name: NSWorkspace.didActivateApplicationNotification, object: nil)
        ws.addObserver(self, selector: #selector(volumeMounted), name: NSWorkspace.didMountNotification, object: nil)

        let dn = DistributedNotificationCenter.default()
        dn.addObserver(self, selector: #selector(screenLocked), name: .init("com.apple.screenIsLocked"), object: nil)
        dn.addObserver(self, selector: #selector(screenUnlocked), name: .init("com.apple.screenIsUnlocked"), object: nil)
        dn.addObserver(self, selector: #selector(saverStarted), name: .init("com.apple.screensaver.didstart"), object: nil)
        dn.addObserver(self, selector: #selector(saverStopped), name: .init("com.apple.screensaver.didstop"), object: nil)

        let nc = NotificationCenter.default
        nc.addObserver(self, selector: #selector(screensChanged), name: NSApplication.didChangeScreenParametersNotification, object: nil)
        nc.addObserver(self, selector: #selector(powerChanged), name: kPowerChanged, object: nil)
        // Low Power Mode and heat changes are posted on a background thread: hop to the main one
        // before touching the player or the menu bar.
        for name in [Notification.Name.NSProcessInfoPowerStateDidChange, ProcessInfo.thermalStateDidChangeNotification] {
            nc.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor in self?.powerChanged() }
            }
        }

        // AC/battery changes. The callback runs on the main run loop; it can't capture, so it posts.
        if let src = IOPSNotificationCreateRunLoopSource({ _ in
            NotificationCenter.default.post(name: kPowerChanged, object: nil)
        }, nil)?.takeRetainedValue() {
            CFRunLoopAddSource(CFRunLoopGetMain(), src, .defaultMode)
        }
    }

    @objc private func screensSlept() { screensAsleep = true; updatePlayState() }
    @objc private func screensWoke() { screensAsleep = false; updatePlayState() }
    @objc private func sessionResigned() { switchedOut = true; updatePlayState() }     // fast user switching
    @objc private func sessionActivated() { switchedOut = false; updatePlayState() }
    @objc private func screenLocked() { locked = true; updatePlayState() }
    @objc private func screenUnlocked() { locked = false; updatePlayState() }
    @objc private func saverStarted() { screenSaver = true; updatePlayState() }
    @objc private func saverStopped() { screenSaver = false; updatePlayState() }
    @objc private func screensChanged() { buildWalls() }
    @objc private func frontAppChanged() { updateAppInFront(); updatePlayState() }
    @objc private func powerChanged() { readPower(); updatePlayState() }

    @objc private func volumeMounted() {
        let saved = videoPath
        guard waitingForSaved, Self.fileExists(saved) else { return }
        waitingForSaved = false
        load(saved)
    }

    private func readPower() {
        onBattery = false
        if let info = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
           let type = IOPSGetProvidingPowerSourceType(info)?.takeUnretainedValue() {
            onBattery = (type as String) == kIOPSBatteryPowerValue
        }
        let pi = ProcessInfo.processInfo
        lowPower = pi.isLowPowerModeEnabled
        hot = pi.thermalState == .serious || pi.thermalState == .critical
    }

    /// Desktop-only mode: anything but Finder (which owns the desktop) in front counts as covering it.
    private func updateAppInFront() {
        guard desktopOnly, let app = NSWorkspace.shared.frontmostApplication else { appInFront = false; return }
        appInFront = !(app.bundleIdentifier == "com.apple.finder" || app.processIdentifier == getpid())
    }

    // MARK: Player

    private func setVideo(_ path: String) {
        waitingForSaved = false
        videoPath = path
        load(path)
    }

    private func load(_ path: String) {
        teardownPlayer()
        loadGen += 1
        let gen = loadGen
        loadFailed = false
        source = path
        updateStatus()

        // Play a composition holding only the video track: audio is never demuxed or decoded,
        // and no audio session is ever opened.
        let asset = AVURLAsset(url: URL(fileURLWithPath: path))
        loadTask = Task { [weak self] in
            do {
                guard let track = try await asset.loadTracks(withMediaType: .video).first else {
                    throw CocoaError(.fileReadCorruptFile)
                }
                let range = try await track.load(.timeRange)
                let transform = try await track.load(.preferredTransform)
                let comp = AVMutableComposition()
                guard let ct = comp.addMutableTrack(withMediaType: .video, preferredTrackID: kCMPersistentTrackID_Invalid) else {
                    throw CocoaError(.fileReadCorruptFile)
                }
                try ct.insertTimeRange(range, of: track, at: .zero)
                ct.preferredTransform = transform
                self?.didLoad(comp, gen: gen)
            } catch {
                self?.didFail(gen: gen)
            }
        }
    }

    private func didLoad(_ asset: AVAsset, gen: Int) {
        guard gen == loadGen else { return }
        let item = AVPlayerItem(asset: asset)
        item.preferredForwardBufferDuration = 1             // a local file needs next to no read-ahead
        let p = AVQueuePlayer()
        p.isMuted = true
        p.preventsDisplaySleepDuringVideoPlayback = false   // a wallpaper must never keep the display awake
        p.automaticallyWaitsToMinimizeStalling = false
        let l = AVPlayerLooper(player: p, templateItem: item) // gapless loop
        looperObs = l.observe(\.status) { [weak self] looper, _ in
            guard looper.status == .failed else { return }
            Task { @MainActor in self?.didFail(gen: gen) }
        }
        // An item can also fail on its own later, e.g. when the drive holding the video is unplugged.
        itemObs = p.observe(\.currentItem?.status) { [weak self] player, _ in
            guard player.currentItem?.status == .failed else { return }
            Task { @MainActor in self?.didFail(gen: gen) }
        }
        looper = l
        player = p
        ready = true
        buildWalls()
    }

    private func didFail(gen: Int) {
        guard gen == loadGen else { return }
        teardownPlayer()
        loadFailed = true
        updatePlayState()
    }

    private func teardownPlayer() {
        loadTask?.cancel()
        loadTask = nil
        looperObs?.invalidate()
        looperObs = nil
        itemObs?.invalidate()
        itemObs = nil
        looper?.disableLooping()
        looper = nil
        player?.pause()
        player?.removeAllItems()
        player = nil
        ready = false
        playing = false
        removeWalls()
    }

    // MARK: Desktop windows

    private func removeWalls() {
        for w in walls {
            NotificationCenter.default.removeObserver(self, name: NSWindow.didChangeOcclusionStateNotification, object: w.window)
            w.layer.player = nil
            w.window.orderOut(nil)
            w.window.close()
        }
        walls = []
    }

    private func buildWalls() {
        removeWalls()
        guard ready, let player else { updatePlayState(); return }
        // NSScreen.main is the screen with the key window; the primary display is always screens[0].
        let screens = allDisplays ? NSScreen.screens : Array(NSScreen.screens.prefix(1))
        for screen in screens {
            let f = screen.frame, v = screen.visibleFrame
            let strips = [
                NSRect(x: f.minX, y: v.maxY, width: f.width, height: f.maxY - v.maxY),     // menu bar
                NSRect(x: f.minX, y: f.minY, width: f.width, height: v.minY - f.minY),     // Dock at the bottom
                NSRect(x: f.minX, y: v.minY, width: v.minX - f.minX, height: v.height),    // Dock on the left
                NSRect(x: v.maxX, y: v.minY, width: f.maxX - v.maxX, height: v.height),    // Dock on the right
            ].filter { $0.width >= 1 && $0.height >= 1 }
            addWall(v.width >= 1 && v.height >= 1 ? v : f, screen: screen, player: player, main: true)
            for rect in strips { addWall(rect, screen: screen, player: player, main: false) }
        }
        occlusionChanged()
    }

    /// A window over `rect` (global coordinates) showing its part of the display-sized picture.
    private func addWall(_ rect: NSRect, screen: NSScreen, player: AVPlayer, main: Bool) {
        let w = NSWindow(contentRect: rect, styleMask: .borderless, backing: .buffered, defer: false)
        w.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.desktopWindow)))
        w.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenNone]
        w.ignoresMouseEvents = true
        w.isOpaque = true
        w.hasShadow = false
        w.backgroundColor = .black
        w.isReleasedWhenClosed = false
        w.animationBehavior = .none
        w.setFrame(rect, display: false)

        let view = NSView(frame: NSRect(origin: .zero, size: rect.size))
        view.wantsLayer = true
        view.layer?.masksToBounds = true
        let layer = AVPlayerLayer(player: player)
        layer.videoGravity = .resizeAspectFill                // "cover": fill the display, crop the overflow
        let f = screen.frame                                  // the whole display, placed so all parts line up
        layer.frame = NSRect(x: f.minX - rect.minX, y: f.minY - rect.minY, width: f.width, height: f.height)
        layer.contentsScale = screen.backingScaleFactor
        layer.backgroundColor = NSColor.black.cgColor
        layer.actions = ["bounds": NSNull(), "position": NSNull(), "contents": NSNull()]
        view.layer?.addSublayer(layer)
        w.contentView = view

        if main {
            NotificationCenter.default.addObserver(self, selector: #selector(occlusionChanged),
                                                   name: NSWindow.didChangeOcclusionStateNotification, object: w)
        }
        w.orderFront(nil)
        walls.append(Wall(window: w, layer: layer, main: main))
    }

    /// The window server works out coverage for us, windows added together, Spaces and full-screen apps included.
    @objc private func occlusionChanged() {
        let mains = walls.filter(\.main)
        allCovered = !mains.isEmpty && mains.allSatisfy { !$0.window.occlusionState.contains(.visible) }
        updatePlayState()
    }

    private func updatePlayState() {
        let blocked = manualPause || locked || switchedOut || screensAsleep || screenSaver || hot || lowPower || (pauseOnBattery && onBattery)
        let want = ready && player != nil && !walls.isEmpty && !blocked && !allCovered && !appInFront
        if want != playing {
            if want { player?.play() } else { player?.pause() }
            playing = want
        }
        updateStatus()
    }

    // MARK: Menu bar

    private func stateText() -> String {
        if loadFailed { return "Couldn't play the video" }
        if !ready {
            if source != nil { return "Loading…" }
            return videoPath.isEmpty ? "No video – choose one" : "Waiting for the video file"
        }
        if manualPause { return "Paused" }
        if playing { return "Playing" }
        // Automatic pauses say why, so a still wallpaper never looks like a bug.
        if locked { return "Idle – Mac locked" }
        if switchedOut { return "Idle – another user is using the Mac" }
        if screensAsleep { return "Idle – display asleep" }
        if screenSaver { return "Idle – screen saver" }
        if hot { return "Idle – Mac is hot" }
        if lowPower { return "Idle – Low Power Mode" }
        if pauseOnBattery && onBattery { return "Idle – on battery" }
        if appInFront { return "Idle – an app is in front" }
        return "Idle – desktop covered"
    }

    private func updateStatus() {
        statusItem?.button?.toolTip = "kumowall – " + stateText()
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        menu.removeAllItems()
        let state = NSMenuItem(title: stateText(), action: nil, keyEquivalent: "")
        state.isEnabled = false
        menu.addItem(state)
        menu.addItem(.separator())
        add(menu, manualPause ? "Resume" : "Pause", #selector(togglePause))
        add(menu, "Choose Video…", #selector(chooseVideo))
        menu.addItem(.separator())
        add(menu, "Play Only When the Desktop Is in Front", #selector(toggleDesktopOnly), on: desktopOnly)
        add(menu, "Pause on Battery", #selector(toggleBattery), on: pauseOnBattery)
        add(menu, "All Displays", #selector(toggleAllDisplays), on: allDisplays)
        add(menu, "Open at Login", #selector(toggleLogin), on: SMAppService.mainApp.status == .enabled)
        menu.addItem(.separator())
        add(menu, "About kumowall", #selector(showAbout))
        add(menu, "Quit kumowall", #selector(quit), key: "q")
    }

    private func add(_ menu: NSMenu, _ title: String, _ action: Selector, on: Bool? = nil, key: String = "") {
        let item = NSMenuItem(title: title, action: action, keyEquivalent: key)
        item.target = self
        if let on { item.state = on ? .on : .off }
        menu.addItem(item)
    }

    private func activate() {
        if #available(macOS 14.0, *) { NSApp.activate() } else { NSApp.activate(ignoringOtherApps: true) }
    }

    @objc private func togglePause() { manualPause.toggle(); updatePlayState() }
    @objc private func toggleBattery() { pauseOnBattery.toggle(); updatePlayState() }
    @objc private func toggleAllDisplays() { allDisplays.toggle(); buildWalls() }
    @objc private func toggleDesktopOnly() { desktopOnly.toggle(); updateAppInFront(); updatePlayState() }
    @objc private func quit() { NSApp.terminate(nil) }

    @objc private func chooseVideo() {
        activate()
        let panel = NSOpenPanel()
        panel.title = "Choose a wallpaper video"
        panel.allowedContentTypes = [.movie]
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        if panel.runModal() == .OK, let url = panel.url { setVideo(url.path) }
    }

    @objc private func toggleLogin() {
        let svc = SMAppService.mainApp
        do {
            if svc.status == .enabled { try svc.unregister() } else { try svc.register() }
        } catch {
            activate()
            let alert = NSAlert()
            alert.messageText = "Couldn't change Open at Login"
            alert.informativeText = error.localizedDescription
            alert.runModal()
        }
        if svc.status == .requiresApproval { SMAppService.openSystemSettingsLoginItems() }
    }

    /// The program's copyright and license notice (GPLv3 "Appropriate Legal Notices").
    @objc private func showAbout() {
        let credits = NSMutableAttributedString(
            string: "Video wallpapers made to use as little of your Mac as possible.\n\nby \(kAuthor)\n",
            attributes: [.font: NSFont.systemFont(ofSize: 11), .foregroundColor: NSColor.labelColor])
        credits.append(NSAttributedString(string: kURL, attributes: [.link: URL(string: kURL)!, .font: NSFont.systemFont(ofSize: 11)]))
        credits.append(NSAttributedString(
            string: "\n\nkumowall is free software under the GNU General Public License v3.0. "
                  + "You can share and change it under that license. It comes with no warranty.\n",
            attributes: [.font: NSFont.systemFont(ofSize: 11), .foregroundColor: NSColor.secondaryLabelColor]))
        let gpl = "https://www.gnu.org/licenses/gpl-3.0.html"
        credits.append(NSAttributedString(string: gpl, attributes: [.link: URL(string: gpl)!, .font: NSFont.systemFont(ofSize: 11)]))
        activate()
        NSApp.orderFrontStandardAboutPanel(options: [.credits: credits])
    }
}

@main
@MainActor
enum Main {
    static func main() {
        let app = NSApplication.shared
        let delegate = App()
        app.delegate = delegate
        app.setActivationPolicy(.accessory) // menu-bar only: no Dock icon, no app menu
        withExtendedLifetime(delegate) { app.run() }
    }
}
