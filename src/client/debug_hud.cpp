#include "client/debug_hud.hpp"

#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QPen>
#include <QString>

#include <algorithm>
#include <cstdio>

namespace xgshell::client {
namespace {

QColor status_dot_color(const HudMetrics& m) {
    if (m.health == TrayStatus::Error || m.ping_ms >= 150.0) return QColor(231, 76, 60);
    if (m.health == TrayStatus::Reconnecting || m.health == TrayStatus::Connecting || m.ping_ms >= 40.0) {
        return QColor(243, 156, 18);
    }
    return QColor(46, 204, 113);
}

QString format_hud_text(const HudMetrics& m) {
    char buf[128]{};
    const char* rend = m.renderer.empty() ? "CPU" : m.renderer.c_str();
    if (m.ping_ms >= 0.0) {
        std::snprintf(buf, sizeof(buf), "%s  |  %.0f ms  |  %.0f/s  |  %.2f ms draw  |  %.0f KiB/s",
                      rend, m.ping_ms, m.updates_per_sec, m.frame_ms, m.rx_kib_s);
    } else {
        std::snprintf(buf, sizeof(buf), "%s  |  %.0f/s  |  %.2f ms draw  |  %.0f KiB/s",
                      rend, m.updates_per_sec, m.frame_ms, m.rx_kib_s);
    }
    return QString::fromUtf8(buf);
}

}  // namespace

void paint_debug_hud(QPainter& painter, const QRect& bounds, const HudMetrics& metrics) {
    if (bounds.width() < 160 || bounds.height() < 48) return;
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);

    QFont font = painter.font();
    font.setPointSize(9);
    font.setWeight(QFont::Medium);
    painter.setFont(font);

    const QString text = format_hud_text(metrics);
    const QFontMetrics fm(font);
    const int dot = 8;
    const int pad_x = 11;
    const int pad_y = 6;
    const int gap = 8;
    const int pill_w = std::min(bounds.width() - 24, pad_x * 2 + dot + gap + fm.horizontalAdvance(text));
    const int pill_h = fm.height() + pad_y * 2;
    const QRect pill(bounds.right() - pill_w - 12, bounds.top() + 12, pill_w, pill_h);

    painter.setPen(QPen(QColor(255, 255, 255, 42), 1.0));
    painter.setBrush(QColor(18, 22, 30, 212));
    painter.drawRoundedRect(pill, 9.0, 9.0);

    const int dot_x = pill.left() + pad_x;
    const int dot_y = pill.top() + (pill.height() - dot) / 2;
    painter.setPen(Qt::NoPen);
    painter.setBrush(status_dot_color(metrics));
    painter.drawEllipse(dot_x, dot_y, dot, dot);

    painter.setPen(QColor(238, 242, 248));
    const QRect text_rect(dot_x + dot + gap, pill.top(), pill.right() - (dot_x + dot + gap) - pad_x + 2, pill.height());
    painter.drawText(text_rect, Qt::AlignVCenter | Qt::AlignLeft, text);
    painter.restore();
}

}  // namespace xgshell::client
