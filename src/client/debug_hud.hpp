#pragma once

#include "xgshell/client/presentation.hpp"

#include <QRect>

class QPainter;

namespace xgshell::client {

// Draws a calm frosted corner pill for live connection and render diagnostics.
void paint_debug_hud(QPainter& painter, const QRect& bounds, const HudMetrics& metrics);

}  // namespace xgshell::client
