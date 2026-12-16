/*
 Overlay text

 What the kiosk draws over the slideshow, as plain strings (the weather as
 a card's worth of them), so every renderer shows the same thing and the
 formatting tests without a screen:
 the clock (bottom left), the date (bottom right), Home Assistant sensors
 (top right) and short toasts confirming a key press (top right, above the
 sensors). Matches native-kiosk and the web kiosk's sensors.js. A status
 line (offline, or a banner the session raised) sits top left, with the
 weather widget under it.
 */

import Foundation
import RoboFrameKit
#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

public enum KioskOverlay {
    /// One line per sensor, sorted by name. A sensor that went unavailable
    /// keeps its last value behind a warning mark.
    public static func sensorLines(_ sensors: some Collection<RoboFrameSensorReading>) -> [String] {
        sensors
            .sorted { $0.sortKey < $1.sortKey }
            .map { reading in
                let name = reading.displayName
                let value = reading.state.isEmpty ? "N/A" : reading.state + reading.unit
                return (reading.isUnavailable ? "❗ " : "") + "\(name): \(value)"
            }
    }

    /// The weather widget's content, laid out by the renderer as a card like
    /// the web kiosk's: a large icon and temperature with the conditions and
    /// feels-like beside them, over rows of forecast columns. Compact, that
    /// is one row (the next few hours, or days when the entity has no hourly
    /// forecast). Detailed, it follows Spatial Home's weather panel in a denser
    /// layout: the current measurements as tiles, then an hourly row and a
    /// daily row.
    public struct WeatherCard: Equatable, Sendable {
        public struct Cell: Equatable, Sendable {
            public var label: String
            public var icon: String
            public var temperature: String
            public var low: String?
            /// Shown from 20 % up, like the other frontends.
            public var rain: String?
        }

        public struct Metric: Equatable, Sendable {
            public var icon: String
            public var label: String
            public var value: String
        }

        public var isDetailed: Bool
        public var icon: String
        public var temperature: String
        public var title: String
        public var feelsLike: String?
        public var metrics: [Metric]
        /// Forecast rows, top to bottom.
        public var rows: [[Cell]]
    }

    public static let compactCells = 5
    public static let detailedCells = 6

    public static func weatherCard(_ weather: RoboFrameWeather, detailed: Bool = false, now: Date = Date()) -> WeatherCard {
        guard weather.isAvailable else {
            return WeatherCard(isDetailed: detailed, icon: "❗", temperature: "—", title: "Weather unavailable",
                               feelsLike: nil, metrics: [], rows: [])
        }
        func cells(_ rows: [RoboFrameWeather.Forecast], hourly: Bool, count: Int) -> [WeatherCard.Cell] {
            let today = clock(now).date
            return rows.prefix(count).map { row in
                return WeatherCard.Cell(
                    label: !hourly && clock(row.date).date == today ? "Today" : forecastLabel(row.date, hourly: hourly),
                    icon: RoboFrameWeather.emoji(row.condition),
                    temperature: weather.formatted(row.temperature, unit: "°"),
                    low: hourly ? nil : row.low.map { weather.formatted($0, unit: "°") },
                    rain: row.rainChance.flatMap { $0 >= 20 ? "\(Int($0.rounded()))%" : nil }
                )
            }
        }
        let rows: [[WeatherCard.Cell]]
        if detailed {
            rows = [cells(weather.hourly, hourly: true, count: detailedCells),
                    cells(weather.daily, hourly: false, count: detailedCells)].filter { !$0.isEmpty }
        } else {
            let (forecast, isHourly) = weather.compactForecast
            rows = [cells(forecast, hourly: isHourly, count: compactCells)].filter { !$0.isEmpty }
        }
        return WeatherCard(
            isDetailed: detailed,
            icon: RoboFrameWeather.emoji(weather.condition),
            temperature: weather.formatted(weather.temperature),
            title: RoboFrameWeather.title(weather.condition),
            feelsLike: weather.apparentTemperature.map { "Feels like \(weather.formatted($0))" },
            metrics: detailed ? metrics(weather) : [],
            rows: rows
        )
    }

    /// Spatial Home's measurement tiles, for the ones the entity reports.
    private static func metrics(_ weather: RoboFrameWeather) -> [WeatherCard.Metric] {
        let units = weather.units
        let all: [(String, String, Double?, String, Bool)] = [
            ("💧", "Humidity", weather.humidity, "%", true),
            ("💨", "Wind", weather.windSpeed.map { metersPerSecond($0, from: units.windSpeed) }, " m/s", false),
            ("🌬️", "Gusts", weather.windGustSpeed.map { metersPerSecond($0, from: units.windSpeed) }, " m/s", false),
            ("🔆", "UV index", weather.uvIndex, "", false),
            ("🌀", "Pressure", weather.pressure, suffix(units.pressure), true),
            ("👁️", "Visibility", weather.visibility, suffix(units.visibility), false),
        ]
        return all.compactMap { icon, label, value, unit, whole in
            guard let value, value.isFinite else { return nil }
            return WeatherCard.Metric(icon: icon, label: label, value: (whole ? String(Int(value.rounded())) : number(value)) + unit)
        }
    }

    /// A wind speed in m/s, whatever unit the entity reports. An unknown unit
    /// is taken to be m/s already.
    static func metersPerSecond(_ value: Double, from unit: String) -> Double {
        let factors: [String: Double] = [
            "m/s": 1, "km/h": 1 / 3.6, "kmh": 1 / 3.6, "mph": 0.44704, "kn": 1852 / 3600, "kt": 1852 / 3600,
            "ft/s": 0.3048, "in/s": 0.0254, "cm/s": 0.01, "mm/s": 0.001,
        ]
        return value * (factors[unit.trimmingCharacters(in: .whitespaces).lowercased()] ?? 1)
    }

    /// At most one decimal, none when it would be `.0`.
    static func number(_ value: Double) -> String {
        let tenths = (value * 10).rounded()
        return tenths.truncatingRemainder(dividingBy: 10) == 0 ? String(Int(tenths / 10)) : String(tenths / 10)
    }

    private static func suffix(_ unit: String) -> String { unit.isEmpty ? "" : " " + unit }

    private static func forecastLabel(_ date: Date, hourly: Bool) -> String {
        let parts = clock(date, seconds: false)
        return hourly ? String(parts.time.prefix(2)) + ":00" : String(parts.date.prefix(3))
    }

    /// The clock and date lines in local time: `14:05:09` (or `14:05`) and `Mon, Oct 12`.
    public static func clock(_ date: Date = Date(), seconds showSeconds: Bool = true) -> (time: String, date: String) {
        var seconds = time_t(date.timeIntervalSince1970)
        var parts = tm()
        localtime_r(&seconds, &parts)
        return (format(showSeconds ? "%H:%M:%S" : "%H:%M", parts), format("%a, %b %-d", parts))
    }

    /// The top-left status line: a banner wins over being offline.
    @MainActor
    public static func status(_ session: KioskSession) -> String? {
        if let banner = session.banner { return "⚠️ " + banner.text }
        return session.isOffline ? "⚠️ Offline, reconnecting…" : nil
    }

    private static func format(_ pattern: String, _ parts: tm) -> String {
        var parts = parts
        var buffer = [CChar](repeating: 0, count: 64)
        let count = strftime(&buffer, buffer.count, pattern, &parts)
        return String(decoding: buffer.prefix(count).map { UInt8(bitPattern: $0) }, as: UTF8.self)
    }
}

/// Short-lived confirmations, newest last, at most `limit` at a time.
public struct KioskToasts: Sendable {
    public struct Toast: Equatable, Sendable {
        public let id: Int
        public let text: String
        /// A small JPEG shown beside the text (the save confirmation's preview).
        public let thumbnail: Data?
        public let created: TimeInterval
        public let expires: TimeInterval

        /// Fades in and slides down as it arrives, fades out before it goes,
        /// like the web kiosk's toasts: opacity and a 0...1 offset.
        public func appearance(now: TimeInterval) -> (alpha: Double, drop: Double) {
            let arriving = min(1, max(0, (now - created) / KioskToasts.fade))
            let leaving = min(1, max(0, (expires - now) / KioskToasts.fade))
            let easedIn = KioskKenBurns.eased(arriving)
            return (min(easedIn, KioskKenBurns.eased(leaving)), 1 - easedIn)
        }

        public func isAnimating(now: TimeInterval) -> Bool {
            now - created < KioskToasts.fade || expires - now < KioskToasts.fade
        }
    }

    public static let duration: TimeInterval = 3
    public static let fade: TimeInterval = 0.3
    public static let limit = 4

    public private(set) var all: [Toast] = []
    private var nextID = 0

    public init() {}

    public mutating func add(_ text: String, thumbnail: Data? = nil, now: TimeInterval) {
        nextID += 1
        all.append(Toast(id: nextID, text: text, thumbnail: thumbnail, created: now, expires: now + Self.duration))
        if all.count > Self.limit { all.removeFirst(all.count - Self.limit) }
    }

    /// Drops expired toasts; true when the list changed.
    @discardableResult
    public mutating func expire(now: TimeInterval) -> Bool {
        let before = all.count
        all.removeAll { $0.expires <= now }
        return all.count != before
    }
}
