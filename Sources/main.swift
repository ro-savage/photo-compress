import AppKit
import ImageIO
import UniformTypeIdentifiers

// MARK: - Settings

/// JPEG quality for mozjpeg (0–100). 70 matches compressor.io's output exactly.
let jpegQuality: Int32 = 70
/// HEIC quality on Apple's ImageIO scale (which runs high: 0.6 ≈ JPEG quality 86).
let heicQuality: Double = 0.6
/// Only replace a file if it shrinks by at least this much (avoids degrading
/// already-compressed images over and over for a trivial gain).
let minSavingsFraction = 0.05

// MARK: - Compression

enum Outcome {
    case compressed(saved: Int64)
    case skipped(String)
    case failed(String)
}

let supportedTypes: [UTType] = [.jpeg, .heic, .heif, .png]

/// HEIC auxiliary data worth keeping: Portrait depth and mattes (so Portrait blur stays
/// editable). HDR gain maps are deliberately dropped to save space.
let auxiliaryTypes: [CFString] = [
    kCGImageAuxiliaryDataTypeDepth,
    kCGImageAuxiliaryDataTypeDisparity,
    kCGImageAuxiliaryDataTypePortraitEffectsMatte,
    kCGImageAuxiliaryDataTypeSemanticSegmentationSkinMatte,
    kCGImageAuxiliaryDataTypeSemanticSegmentationHairMatte,
    kCGImageAuxiliaryDataTypeSemanticSegmentationTeethMatte,
    kCGImageAuxiliaryDataTypeSemanticSegmentationGlassesMatte,
    kCGImageAuxiliaryDataTypeSemanticSegmentationSkyMatte,
]

/// Appends a line to ~/Library/Logs/Image Compressor.log (viewable in Console.app).
let logURL = FileManager.default.homeDirectoryForCurrentUser
    .appendingPathComponent("Library/Logs/Image Compressor.log")
let logLock = NSLock()
func log(_ message: String) {
    let line = "\(ISO8601DateFormatter().string(from: Date())) \(message)\n"
    logLock.lock(); defer { logLock.unlock() }
    if let h = try? FileHandle(forWritingTo: logURL) {
        h.seekToEndOfFile(); h.write(line.data(using: .utf8)!); try? h.close()
    } else {
        try? line.write(to: logURL, atomically: true, encoding: .utf8)
    }
}

func fileSize(_ url: URL) -> Int64 {
    Int64((try? url.resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 0)
}

func compress(_ url: URL) -> Outcome {
    guard let src = CGImageSourceCreateWithURL(url as CFURL, nil),
          let typeID = CGImageSourceGetType(src),
          let type = UTType(typeID as String)
    else { return .skipped("not a readable image") }
    guard supportedTypes.contains(where: { type.conforms(to: $0) }) else { return .skipped("unsupported type \(type.identifier)") }
    guard CGImageSourceGetCount(src) == 1 else { return .skipped("animated / multi-page") }

    let originalSize = fileSize(url)
    let tmp = url.deletingLastPathComponent()
        .appendingPathComponent(".\(UUID().uuidString)-\(url.lastPathComponent)")
    defer { try? FileManager.default.removeItem(at: tmp) }

    let error: String?
    if type.conforms(to: .jpeg) {
        error = encodeWithMozJPEG(url, to: tmp)
    } else if type.conforms(to: .png) {
        error = encodePNG(url, src, to: tmp)
    } else {
        error = encodeWithImageIO(src, type: type, to: tmp)
    }
    if let error { return .failed(error) }

    let newSize = fileSize(tmp)
    guard newSize > 0, Double(newSize) <= Double(originalSize) * (1 - minSavingsFraction) else {
        return .skipped("already well compressed: \(originalSize) → \(newSize) bytes")
    }

    do {
        let attrs = try FileManager.default.attributesOfItem(atPath: url.path)
        // replaceItemAt keeps the original's metadata (permissions, tags, xattrs).
        _ = try FileManager.default.replaceItemAt(url, withItemAt: tmp)
        var keep: [FileAttributeKey: Any] = [:]
        keep[.creationDate] = attrs[.creationDate]
        keep[.modificationDate] = attrs[.modificationDate]
        try? FileManager.default.setAttributes(keep, ofItemAtPath: url.path)
    } catch {
        return .failed(error.localizedDescription)
    }
    return .compressed(saved: originalSize - newSize)
}

/// JPEG → mozjpeg. Keeps EXIF + colour profile; drops the HDR gain map. Returns an error message or nil.
func encodeWithMozJPEG(_ url: URL, to tmp: URL) -> String? {
    guard let data = try? Data(contentsOf: url) else { return "can't read file" }
    var out: UnsafeMutablePointer<UInt8>?
    var outLen = 0
    let errCapacity = 256
    var err = [CChar](repeating: 0, count: errCapacity)
    let rc = data.withUnsafeBytes { raw in
        mozjpeg_recompress(raw.bindMemory(to: UInt8.self).baseAddress, raw.count, jpegQuality,
                           &out, &outLen, &err, errCapacity)
    }
    guard rc == 0, let out else { return String(cString: err) }
    defer { free(out) }
    do {
        try Data(bytesNoCopy: out, count: outLen, deallocator: .none).write(to: tmp)
    } catch {
        return "can't write next to the original"
    }
    return nil
}

/// PNG → reduced palette, like compressor.io (quality settings are in png_recompress.c).
/// Kinds it doesn't handle (16-bit, interlaced, ...) are re-saved losslessly by ImageIO.
/// Returns an error message or nil.
func encodePNG(_ url: URL, _ src: CGImageSource, to tmp: URL) -> String? {
    guard let data = try? Data(contentsOf: url) else { return "can't read file" }
    var out: UnsafeMutablePointer<UInt8>?
    var outLen = 0
    let errCapacity = 256
    var err = [CChar](repeating: 0, count: errCapacity)
    let rc = data.withUnsafeBytes { raw in
        png_recompress(raw.bindMemory(to: UInt8.self).baseAddress, raw.count,
                       &out, &outLen, &err, errCapacity)
    }
    if rc == 1 { return encodeWithImageIO(src, type: .png, to: tmp) }
    guard rc == 0, let out else { return String(cString: err) }
    defer { free(out) }
    do {
        try Data(bytesNoCopy: out, count: outLen, deallocator: .none).write(to: tmp)
    } catch {
        return "can't write next to the original"
    }
    return nil
}

/// HEIC (and unusual PNGs) → Apple ImageIO. Keeps all metadata. Returns an error message or nil.
func encodeWithImageIO(_ src: CGImageSource, type: UTType, to tmp: URL) -> String? {
    guard let dest = CGImageDestinationCreateWithURL(tmp as CFURL, type.identifier as CFString, 1, nil) else {
        return "can't write next to the original"
    }
    var options: [CFString: Any] = [:]
    if !type.conforms(to: .png) {
        options[kCGImageDestinationLossyCompressionQuality] = heicQuality
    }
    CGImageDestinationAddImageFromSource(dest, src, 0, options as CFDictionary)
    for aux in auxiliaryTypes {
        if let info = CGImageSourceCopyAuxiliaryDataInfoAtIndex(src, 0, aux) {
            CGImageDestinationAddAuxiliaryDataInfo(dest, aux, info)
        }
    }
    return CGImageDestinationFinalize(dest) ? nil : "encoding failed"
}

struct Summary {
    var compressed = 0, skipped = 0, failed = 0
    var saved: Int64 = 0
    var failures: [String] = []

    var title: String {
        if compressed == 0 && failed == 0 { return "Nothing to compress" }
        return "Compressed \(compressed) image\(compressed == 1 ? "" : "s")"
    }
    var body: String {
        var parts: [String] = []
        if compressed > 0 {
            parts.append("Saved " + ByteCountFormatter.string(fromByteCount: saved, countStyle: .file))
        }
        if skipped > 0 { parts.append("\(skipped) already small or unsupported") }
        if failed > 0 { parts.append("\(failed) failed: " + failures.prefix(3).joined(separator: ", ")) }
        return parts.joined(separator: " · ")
    }
}

func compressAll(_ urls: [URL]) -> Summary {
    let lock = NSLock()
    var summary = Summary()
    DispatchQueue.concurrentPerform(iterations: urls.count) { i in
        let outcome = compress(urls[i])
        log("\(urls[i].path): \(outcome)")
        lock.lock(); defer { lock.unlock() }
        switch outcome {
        case .compressed(let saved): summary.compressed += 1; summary.saved += saved
        case .skipped(_): summary.skipped += 1
        case .failed(let why):
            summary.failed += 1
            summary.failures.append("\(urls[i].lastPathComponent) (\(why))")
        }
    }
    return summary
}

// MARK: - App (no window, no Dock icon: launch → compress → notify → quit)

final class AppDelegate: NSObject, NSApplicationDelegate {
    private var pending: [URL] = []
    private var debounce: DispatchWorkItem?
    private var working = false
    private var receivedFiles = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.servicesProvider = self
        // Launched by double-click with nothing to do: explain, then quit.
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) { [self] in
            if !receivedFiles { showHelpAndQuit() }
        }
    }

    /// "Open With → Image Compressor" (and drag onto the app icon).
    func application(_ application: NSApplication, open urls: [URL]) {
        log("open with: \(urls.map(\.path))")
        enqueue(urls)
    }

    /// Finder right-click → Quick Actions / Services → "Compress".
    @objc func compressFiles(_ pboard: NSPasteboard, userData: String?,
                             error: AutoreleasingUnsafeMutablePointer<NSString?>) {
        let urls = pboard.readObjects(forClasses: [NSURL.self],
                                      options: [.urlReadingFileURLsOnly: true]) as? [URL] ?? []
        log("service: \(urls.map(\.path))")
        enqueue(urls)  // return immediately so Finder isn't kept waiting
    }

    private func enqueue(_ urls: [URL]) {
        receivedFiles = true
        pending.append(contentsOf: urls.flatMap(expand))
        // Finder may deliver a big selection in several batches; wait for them to settle.
        debounce?.cancel()
        let item = DispatchWorkItem { [weak self] in self?.processPending() }
        debounce = item
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.4, execute: item)
    }

    /// Folders: compress the images directly inside them.
    private func expand(_ url: URL) -> [URL] {
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir), isDir.boolValue else {
            return [url]
        }
        return (try? FileManager.default.contentsOfDirectory(
            at: url, includingPropertiesForKeys: nil, options: [.skipsHiddenFiles])) ?? []
    }

    private func processPending() {
        guard !working else { return }
        guard !pending.isEmpty else { return quitSoon() }
        working = true
        let batch = Array(Set(pending)); pending.removeAll()
        DispatchQueue.global(qos: .userInitiated).async {
            let summary = compressAll(batch)
            DispatchQueue.main.async { [self] in
                notify(summary) { [self] in
                    working = false
                    pending.isEmpty ? quitSoon() : processPending()
                }
            }
        }
    }

    /// A small floating message near the top of the screen that fades out on its own.
    /// (System notifications need a paid developer certificate, so we draw our own.)
    private var hud: NSPanel?
    private func notify(_ summary: Summary, then done: @escaping () -> Void) {
        log("\(summary.title). \(summary.body)")
        let title = NSTextField(labelWithString: summary.title)
        title.font = .systemFont(ofSize: 15, weight: .semibold)
        let body = NSTextField(wrappingLabelWithString: summary.body)
        body.font = .systemFont(ofSize: 12)
        body.textColor = .secondaryLabelColor
        body.isHidden = summary.body.isEmpty
        let stack = NSStackView(views: [title, body])
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 2
        stack.edgeInsets = NSEdgeInsets(top: 12, left: 18, bottom: 12, right: 18)
        body.preferredMaxLayoutWidth = 320

        let effect = NSVisualEffectView()
        effect.material = .hudWindow
        effect.state = .active
        effect.wantsLayer = true
        effect.layer?.cornerRadius = 12
        effect.addSubview(stack)
        stack.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: effect.leadingAnchor),
            stack.trailingAnchor.constraint(equalTo: effect.trailingAnchor),
            stack.topAnchor.constraint(equalTo: effect.topAnchor),
            stack.bottomAnchor.constraint(equalTo: effect.bottomAnchor),
        ])
        let size = stack.fittingSize
        let panel = NSPanel(contentRect: NSRect(origin: .zero, size: NSSize(width: max(size.width, 220), height: size.height)),
                            styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false)
        panel.contentView = effect
        panel.appearance = NSAppearance(named: .vibrantDark)  // readable on any background
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.hasShadow = true
        panel.level = .statusBar
        panel.ignoresMouseEvents = true
        panel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        if let screen = NSScreen.main?.visibleFrame {
            panel.setFrameOrigin(NSPoint(x: screen.midX - panel.frame.width / 2,
                                         y: screen.maxY - panel.frame.height - 24))
        }
        panel.alphaValue = 0
        panel.orderFrontRegardless()
        hud = panel
        NSAnimationContext.runAnimationGroup { $0.duration = 0.2; panel.animator().alphaValue = 1 }
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.5) {
            NSAnimationContext.runAnimationGroup({ $0.duration = 0.4; panel.animator().alphaValue = 0 },
                                                 completionHandler: { panel.orderOut(nil); done() })
        }
    }

    private func quitSoon() {
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [self] in
            if pending.isEmpty && !working { NSApp.terminate(nil) }
        }
    }

    private func showHelpAndQuit() {
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.messageText = "Image Compressor runs from Finder"
        alert.informativeText = """
            Select one or more photos in Finder, right-click, and choose \
            Quick Actions → Compress (or Open With → Image Compressor).

            JPEG, HEIC and PNG files are compressed in place.
            """
        alert.runModal()
        NSApp.terminate(nil)
    }
}

// MARK: - Entry point

let args = CommandLine.arguments
if args.count > 2, args[1] == "--compress" {
    // Command-line mode (used for testing): ImageCompressor --compress file...
    let urls = args.dropFirst(2).map { URL(fileURLWithPath: $0) }
    let s = compressAll(urls)
    print("\(s.title). \(s.body)")
    exit(s.failed == 0 ? 0 : 1)
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.accessory)
app.run()
