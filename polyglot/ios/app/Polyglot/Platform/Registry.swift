import Foundation
#if canImport(FoundationNetworking)
import FoundationNetworking   // (Linux, where the core is type-checked)
#endif
#if canImport(CryptoKit)
import CryptoKit
#endif

/// Docker Hub's registry API, enough to fetch an image's layers for linux/arm64 (no Docker needed).
struct RegistryClient {
    let image: String, tag: String

    struct Layer {
        let url: URL, digest: String, size: Int64, token: String

        /// Downloads to a temporary file and checks the sha256.
        func download(progress: @escaping (Int64, Int64) -> Void) async throws -> URL {
            var req = URLRequest(url: url)
            req.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization")
            let file = try await Downloader().download(req, expected: size, progress: progress)
            #if canImport(CryptoKit)
            let data = try Data(contentsOf: file, options: .mappedIfSafe)
            let hash = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
            guard "sha256:" + hash == digest else { throw LinuxError("The download was damaged (checksum). Try again.") }
            #endif
            return file
        }
    }

    func layers() async throws -> [Layer] {
        let tokenURL = URL(string: "https://auth.docker.io/token?service=registry.docker.io&scope=repository:\(image):pull")!
        let (td, _) = try await URLSession.shared.data(from: tokenURL)
        guard let token = JSON.parse(td)?["token"]?.string else { throw LinuxError("Docker Hub gave no access token") }
        let accept = "application/vnd.oci.image.index.v1+json, application/vnd.docker.distribution.manifest.list.v2+json, " +
            "application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json"
        func get(_ ref: String) async throws -> JSON {
            var r = URLRequest(url: URL(string: "https://registry-1.docker.io/v2/\(image)/manifests/\(ref)")!)
            r.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization")
            r.setValue(accept, forHTTPHeaderField: "Accept")
            let (d, resp) = try await URLSession.shared.data(for: r)
            guard (resp as? HTTPURLResponse)?.statusCode == 200, let j = JSON.parse(d) else { throw LinuxError("Docker Hub: no manifest for \(image):\(ref)") }
            return j
        }
        var m = try await get(tag)
        if let list = m["manifests"]?.array {
            guard let e = list.first(where: { $0["platform"]?["os"]?.string == "linux" && $0["platform"]?["architecture"]?.string == "arm64" }),
                  let dg = e["digest"]?.string else { throw LinuxError("Docker Hub: no arm64 Debian") }
            m = try await get(dg)
        }
        return (m["layers"]?.array ?? []).compactMap { l in
            guard let dg = l["digest"]?.string else { return nil }
            return Layer(url: URL(string: "https://registry-1.docker.io/v2/\(image)/blobs/\(dg)")!, digest: dg,
                         size: Int64(l["size"]?.number ?? 0), token: token)
        }
    }
}

/// URLSession download with progress (a delegate; the async download API reports none).
final class Downloader: NSObject, URLSessionDownloadDelegate {
    private var cont: CheckedContinuation<URL, Error>?
    private var progress: (Int64, Int64) -> Void = { _, _ in }
    private var expected: Int64 = 0

    func download(_ req: URLRequest, expected: Int64, progress: @escaping (Int64, Int64) -> Void) async throws -> URL {
        self.progress = progress
        self.expected = expected
        let session = URLSession(configuration: .default, delegate: self, delegateQueue: nil)
        defer { session.finishTasksAndInvalidate() }
        return try await withCheckedThrowingContinuation { c in
            cont = c
            session.downloadTask(with: req).resume()
        }
    }

    func urlSession(_ s: URLSession, downloadTask: URLSessionDownloadTask, didWriteData _: Int64, totalBytesWritten: Int64, totalBytesExpectedToWrite: Int64) {
        progress(totalBytesWritten, totalBytesExpectedToWrite > 0 ? totalBytesExpectedToWrite : expected)
    }

    func urlSession(_ s: URLSession, downloadTask: URLSessionDownloadTask, didFinishDownloadingTo location: URL) {
        let keep = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString + ".tar.gz")
        do {
            if let http = downloadTask.response as? HTTPURLResponse, http.statusCode != 200 { throw LinuxError("download: HTTP \(http.statusCode)") }
            try FileManager.default.moveItem(at: location, to: keep)
            cont?.resume(returning: keep)
        } catch { cont?.resume(throwing: error) }
        cont = nil
    }

    func urlSession(_ s: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        if let error { cont?.resume(throwing: error); cont = nil }
    }
}
