import Foundation
#if canImport(FoundationNetworking)
import FoundationNetworking
#endif
import RoboFrameKit
import Testing
@testable import KioskCore

@Suite("Kiosk config")
struct KioskConfigTests {

    private func write(_ json: String) throws -> String {
        let path = FileManager.default.temporaryDirectory.appendingPathComponent("kiosk-\(UUID().uuidString).json").path
        try Data(json.utf8).write(to: URL(fileURLWithPath: path))
        return path
    }

    @Test("native-kiosk's config file reads the same, loose types included")
    func file() throws {
        let path = try write("""
        {"accessToken":"t0k","deviceId":"slideshow_display",
         "display":{"wsUrl":"ws://display.local:3123/rpc/ws"},
         "kiosk":{"wsUrl":"ws://100.103.115.47:3123/rpc/ws","interval":"20000","bright":"1",
                  "lowmem":0,"modTags":["rating:s"],"vcodec":"h264","hwdec":"v4l2m2m-copy","wallpaper":true}}
        """)
        defer { try? FileManager.default.removeItem(atPath: path) }
        let config = try KioskConfig.load(path: path, environment: [:])
        #expect(config.webSocketURL.absoluteString == "ws://100.103.115.47:3123/rpc/ws")
        #expect(config.accessToken == "t0k")
        #expect(config.deviceId == "slideshow_display")
        #expect(config.intervalMs == 20_000)
        #expect(config.bright)
        #expect(!config.lowmem)
        #expect(config.modTags == ["rating:s"])
        #expect(config.vcodec == "h264")
        #expect(config.wallpaper && config.ratioFilter)

        let anyAspectPath = try write(#"{"accessToken":"t0k","kiosk":{"wallpaper":true,"ratioFilter":false}}"#)
        defer { try? FileManager.default.removeItem(atPath: anyAspectPath) }
        let anyAspect = try KioskConfig.load(path: anyAspectPath, environment: [:])
        #expect(anyAspect.wallpaper && !anyAspect.ratioFilter)
    }

    @Test("The environment overrides the file")
    func environment() throws {
        let path = try write(#"{"accessToken":"file","kiosk":{"interval":15000,"vcodec":"h264"}}"#)
        defer { try? FileManager.default.removeItem(atPath: path) }
        let config = try KioskConfig.load(path: path, environment: [
            "ACCESS_TOKEN": "env", "INTERVAL": "9000", "VCODEC": "off",
            "MOD_TAGS": "a, b,,c", "SCREEN_SIZE": "1280x720",
        ])
        #expect(config.accessToken == "env")
        #expect(config.intervalMs == 9_000)
        #expect(config.vcodec == nil)
        #expect(config.modTags == ["a", "b", "c"])
        #expect(config.screenWidth == 1280 && config.screenHeight == 720)
        #expect(config.webSocketURL.absoluteString == "ws://localhost:3123/rpc/ws")
    }

    @Test("A number past Int's range is ignored, not a crash on start")
    func hugeNumber() throws {
        let path = try write(#"{"accessToken":1e19,"kiosk":{"interval":1e19,"maxMediaBytes":-1e300}}"#)
        defer { try? FileManager.default.removeItem(atPath: path) }
        let config = try KioskConfig.load(path: path, environment: [:])
        #expect(config.intervalMs == 15_000)
        #expect(config.accessToken == "1e+19")
    }

    @Test("No token is an error, not an unauthenticated kiosk")
    func missingToken() {
        #expect(throws: KioskConfig.LoadError.self) {
            try KioskConfig.load(path: nil, environment: [:])
        }
    }
}

/// Fails every request, keeping the last one.
private final class FailingURLProtocol: URLProtocol, @unchecked Sendable {
    nonisolated(unsafe) static var last: URLRequest?
    override class func canInit(with request: URLRequest) -> Bool { true }
    override class func canonicalRequest(for request: URLRequest) -> URLRequest { request }
    override func startLoading() {
        Self.last = request
        client?.urlProtocol(self, didFailWithError: URLError(.timedOut))
    }
    override func stopLoading() {}
}

@Suite("Kiosk media loading")
@MainActor
struct KioskMediaLoadingTests {

    @Test("A still's request gives up on a dead connection within the server's readiness timeout, and the failure is thrown")
    func stillTimeout() async throws {
        let config = KioskConfig(webSocketURL: URL(string: "ws://s:3123/rpc/ws")!, accessToken: "t", deviceId: "d")
        let endpoint = try #require(RoboFrameEndpoint(webSocketURL: config.webSocketURL, accessToken: config.accessToken, deviceId: config.deviceId))
        let sessionConfig = URLSessionConfiguration.ephemeral
        sessionConfig.protocolClasses = [FailingURLProtocol.self]
        let provider = KioskMediaProvider(endpoint: endpoint, config: config, session: URLSession(configuration: sessionConfig))
        await #expect(throws: (any Error).self) {
            try await provider.loadMedia(for: RoboFramePost(id: 5, ext: "png").slideshowItem, maxResolution: 0)
        }
        #expect(FailingURLProtocol.last?.timeoutInterval == 15)
    }
}

@Suite("Kiosk media URLs")
@MainActor
struct KioskMediaURLTests {

    private func provider(_ config: KioskConfig) throws -> KioskMediaProvider {
        let endpoint = try #require(RoboFrameEndpoint(webSocketURL: config.webSocketURL, accessToken: config.accessToken, deviceId: config.deviceId))
        return KioskMediaProvider(endpoint: endpoint, config: config)
    }

    @Test("Stills are screen-sized JPEGs; the variant matches what slideshowConfig advertises")
    func still() throws {
        let config = KioskConfig(webSocketURL: URL(string: "ws://s:3123/rpc/ws")!, accessToken: "t", deviceId: "d", bright: true)
        let url = try provider(config).stillURL(for: RoboFramePost(id: 5, ext: "jxl"))
        #expect(url?.absoluteString == "http://s:3123/get?id=5&record=1&width=1920&height=1080&convert=1&lowmem=1&bright=1&deviceId=d&token=t")
    }

    @Test("Videos ask for the capped H.264 transcode and nothing else")
    func video() throws {
        let config = KioskConfig(webSocketURL: URL(string: "ws://s:3123/rpc/ws")!, accessToken: "t", deviceId: "d")
        let url = try provider(config).videoURL(for: RoboFramePost(id: 6, ext: "webm"))
        #expect(url?.absoluteString == "http://s:3123/get?id=6&record=1&vcodec=h264&vmaxh=720&loopfor=23&vmaxsec=23&deviceId=d&token=t")
    }

    @Test("A video asks the server to repeat a short clip to cover the dwell, with headroom, so the player never wraps")
    func videoLoopFor() throws {
        let config = KioskConfig(webSocketURL: URL(string: "ws://s:3123/rpc/ws")!, accessToken: "t", deviceId: "d")
        let media = try provider(config)
        media.setDwell(40)
        let url = try #require(media.videoURL(for: RoboFramePost(id: 6, ext: "webm"))).absoluteString
        #expect(url.contains("&loopfor=60&"))
        #expect(url.contains("&vmaxsec=60&"))
    }
}
