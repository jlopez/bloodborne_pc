// Helper for tools/bench-mac.sh (macOS only), built by it with swiftc on first use.
//   bench-mac-win id <pid>     prints the CoreGraphics id of the on-screen window owned by <pid>
//                              (so the benchmark captures its own game window, never another one)
//   bench-mac-win ocr <image>  prints the text Vision recognizes in a capture, one line per item
//                              (the script checks menu texts such as "Play Offline" and "Continue")
import CoreGraphics
import Foundation
import Vision

let args = CommandLine.arguments
guard args.count == 3 else {
    FileHandle.standardError.write("usage: bench-mac-win id <pid> | ocr <image>\n".data(using: .utf8)!)
    exit(2)
}
if args[1] == "id" {
    let pid = Int(args[2]) ?? -1
    let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
    for w in list where (w[kCGWindowOwnerPID as String] as? Int) == pid && (w[kCGWindowLayer as String] as? Int) == 0 {
        print(w[kCGWindowNumber as String] as? Int ?? 0)
        exit(0)
    }
    exit(1)
}
guard let source = CGImageSourceCreateWithURL(URL(fileURLWithPath: args[2]) as CFURL, nil),
      let image = CGImageSourceCreateImageAtIndex(source, 0, nil) else { exit(1) }
let request = VNRecognizeTextRequest()
request.recognitionLevel = .accurate
try? VNImageRequestHandler(cgImage: image, options: [:]).perform([request])
for observation in request.results ?? [] {
    if let text = observation.topCandidates(1).first?.string { print(text) }
}
