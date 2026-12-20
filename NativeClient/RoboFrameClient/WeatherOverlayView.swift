import RoboFrameKit
import SwiftUI

/// The weather widget over the slideshow, top left. Built from the shared
/// `RoboFrameWeatherCard` model so layout, density tiers, labels, wind
/// conversion and precipitation formatting match swift-kiosk and the web kiosk.
struct WeatherOverlayView: View {
    let weather: RoboFrameWeather
    var scale: Double = 1

    private static let rainColor = Color(red: 110 / 255, green: 198 / 255, blue: 1)
    private static let cardBackground = Color.black.opacity(0.68)
    private static let cardBorder = Color.white.opacity(0.14)
    private static let tileBackground = Color.white.opacity(0.09)
    private static let primaryText = Color(red: 222 / 255, green: 222 / 255, blue: 222 / 255)
    private static let dimText = Color(red: 154 / 255, green: 154 / 255, blue: 154 / 255)

    var body: some View {
        GeometryReader { proxy in
            let density = RoboFrameWeatherCard.Density.forSize(
                width: proxy.size.width,
                height: proxy.size.height
            )
            let model = RoboFrameWeatherCard.build(from: weather, density: density)
            VStack {
                HStack {
                    card(model)
                    Spacer()
                }
                Spacer()
            }
            .allowsHitTesting(false)
        }
    }

    private func card(_ model: RoboFrameWeatherCard) -> some View {
        let tiled = model.showsTiles
        let s = scale
        let gap = (tiled ? 8 : 12) * s
        let radius = (tiled ? 14 : 12) * s

        return VStack(alignment: .leading, spacing: (tiled ? 12 : 14) * s) {
            // Current conditions header.
            HStack(spacing: (tiled ? 12 : 14) * s) {
                Image(systemName: model.isAvailable ? RoboFrameWeather.symbol(model.condition) : "exclamationmark.triangle.fill")
                    .symbolRenderingMode(.multicolor)
                    .font(.system(size: (tiled ? 46 : 54) * s))
                    .accessibilityHidden(true)
                Text(model.temperature)
                    .font(.system(size: (tiled ? 46 : 54) * s, weight: .light, design: .rounded))
                    .foregroundStyle(Self.primaryText)
                VStack(alignment: .leading, spacing: 2 * s) {
                    Text(model.title)
                        .font(.system(size: (tiled ? 22 : 24) * s, weight: .medium))
                        .foregroundStyle(Self.primaryText)
                    if let feelsLike = model.feelsLike {
                        Text(feelsLike)
                            .font(.system(size: (tiled ? 16 : 18) * s))
                            .foregroundStyle(Self.dimText)
                    }
                }
            }

            // Measurement tiles (medium & detailed), three to a row.
            if !model.metrics.isEmpty {
                let columns = Array(repeating: GridItem(.flexible(), spacing: gap), count: 3)
                LazyVGrid(columns: columns, spacing: gap) {
                    ForEach(model.metrics) { metric in
                        metricTile(metric, scale: s)
                    }
                }
            }

            // Forecast rows.
            if !model.rows.isEmpty {
                if !tiled {
                    Rectangle()
                        .fill(Self.cardBorder)
                        .frame(height: 1)
                }
                VStack(alignment: .leading, spacing: gap) {
                    ForEach(model.rows) { row in
                        HStack(spacing: gap) {
                            ForEach(row.cells) { cell in
                                forecastCell(cell, tiled: tiled, scale: s)
                            }
                        }
                    }
                }
            }
        }
        .padding(.horizontal, (tiled ? 20 : 22) * s)
        .padding(.vertical, (tiled ? 16 : 18) * s)
        .background(
            RoundedRectangle(cornerRadius: radius)
                .fill(Self.cardBackground)
                .overlay(
                    RoundedRectangle(cornerRadius: radius)
                        .strokeBorder(Self.cardBorder, lineWidth: 1)
                )
        )
        .fixedSize(horizontal: true, vertical: true)
        .padding(16)
        .accessibilityElement(children: .combine)
    }

    private func metricTile(_ metric: RoboFrameWeatherCard.Metric, scale s: Double) -> some View {
        VStack(alignment: .leading, spacing: 2 * s) {
            HStack(spacing: 4 * s) {
                Image(systemName: metric.symbol)
                    .font(.system(size: 13 * s))
                    .foregroundStyle(Self.dimText)
                    .accessibilityHidden(true)
                Text(metric.label)
                    .font(.system(size: 14 * s))
                    .foregroundStyle(Self.dimText)
                    .lineLimit(1)
            }
            Text(metric.value)
                .font(.system(size: 20 * s, weight: .semibold))
                .foregroundStyle(Self.primaryText)
                .lineLimit(1)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(.horizontal, 10 * s)
        .padding(.vertical, 8 * s)
        .background(RoundedRectangle(cornerRadius: 9 * s).fill(Self.tileBackground))
    }

    private func forecastCell(_ cell: RoboFrameWeatherCard.Cell, tiled: Bool, scale s: Double) -> some View {
        let content = VStack(spacing: 2 * s) {
            Text(cell.label)
                .font(.system(size: (tiled ? 15 : 17) * s))
                .foregroundStyle(Self.dimText)
                .lineLimit(1)
            Image(systemName: RoboFrameWeather.symbol(cell.condition))
                .symbolRenderingMode(.multicolor)
                .font(.system(size: (tiled ? 24 : 28) * s))
                .padding(.vertical, 1 * s)
                .accessibilityLabel(RoboFrameWeather.title(cell.condition))
            Text(cell.temperature)
                .font(.system(size: (tiled ? 20 : 22) * s, weight: .medium))
                .foregroundStyle(Self.primaryText)
                .lineLimit(1)
            if let low = cell.low {
                Text(low)
                    .font(.system(size: (tiled ? 15 : 17) * s))
                    .foregroundStyle(Self.dimText)
                    .lineLimit(1)
            }
            if let rain = cell.rain {
                Text(rain)
                    .font(.system(size: (tiled ? 14 : 16) * s, weight: .medium))
                    .foregroundStyle(Self.rainColor)
                    .lineLimit(1)
            }
            if let precipitation = cell.precipitation {
                Text(precipitation)
                    .font(.system(size: (tiled ? 13 : 15) * s))
                    .foregroundStyle(Self.rainColor)
                    .lineLimit(1)
            }
        }
        .frame(minWidth: (tiled ? 58 : 64) * s, maxWidth: .infinity)

        return Group {
            if tiled {
                content
                    .padding(.horizontal, 6 * s)
                    .padding(.vertical, 7 * s)
                    .background(RoundedRectangle(cornerRadius: 9 * s).fill(Self.tileBackground))
            } else {
                content
            }
        }
    }
}
