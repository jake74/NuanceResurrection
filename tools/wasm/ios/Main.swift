// The WebAssembly build (docs/wasm-port.md) as an iPhone test app: the page of
// tools/wasm/web in a WKWebView, served by a small server on localhost inside
// the app (a custom URL scheme has too coarse a clock). The disc image is not
// in the app: it is Documents/game.iso.
//
// Opened by hand it shows a menu. For a measured run, start it with
//   -seconds <n> -tag <name> [-option key=value]... [-env NAME=value]... [-volume <0..1>] [-go-on] [-no-pause] [-kill-away]
// Everything reported goes to Documents/<tag>.log ("hand" from the menu).
import AVFoundation
import Network
import SwiftUI
import WebKit

struct Options {
  var seconds = 0.0, tag = "hand", options: [String] = [], volume = 0.5, menu = true, goOn = false, noPause = false, killAway = false
  var env = ["NUANCE_ARM64_JIT": "1", "NUANCE_MPE_THREADS": "1", "NUANCE_PERF": "1"]
  init() {
    var args = Array(CommandLine.arguments.dropFirst()).makeIterator()
    while let a = args.next() {
      switch a {
      case "-seconds": seconds = Double(args.next() ?? "") ?? 0; menu = false
      case "-tag": tag = args.next() ?? tag
      case "-option": options.append(args.next() ?? "")
      case "-env": let p = (args.next() ?? "").split(separator: "=", maxSplits: 1).map(String.init); if p.count == 2 { env[p[0]] = p[1] }
      case "-go-on": goOn = true // back in front: go on without a tap
      case "-kill-away": killAway = true // end the web process on the way back, as iOS may do
      case "-no-pause": noPause = true // as before pausing was written, to compare
      case "-volume": volume = Double(args.next() ?? "") ?? 0
      default: break
      }
    }
  }
}
var options = Options()
let documents = URL.documentsDirectory

struct Reply { var status = 200, headers: [String: String] = [:], body = Data() }

func reply(_ path: String, range: (UInt64, UInt64)?) -> Reply {
  var headers = ["Cache-Control": "no-store", "Cross-Origin-Opener-Policy": "same-origin", "Cross-Origin-Embedder-Policy": "require-corp",
    "Cross-Origin-Resource-Policy": "same-origin", "Accept-Ranges": "bytes"]
  if path == "/config.json" {
    let config: [String: Any] = ["seconds": options.seconds, "game": "/disc/game.iso", "options": options.options, "env": options.env, "volume": options.volume, "touch": true, "menu": options.menu]
    headers["Content-Type"] = "application/json"
    return Reply(headers: headers, body: (try? JSONSerialization.data(withJSONObject: config)) ?? Data())
  }
  let name = path == "/" ? "/index.html" : path
  guard !name.contains("..") else { return Reply(status: 404) }
  let bundle = Bundle.main.bundleURL.path
  let file = name == "/disc/game.iso" ? documents.appendingPathComponent("game.iso").path : bundle + (name.hasPrefix("/nuance_wasm") ? "/core" : "/web") + name
  guard let handle = FileHandle(forReadingAtPath: file), let size = try? handle.seekToEnd() else { return Reply(status: 404, headers: headers) }
  defer { try? handle.close() }
  let types = ["html": "text/html", "js": "text/javascript", "wasm": "application/wasm"]
  headers["Content-Type"] = types[(name as NSString).pathExtension] ?? "application/octet-stream"
  var first: UInt64 = 0, last = size == 0 ? 0 : size - 1, status = 200
  if let r = range, r.0 < size {
    first = r.0; last = min(r.1, size - 1); status = 206
    headers["Content-Range"] = "bytes \(first)-\(last)/\(size)"
  }
  // The whole of a disc image is never sent: the core only asks for pieces.
  if name == "/disc/game.iso" && status == 200 { headers["Content-Length"] = "\(size)"; return Reply(headers: headers) }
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

final class Server {
  let listener: NWListener
  let queue = DispatchQueue(label: "server", attributes: .concurrent)
  init(port: UInt16, ready: @escaping (UInt16) -> Void, failed: @escaping (String) -> Void) throws {
    let parameters = NWParameters.tcp
    parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: NWEndpoint.Port(rawValue: port) ?? .any)
    parameters.allowLocalEndpointReuse = true
    listener = try NWListener(using: parameters)
    listener.stateUpdateHandler = { [listener] state in
      switch state {
      case .ready: let port = listener.port!.rawValue; DispatchQueue.main.async { ready(port) }
      case .waiting(let e), .failed(let e): listener.cancel(); DispatchQueue.main.async { failed("\(e)") }
      default: break
      }
    }
    listener.newConnectionHandler = { [queue] c in c.start(queue: queue); Server.receive(c, Data()) }
    listener.start(queue: queue)
  }
  static func receive(_ c: NWConnection, _ sofar: Data) {
    c.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, done, error in
      let all = sofar + (data ?? Data())
      guard let end = all.range(of: Data("\r\n\r\n".utf8)) else { if done || error != nil { c.cancel() } else { receive(c, all) }; return }
      let lines = String(decoding: all[..<end.lowerBound], as: UTF8.self).components(separatedBy: "\r\n")
      let words = lines[0].split(separator: " ")
      let path = words.count > 1 ? String(words[1].split(separator: "?")[0]) : "/"
      let range = lines.first { $0.lowercased().hasPrefix("range:") }.map { String($0.dropFirst(6)).trimmingCharacters(in: .whitespaces) }
      let r = reply(path, range: parseRange(range))
      var headers = r.headers
      if headers["Content-Length"] == nil { headers["Content-Length"] = "\(r.body.count)" }
      var head = "HTTP/1.1 \(r.status) \([200: "OK", 206: "Partial Content"][r.status] ?? "Not Found")\r\nConnection: close\r\n"
      for (k, v) in headers { head += "\(k): \(v)\r\n" }
      c.send(content: Data((head + "\r\n").utf8) + (words.first == "HEAD" ? Data() : r.body), contentContext: .finalMessage, isComplete: true, completion: .contentProcessed { _ in c.cancel() })
    }
  }
}

final class Run: NSObject, WKScriptMessageHandler, WKNavigationDelegate {
  let view: WKWebView, began = Date()
  var server: Server?, port: UInt16 = 0, serving = 0, log: FileHandle?, shots = 0
  var grace = UIBackgroundTaskIdentifier.invalid, bEnded = false, bAway = false, bPaused = false

  func write(_ kind: String, _ text: String) { log?.write(Data(String(format: "%8.2f %@: %@\n", Date().timeIntervalSince(began), kind, text).utf8)) }

  override init() {
    let c = WKWebViewConfiguration()
    c.mediaTypesRequiringUserActionForPlayback = []
    c.allowsInlineMediaPlayback = true
    view = WKWebView(frame: .zero, configuration: c)
    super.init()
    let file = documents.appendingPathComponent(options.tag + ".log")
    FileManager.default.createFile(atPath: file.path, contents: nil)
    log = FileHandle(forWritingAtPath: file.path)
    c.userContentController.add(self, name: "app")
    view.navigationDelegate = self
    view.isInspectable = true
    view.isOpaque = false; view.backgroundColor = .black
    view.scrollView.isScrollEnabled = false
    view.scrollView.contentInsetAdjustmentBehavior = .never
    UIApplication.shared.isIdleTimerDisabled = true
    try? AVAudioSession.sharedInstance().setCategory(.playback, options: .mixWithOthers)
    try? AVAudioSession.sharedInstance().setActive(true)
    serve { [self] in view.load(URLRequest(url: URL(string: "http://localhost:\(port)/")!)) }
    let center = NotificationCenter.default
    center.addObserver(forName: UIApplication.willResignActiveNotification, object: nil, queue: .main) { [self] _ in leave() }
    center.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: .main) { [self] _ in write("app", "in the background"); if bPaused { closeServer() } }
    center.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) { [self] _ in comeBack() }
    Timer.scheduledTimer(withTimeInterval: 5, repeats: true) { [self] _ in
      let p = ProcessInfo.processInfo
      write("use", "heat \(p.thermalState.rawValue) of 3, low power mode \(p.isLowPowerModeEnabled), app \(UIApplication.shared.applicationState == .active ? "in front" : "not in front")")
    }
    if !options.menu { Timer.scheduledTimer(withTimeInterval: 60, repeats: true) { [self] _ in shot() } }
  }

  // The page keeps its address, so the server keeps its port.
  // The old one's port can take a moment to come free. A server that a later
  // call has replaced says nothing more.
  func serve(_ then: @escaping () -> Void) {
    serving += 1
    let mine = serving
    let again: (String) -> Void = { [self] why in
      guard mine == serving else { return }
      write("app", "no server yet: \(why)")
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.2) { [self] in if mine == serving { serve(then) } }
    }
    do { server = try Server(port: port, ready: { [self] p in if mine == serving { port = p; write("app", "server on port \(p)"); then() } }, failed: again) }
    catch { again("\(error)") }
  }
  func closeServer() { serving += 1; server?.listener.cancel(); server = nil }

  // On the way out the game is stopped and all drawing finished before iOS
  // suspends the app: WebKit ends a page that was drawing. A suspended app's
  // server is dead when it wakes, so it is closed and opened again.
  func leave() {
    guard !options.noPause, !bAway else { return }
    bAway = true
    write("app", "leaving")
    if grace == .invalid { grace = UIApplication.shared.beginBackgroundTask(withName: "pause") { [self] in write("app", "out of time to pause"); endGrace() } }
    view.evaluateJavaScript("nuancePause('leaving')") { [self] _, error in if let error { write("app", "could not ask for a pause: \(error)"); endGrace() } }
  }
  func endGrace() {
    if grace != .invalid { UIApplication.shared.endBackgroundTask(grace); grace = .invalid }
  }
  func paused() {
    // For a banner or Control Centre the app is still in front, and is not suspended.
    guard bAway else { return }
    bPaused = true
    if UIApplication.shared.applicationState == .background { closeServer() }
    endGrace()
  }
  func comeBack() {
    guard bAway else { return }
    bAway = false; bPaused = false
    write("app", "back in front")
    endGrace()
    if options.killAway { options.killAway = false; view.perform(NSSelectorFromString("_killWebContentProcess")) }
    try? AVAudioSession.sharedInstance().setActive(true)
    if bEnded { restart(); return }
    let goOn: () -> Void = { [self] in if options.goOn { view.evaluateJavaScript("nuanceResume('back')") } }
    if server == nil { serve(goOn) } else { goOn() }
  }
  // The game is gone with the web process; the page starts afresh and says so.
  func restart() {
    bEnded = false
    closeServer()
    serve { [self] in view.load(URLRequest(url: URL(string: "http://localhost:\(port)/?ended=1")!)) }
  }

  func shot() {
    view.takeSnapshot(with: nil) { [self] image, _ in
      shots += 1
      try? image?.pngData()?.write(to: documents.appendingPathComponent("\(options.tag)-\(shots).png"))
    }
  }

  func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
    guard let body = message.body as? [String: Any], let kind = body["kind"] as? String, let text = body["text"] as? String else { return }
    write(kind, text)
    if kind == "paused" { paused() }
    if kind == "done" { shot() }
  }
  func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) { write("app", "page failed: \(error)") }
  func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
    write("app", "the web process ended")
    bEnded = true
    if UIApplication.shared.applicationState == .active && !bAway { restart() }
  }
}

struct Web: UIViewRepresentable {
  static let run = Run()
  func makeUIView(context: Context) -> WKWebView { Web.run.view }
  func updateUIView(_ view: WKWebView, context: Context) {}
}

@main struct WasmTestApp: App {
  var body: some Scene { WindowGroup { Web().ignoresSafeArea().background(.black).statusBarHidden().persistentSystemOverlays(.hidden) } }
}
