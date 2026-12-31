/*
 Kiosk media provider

 Feeds the shared slideshow engine. RoboFrame's channel is server-
 authoritative, so the engine never searches: `playback` frames choose the
 items, and this only loads them.

 Stills come from `/get` already sized to the screen and re-encoded to JPEG
 (`convert`, `lowmem`), which the Pi decodes in hardware. Video posts aren't
 fetched at all: the player streams them from the URL, as the H.264 transcode
 VideoCore can decode. An animated post comes back from the stills path as an
 mp4 (the response's Content-Type is the only signal), so it is handed to the
 player the same way, from its still URL; the server keeps that variant
 cached, so the second fetch is a cache hit, and it asks without `record`,
 since the first fetch already counted the view.
 */

import Foundation
#if canImport(FoundationNetworking)
import FoundationNetworking
#endif
import RAVENet
import RoboFrameKit
import RAVESlideshowCore

public enum KioskMediaError: Error, CustomStringConvertible {
    case badPost
    case badURL
    case status(Int)
    case tooLarge(Int)

    public var description: String {
        switch self {
        case .badPost: "not a RoboFrame post"
        case .badURL: "couldn't build the media URL"
        case .status(let code): "server answered \(code)"
        case .tooLarge(let bytes): "response too large (\(bytes) bytes)"
        }
    }
}

@MainActor
public final class KioskMediaProvider: RAVESlideshowContentProvider {
    public private(set) var endpoint: RoboFrameEndpoint
    private var config: KioskConfig
    private let session: URLSession
    private let logger: any RAVENetLogger
    /// How long a still's request may go without a byte. A connection that
    /// died without closing is only noticed by this running out, and until
    /// then nothing newer loads, so it matches the server's readiness timeout
    /// rather than URLSession's 60 seconds. A variant that takes longer to
    /// render isn't lost: the retry joins the server's render in progress.
    nonisolated static let stillTimeout: TimeInterval = 15

    /// The timeout is the session's: Linux's URLSession ignores a request's own.
    public nonisolated static func makeSession() -> URLSession {
        let configuration = URLSessionConfiguration.default
        configuration.timeoutIntervalForRequest = stillTimeout
        return URLSession(configuration: configuration)
    }
    private var screen: (width: Int, height: Int)
    /// How long a video post is shown for when it is shorter than that, in
    /// seconds: the engine's dwell. The server lengthens a shorter clip to
    /// cover it (with headroom), so a looping player never wraps in that time.
    private var dwell: TimeInterval

    public init(endpoint: RoboFrameEndpoint, config: KioskConfig, session: URLSession = KioskMediaProvider.makeSession(), logger: any RAVENetLogger = RAVENetOSLogger(subsystem: "roboframe.kiosk", category: "media")) {
        self.endpoint = endpoint
        self.logger = logger
        self.config = config
        self.session = session
        self.screen = (config.screenWidth, config.screenHeight)
        self.dwell = TimeInterval(config.intervalMs) / 1_000
    }

    /// The slideshow's dwell changed (the menu, or the server's `playback`).
    public func setDwell(_ seconds: TimeInterval) {
        dwell = seconds
    }

    /// The size stills are requested at. Must match what `slideshowConfig` advertised.
    public func setScreenSize(width: Int, height: Int) {
        screen = (width, height)
    }

    /// The night light (or the menu) switched the `bright` variant.
    public func setBright(_ bright: Bool) {
        config.bright = bright
    }

    /// The most of one video this kiosk plays: what `videoURL` asks the server
    /// to trim to, and what `slideshowConfig` tells it to dwell for at most.
    /// Half as long again as the dwell, since the readiness barrier and a slow
    /// start eat into it. Nil when clips are played whole.
    public var videoMaxSeconds: Int? {
        config.vcodec == "h264" && dwell > 0 ? Int((dwell * 1.5).rounded(.up)) : nil
    }

    public func fetchMoreContent(_ request: RAVESlideshowFetchRequest) async throws -> [RAVESlideshowItem] {
        []
    }

    public func loadMedia(for item: RAVESlideshowItem, maxResolution: Int) async throws -> RAVESlideshowLoadedMedia {
        do {
            return try await load(item)
        } catch {
            // Not the error's own text: a URLError's carries the URL, and with it the token.
            let reason = (error as? KioskMediaError)?.description ?? "\((error as NSError).domain) \((error as NSError).code)"
            logger.log(.warning, "loading post \(item.id, privacy: .public) failed: \(reason, privacy: .public)")
            throw error
        }
    }

    private func load(_ item: RAVESlideshowItem) async throws -> RAVESlideshowLoadedMedia {
        guard let post = RoboFramePost(slideshowItem: item) else { throw KioskMediaError.badPost }
        if post.isVideo {
            guard let url = videoURL(for: post) else { throw KioskMediaError.badURL }
            return .video(url: url, hlsURL: nil)
        }
        guard let url = stillURL(for: post) else { throw KioskMediaError.badURL }
        let (data, response) = try await session.data(from: url)
        let http = response as? HTTPURLResponse
        if let status = http?.statusCode, status != 200 { throw KioskMediaError.status(status) }
        guard data.count <= config.maxMediaBytes else { throw KioskMediaError.tooLarge(data.count) }
        if http?.value(forHTTPHeaderField: "Content-Type")?.lowercased().hasPrefix("video/") == true {
            guard let playerURL = stillURL(for: post, record: false) else { throw KioskMediaError.badURL }
            return .video(url: playerURL, hlsURL: nil)
        }
        return .still(data: data, displayURL: url)
    }

    public func displayURL(for item: RAVESlideshowItem) -> URL? {
        nil
    }

    /// `/get` for a still, sized to the screen. Recorded as a view by default.
    public func stillURL(for post: RoboFramePost, record: Bool = true) -> URL? {
        endpoint.mediaURL(postID: post.id, options: RoboFrameMediaOptions(
            record: record,
            width: screen.width,
            height: screen.height,
            convert: true,
            lowmem: config.lowmem,
            bright: config.bright,
            wallpaper: config.wallpaper
        ))
    }

    /// `/get` for a video post: the hardware-decodable transcode, capped in
    /// height. Resizing flags are ignored server-side for video, so none are sent.
    public func videoURL(for post: RoboFramePost) -> URL? {
        var options = RoboFrameMediaOptions(record: true)
        if let vcodec = config.vcodec {
            options.vcodec = vcodec
            options.videoMaxHeight = config.videoMaxHeight
            // A shorter clip is repeated to fill the budget, since a wrap is
            // what the repeat avoids; a longer one stops encoding there.
            options.videoLoopFor = videoMaxSeconds
            options.videoMaxSeconds = videoMaxSeconds
        }
        return endpoint.mediaURL(postID: post.id, options: options)
    }
}
