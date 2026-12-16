// Mac desktop server for Folk's builtin-programs/mac-desktop/.
//
// Serves the Mac's screen and windows over HTTP so a Folk table can
// show them, and draws highlights/animations on the Mac itself.
//
//   GET /info                    -> Tcl dict: version, screen size
//   GET /windows                 -> Tcl dict: screen {width W height H} windows {{id .. app .. title .. x .. y .. w .. h .. layer ..} ...}
//                                   (front-to-back; coordinates in points, top-left origin of the main display)
//   GET /desktop.jpg?w=1280      -> JPEG of the main display
//   GET /window/<id>.jpg?w=1024  -> JPEG of one window (even if it's covered by other windows)
//   GET /highlight?id=<id|none>  -> outline a window on the Mac
//   GET /shlorp?id=<id>          -> play the "sucked into the table" animation over a window
//   GET /raise?id=<id>           -> bring a window to the front   (needs Accessibility permission)
//   GET /resize?id=<id>&w=&h=    -> resize a window (points)      (needs Accessibility permission)
//
// Run:   ./run.sh            (compiles with swiftc, then runs)
//   or:  swift MacDesktopServer.swift [port]
//
// Environment: MAC_DESKTOP_PORT (default 4274), MAC_DESKTOP_EXCLUDE
// (apps to leave out of the stream; default "folk").
//
// Needs macOS 14+ (ScreenCaptureKit screenshots). The first time, macOS
// asks for Screen Recording permission for your terminal app: grant it
// in System Settings > Privacy & Security > Screen Recording, then
// restart this server.

import AppKit
import ApplicationServices
import CoreGraphics
import Foundation
import ImageIO
import QuartzCore
import Network
import ScreenCaptureKit

let port: UInt16 = {
    if CommandLine.arguments.count > 1, let p = UInt16(CommandLine.arguments[1]) { return p }
    if let s = ProcessInfo.processInfo.environment["MAC_DESKTOP_PORT"], let p = UInt16(s) { return p }
    return 4274
}()

/// Apps whose windows are left out of the window list and the desktop
/// stream. By default that's Folk itself, so running Folk on this same
/// Mac doesn't make an infinite mirror. Comma-separated, e.g.
/// MAC_DESKTOP_EXCLUDE=folk,Zoom
let excludedApps: Set<String> = Set(
    (ProcessInfo.processInfo.environment["MAC_DESKTOP_EXCLUDE"] ?? "folk")
        .split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces).lowercased() }
        .filter { !$0.isEmpty })

let highlightColor = NSColor(calibratedRed: 1.0, green: 0.55, blue: 0.1, alpha: 1.0)

// MARK: - Tcl encoding

/// Quotes a string as a single Tcl list element using backslash escapes
/// (which both Tcl and Jim Tcl understand).
func tclQuote(_ s: String) -> String {
    if s.isEmpty { return "{}" }
    var out = ""
    for ch in s.unicodeScalars {
        switch ch {
        case "\\", "{", "}", "[", "]", "$", "\"", ";", " ", "#":
            out.append("\\"); out.unicodeScalars.append(ch)
        case "\n": out.append("\\n")
        case "\r": out.append("\\r")
        case "\t": out.append("\\t")
        default:
            if ch.value < 0x20 { continue }
            out.unicodeScalars.append(ch)
        }
    }
    return out
}

func tclDict(_ pairs: [(String, String)]) -> String {
    pairs.map { "\($0.0) \($0.1)" }.joined(separator: " ")
}

func num(_ d: CGFloat) -> String { String(Int(d.rounded())) }

// MARK: - Windows

struct WindowInfo {
    let id: CGWindowID
    let pid: pid_t
    let app: String
    let title: String
    let bounds: CGRect
    let layer: Int

    var tcl: String {
        "{" + tclDict([
            ("id", String(id)), ("pid", String(pid)),
            ("app", tclQuote(app)), ("title", tclQuote(title)),
            ("x", num(bounds.origin.x)), ("y", num(bounds.origin.y)),
            ("w", num(bounds.width)), ("h", num(bounds.height)),
            ("layer", String(layer)),
        ]) + "}"
    }
}

let ownPid = ProcessInfo.processInfo.processIdentifier

/// On-screen windows, front to back.
func listWindows() -> [WindowInfo] {
    let opts: CGWindowListOption = [.optionOnScreenOnly, .excludeDesktopElements]
    guard let infos = CGWindowListCopyWindowInfo(opts, kCGNullWindowID) as? [[String: Any]] else {
        return []
    }
    var result: [WindowInfo] = []
    for info in infos {
        guard let id = (info[kCGWindowNumber as String] as? NSNumber)?.uint32Value,
              let boundsDict = info[kCGWindowBounds as String] as? [String: Any],
              let bounds = CGRect(dictionaryRepresentation: boundsDict as CFDictionary) else { continue }
        let pid = (info[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value ?? 0
        if pid == ownPid { continue }
        let app = (info[kCGWindowOwnerName as String] as? String) ?? ""
        if excludedApps.contains(app.lowercased()) { continue }
        let alpha = (info[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1
        if alpha <= 0.01 { continue }
        result.append(WindowInfo(
            id: id, pid: pid,
            app: app,
            title: (info[kCGWindowName as String] as? String) ?? "",
            bounds: bounds,
            layer: (info[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0))
    }
    return result
}

func mainScreenSize() -> CGSize {
    CGDisplayBounds(CGMainDisplayID()).size
}

// MARK: - Capture

enum CaptureError: Error { case notFound, failed(String) }

/// Shareable content is slowish to fetch, so cache it briefly.
actor ContentCache {
    private var content: SCShareableContent?
    private var fetchedAt = Date.distantPast

    func get(fresh: Bool = false) async throws -> SCShareableContent {
        if !fresh, let c = content, Date().timeIntervalSince(fetchedAt) < 1.0 { return c }
        let c = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        content = c; fetchedAt = Date()
        return c
    }
}
let contentCache = ContentCache()

func jpegData(_ image: CGImage, quality: Double = 0.7) -> Data? {
    let data = NSMutableData()
    guard let dest = CGImageDestinationCreateWithData(data as CFMutableData, "public.jpeg" as CFString, 1, nil) else {
        return nil
    }
    CGImageDestinationAddImage(dest, image, [kCGImageDestinationLossyCompressionQuality: quality] as CFDictionary)
    guard CGImageDestinationFinalize(dest) else { return nil }
    return data as Data
}

func scaledSize(_ size: CGSize, maxWidth: Int) -> (Int, Int) {
    let w = max(16, min(maxWidth, Int(size.width * 2)))  // at most 2x points (Retina)
    let h = max(16, Int((CGFloat(w) * size.height / max(size.width, 1)).rounded()))
    return (w, h)
}

func captureDesktop(maxWidth: Int) async throws -> Data {
    let content = try await contentCache.get()
    let mainId = CGMainDisplayID()
    guard let display = content.displays.first(where: { $0.displayID == mainId }) ?? content.displays.first else {
        throw CaptureError.notFound
    }
    // Leave our own highlight overlays out of the stream; Folk draws its own.
    let ours = content.applications.filter {
        $0.processID == ownPid || excludedApps.contains($0.applicationName.lowercased())
    }
    let filter = SCContentFilter(display: display, excludingApplications: ours, exceptingWindows: [])
    let config = SCStreamConfiguration()
    let (w, h) = scaledSize(CGSize(width: display.width, height: display.height), maxWidth: maxWidth)
    config.width = w; config.height = h
    config.showsCursor = true
    let image = try await SCScreenshotManager.captureImage(contentFilter: filter, configuration: config)
    guard let data = jpegData(image) else { throw CaptureError.failed("jpeg") }
    return data
}

func captureWindow(id: CGWindowID, maxWidth: Int) async throws -> Data {
    var content = try await contentCache.get()
    var window = content.windows.first(where: { $0.windowID == id })
    if window == nil {
        content = try await contentCache.get(fresh: true)
        window = content.windows.first(where: { $0.windowID == id })
    }
    guard let window else { throw CaptureError.notFound }
    let filter = SCContentFilter(desktopIndependentWindow: window)
    let config = SCStreamConfiguration()
    let (w, h) = scaledSize(window.frame.size, maxWidth: maxWidth)
    config.width = w; config.height = h
    config.showsCursor = false
    config.ignoreShadowsSingleWindow = true
    let image = try await SCScreenshotManager.captureImage(contentFilter: filter, configuration: config)
    guard let data = jpegData(image, quality: 0.75) else { throw CaptureError.failed("jpeg") }
    return data
}

// MARK: - Overlays on the Mac (highlight + shlorp)

final class OutlineView: NSView {
    var lineWidth: CGFloat = 6
    override func draw(_ dirtyRect: NSRect) {
        let r = bounds.insetBy(dx: lineWidth / 2 + 1, dy: lineWidth / 2 + 1)
        let path = NSBezierPath(roundedRect: r, xRadius: 10, yRadius: 10)
        highlightColor.withAlphaComponent(0.12).setFill()
        path.fill()
        highlightColor.setStroke()
        path.lineWidth = lineWidth
        path.stroke()
    }
}

/// Converts a CG (top-left origin) rect to a Cocoa (bottom-left origin) rect.
func cocoaRect(_ r: CGRect) -> NSRect {
    let primaryHeight = NSScreen.screens.first?.frame.height ?? mainScreenSize().height
    return NSRect(x: r.origin.x, y: primaryHeight - r.origin.y - r.height, width: r.width, height: r.height)
}

func makeOverlayWindow(frame: NSRect) -> NSWindow {
    let win = NSWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    win.isOpaque = false
    win.backgroundColor = .clear
    win.hasShadow = false
    win.ignoresMouseEvents = true
    win.level = .statusBar
    win.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]
    win.isReleasedWhenClosed = false
    win.contentView = OutlineView(frame: NSRect(origin: .zero, size: frame.size))
    win.contentView?.autoresizingMask = [.width, .height]
    return win
}

final class Overlays {
    private var highlight: NSWindow?
    private var highlightedId: CGWindowID?
    private var trackTimer: Timer?

    func setHighlight(_ id: CGWindowID?) {
        highlightedId = id
        guard let id, let info = listWindows().first(where: { $0.id == id }) else {
            highlight?.orderOut(nil)
            trackTimer?.invalidate(); trackTimer = nil
            return
        }
        let frame = cocoaRect(info.bounds.insetBy(dx: -6, dy: -6))
        if highlight == nil { highlight = makeOverlayWindow(frame: frame) }
        highlight!.setFrame(frame, display: true)
        highlight!.alphaValue = 1
        highlight!.orderFrontRegardless()
        // Follow the window if it moves.
        if trackTimer == nil {
            trackTimer = Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { [weak self] _ in
                guard let self, let id = self.highlightedId,
                      let info = listWindows().first(where: { $0.id == id }) else { return }
                self.highlight?.setFrame(cocoaRect(info.bounds.insetBy(dx: -6, dy: -6)), display: true)
            }
        }
    }

    /// An outline that gets slurped down off the bottom of the screen,
    /// toward the table.
    func shlorp(_ id: CGWindowID) {
        setHighlight(nil)
        guard let info = listWindows().first(where: { $0.id == id }) else { return }
        let start = cocoaRect(info.bounds)
        let win = makeOverlayWindow(frame: start)
        (win.contentView as? OutlineView)?.lineWidth = 8
        win.orderFrontRegardless()
        let screen = NSScreen.screens.first?.frame ?? start
        // Squeeze to a sliver over the bottom-center of the window, then
        // drop off the bottom edge of the screen.
        let pinched = NSRect(x: start.midX - start.width * 0.15, y: start.minY,
                             width: start.width * 0.3, height: start.height * 0.35)
        let gone = NSRect(x: start.midX - 20, y: screen.minY - 80, width: 40, height: 60)
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.25
            ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
            win.animator().setFrame(pinched, display: true)
        }, completionHandler: {
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.3
                ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
                win.animator().setFrame(gone, display: true)
                win.animator().alphaValue = 0
            }, completionHandler: {
                win.orderOut(nil)
            })
        })
    }
}
let overlays = Overlays()

// MARK: - Accessibility (raise / resize)

func axWindow(for info: WindowInfo) -> AXUIElement? {
    let app = AXUIElementCreateApplication(info.pid)
    var value: CFTypeRef?
    guard AXUIElementCopyAttributeValue(app, kAXWindowsAttribute as CFString, &value) == .success,
          let windows = value as? [AXUIElement] else { return nil }
    // Match on position + size (AX has no public window id).
    var best: AXUIElement?
    var bestScore = CGFloat.infinity
    for w in windows {
        var posRef: CFTypeRef?; var sizeRef: CFTypeRef?
        AXUIElementCopyAttributeValue(w, kAXPositionAttribute as CFString, &posRef)
        AXUIElementCopyAttributeValue(w, kAXSizeAttribute as CFString, &sizeRef)
        var pos = CGPoint.zero; var size = CGSize.zero
        if let posRef { AXValueGetValue(posRef as! AXValue, .cgPoint, &pos) }
        if let sizeRef { AXValueGetValue(sizeRef as! AXValue, .cgSize, &size) }
        let score = abs(pos.x - info.bounds.minX) + abs(pos.y - info.bounds.minY)
            + abs(size.width - info.bounds.width) + abs(size.height - info.bounds.height)
        if score < bestScore { bestScore = score; best = w }
    }
    return best
}

func raiseWindow(_ id: CGWindowID) -> Bool {
    guard let info = listWindows().first(where: { $0.id == id }), let w = axWindow(for: info) else { return false }
    NSRunningApplication(processIdentifier: info.pid)?.activate()
    return AXUIElementPerformAction(w, kAXRaiseAction as CFString) == .success
}

func resizeWindow(_ id: CGWindowID, width: CGFloat, height: CGFloat) -> Bool {
    guard let info = listWindows().first(where: { $0.id == id }), let w = axWindow(for: info) else { return false }
    var size = CGSize(width: width, height: height)
    guard let value = AXValueCreate(.cgSize, &size) else { return false }
    return AXUIElementSetAttributeValue(w, kAXSizeAttribute as CFString, value) == .success
}

// MARK: - HTTP

struct Response {
    var status: Int = 200
    var contentType = "text/plain; charset=utf-8"
    var body = Data()

    static func text(_ s: String, status: Int = 200) -> Response {
        Response(status: status, body: Data(s.utf8))
    }
}

func statusText(_ code: Int) -> String {
    switch code {
    case 200: return "OK"
    case 400: return "Bad Request"
    case 404: return "Not Found"
    case 500: return "Internal Server Error"
    default: return "Status"
    }
}

func query(_ target: String) -> (String, [String: String]) {
    let parts = target.split(separator: "?", maxSplits: 1).map(String.init)
    var params: [String: String] = [:]
    if parts.count > 1 {
        for pair in parts[1].split(separator: "&") {
            let kv = pair.split(separator: "=", maxSplits: 1).map(String.init)
            params[kv[0]] = kv.count > 1 ? (kv[1].removingPercentEncoding ?? kv[1]) : ""
        }
    }
    return (parts[0], params)
}

func handle(_ target: String) async -> Response {
    let (path, params) = query(target)
    do {
        switch path {
        case "/", "/info":
            let s = mainScreenSize()
            return .text(tclDict([("version", "1"),
                                  ("screen", "{width \(num(s.width)) height \(num(s.height))}")]) + "\n")

        case "/windows":
            let s = mainScreenSize()
            let windows = listWindows().map(\.tcl).joined(separator: " ")
            return .text(tclDict([("screen", "{width \(num(s.width)) height \(num(s.height))}"),
                                  ("windows", "{\(windows)}")]) + "\n")

        case "/desktop.jpg":
            let w = Int(params["w"] ?? "") ?? 1280
            let jpeg = try await captureDesktop(maxWidth: w)
            return Response(contentType: "image/jpeg", body: jpeg)

        case "/highlight":
            let id = params["id"].flatMap { CGWindowID($0) }
            await MainActor.run { overlays.setHighlight(id) }
            return .text("ok\n")

        case "/shlorp":
            guard let id = params["id"].flatMap({ CGWindowID($0) }) else { return .text("need id\n", status: 400) }
            await MainActor.run { overlays.shlorp(id) }
            return .text("ok\n")

        case "/raise":
            guard let id = params["id"].flatMap({ CGWindowID($0) }) else { return .text("need id\n", status: 400) }
            let ok = await MainActor.run { raiseWindow(id) }
            return .text(ok ? "ok\n" : "failed (grant Accessibility permission?)\n", status: ok ? 200 : 500)

        case "/resize":
            guard let id = params["id"].flatMap({ CGWindowID($0) }),
                  let w = Double(params["w"] ?? ""), let h = Double(params["h"] ?? "") else {
                return .text("need id, w, h\n", status: 400)
            }
            let ok = await MainActor.run { resizeWindow(id, width: w, height: h) }
            return .text(ok ? "ok\n" : "failed (grant Accessibility permission?)\n", status: ok ? 200 : 500)

        default:
            if path.hasPrefix("/window/"), path.hasSuffix(".jpg"),
               let id = CGWindowID(path.dropFirst("/window/".count).dropLast(".jpg".count)) {
                let w = Int(params["w"] ?? "") ?? 1024
                let jpeg = try await captureWindow(id: id, maxWidth: w)
                return Response(contentType: "image/jpeg", body: jpeg)
            }
            return .text("not found\n", status: 404)
        }
    } catch CaptureError.notFound {
        return .text("no such window\n", status: 404)
    } catch {
        return .text("error: \(error)\n", status: 500)
    }
}

final class RequestBuffer: @unchecked Sendable { var data = Data() }

func serve(_ conn: NWConnection) {
    conn.start(queue: .global())
    let buffer = RequestBuffer()
    func receive() {
        conn.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, isComplete, error in
            if let data { buffer.data.append(data) }
            if let headerEnd = buffer.data.range(of: Data("\r\n\r\n".utf8)) {
                let head = String(decoding: buffer.data[..<headerEnd.lowerBound], as: UTF8.self)
                let requestLine = head.split(separator: "\r\n").first.map(String.init) ?? ""
                let parts = requestLine.split(separator: " ")
                let target = parts.count > 1 ? String(parts[1]) : "/"
                Task {
                    let res = await handle(target)
                    var header = "HTTP/1.1 \(res.status) \(statusText(res.status))\r\n"
                    header += "Content-Type: \(res.contentType)\r\n"
                    header += "Content-Length: \(res.body.count)\r\n"
                    header += "Access-Control-Allow-Origin: *\r\n"
                    header += "Cache-Control: no-store\r\n"
                    header += "Connection: close\r\n\r\n"
                    var out = Data(header.utf8); out.append(res.body)
                    conn.send(content: out, completion: .contentProcessed { _ in conn.cancel() })
                }
                return
            }
            if isComplete || error != nil || buffer.data.count > 1_000_000 { conn.cancel(); return }
            receive()
        }
    }
    receive()
}

// MARK: - Main

let app = NSApplication.shared
app.setActivationPolicy(.accessory)

if !CGPreflightScreenCaptureAccess() {
    print("mac-desktop-server: asking for Screen Recording permission.")
    print("  Grant it to your terminal app in System Settings > Privacy & Security > Screen Recording,")
    print("  then restart this server.")
    CGRequestScreenCaptureAccess()
}
if !AXIsProcessTrusted() {
    print("mac-desktop-server: (optional) grant Accessibility permission too, to let Folk raise/resize windows.")
}

do {
    let params = NWParameters.tcp
    params.allowLocalEndpointReuse = true
    let listener = try NWListener(using: params, on: NWEndpoint.Port(rawValue: port)!)
    listener.newConnectionHandler = { serve($0) }
    listener.stateUpdateHandler = { state in
        switch state {
        case .ready:
            let host = ProcessInfo.processInfo.hostName
            print("mac-desktop-server: listening on port \(port)")
            print("  On the Folk table, run in a program (or set it on http://<folk>:4273/mac-desktop):")
            print("    Claim the mac desktop server is \"http://\(host):\(port)\"")
        case .failed(let error):
            print("mac-desktop-server: listener failed: \(error)")
            exit(1)
        default: break
        }
    }
    listener.start(queue: .global())
    withExtendedLifetime(listener) { app.run() }
} catch {
    print("mac-desktop-server: couldn't listen on port \(port): \(error)")
    exit(1)
}
