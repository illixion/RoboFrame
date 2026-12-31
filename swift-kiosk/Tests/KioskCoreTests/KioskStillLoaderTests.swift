import Foundation
#if canImport(FoundationNetworking)
import FoundationNetworking
#endif
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import Testing
@testable import KioskCore

/// Answers one HTTP request on a loopback port with `head`, then `body`, then
/// (for `endless`) more bytes until the client hangs up, as a running encode does.
private final class OneShotServer: Sendable {
    let url: URL
    /// Whether the client closed the connection, once known.
    let hungUp: Task<Bool, Never>

    init(head: String, body: Data = Data(), endless: Bool = false) throws {
        #if canImport(Glibc)
        let stream = Int32(SOCK_STREAM.rawValue)
        #else
        let stream = SOCK_STREAM
        #endif
        let listener = socket(AF_INET, stream, 0)
        var address = sockaddr_in()
        address.sin_family = sa_family_t(AF_INET)
        address.sin_addr.s_addr = inet_addr("127.0.0.1")
        var length = socklen_t(MemoryLayout<sockaddr_in>.size)
        let port = withUnsafeMutablePointer(to: &address) { pointer in
            pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) { generic -> UInt16 in
                guard bind(listener, generic, length) == 0, listen(listener, 1) == 0 else { return 0 }
                getsockname(listener, generic, &length)
                return UInt16(bigEndian: pointer.pointee.sin_port)
            }
        }
        url = try #require(URL(string: "http://127.0.0.1:\(port)/get"))
        let answer = Data(head.utf8) + body
        hungUp = Task.detached {
            signal(SIGPIPE, SIG_IGN)
            let client = accept(listener, nil, nil)
            defer { close(client); close(listener) }
            var request = [UInt8](repeating: 0, count: 4096)
            _ = recv(client, &request, request.count, 0)
            _ = answer.withUnsafeBytes { send(client, $0.baseAddress, $0.count, 0) }
            guard endless else { return false }
            for _ in 0..<100 {
                try? await Task.sleep(for: .milliseconds(50))
                if send(client, request, 512, 0) < 0 { return true }
            }
            return false
        }
    }
}

@Suite("Kiosk still loader")
struct KioskStillLoaderTests {

    @Test("A dead connection is noticed within the server's readiness timeout")
    func timeout() {
        let handle = KioskStillLoader.Handle(timeout: KioskMediaProvider.stillTimeout)
        #expect(handle.session.configuration.timeoutIntervalForRequest == 15)
    }

    @Test("A still's bytes are collected")
    func still() async throws {
        let body = Data((0..<200_000).map { UInt8(truncatingIfNeeded: $0) })
        let server = try OneShotServer(head: "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: \(body.count)\r\nConnection: close\r\n\r\n", body: body)
        #expect(try await KioskStillLoader.Handle(timeout: 5).load(server.url, maxBytes: 1_000_000) == .still(body))
    }

    @Test("A video is let go at its headers, while the server is still sending it")
    func video() async throws {
        let server = try OneShotServer(head: "HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\nConnection: close\r\n\r\n", body: Data(count: 1_000), endless: true)
        let handle = KioskStillLoader.Handle(timeout: 5)
        let started = ContinuousClock.now
        #expect(try await handle.load(server.url, maxBytes: 100) == .video)
        #expect(ContinuousClock.now - started < .seconds(2))
        #expect(await server.hungUp.value)
    }

    @Test("An error status and an oversized body fail")
    func failures() async throws {
        let busy = try OneShotServer(head: "HTTP/1.1 503 Busy\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
        await #expect { try await KioskStillLoader.Handle(timeout: 5).load(busy.url, maxBytes: 100) } throws: { error in
            if case KioskMediaError.status(503) = error { true } else { false }
        }
        let big = try OneShotServer(head: "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nConnection: close\r\n\r\n", body: Data(count: 5_000))
        await #expect { try await KioskStillLoader.Handle(timeout: 5).load(big.url, maxBytes: 100) } throws: { error in
            if case KioskMediaError.tooLarge = error { true } else { false }
        }
    }

    @Test("Cancelling the caller ends the request")
    func cancellation() async throws {
        let server = try OneShotServer(head: "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nConnection: close\r\n\r\n", endless: true)
        let handle = KioskStillLoader.Handle(timeout: 30)
        let load = Task { try await handle.load(server.url, maxBytes: 10_000_000) }
        try await Task.sleep(for: .milliseconds(200))
        load.cancel()
        await #expect(throws: (any Error).self) { try await load.value }
        #expect(await server.hungUp.value)
    }
}
