// A small Mac app around the WebAssembly build (docs/wasm-port.md): one
// window, one WKWebView, and a server on localhost inside the app that gives
// the page its files with the headers shared memory needs. Nothing is copied
// into the app: it is told where the page, the core and the game are, and
// the disc image is read in the pieces the core asks for.
//
//   NuanceWasm --web <tools/wasm/web> --core <build/wasm> --game <image>
//     [--seconds <n>] [--option key=value]... [--env NAME=value]... [--keys <script>]
//     [--volume <0..1>] [--log <file>] [--shots <prefix> --shot-every <seconds>] [--scheme]
//
// --log gets every line the core and the page report, and every five seconds
// the memory and processor time of the web view's processes. --shots saves
// pictures of the web view as it is shown. --scheme serves the page through a
// custom URL scheme instead, where the clock is too coarse and the game runs at
// about half speed (docs/wasm-port.md). It quits when the run ends.
import Cocoa
import Network
import WebKit

struct Options {
  var web = "", core = "", game = "", seconds = 0.0, options: [String] = [], env: [String: String] = [:], keys = ""
  var volume = 0.02, log: String?, shots: String?, shotEvery = 0.0, scheme = false
  init() {
    var args = Array(CommandLine.arguments.dropFirst()).makeIterator()
    while let a = args.next() {
      switch a {
      case "--web": web = args.next() ?? ""
      case "--core": core = args.next() ?? ""
      case "--game": game = args.next() ?? ""
      case "--seconds": seconds = Double(args.next() ?? "") ?? 0
      case "--option": options.append(args.next() ?? "")
      case "--env": let p = (args.next() ?? "").split(separator: "=", maxSplits: 1).map(String.init); if p.count == 2 { env[p[0]] = p[1] }
      case "--keys": keys = args.next() ?? ""
      case "--volume": volume = Double(args.next() ?? "") ?? 0
      case "--log": log = args.next()
      case "--shots": shots = args.next()
      case "--shot-every": shotEvery = Double(args.next() ?? "") ?? 0
      case "--scheme": scheme = true
      default: break
      }
    }
  }
}
let options = Options()

// --- Files ---

struct Reply { var status = 200, headers: [String: String] = [:], body = Data() }

// What a request for 'path' gets. 'range' is the first and last byte asked for, if any.
func reply(_ path: String, range: (UInt64, UInt64)?) -> Reply {
  var headers = ["Cache-Control": "no-store", "Cross-Origin-Opener-Policy": "same-origin", "Cross-Origin-Embedder-Policy": "require-corp",
    "Cross-Origin-Resource-Policy": "same-origin", "Accept-Ranges": "bytes"]
  if path == "/config.json" {
    let config: [String: Any] = ["seconds": options.seconds, "game": "/disc/game.iso", "options": options.options, "env": options.env, "volume": options.volume, "keys": options.keys]
    headers["Content-Type"] = "application/json"
    return Reply(headers: headers, body: (try? JSONSerialization.data(withJSONObject: config)) ?? Data())
  }
  let name = path == "/" ? "/index.html" : path
  guard !name.contains("..") else { return Reply(status: 404) }
  let file = name == "/disc/game.iso" ? options.game : (name.hasPrefix("/nuance_wasm") ? options.core : options.web) + name
  guard let handle = FileHandle(forReadingAtPath: file), let size = try? handle.seekToEnd() else { return Reply(status: 404, headers: headers) }
  defer { try? handle.close() }
  let types = ["html": "text/html", "js": "text/javascript", "json": "application/json", "wasm": "application/wasm"]
  headers["Content-Type"] = types[(name as NSString).pathExtension] ?? "application/octet-stream"
  var first: UInt64 = 0, last = size == 0 ? 0 : size - 1, status = 200
  if let r = range, r.0 < size {
    first = r.0; last = min(r.1, size - 1); status = 206
    headers["Content-Range"] = "bytes \(first)-\(last)/\(size)"
  }
  // The whole of a disc image is never sent: the core only asks for pieces.
  if name == "/disc/game.iso" && status == 200 { headers["Content-Length"] = "\(size)"; return Reply(status: 200, headers: headers) }
  try? handle.seek(toOffset: first)
  let body = size == 0 ? Data() : ((try? handle.read(upToCount: Int(last - first + 1))) ?? Data())
  return Reply(status: status, headers: headers, body: body)
}

func parseRange(_ value: String?) -> (UInt64, UInt64)? {
  guard let v = value, v.hasPrefix("bytes=") else { return nil }
  let parts = v.dropFirst(6).split(separator: "-", omittingEmptySubsequences: false)
  guard parts.count == 2, let a = UInt64(parts[0]) else { return nil }
  return (a, UInt64(parts[1]) ?? UInt64.max)
}

final class Scheme: NSObject, WKURLSchemeHandler {
  func webView(_ webView: WKWebView, start task: WKURLSchemeTask) {
    let url = task.request.url!, r = reply(url.path, range: parseRange(task.request.value(forHTTPHeaderField: "Range")))
    var headers = r.headers
    if headers["Content-Length"] == nil { headers["Content-Length"] = "\(r.body.count)" }
    task.didReceive(HTTPURLResponse(url: url, statusCode: r.status, httpVersion: "HTTP/1.1", headerFields: headers)!)
    task.didReceive(task.request.httpMethod == "HEAD" ? Data() : r.body)
    task.didFinish()
  }
  func webView(_ webView: WKWebView, stop task: WKURLSchemeTask) {}
}

final class Server {
  let listener: NWListener
  let queue = DispatchQueue(label: "server", attributes: .concurrent)
  init(ready: @escaping (UInt16) -> Void) throws {
    let parameters = NWParameters.tcp
    parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
    listener = try NWListener(using: parameters)
    listener.stateUpdateHandler = { [listener] in if case .ready = $0 { let port = listener.port!.rawValue; DispatchQueue.main.async { ready(port) } } }
    listener.newConnectionHandler = { [queue] c in c.start(queue: queue); Server.receive(c, Data()) }
    listener.start(queue: queue)
  }
  // One request for each connection: simple, and quick enough on localhost.
  static func receive(_ c: NWConnection, _ sofar: Data) {
    c.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, done, error in
      let all = sofar + (data ?? Data())
      guard let end = all.range(of: Data("\r\n\r\n".utf8)) else { if done || error != nil { c.cancel() } else { receive(c, all) }; return }
      let lines = String(decoding: all[..<end.lowerBound], as: UTF8.self).components(separatedBy: "\r\n")
      let words = lines[0].split(separator: " ")
      let path = words.count > 1 ? String(words[1].split(separator: "?")[0]).removingPercentEncoding ?? "/" : "/"
      let range = lines.first { $0.lowercased().hasPrefix("range:") }.map { String($0.dropFirst(6)).trimmingCharacters(in: .whitespaces) }
      let r = reply(path, range: parseRange(range))
      var headers = r.headers
      if headers["Content-Length"] == nil { headers["Content-Length"] = "\(r.body.count)" }
      let text = [200: "OK", 206: "Partial Content"][r.status] ?? "Not Found"
      var head = "HTTP/1.1 \(r.status) \(text)\r\nConnection: close\r\n"
      for (k, v) in headers { head += "\(k): \(v)\r\n" }
      let body = words.first == "HEAD" ? Data() : r.body
      c.send(content: Data((head + "\r\n").utf8) + body, contentContext: .finalMessage, isComplete: true, completion: .contentProcessed { _ in c.cancel() })
    }
  }
}

// --- The web view's processes: memory and processor time ---

@_silgen_name("proc_listallpids") func proc_listallpids(_ buffer: UnsafeMutableRawPointer?, _ size: Int32) -> Int32
@_silgen_name("proc_name") func proc_name(_ pid: Int32, _ buffer: UnsafeMutableRawPointer, _ size: UInt32) -> Int32

struct Usage { var name: String, pid: Int32, footprintMB: Double, cpuSeconds: Double }

// WebKit's helpers are not children of the app: they are found as the
// processes named com.apple.WebKit.* that began after it did.
func webProcesses(since start: Date) -> [Usage] {
  var pids = [Int32](repeating: 0, count: 8192), found: [Usage] = []
  let count = Int(proc_listallpids(&pids, Int32(pids.count * 4)))
  var timebase = mach_timebase_info_data_t(); mach_timebase_info(&timebase)
  for pid in pids.prefix(max(count, 0)) where pid > 0 {
    var name = [CChar](repeating: 0, count: 256)
    guard proc_name(pid, &name, 256) > 0 else { continue }
    let text = String(cString: name)
    guard text.hasPrefix("com.apple.WebKit") else { continue }
    var info = proc_bsdinfo()
    guard proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, Int32(MemoryLayout<proc_bsdinfo>.size)) > 0, Double(info.pbi_start_tvsec) >= start.timeIntervalSince1970 - 2 else { continue }
    var usage = rusage_info_v4()
    let ok = withUnsafeMutablePointer(to: &usage) { $0.withMemoryRebound(to: rusage_info_t?.self, capacity: 1) { proc_pid_rusage(pid, RUSAGE_INFO_V4, $0) } }
    guard ok == 0 else { continue }
    let ticks = Double(usage.ri_user_time + usage.ri_system_time) * Double(timebase.numer) / Double(timebase.denom)
    found.append(Usage(name: text.replacingOccurrences(of: "com.apple.WebKit.", with: ""), pid: pid, footprintMB: Double(usage.ri_phys_footprint) / 1048576, cpuSeconds: ticks / 1e9))
  }
  return found.sorted { $0.pid < $1.pid }
}

// --- The app ---

final class Run: NSObject, NSApplicationDelegate, WKScriptMessageHandler, WKNavigationDelegate {
  var window: NSWindow!, view: WKWebView!, server: Server?
  let began = Date()
  var log: FileHandle?, shots = 0, bDone = false, activity: NSObjectProtocol?

  func write(_ kind: String, _ text: String) {
    let line = String(format: "%8.2f %@: %@\n", Date().timeIntervalSince(began), kind, text)
    if let log = log { log.write(Data(line.utf8)) } else { FileHandle.standardError.write(Data(line.utf8)) }
  }

  func applicationDidFinishLaunching(_ notification: Notification) {
    if let path = options.log {
      FileManager.default.createFile(atPath: path, contents: nil)
      log = FileHandle(forWritingAtPath: path)
    }
    // A window that is covered, or an app that is not in front, has its page's
    // timers slowed and its process put to sleep: no way to measure anything.
    activity = ProcessInfo.processInfo.beginActivity(options: [.userInitiated, .latencyCritical], reason: "running the emulator")
    let c = WKWebViewConfiguration()
    c.mediaTypesRequiringUserActionForPlayback = []
    for name in ["_setHiddenPageDOMTimerThrottlingEnabled:", "_setPageVisibilityBasedProcessSuppressionEnabled:"] {
      let selector = Selector((name))
      if c.preferences.responds(to: selector) { c.preferences.perform(selector, with: nil) } // nil: off
    }
    c.userContentController.add(self, name: "app")
    if options.scheme { c.setURLSchemeHandler(Scheme(), forURLScheme: "nuance") }
    view = WKWebView(frame: NSRect(x: 0, y: 0, width: 720, height: 560), configuration: c)
    view.navigationDelegate = self
    // With the screen locked or the window covered WebKit calls the page hidden,
    // and about ten seconds later slows all of it. This private switch makes it
    // go by the window being open instead. (A measuring aid for this Mac only.)
    let occlusion = Selector(("_setWindowOcclusionDetectionEnabled:"))
    if view.responds(to: occlusion) { view.perform(occlusion, with: nil) } else { write("app", "cannot switch off occlusion detection") }
    if #available(macOS 13.3, *) { view.isInspectable = true }
    window = NSWindow(contentRect: view.frame, styleMask: [.titled, .closable, .resizable, .miniaturizable], backing: .buffered, defer: false)
    window.title = "nagori3k (WebAssembly)"
    window.contentView = view
    window.center()
    window.level = .floating
    window.makeKeyAndOrderFront(nil)
    window.orderFrontRegardless()
    NSApp.activate(ignoringOtherApps: true)

    if options.scheme { view.load(URLRequest(url: URL(string: "nuance://app/")!)) }
    else {
      do { server = try Server { [self] port in view.load(URLRequest(url: URL(string: "http://localhost:\(port)/")!)) } }
      catch { write("app", "no server: \(error)"); NSApp.terminate(nil) }
    }

    Timer.scheduledTimer(withTimeInterval: 5, repeats: true) { [self] _ in
      let text = webProcesses(since: began).map { String(format: "%@ %d: %.0f MB, %.1f s of processor", $0.name, $0.pid, $0.footprintMB, $0.cpuSeconds) }.joined(separator: "; ")
      write("use", text)
      // A page that WebKit thinks nobody can see is slowed down: say so.
      let seen = window.occlusionState.contains(.visible), asleep = CGDisplayIsAsleep(CGMainDisplayID()) != 0
      view.evaluateJavaScript("document.visibilityState") { [self] state, _ in
        write("use", "window \(seen ? "visible" : "covered"), display \(asleep ? "asleep" : "on"), page \(state as? String ?? "?"), app \(NSApp.isActive ? "in front" : "behind")")
      }
    }
    if options.shots != nil && options.shotEvery > 0 {
      Timer.scheduledTimer(withTimeInterval: options.shotEvery, repeats: true) { [self] _ in shot {} }
    }
    // Should the page never say that it is done.
    if options.seconds > 0 {
      Timer.scheduledTimer(withTimeInterval: options.seconds + 60, repeats: false) { [self] _ in write("app", "no end reported: quitting"); NSApp.terminate(nil) }
    }
  }

  func shot(_ then: @escaping () -> Void) {
    guard let prefix = options.shots else { then(); return }
    view.takeSnapshot(with: nil) { [self] image, _ in
      if let tiff = image?.tiffRepresentation, let png = NSBitmapImageRep(data: tiff)?.representation(using: .png, properties: [:]) {
        shots += 1
        let name = String(format: "%@-%03d-%04ds.png", prefix, shots, Int(Date().timeIntervalSince(began)))
        try? png.write(to: URL(fileURLWithPath: name))
        write("app", "picture \(name)")
      }
      then()
    }
  }

  func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
    guard let body = message.body as? [String: Any], let kind = body["kind"] as? String, let text = body["text"] as? String else { return }
    write(kind, text)
    if kind == "done" && !bDone {
      bDone = true
      let text = webProcesses(since: began).map { String(format: "%@ %d: %.0f MB, %.1f s of processor", $0.name, $0.pid, $0.footprintMB, $0.cpuSeconds) }.joined(separator: "; ")
      write("use", text)
      shot { NSApp.terminate(nil) }
    }
  }

  func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) { write("app", "page failed: \(error)") }
  func webViewWebContentProcessDidTerminate(_ webView: WKWebView) { write("app", "the web process ended"); NSApp.terminate(nil) }
  func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

let app = NSApplication.shared
let run = Run()
app.delegate = run
app.setActivationPolicy(.regular)
app.run()
