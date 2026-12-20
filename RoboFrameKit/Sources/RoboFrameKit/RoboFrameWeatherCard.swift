import Foundation
#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// The shared weather card model used by both Swift frontends (swift-kiosk and
/// NativeClient) so layout, density tiers, labels, wind conversion and
/// precipitation formatting stay consistent with the web kiosk.
public struct RoboFrameWeatherCard: Equatable, Sendable {
    public enum Density: String, Equatable, Sendable {
        /// Small screens or narrow windows: conditions plus one compact forecast row.
        case compact
        /// Medium screens or tablets: conditions, measurement tiles, one forecast row.
        case medium
        /// Large displays (e.g. 1920x1080): conditions, measurement tiles, hourly and daily rows.
        case detailed

        /// Picks a density tier from the viewport's logical/pixel dimensions.
        public static func forSize(width: Double, height: Double) -> Density {
            if width >= 1100 && height >= 720 { return .detailed }
            if width >= 640 && height >= 520 { return .medium }
            return .compact
        }

        public var forecastCells: Int {
            switch self {
            case .compact: 5
            case .medium: 5
            case .detailed: 6
            }
        }
    }

    public struct Cell: Equatable, Sendable, Identifiable {
        public var id: Date
        public var label: String
        public var condition: String
        public var icon: String
        public var temperature: String
        public var low: String?
        /// Probability of precipitation, shown from 20 % up.
        public var rain: String?
        /// Precipitation amount (e.g. "1.2mm"), shown when > 0.
        public var precipitation: String?

        public init(id: Date, label: String, condition: String, icon: String, temperature: String,
                    low: String? = nil, rain: String? = nil, precipitation: String? = nil) {
            self.id = id
            self.label = label
            self.condition = condition
            self.icon = icon
            self.temperature = temperature
            self.low = low
            self.rain = rain
            self.precipitation = precipitation
        }
    }

    public struct Metric: Equatable, Sendable, Identifiable {
        public var id: String { label }
        public var icon: String
        public var symbol: String
        public var label: String
        public var value: String

        public init(icon: String, symbol: String, label: String, value: String) {
            self.icon = icon
            self.symbol = symbol
            self.label = label
            self.value = value
        }
    }

    public struct Row: Equatable, Sendable, Identifiable {
        public var id: String { isHourly ? "hourly" : "daily" }
        public var isHourly: Bool
        public var cells: [Cell]

        public init(isHourly: Bool, cells: [Cell]) {
            self.isHourly = isHourly
            self.cells = cells
        }
    }

    public var density: Density
    public var isAvailable: Bool
    public var condition: String
    public var icon: String
    public var temperature: String
    public var title: String
    public var feelsLike: String?
    public var metrics: [Metric]
    public var rows: [Row]

    public var isDetailed: Bool { density == .detailed }
    public var showsTiles: Bool { density != .compact }

    public init(density: Density, isAvailable: Bool, condition: String, icon: String, temperature: String,
                title: String, feelsLike: String?, metrics: [Metric], rows: [Row]) {
        self.density = density
        self.isAvailable = isAvailable
        self.condition = condition
        self.icon = icon
        self.temperature = temperature
        self.title = title
        self.feelsLike = feelsLike
        self.metrics = metrics
        self.rows = rows
    }

    public static func build(from weather: RoboFrameWeather, density: Density, now: Date = Date()) -> RoboFrameWeatherCard {
        guard weather.isAvailable else {
            return RoboFrameWeatherCard(
                density: density, isAvailable: false, condition: "unknown", icon: "❗",
                temperature: "—", title: "Weather unavailable", feelsLike: nil, metrics: [], rows: []
            )
        }
        let today = localDateParts(now).date
        let precipUnit = weather.units.precipitation.trimmingCharacters(in: .whitespaces)
        func cells(_ list: [RoboFrameWeather.Forecast], hourly: Bool, count: Int) -> [Cell] {
            list.prefix(count).map { row in
                let label: String
                if hourly {
                    let parts = localDateParts(row.date)
                    label = String(parts.time.prefix(2)) + ":00"
                } else {
                    let parts = localDateParts(row.date)
                    label = parts.date == today ? "Today" : String(parts.date.prefix(3))
                }
                return Cell(
                    id: row.date,
                    label: label,
                    condition: row.condition,
                    icon: RoboFrameWeather.emoji(row.condition),
                    temperature: weather.formatted(row.temperature, unit: "°"),
                    low: hourly ? nil : row.low.map { weather.formatted($0, unit: "°") },
                    rain: row.rainChance.flatMap { $0 >= 20 ? "\(Int($0.rounded()))%" : nil },
                    precipitation: formatPrecipitation(row.precipitation, unit: precipUnit)
                )
            }
        }
        let rows: [Row]
        switch density {
        case .detailed:
            rows = [
                Row(isHourly: true, cells: cells(weather.hourly, hourly: true, count: density.forecastCells)),
                Row(isHourly: false, cells: cells(weather.daily, hourly: false, count: density.forecastCells)),
            ].filter { !$0.cells.isEmpty }
        case .compact, .medium:
            let (forecast, isHourly) = weather.compactForecast
            rows = [Row(isHourly: isHourly, cells: cells(forecast, hourly: isHourly, count: density.forecastCells))]
                .filter { !$0.cells.isEmpty }
        }
        return RoboFrameWeatherCard(
            density: density,
            isAvailable: true,
            condition: weather.condition,
            icon: RoboFrameWeather.emoji(weather.condition),
            temperature: weather.formatted(weather.temperature),
            title: RoboFrameWeather.title(weather.condition),
            feelsLike: weather.apparentTemperature.map { "Feels like \(weather.formatted($0))" },
            metrics: density == .compact ? [] : metrics(from: weather),
            rows: rows
        )
    }

    private static func metrics(from weather: RoboFrameWeather) -> [Metric] {
        let units = weather.units
        let all: [(String, String, String, Double?, String, Bool)] = [
            ("💧", "humidity.fill", "Humidity", weather.humidity, "%", true),
            ("💨", "wind", "Wind", weather.windSpeed.map { metersPerSecond($0, from: units.windSpeed) }, " m/s", false),
            ("🌬️", "wind.snow", "Gusts", weather.windGustSpeed.map { metersPerSecond($0, from: units.windSpeed) }, " m/s", false),
            ("🔆", "sun.max.fill", "UV index", weather.uvIndex, "", false),
            ("🌀", "gauge.with.dots.needle.33percent", "Pressure", weather.pressure, suffix(units.pressure), true),
            ("👁️", "eye.fill", "Visibility", weather.visibility, suffix(units.visibility), false),
        ]
        return all.compactMap { icon, symbol, label, value, unit, whole in
            guard let value, value.isFinite else { return nil }
            let formatted = whole ? String(Int(value.rounded())) : formatNumber(value)
            return Metric(icon: icon, symbol: symbol, label: label, value: formatted + unit)
        }
    }

    /// A wind speed in m/s, whatever unit the entity reports. An unknown unit
    /// is taken to be m/s already.
    public static func metersPerSecond(_ value: Double, from unit: String) -> Double {
        let factors: [String: Double] = [
            "m/s": 1, "km/h": 1 / 3.6, "kmh": 1 / 3.6, "mph": 0.44704, "kn": 1852 / 3600, "kt": 1852 / 3600,
            "ft/s": 0.3048, "in/s": 0.0254, "cm/s": 0.01, "mm/s": 0.001,
        ]
        return value * (factors[unit.trimmingCharacters(in: .whitespaces).lowercased()] ?? 1)
    }

    /// At most one decimal, none when it would be `.0`.
    public static func formatNumber(_ value: Double) -> String {
        let tenths = (value * 10).rounded()
        if tenths.truncatingRemainder(dividingBy: 10) == 0 {
            return String(Int(tenths / 10))
        }
        return String(tenths / 10)
    }

    /// Precipitation amount rounded to one decimal, omitted when zero or missing.
    public static func formatPrecipitation(_ value: Double?, unit: String) -> String? {
        guard let value, value.isFinite, value > 0 else { return nil }
        let tenths = (value * 10).rounded()
        guard tenths > 0 else { return nil }
        return formatNumber(tenths / 10) + unit
    }

    private static func suffix(_ unit: String) -> String { unit.isEmpty ? "" : " " + unit }

    private static func localDateParts(_ date: Date) -> (time: String, date: String) {
        var seconds = time_t(date.timeIntervalSince1970)
        var parts = tm()
        localtime_r(&seconds, &parts)
        return (formatTime("%H:%M", parts), formatTime("%a, %b %-d", parts))
    }

    private static func formatTime(_ pattern: String, _ parts: tm) -> String {
        var parts = parts
        var buffer = [CChar](repeating: 0, count: 64)
        let count = strftime(&buffer, buffer.count, pattern, &parts)
        return String(decoding: buffer.prefix(count).map { UInt8(bitPattern: $0) }, as: UTF8.self)
    }
}
