// The WebAssembly build (docs/wasm-port.md) as an iPhone test app: the page of
// tools/wasm/web in a WKWebView, served by a small server on localhost inside
// the app (a custom URL scheme has too coarse a clock). The disc image is not
// in the app: it is Documents/game.iso.
//
// Opened by hand it shows a menu. For a measured run, start it with
//   -seconds <n> -tag <name> [-option key=value]... [-env NAME=value]... [-volume <0..1>]
// Everything reported goes to Documents/<tag>.log ("hand" from the menu).
import AVFoundation
import Network
import SwiftUI
import WebKit

struct Options {
  var seconds = 0.0, tag = "hand", options: [String] = [], volume = 0.5, menu = true
  var env = ["NUANCE_ARM64_JIT": "1", "NUANCE_MPE_THREADS": "1", "NUANCE_PERF": "1"]
  init() {
    var args = Array(CommandLine.arguments.dropFirst()).makeIterator()
    while let a = args.next() {
      switch a {
      case "-seconds": seconds = Double(args.next() ?? "") ?? 0; menu = false
      case "-tag": tag = args.next() ?? tag
      case "-option": options.append(args.next() ?? "")
      case "-env": let p = (args.next() ?? "").split(separator: "=", maxSplits: 1).map(String.init); if p.count == 2 { env[p[0]] = p[1] }
      case "-volume": volume = Double(args.next() ?? "") ?? 0
      default: break
      }
    }
  }
}
let options = Options()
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
  init(ready: @escaping (UInt16) -> Void) throws {
    let parameters = NWParameters.tcp
    parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
    listener = try NWListener(using: parameters)
    listener.stateUpdateHandler = { [listener] in if case .ready = $0 { let port = listener.port!.rawValue; DispatchQueue.main.async { ready(port) } } }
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
  var server: Server?, log: FileHandle?, shots = 0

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
    do { server = try Server { [self] port in view.load(URLRequest(url: URL(string: "http://localhost:\(port)/")!)) } }
    catch { write("app", "no server: \(error)") }
    Timer.scheduledTimer(withTimeInterval: 5, repeats: true) { [self] _ in
      let p = ProcessInfo.processInfo
      write("use", "heat \(p.thermalState.rawValue) of 3, low power mode \(p.isLowPowerModeEnabled), app \(UIApplication.shared.applicationState == .active ? "in front" : "not in front")")
    }
    if !options.menu { Timer.scheduledTimer(withTimeInterval: 60, repeats: true) { [self] _ in shot() } }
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
    if kind == "done" { shot() }
  }
  func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) { write("app", "page failed: \(error)") }
  func webViewWebContentProcessDidTerminate(_ webView: WKWebView) { write("app", "the web process ended") }
}

struct Web: UIViewRepresentable {
  static let run = Run()
  func makeUIView(context: Context) -> WKWebView { Web.run.view }
  func updateUIView(_ view: WKWebView, context: Context) {}
}

@main struct WasmTestApp: App {
  var body: some Scene { WindowGroup { Web().ignoresSafeArea().background(.black).statusBarHidden().persistentSystemOverlays(.hidden) } }
}
