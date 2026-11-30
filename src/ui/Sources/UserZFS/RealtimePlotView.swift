// RealtimePlotView.swift — live line plot (copy of the Cetus apps' plot view).

import SwiftUI

// Qt-matched plot colors: QColor(16,185,129) and QColor(245,158,11)
extension Color {
    static let plotRead  = Color(red: 16.0/255, green: 185.0/255, blue: 129.0/255) // #10B981
    static let plotWrite = Color(red: 245.0/255, green: 158.0/255, blue: 11.0/255) // #F59E0B
}

// Exact Qt plot theme colors — must match realtime_plot_widget.cpp
private enum PlotTheme {
    static let background   = Color(red: 24/255, green: 24/255, blue: 30/255)    // QColor(24,24,30)
    static let gridLine     = Color(red: 50/255, green: 50/255, blue: 58/255)    // QColor(50,50,58)
    static let yAxisLabel   = Color(red: 140/255, green: 140/255, blue: 150/255) // QColor(140,140,150)
    static let titleColor   = Color(red: 220/255, green: 220/255, blue: 230/255) // QColor(220,220,230)
    static let borderColor  = Color(red: 60/255, green: 60/255, blue: 70/255)    // QColor(60,60,70)
}

/// A faithful SwiftUI port of the Qt RealtimePlotWidget.
/// All colors, grid style, fonts, and gradient fill match the Qt version exactly.
class RealtimePlotViewModel: ObservableObject {
    @Published var dataPoints: [Double] = []
    @Published var maxDataPoints: Int = 300
    @Published var yMin: Double = 0
    @Published var yMax: Double = 100
    @Published var autoScale: Bool = true
    @Published var peakValue: Double = 0

    let title: String
    let yAxisLabel: String
    let lineColor: Color

    init(title: String, yAxisLabel: String, lineColor: Color = .accentColor) {
        self.title = title
        self.yAxisLabel = yAxisLabel
        self.lineColor = lineColor
    }

    func addDataPoint(_ value: Double) {
        // Seed the first visible segment from zero so a new chart doesn't
        // appear to start mid-air at a large value.
        if dataPoints.isEmpty && abs(value) > .ulpOfOne {
            dataPoints.append(0)
        }
        dataPoints.append(value)
        while dataPoints.count > maxDataPoints {
            dataPoints.removeFirst()
        }
        // Track peak across the visible window
        peakValue = dataPoints.max() ?? 0
    }

    func setMaxDataPoints(_ count: Int) {
        maxDataPoints = count
    }

    func setYRange(_ minVal: Double, _ maxVal: Double) {
        yMin = minVal
        yMax = maxVal
        autoScale = false
    }

    func setAutoScale(_ enabled: Bool) {
        autoScale = enabled
    }

    func clear() {
        dataPoints.removeAll()
        peakValue = 0
    }

    func lastValue() -> Double {
        dataPoints.last ?? 0.0
    }
}

/// Real-time plot using Canvas. Exact 1:1 match of Qt's RealtimePlotWidget::paintEvent().
/// Uses .id(dataPoints.count) to force re-rendering on data updates.
struct RealtimePlotView: View {
    @ObservedObject var viewModel: RealtimePlotViewModel

    var body: some View {
        Canvas { context, size in
            drawPlot(context: context, size: size)
        }
        .id(viewModel.dataPoints.count)
        .clipped()
    }

    // MARK: - Drawing (matches Qt paintEvent exactly)

    private func drawPlot(context: GraphicsContext, size: CGSize) {
        let w = size.width
        let h = size.height

        // ── Background ──────────────────────────────────────────────────────
        // Qt: painter.fillRect(rect(), QColor(24, 24, 30));
        context.fill(Path(CGRect(origin: .zero, size: size)), with: .color(PlotTheme.background))

        // ── Margins ─────────────────────────────────────────────────────────
        // Qt: marginLeft=50, marginRight=10, marginTop=26, marginBottom=16
        let marginLeft: CGFloat   = 50
        let marginRight: CGFloat  = 10
        let marginTop: CGFloat    = 26
        let marginBottom: CGFloat = 16
        let plotArea = CGRect(
            x: marginLeft,
            y: marginTop,
            width: max(w - marginLeft - marginRight, 1),
            height: max(h - marginTop - marginBottom, 1)
        )

        // ── Auto-scale Y axis ───────────────────────────────────────────────
        var yMin = viewModel.yMin
        var yMax = viewModel.yMax
        if viewModel.autoScale {
            yMin = 0
            yMax = 0
            for v in viewModel.dataPoints { if v > yMax { yMax = v } }
            if yMax < 1.0 { yMax = 1.0 }
            yMax *= 1.15  // 15% headroom
        }
        let range = max(yMax - yMin, 1.0)

        // ── Grid lines (horizontal) ─────────────────────────────────────────
        // Qt: QPen(QColor(50,50,58), 1, Qt::DotLine)
        let numHGrid = 3
        let gridStyle = StrokeStyle(lineWidth: 1, dash: [2, 3])  // DotLine
        for i in 0...numHGrid {
            let y = plotArea.minY + plotArea.height * CGFloat(i) / CGFloat(numHGrid)
            var path = Path()
            path.move(to: CGPoint(x: plotArea.minX, y: y))
            path.addLine(to: CGPoint(x: plotArea.maxX, y: y))
            context.stroke(path, with: .color(PlotTheme.gridLine), style: gridStyle)
        }

        // ── Grid lines (vertical) ───────────────────────────────────────────
        let numVGrid = 6
        for i in 0...numVGrid {
            let x = plotArea.minX + plotArea.width * CGFloat(i) / CGFloat(numVGrid)
            var path = Path()
            path.move(to: CGPoint(x: x, y: plotArea.minY))
            path.addLine(to: CGPoint(x: x, y: plotArea.maxY))
            context.stroke(path, with: .color(PlotTheme.gridLine), style: gridStyle)
        }

        // ── Y-axis labels ───────────────────────────────────────────────────
        // Qt: 8pt font, QColor(140,140,150), AlignRight|AlignVCenter
        for i in 0...numHGrid {
            let y = plotArea.minY + plotArea.height * CGFloat(i) / CGFloat(numHGrid)
            let val = yMax - (yMax - yMin) * Double(i) / Double(numHGrid)
            let label = formatValue(val)

            let text = Text(label)
                .font(.system(size: 9))
                .foregroundColor(PlotTheme.yAxisLabel)

            context.draw(text, at: CGPoint(x: marginLeft - 4, y: y), anchor: .trailing)
        }

        // ── Title + current value ───────────────────────────────────────────
        // Qt: 10pt bold, QColor(220,220,230)
        let titleText = Text(viewModel.title)
            .font(.system(size: 11, weight: .bold))
            .foregroundColor(PlotTheme.titleColor)

        context.draw(
            titleText,
            at: CGPoint(x: plotArea.minX, y: plotArea.minY - 6),
            anchor: .bottomLeading
        )

        // Current value + peak top-right — e.g. "235 MB/s (peak 351 MB/s)"
        if !viewModel.dataPoints.isEmpty {
            let current = formatValue(viewModel.lastValue()) + " " + viewModel.yAxisLabel
            let peak = formatValue(viewModel.peakValue) + " " + viewModel.yAxisLabel
            let valueLabel = current + " (peak " + peak + ")"
            let valueText = Text(valueLabel)
                .font(.system(size: 11, weight: .bold))
                .foregroundColor(viewModel.lineColor)

            context.draw(
                valueText,
                at: CGPoint(x: plotArea.maxX, y: plotArea.minY - 6),
                anchor: .bottomTrailing
            )
        }

        // ── Draw series ─────────────────────────────────────────────────────
        if viewModel.dataPoints.count >= 2 {
            var linePath = Path()
            var fillPath = Path()
            let maxLineY = max(plotArea.minY, plotArea.maxY - 1)

            for (i, dataValue) in viewModel.dataPoints.enumerated() {
                let x = plotArea.minX + plotArea.width * CGFloat(i) / CGFloat(max(viewModel.maxDataPoints - 1, 1))
                let normalizedY = (dataValue - yMin) / range
                var y = plotArea.maxY - normalizedY * plotArea.height
                // Keep a flat zero-value series visible instead of hiding it under the border.
                y = min(max(y, plotArea.minY), maxLineY)

                if i == 0 {
                    linePath.move(to: CGPoint(x: x, y: y))
                    fillPath.move(to: CGPoint(x: x, y: plotArea.maxY))
                    fillPath.addLine(to: CGPoint(x: x, y: y))
                } else {
                    linePath.addLine(to: CGPoint(x: x, y: y))
                    fillPath.addLine(to: CGPoint(x: x, y: y))
                }
            }

            // Close fill path
            let lastX = plotArea.minX + plotArea.width * CGFloat(viewModel.dataPoints.count - 1)
                / CGFloat(max(viewModel.maxDataPoints - 1, 1))
            fillPath.addLine(to: CGPoint(x: lastX, y: plotArea.maxY))
            fillPath.closeSubpath()

            // Gradient fill — Qt: QLinearGradient, lineColor alpha 50→5
            context.drawLayer { layerCtx in
                layerCtx.clip(to: fillPath)
                let gradientRect = CGRect(
                    x: plotArea.minX, y: plotArea.minY,
                    width: plotArea.width, height: plotArea.height
                )
                let gradient = Gradient(colors: [
                    viewModel.lineColor.opacity(50.0 / 255.0),
                    viewModel.lineColor.opacity(5.0 / 255.0)
                ])
                layerCtx.fill(
                    Path(gradientRect),
                    with: .linearGradient(
                        gradient,
                        startPoint: CGPoint(x: 0, y: plotArea.minY),
                        endPoint: CGPoint(x: 0, y: plotArea.maxY)
                    )
                )
            }

            // Line — Qt: QPen(m_lineColor, 2), antialiased
            context.stroke(linePath, with: .color(viewModel.lineColor), lineWidth: 2)
        }

        // ── Plot border ─────────────────────────────────────────────────────
        // Qt: QPen(QColor(60,60,70), 1), solid line
        var borderPath = Path()
        borderPath.addRect(plotArea)
        context.stroke(borderPath, with: .color(PlotTheme.borderColor), lineWidth: 1)
    }

    // ── Value formatting (matches Qt formatValue exactly) ───────────────────
    private func formatValue(_ val: Double) -> String {
        if val >= 1_000_000 {
            return String(format: "%.1fM", val / 1_000_000)
        } else if val >= 10_000 {
            return String(format: "%.0fK", val / 1_000)
        } else if val >= 1_000 {
            return String(format: "%.1fK", val / 1_000)
        } else if val >= 10 {
            return String(format: "%.0f", val)
        } else {
            return String(format: "%.2f", val)
        }
    }
}

#Preview {
    let vm = RealtimePlotViewModel(title: "Read IOPS", yAxisLabel: "ops/s", lineColor: .plotRead)
    for i in 0..<100 {
        vm.dataPoints.append(max(0, Double(i) * 10.0 * sin(Double(i) * 0.1)))
    }
    return RealtimePlotView(viewModel: vm)
        .frame(width: 400, height: 200)
}
