/*
 Kiosk still loader

 Fetches `/get` for a post whose kind only the response tells: a still's bytes
 are collected, while a video (an animated post, which the server streams as
 it encodes) is let go at its headers, for the player to open itself. Waiting
 for the whole body would hold the picture back until the encode finished.
 */

import Foundation
#if canImport(FoundationNetworking)
import FoundationNetworking
#endif

/// `@unchecked`: `requests` is only touched under `lock`.
final class KioskStillLoader: NSObject, URLSessionDataDelegate, @unchecked Sendable {
    enum Response: Sendable, Equatable {
        case still(Data)
        /// The response is a video; its body wasn't read.
        case video
    }

    private struct Request {
        let continuation: CheckedContinuation<Response, any Error>
        let maxBytes: Int
        var data = Data()
    }

    /// Owns the session, which keeps its delegate alive until invalidated.
    final class Handle: Sendable {
        let session: URLSession
        private let loader = KioskStillLoader()

        /// `timeout` is how long a request may go without a byte. It is set on
        /// the session: Linux's URLSession ignores a request's own.
        init(timeout: TimeInterval) {
            let configuration = URLSessionConfiguration.default
            configuration.timeoutIntervalForRequest = timeout
            session = URLSession(configuration: configuration, delegate: loader, delegateQueue: nil)
        }

        deinit { session.invalidateAndCancel() }

        func load(_ url: URL, maxBytes: Int) async throws -> Response {
            let task = session.dataTask(with: url)
            return try await withTaskCancellationHandler {
                try await withCheckedThrowingContinuation { continuation in
                    loader.lock.withLock {
                        loader.requests[task.taskIdentifier] = Request(continuation: continuation, maxBytes: maxBytes)
                    }
                    task.resume()
                }
            } onCancel: {
                task.cancel()
            }
        }
    }

    private let lock = NSLock()
    private var requests: [Int: Request] = [:]

    private func finish(_ task: URLSessionTask, _ result: Result<Response, any Error>) {
        lock.withLock { requests.removeValue(forKey: task.taskIdentifier) }?.continuation.resume(with: result)
    }

    /// Ends the request early. The task is cancelled outright because Linux's
    /// URLSession ignores the disposition handed to `completionHandler`.
    private func stop(_ task: URLSessionTask, _ result: Result<Response, any Error>) {
        finish(task, result)
        task.cancel()
    }

    func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive response: URLResponse, completionHandler: @escaping @Sendable (URLSession.ResponseDisposition) -> Void) {
        let maxBytes = lock.withLock { requests[dataTask.taskIdentifier]?.maxBytes } ?? 0
        let http = response as? HTTPURLResponse
        if let status = http?.statusCode, status != 200 {
            stop(dataTask, .failure(KioskMediaError.status(status)))
        } else if http?.value(forHTTPHeaderField: "Content-Type")?.lowercased().hasPrefix("video/") == true {
            stop(dataTask, .success(.video))
        } else if response.expectedContentLength > Int64(maxBytes) {
            stop(dataTask, .failure(KioskMediaError.tooLarge(Int(response.expectedContentLength))))
        } else {
            return completionHandler(.allow)
        }
        completionHandler(.cancel)
    }

    func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
        let tooLarge: Int? = lock.withLock {
            guard let maxBytes = requests[dataTask.taskIdentifier]?.maxBytes else { return nil }
            requests[dataTask.taskIdentifier]?.data.append(data)
            let count = requests[dataTask.taskIdentifier]?.data.count ?? 0
            return count > maxBytes ? count : nil
        }
        if let tooLarge { stop(dataTask, .failure(KioskMediaError.tooLarge(tooLarge))) }
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: (any Error)?) {
        if let error { return finish(task, .failure(error)) }
        finish(task, .success(.still(lock.withLock { requests[task.taskIdentifier]?.data } ?? Data())))
    }
}
