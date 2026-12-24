/*
 RoboFrameKit - wire models

 The values RoboFrame's server sends and the slideshow config a session joins
 with, typed. The protocol itself is documented in RoboFrame's
 `docs/protocol.md`; field names here follow it exactly, and a change there is
 a change here.
 */

import Foundation

/// A post as `playback` frames and `/history.json` announce it: id and file
/// extension, plus the indexed clip length for a video.
public struct RoboFramePost: Identifiable, Hashable, Sendable, Codable {
    public let id: Int
    public let ext: String
    /// The library's indexed clip length, absent for images and for a video
    /// the library indexed as 0.
    public let durationMs: Int?

    public init(id: Int, ext: String, durationMs: Int? = nil) {
        self.id = id
        self.ext = ext
        self.durationMs = durationMs
    }

    public init(from decoder: any Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        id = try values.decode(Int.self, forKey: .id)
        ext = try values.decodeIfPresent(String.self, forKey: .ext) ?? ""
        let duration = try values.decodeIfPresent(RoboFrameNumber.self, forKey: .durationMs)?.int
        durationMs = duration.flatMap { $0 > 0 ? $0 : nil }
    }

    /// The server's video containers (`packages/shared/src/mediaTypes.js`).
    public static let videoExtensions: Set<String> = ["mp4", "m4v", "mov", "mkv", "webm", "avi", "wmv", "flv", "3gp"]
    /// ISO BMFF containers, which AVPlayer opens directly. The rest play
    /// through one of the server's transcodes (`vcodec=hls` or `h264`).
    public static let isoMediaExtensions: Set<String> = ["mp4", "m4v", "mov", "3gp"]

    public var isVideo: Bool { Self.videoExtensions.contains(ext.lowercased()) }
    public var isISOMedia: Bool { Self.isoMediaExtensions.contains(ext.lowercased()) }
}

/// A channel's playback state, from a `playback` frame. Optional fields are
/// the ones a frame may leave out; a client keeps its previous value then.
public struct RoboFramePlayback: Equatable, Sendable {
    public var deviceId: String?
    /// The deviceId holding the displaySync claim, or nil when no merge is active.
    public var mergeDriver: String?
    /// Dwell time in seconds. Nil when the frame carried none (or a non-positive one).
    public var interval: TimeInterval?
    /// Index of the channel's active tag list.
    public var currentList: Int?
    public var modTags: [String]?
    public var current: RoboFramePost?
    public var next: RoboFramePost?
    /// The server's whole look-ahead, `next` usually first.
    public var upcoming: [RoboFramePost]

    public init(
        deviceId: String? = nil,
        mergeDriver: String? = nil,
        interval: TimeInterval? = nil,
        currentList: Int? = nil,
        modTags: [String]? = nil,
        current: RoboFramePost? = nil,
        next: RoboFramePost? = nil,
        upcoming: [RoboFramePost] = []
    ) {
        self.deviceId = deviceId
        self.mergeDriver = mergeDriver
        self.interval = interval
        self.currentList = currentList
        self.modTags = modTags
        self.current = current
        self.next = next
        self.upcoming = upcoming
    }
}

/// `/history.json`: the posts the server served recently, newest first.
/// `history` is deduped across every display; `groups` is per display, so a
/// post two displays showed appears in both.
public struct RoboFrameHistory: Decodable, Equatable, Sendable {
    public struct Group: Decodable, Identifiable, Equatable, Sendable {
        public let deviceId: String
        public let posts: [RoboFramePost]
        public var id: String { deviceId }

        public init(deviceId: String, posts: [RoboFramePost]) {
            self.deviceId = deviceId
            self.posts = posts
        }
    }

    public let history: [RoboFramePost]
    public let groups: [Group]

    public init(history: [RoboFramePost], groups: [Group] = []) {
        self.history = history
        self.groups = groups
    }

    public init(from decoder: any Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        history = try values.decodeIfPresent([RoboFramePost].self, forKey: .history) ?? []
        groups = try values.decodeIfPresent([Group].self, forKey: .groups) ?? []
    }

    private enum CodingKeys: String, CodingKey { case history, groups }
}

/// A Home Assistant sensor reading forwarded by the server (`update`).
public struct RoboFrameSensorReading: Identifiable, Equatable, Sendable {
    public let entityId: String
    public var state: String
    public var friendlyName: String
    public var unit: String
    /// HA's `device_class` attribute (`temperature`, `humidity`, ...).
    public var deviceClass: String?
    /// HA reported `unavailable`; `state` keeps the last real value.
    public var isUnavailable: Bool

    public var id: String { entityId }

    /// An emoji for the kind of reading, from HA's `device_class` and, when
    /// that is absent, from units only one kind of sensor uses. `%` alone
    /// says nothing (humidity, battery, ...), so it never picks one.
    public var emoji: String? {
        switch deviceClass {
        case "temperature": return "🌡️"
        case "humidity": return "💧"
        case "pressure", "atmospheric_pressure": return "🌬️"
        case .some: return nil
        case nil: break
        }
        switch unit {
        case "°C", "°F", "K": return "🌡️"
        case "hPa", "mbar", "kPa", "inHg", "mmHg": return "🌬️"
        default: return nil
        }
    }

    /// The friendly name followed by the reading's emoji, when it has one.
    public var displayName: String {
        emoji.map { friendlyName + " " + $0 } ?? friendlyName
    }

    /// Sorting ignores everything outside printable ASCII, so a name that
    /// starts with an emoji sorts by its words.
    public var sortKey: String {
        String(friendlyName.unicodeScalars.filter { $0.value >= 32 && $0.value < 127 })
    }

    public init(entityId: String, state: String, friendlyName: String, unit: String, deviceClass: String? = nil, isUnavailable: Bool = false) {
        self.entityId = entityId
        self.state = state
        self.friendlyName = friendlyName
        self.unit = unit
        self.deviceClass = deviceClass
        self.isUnavailable = isUnavailable
    }
}

/// The weather widget's feed (`weather`): one Home Assistant weather entity's
/// conditions and forecasts. Numbers are in `units`; clients format them.
public struct RoboFrameWeather: Equatable, Sendable, Decodable {
    public struct Units: Equatable, Sendable, Decodable {
        public var temperature = ""
        public var windSpeed = ""
        public var pressure = ""
        public var visibility = ""
        public var precipitation = ""

        public init(temperature: String = "", windSpeed: String = "", pressure: String = "", visibility: String = "", precipitation: String = "") {
            self.temperature = temperature
            self.windSpeed = windSpeed
            self.pressure = pressure
            self.visibility = visibility
            self.precipitation = precipitation
        }

        public init(from decoder: any Decoder) throws {
            let values = try decoder.container(keyedBy: CodingKeys.self)
            temperature = try values.decodeIfPresent(String.self, forKey: .temperature) ?? ""
            windSpeed = try values.decodeIfPresent(String.self, forKey: .windSpeed) ?? ""
            pressure = try values.decodeIfPresent(String.self, forKey: .pressure) ?? ""
            visibility = try values.decodeIfPresent(String.self, forKey: .visibility) ?? ""
            precipitation = try values.decodeIfPresent(String.self, forKey: .precipitation) ?? ""
        }

        private enum CodingKeys: String, CodingKey { case temperature, windSpeed, pressure, visibility, precipitation }
    }

    public struct Forecast: Equatable, Sendable, Identifiable, Decodable {
        public var date: Date
        public var condition: String
        public var temperature: Double?
        public var low: Double?
        public var rainChance: Double?
        public var precipitation: Double?
        public var isDaytime: Bool?
        public var id: Date { date }

        public init(date: Date, condition: String, temperature: Double? = nil, low: Double? = nil,
                    rainChance: Double? = nil, precipitation: Double? = nil, isDaytime: Bool? = nil) {
            self.date = date
            self.condition = condition
            self.temperature = temperature
            self.low = low
            self.rainChance = rainChance
            self.precipitation = precipitation
            self.isDaytime = isDaytime
        }

        public init(from decoder: any Decoder) throws {
            let values = try decoder.container(keyedBy: CodingKeys.self)
            let raw = try values.decode(String.self, forKey: .datetime)
            guard let parsed = RoboFrameWeather.date(from: raw) else {
                throw DecodingError.dataCorruptedError(forKey: .datetime, in: values, debugDescription: "Not an ISO 8601 date: \(raw)")
            }
            date = parsed
            condition = try values.decodeIfPresent(String.self, forKey: .condition) ?? "unknown"
            temperature = try values.decodeIfPresent(Double.self, forKey: .temperature)
            low = try values.decodeIfPresent(Double.self, forKey: .templow)
            rainChance = try values.decodeIfPresent(Double.self, forKey: .precipitationProbability)
            precipitation = try values.decodeIfPresent(Double.self, forKey: .precipitation)
            isDaytime = try values.decodeIfPresent(Bool.self, forKey: .isDaytime)
        }

        private enum CodingKeys: String, CodingKey {
            case datetime, condition, temperature, templow, precipitationProbability, precipitation, isDaytime
        }
    }

    public var entityId: String
    public var name: String
    /// HA reported the entity `unavailable` (or has not reported it yet).
    public var isAvailable: Bool
    public var condition: String
    public var temperature: Double?
    public var apparentTemperature: Double?
    public var humidity: Double?
    public var windSpeed: Double?
    public var windGustSpeed: Double?
    public var uvIndex: Double?
    public var pressure: Double?
    public var visibility: Double?
    public var units: Units
    public var attribution: String?
    public var hourly: [Forecast]
    public var daily: [Forecast]

    public init(entityId: String, name: String, isAvailable: Bool = true, condition: String, temperature: Double? = nil,
                apparentTemperature: Double? = nil, humidity: Double? = nil, windSpeed: Double? = nil,
                windGustSpeed: Double? = nil, uvIndex: Double? = nil, pressure: Double? = nil, visibility: Double? = nil,
                units: Units = Units(), attribution: String? = nil, hourly: [Forecast] = [], daily: [Forecast] = []) {
        self.entityId = entityId
        self.name = name
        self.isAvailable = isAvailable
        self.condition = condition
        self.temperature = temperature
        self.apparentTemperature = apparentTemperature
        self.humidity = humidity
        self.windSpeed = windSpeed
        self.windGustSpeed = windGustSpeed
        self.uvIndex = uvIndex
        self.pressure = pressure
        self.visibility = visibility
        self.units = units
        self.attribution = attribution
        self.hourly = hourly
        self.daily = daily
    }

    public init(from decoder: any Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        entityId = try values.decode(String.self, forKey: .entity)
        name = try values.decodeIfPresent(String.self, forKey: .name) ?? entityId
        isAvailable = try values.decodeIfPresent(Bool.self, forKey: .available) ?? true
        condition = try values.decodeIfPresent(String.self, forKey: .condition) ?? "unknown"
        temperature = try values.decodeIfPresent(Double.self, forKey: .temperature)
        apparentTemperature = try values.decodeIfPresent(Double.self, forKey: .apparentTemperature)
        humidity = try values.decodeIfPresent(Double.self, forKey: .humidity)
        windSpeed = try values.decodeIfPresent(Double.self, forKey: .windSpeed)
        windGustSpeed = try values.decodeIfPresent(Double.self, forKey: .windGustSpeed)
        uvIndex = try values.decodeIfPresent(Double.self, forKey: .uvIndex)
        pressure = try values.decodeIfPresent(Double.self, forKey: .pressure)
        visibility = try values.decodeIfPresent(Double.self, forKey: .visibility)
        units = try values.decodeIfPresent(Units.self, forKey: .units) ?? Units()
        attribution = try values.decodeIfPresent(String.self, forKey: .attribution)
        let forecast = try values.decodeIfPresent(ForecastLists.self, forKey: .forecast)
        hourly = forecast?.hourly ?? []
        daily = forecast?.daily ?? []
    }

    /// Hourly rows when the entity has them, else daily: what a compact strip shows.
    public var compactForecast: (rows: [Forecast], isHourly: Bool) {
        hourly.isEmpty ? (daily, false) : (hourly, true)
    }

    /// `temperature` rounded and suffixed with the unit, or an em dash.
    public func formatted(_ value: Double?, unit: String? = nil) -> String {
        guard let value, value.isFinite else { return "—" }
        return String(Int(value.rounded())) + (unit ?? units.temperature)
    }

    /// HA's weather condition as words.
    public static func title(_ condition: String) -> String {
        if condition == "partlycloudy" { return "Partly cloudy" }
        let words = condition.replacingOccurrences(of: "-", with: " ")
        return words.prefix(1).uppercased() + words.dropFirst()
    }

    /// HA's weather condition as an SF Symbol name.
    public static func symbol(_ condition: String) -> String {
        switch condition {
        case "sunny": "sun.max.fill"
        case "clear-night": "moon.stars.fill"
        case "partlycloudy": "cloud.sun.fill"
        case "cloudy": "cloud.fill"
        case "fog": "cloud.fog.fill"
        case "rainy": "cloud.rain.fill"
        case "pouring": "cloud.heavyrain.fill"
        case "snowy": "cloud.snow.fill"
        case "snowy-rainy": "cloud.sleet.fill"
        case "hail": "cloud.hail.fill"
        case "lightning", "lightning-rainy": "cloud.bolt.rain.fill"
        case "windy", "windy-variant": "wind"
        case "exceptional": "exclamationmark.triangle.fill"
        default: "cloud.sun.fill"
        }
    }

    /// HA's weather condition as an emoji, for clients that draw text.
    public static func emoji(_ condition: String) -> String {
        switch condition {
        case "sunny": "☀️"
        case "clear-night": "🌙"
        case "partlycloudy": "⛅"
        case "cloudy": "☁️"
        case "fog": "🌫️"
        case "rainy": "🌦️"
        case "pouring": "🌧️"
        case "snowy", "snowy-rainy", "hail": "🌨️"
        case "lightning": "🌩️"
        case "lightning-rainy": "⛈️"
        case "windy", "windy-variant": "💨"
        case "exceptional": "⚠️"
        default: "🌡️"
        }
    }

    static func date(from raw: String) -> Date? {
        let formatter = ISO8601DateFormatter()
        formatter.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        if let date = formatter.date(from: raw) { return date }
        formatter.formatOptions = [.withInternetDateTime]
        return formatter.date(from: raw)
    }

    private struct ForecastLists: Decodable {
        let hourly: [Forecast]?
        let daily: [Forecast]?
    }

    private enum CodingKeys: String, CodingKey {
        case entity, name, available, condition, temperature, apparentTemperature, humidity
        case windSpeed, windGustSpeed, uvIndex, pressure, visibility, units, attribution, forecast
    }
}

/// A `showText` effect: a full-screen message, optionally with an image.
public struct RoboFrameAlert: Equatable, Sendable {
    public let text: String
    public let backgroundHex: String
    public let imageURL: URL?

    public init(text: String, backgroundHex: String = "#000000", imageURL: URL? = nil) {
        self.text = text
        self.backgroundHex = backgroundHex
        self.imageURL = imageURL
    }
}

/// A `playScene` effect: one live stream, offered per transport. A client
/// plays whichever it can and drops the frame when it can play neither.
public struct RoboFrameScene: Equatable, Sendable {
    public let streamId: String?
    public let rtsp: URL?
    public let whep: URL?

    public init(streamId: String?, rtsp: URL?, whep: URL?) {
        self.streamId = streamId
        self.rtsp = rtsp
        self.whep = whep
    }
}

/// Everything a session hears from the server. `playback` reaches only the
/// sessions it addresses; the rest go to every session on the connection.
public enum RoboFrameMessage: Equatable, Sendable {
    case playback(RoboFramePlayback)
    case tagLists([[String]])
    case currentTagList(Int)
    case sensor(RoboFrameSensorReading)
    /// The weather widget's conditions and forecasts.
    case weather(RoboFrameWeather)
    case alert(RoboFrameAlert)
    case dismissAlert
    case playVideo(URL)
    case stopVideo
    case playScene(RoboFrameScene)
    case stopScene
    /// `volume` runs from 0 to 1; nil is full volume.
    case playAudio(URL, volume: Double?)
    case stopAudio
    /// Reload: drop warm caches and follow the server's next frame. Not "advance".
    case refresh
    /// A refill found no posts for this non-empty query; the slideshow stays put.
    case searchEmpty(query: String)
    /// Panel power for `target`. Frames without a `state` never arrive here.
    case displayState(target: String, on: Bool)
    case brightness(target: String, value: Int)
    /// The wake suppressor for `target`: while on, ambient wake (PIR) is ignored.
    case suppress(target: String, on: Bool)
    /// The last client reporting `target` went away.
    case displayDisconnect(target: String)
    /// The connection stopped for good (the server rejected the token);
    /// reconnects stay halted until a new connection is made.
    case halted(reason: String)
}

/// What a session joins its channel with. Send it on every (re)connect.
public struct RoboFrameSlideshowConfig: Equatable, Sendable {
    public var deviceId: String
    /// Dwell time in milliseconds; the server clamps it to 2 s – 1 h.
    public var intervalMs: Int
    public var modTags: [String]
    /// The display's aspect ratio (width/height); the server picks posts within ±15 %.
    public var ratio: Double?
    /// The variant fingerprint. These must match the `/get` parameters this
    /// session fetches with, or the server's pre-conversion makes the wrong
    /// variant. Leave width/height nil to fetch at source resolution.
    public var width: Int?
    public var height: Int?
    public var bright: Bool
    public var convert: Bool
    public var lowmem: Bool
    public var gif: Bool
    /// The most of one video this session plays, for a display that asks
    /// `/get` to trim clips (`vmaxsec`): the server's dwell stops there
    /// instead of waiting out the whole clip. Nil plays clips whole.
    public var videoMaxSeconds: Int?

    public init(
        deviceId: String,
        intervalMs: Int,
        modTags: [String] = [],
        ratio: Double? = nil,
        width: Int? = nil,
        height: Int? = nil,
        bright: Bool = false,
        convert: Bool = false,
        lowmem: Bool = false,
        gif: Bool = false,
        videoMaxSeconds: Int? = nil
    ) {
        self.deviceId = deviceId
        self.intervalMs = intervalMs
        self.modTags = modTags
        self.ratio = ratio
        self.width = width
        self.height = height
        self.bright = bright
        self.convert = convert
        self.lowmem = lowmem
        self.gif = gif
        self.videoMaxSeconds = videoMaxSeconds
    }
}

/// A JSON number the server may write as an integer or a float.
struct RoboFrameNumber: Decodable {
    let int: Int

    init(from decoder: any Decoder) throws {
        let value = try decoder.singleValueContainer()
        if let int = try? value.decode(Int.self) {
            self.int = int
        } else {
            let double = try value.decode(Double.self)
            // Int(_:) traps outside Int's range, and the server forwards some
            // values (an HA brightness) unvalidated.
            guard let int = Int(exactly: double.rounded()) else {
                throw DecodingError.dataCorruptedError(in: value, debugDescription: "number out of range")
            }
            self.int = int
        }
    }
}
