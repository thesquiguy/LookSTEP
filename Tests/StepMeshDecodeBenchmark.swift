import Foundation

@main
struct StepMeshDecodeBenchmark {
    static func main() throws {
        for path in CommandLine.arguments.dropFirst() {
            let bytes = try Data(contentsOf: URL(fileURLWithPath: path), options: .mappedIfSafe)
            let envelope = try StepCacheEnvelope.decode(
                bytes, maximumArchiveBytes: StepPreviewCache.maximumDecodedArchiveBytes
            )
            let archive = envelope.archive
            let reference = try StepMeshArchive.decode(archive)
            var samples: [Double] = []
            for _ in 0..<31 {
                let start = DispatchTime.now().uptimeNanoseconds
                let decoded = try StepMeshArchive.decode(archive)
                let elapsed = DispatchTime.now().uptimeNanoseconds - start
                precondition(decoded.triangleCount == reference.triangleCount)
                samples.append(Double(elapsed) / 1_000_000)
                withExtendedLifetime(decoded) {}
            }
            let median = samples.sorted()[samples.count / 2]
            print("\(reference.triangleCount) triangles, \(archive.count) bytes, "
                + String(format: "%.3f ms median", median))
        }
    }
}
