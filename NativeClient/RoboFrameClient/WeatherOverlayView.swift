import RoboFrameKit
import SwiftUI

/// The weather widget over the slideshow, top left: conditions, feels-like and
/// the next few forecast rows (hourly, else daily). It follows the server's
/// `weather` frame, so the layout mirrors Spatial Home's weather panel in
/// miniature and the other frontends' widgets.
struct WeatherOverlayView: View {
    let weather: RoboFrameWeather
    var scale: Double = 1
    private static let cells = 5

    var body: some View {
        VStack {
            HStack {
                card
                Spacer()
            }
            Spacer()
        }
    }

    private var card: some View {
        VStack(alignment: .leading, spacing: 10 * scale) {
            HStack(spacing: 14 * scale) {
                Image(systemName: weather.isAvailable ? RoboFrameWeather.symbol(weather.condition) : "exclamationmark.triangle.fill")
                    .symbolRenderingMode(.multicolor)
                    .font(.system(size: 40 * scale))
                    .accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 2) {
                    Text(weather.isAvailable ? weather.formatted(weather.temperature) : "—")
                        .font(.system(size: 40 * scale, weight: .light, design: .rounded))
                    Text(weather.isAvailable ? RoboFrameWeather.title(weather.condition) : "Weather unavailable")
                        .font(.system(size: 16 * scale))
                    if weather.isAvailable, weather.apparentTemperature != nil {
                        Text("Feels like \(weather.formatted(weather.apparentTemperature))")
                            .font(.system(size: 13 * scale))
                            .foregroundStyle(.white.opacity(0.65))
                    }
                }
            }
            let (rows, isHourly) = weather.compactForecast
            if weather.isAvailable, !rows.isEmpty {
                HStack(spacing: 12 * scale) {
                    ForEach(Array(rows.prefix(Self.cells))) { row in
                        cell(row, isHourly: isHourly)
                    }
                }
            }
        }
        .foregroundStyle(.white)
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
        .background(RoundedRectangle(cornerRadius: 12).fill(Color.black.opacity(0.7)))
        .padding(16)
        .accessibilityElement(children: .combine)
    }

    private func cell(_ row: RoboFrameWeather.Forecast, isHourly: Bool) -> some View {
        VStack(spacing: 3 * scale) {
            Text(row.date, format: isHourly ? .dateTime.hour() : .dateTime.weekday(.abbreviated))
                .font(.system(size: 11 * scale))
                .foregroundStyle(.white.opacity(0.65))
            Image(systemName: RoboFrameWeather.symbol(row.condition))
                .symbolRenderingMode(.multicolor)
                .font(.system(size: 18 * scale))
                .accessibilityLabel(RoboFrameWeather.title(row.condition))
            Text(weather.formatted(row.temperature, unit: "°"))
                .font(.system(size: 14 * scale, weight: .medium))
            if let low = row.low {
                Text(weather.formatted(low, unit: "°"))
                    .font(.system(size: 11 * scale))
                    .foregroundStyle(.white.opacity(0.65))
            }
            if let chance = row.rainChance, chance >= 20 {
                Text("\(Int(chance.rounded()))%")
                    .font(.system(size: 11 * scale))
                    .foregroundStyle(.cyan)
            }
        }
        .frame(minWidth: 40 * scale)
    }
}
