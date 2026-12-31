// Gauntlet Recorder: films one window of one program, nothing else of the desktop, into an HEVC file (ScreenCaptureKit, the Mac's own video encoder).
//   --pid N --out FILE.mov --stop FILE [--log FILE] [--max SECONDS] [--mbit N]   film the largest window of process N until the stop file is there, the window is gone or SECONDS are over
//   --ask                                                                       ask macOS for the permission to record the screen
//   --selftest FILE.mov [--mbit N]                                              no screen: made-up moving pictures through the same encoder
// Every new picture is kept with the time it was shown (up to 120 a second), so uneven play stays uneven in the film. Beside FILE.mov: FILE.json with what was filmed and
// when each "label X" line appeared in --log, for cutting two films to the same places. Everything it says goes to FILE.txt.
import AppKit
import AVFoundation
import CoreMedia
import ScreenCaptureKit
import VideoToolbox

let args = CommandLine.arguments
func opt(_ n: String) -> String? { args.firstIndex(of: n).flatMap { $0 + 1 < args.count ? args[$0 + 1] : nil } }
let outPath = opt("--out") ?? opt("--selftest") ?? ""
let base = (outPath as NSString).deletingPathExtension
let sayFile: UnsafeMutablePointer<FILE>? = base.isEmpty ? stdout : fopen(base + ".txt", "w")
func say(_ s: String) { fputs(s + "\n", sayFile); fflush(sayFile) }
func fail(_ s: String, _ code: Int32 = 1) -> Never { say("FAILED: " + s); exit(code) }

final class Film: NSObject, SCStreamOutput, SCStreamDelegate {
  let q = DispatchQueue(label: "film", qos: .userInitiated)
  var writer: AVAssetWriter!, input: AVAssetWriterInput!
  var first: CMTime?, last = CMTime.zero, kept = 0, full = 0, broken: String?
  var marks: [[String: Any]] = [], logRead: UInt64 = 0, logRest = Data(), info: [String: Any] = [:]

  func open(width: Int, height: Int, mbit: Double) throws {
    let u = URL(fileURLWithPath: outPath)
    if FileManager.default.fileExists(atPath: outPath) { fail("\(outPath) is there already") }
    writer = try AVAssetWriter(outputURL: u, fileType: .mov)
    writer.movieFragmentInterval = CMTime(seconds: 10, preferredTimescale: 600)   // a film that is cut off can still be opened
    input = AVAssetWriterInput(mediaType: .video, outputSettings: [
      AVVideoCodecKey: AVVideoCodecType.hevc, AVVideoWidthKey: width, AVVideoHeightKey: height,
      AVVideoColorPropertiesKey: [AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2, AVVideoTransferFunctionKey: AVVideoTransferFunction_ITU_R_709_2, AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2],
      AVVideoCompressionPropertiesKey: [AVVideoAverageBitRateKey: mbit * 1e6, AVVideoExpectedSourceFrameRateKey: 60, AVVideoMaxKeyFrameIntervalDurationKey: 1,
                                        AVVideoAllowFrameReorderingKey: false, AVVideoProfileLevelKey: kVTProfileLevel_HEVC_Main_AutoLevel as String]])
    input.expectsMediaDataInRealTime = true
    writer.add(input)
    if !writer.startWriting() { throw writer.error! }
    info = ["width": width, "height": height, "mbit": mbit]
  }
  func add(_ b: CMSampleBuffer) {
    let t = CMSampleBufferGetPresentationTimeStamp(b)
    if first == nil { first = t; writer.startSession(atSourceTime: t); say("first picture") }
    if input.isReadyForMoreMediaData { if input.append(b) { kept += 1; last = t } else { broken = "\(writer.error as Any)" } } else { full += 1 }
  }
  func stream(_ s: SCStream, didOutputSampleBuffer b: CMSampleBuffer, of type: SCStreamOutputType) {
    guard type == .screen, b.isValid, broken == nil,
          let a = (CMSampleBufferGetSampleAttachmentsArray(b, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]])?.first,
          let r = a[.status] as? Int, r == SCFrameStatus.complete.rawValue, CMSampleBufferGetImageBuffer(b) != nil else { return }   // idle: nothing new was shown
    add(b)
  }
  func stream(_ s: SCStream, didStopWithError e: Error) { q.async { self.broken = self.broken ?? "the stream stopped: \(e.localizedDescription)" } }
  func readLog(_ path: String) {   // on q; host clock, the clock of the pictures
    guard let h = FileHandle(forReadingAtPath: path) else { return }
    defer { try? h.close() }
    try? h.seek(toOffset: logRead)
    guard let d = try? h.readToEnd(), !d.isEmpty else { return }
    logRead += UInt64(d.count); logRest += d
    let now = CMClockGetTime(CMClockGetHostTimeClock())
    while let nl = logRest.firstIndex(of: 10) {
      let line = String(decoding: logRest[logRest.startIndex..<nl], as: UTF8.self); logRest = Data(logRest[(nl + 1)...])
      if let m = line.range(of: #"\blabel [A-Za-z0-9_.-]+"#, options: .regularExpression), let f = first { marks.append(["label": String(line[m].dropFirst(6)), "s": (now - f).seconds]) }
    }
  }
  func close() async {
    input.markAsFinished()
    if first == nil { writer.cancelWriting(); fail("no picture came") }
    await writer.finishWriting()
    info["pictures"] = kept; info["lost_encoder_full"] = full; info["seconds"] = (last - first!).seconds; info["labels"] = marks
    if let d = try? JSONSerialization.data(withJSONObject: info, options: [.prettyPrinted, .sortedKeys]) { try? d.write(to: URL(fileURLWithPath: base + ".json")) }
    say("\(kept) pictures in \(String(format: "%.1f", (last - first!).seconds)) s, \(full) lost because the encoder was full, \(marks.count) labels")
    if writer.status != .completed { fail("the film was not finished: \(writer.error as Any)") }
    if let b = broken { fail(b) }
    say("done")
  }
}

func record() async {
  guard let pid = opt("--pid").flatMap({ pid_t($0) }), !outPath.isEmpty, let stop = opt("--stop") else { fail("needs --pid, --out and --stop") }
  if !CGPreflightScreenCaptureAccess() { fail("macOS does not allow this program to record the screen yet: start it once with --ask", 3) }
  let end = Date().addingTimeInterval(opt("--max").flatMap(Double.init) ?? 900), film = Film()
  do {
    var win: SCWindow?
    while win == nil {
      if FileManager.default.fileExists(atPath: stop) || kill(pid, 0) != 0 || Date() > end { fail("no window of process \(pid) came") }
      let c = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
      win = c.windows.filter { $0.owningApplication?.processID == pid && $0.windowLayer == 0 && $0.frame.width >= 640 && $0.frame.height >= 360 }.max { $0.frame.width * $0.frame.height < $1.frame.width * $1.frame.height }
      if win == nil { try await Task.sleep(nanoseconds: 500_000_000) }
    }
    let f = SCContentFilter(desktopIndependentWindow: win!), c = SCStreamConfiguration(), k = CGFloat(f.pointPixelScale)
    c.width = Int(f.contentRect.width * k) / 2 * 2; c.height = Int(f.contentRect.height * k) / 2 * 2
    c.minimumFrameInterval = CMTime(value: 1, timescale: 120); c.queueDepth = 8; c.showsCursor = false; c.ignoreShadowsSingleWindow = true; c.scalesToFit = false
    c.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange; c.colorSpaceName = CGColorSpace.itur_709; c.colorMatrix = CGDisplayStream.yCbCrMatrix_ITU_R_709_2; c.capturesAudio = false
    try film.open(width: c.width, height: c.height, mbit: opt("--mbit").flatMap(Double.init) ?? 100)
    film.info["window"] = win!.title ?? ""; film.info["pid"] = Int(pid); film.info["scale"] = Double(k)
    say("window \"\(win!.title ?? "")\" of process \(pid), \(c.width)x\(c.height) pixels")
    let s = SCStream(filter: f, configuration: c, delegate: film)
    try s.addStreamOutput(film, type: .screen, sampleHandlerQueue: film.q)
    if let l = opt("--log") { film.logRead = (try? FileManager.default.attributesOfItem(atPath: l)[.size] as? UInt64) ?? 0 }
    try await s.startCapture()
    while !FileManager.default.fileExists(atPath: stop), kill(pid, 0) == 0, Date() < end, film.q.sync(execute: { film.broken }) == nil {
      if let l = opt("--log") { film.q.sync { film.readLog(l) } }
      try await Task.sleep(nanoseconds: 50_000_000)
    }
    try? await s.stopCapture()
    film.q.sync {}
    if kill(pid, 0) != 0 { film.broken = nil }   // the game ended by itself: a normal end
    await film.close(); exit(0)
  } catch { fail("\(error)") }
}

func selftest() async {
  let film = Film(), w = 1920, h = 1136
  do { try film.open(width: w, height: h, mbit: opt("--mbit").flatMap(Double.init) ?? 100) } catch { fail("\(error)") }
  var fd: CMVideoFormatDescription?
  for i in 0..<240 {
    var p: CVPixelBuffer?
    CVPixelBufferCreate(nil, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, [kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary, &p)
    CVPixelBufferLockBaseAddress(p!, [])
    for pl in 0..<2 {
      let b = CVPixelBufferGetBaseAddressOfPlane(p!, pl)!, r = CVPixelBufferGetBytesPerRowOfPlane(p!, pl)
      for y in 0..<CVPixelBufferGetHeightOfPlane(p!, pl) { memset(b + y * r, pl == 0 ? Int32(16 + (y + i * 4) % 220) : 128, r) }
    }
    CVPixelBufferUnlockBaseAddress(p!, [])
    if fd == nil { CMVideoFormatDescriptionCreateForImageBuffer(allocator: nil, imageBuffer: p!, formatDescriptionOut: &fd) }
    // uneven on purpose: 1/60, 1/60, 1/30 s
    let t = CMTime(value: CMTimeValue(i / 3 * 4 + i % 3), timescale: 60)
    var ti = CMSampleTimingInfo(duration: .invalid, presentationTimeStamp: t, decodeTimeStamp: .invalid), s: CMSampleBuffer?
    CMSampleBufferCreateReadyWithImageBuffer(allocator: nil, imageBuffer: p!, formatDescription: fd!, sampleTiming: &ti, sampleBufferOut: &s)
    while !film.input.isReadyForMoreMediaData { try? await Task.sleep(nanoseconds: 1_000_000) }
    film.add(s!)
  }
  await film.close(); exit(0)
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
if args.contains("--ask") {
  if CGPreflightScreenCaptureAccess() { exit(0) }
  _ = CGRequestScreenCaptureAccess()
  DispatchQueue.main.asyncAfter(deadline: .now() + 3) { exit(0) }
} else if opt("--selftest") != nil { Task { await selftest() } } else { Task { await record() } }
app.run()
