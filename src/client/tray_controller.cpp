#include "client/tray_controller.hpp"

#include <QAction>
#include <QColor>
#include <QIcon>
#include <QMenu>
#include <QPainter>
#include <QPixmap>
#include <QString>
#include <QSystemTrayIcon>

#include <utility>

namespace xgshell::client {
namespace {

QColor dot_color(TrayStatus status) {
    switch (status) {
    case TrayStatus::Connecting: return QColor(245, 194, 17);
    case TrayStatus::Connected: return QColor(46, 204, 113);
    case TrayStatus::Reconnecting: return QColor(243, 156, 18);
    case TrayStatus::Error: return QColor(231, 76, 60);
    }
    return QColor(149, 165, 166);
}

QString status_label(TrayStatus status) {
    switch (status) {
    case TrayStatus::Connecting: return QStringLiteral("XGshell: Connecting");
    case TrayStatus::Connected: return QStringLiteral("XGshell: Connected");
    case TrayStatus::Reconnecting: return QStringLiteral("XGshell: Reconnecting");
    case TrayStatus::Error: return QStringLiteral("XGshell: Disconnected");
    }
    return QStringLiteral("XGshell");
}

QIcon make_tray_icon(TrayStatus status) {
    QPixmap pixmap(32, 32);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(28, 34, 45));
    painter.drawRoundedRect(2, 2, 28, 28, 7, 7);
    painter.setPen(QPen(QColor(235, 240, 248), 2.5));
    painter.drawLine(8, 10, 18, 22);
    painter.drawLine(18, 10, 8, 22);
    painter.setPen(QPen(QColor(28, 34, 45), 1.5));
    painter.setBrush(dot_color(status));
    painter.drawEllipse(20, 20, 10, 10);
    return QIcon(pixmap);
}

}  // namespace

struct TrayController::Impl {
    std::unique_ptr<QSystemTrayIcon> tray;
    std::unique_ptr<QMenu> menu;
    QAction* status_action = nullptr;
    QAction* audio_mute_action = nullptr;
    QAction* mic_mute_action = nullptr;
    QAction* scale_stretch_action = nullptr;
    QAction* hud_action = nullptr;
    QAction* reconnect_action = nullptr;
    QAction* refresh_action = nullptr;
    QAction* stats_action = nullptr;
    QAction* quit_action = nullptr;
    TrayCallbacks callbacks;
    TrayStatus status = TrayStatus::Connecting;
};

TrayController::TrayController(bool has_audio, bool has_mic, bool stretch_mode, bool hud_visible)
    : impl_(std::make_unique<Impl>()) {
    if (!QSystemTrayIcon::isSystemTrayAvailable()) return;
    impl_->menu = std::make_unique<QMenu>();
    impl_->status_action = impl_->menu->addAction(status_label(TrayStatus::Connecting));
    impl_->status_action->setEnabled(false);
    impl_->menu->addSeparator();

    if (has_audio) {
        impl_->audio_mute_action = impl_->menu->addAction(QStringLiteral("Mute app audio"));
        impl_->audio_mute_action->setCheckable(true);
        QObject::connect(impl_->audio_mute_action, &QAction::toggled, [this](bool muted) {
            if (impl_->callbacks.on_audio_mute) impl_->callbacks.on_audio_mute(muted);
        });
    }
    if (has_mic) {
        impl_->mic_mute_action = impl_->menu->addAction(QStringLiteral("Mute microphone"));
        impl_->mic_mute_action->setCheckable(true);
        QObject::connect(impl_->mic_mute_action, &QAction::toggled, [this](bool muted) {
            if (impl_->callbacks.on_mic_mute) impl_->callbacks.on_mic_mute(muted);
        });
    }
    impl_->scale_stretch_action = impl_->menu->addAction(QStringLiteral("Zoom to fit window"));
    impl_->scale_stretch_action->setCheckable(true);
    impl_->scale_stretch_action->setChecked(stretch_mode);
    QObject::connect(impl_->scale_stretch_action, &QAction::toggled, [this](bool stretch) {
        if (impl_->callbacks.on_scale_stretch) impl_->callbacks.on_scale_stretch(stretch);
    });
    impl_->hud_action = impl_->menu->addAction(QStringLiteral("Show debug HUD"));
    impl_->hud_action->setCheckable(true);
    impl_->hud_action->setChecked(hud_visible);
    QObject::connect(impl_->hud_action, &QAction::toggled, [this](bool visible) {
        if (impl_->callbacks.on_hud_toggle) impl_->callbacks.on_hud_toggle(visible);
    });
    impl_->menu->addSeparator();

    impl_->reconnect_action = impl_->menu->addAction(QStringLiteral("Reconnect now"));
    QObject::connect(impl_->reconnect_action, &QAction::triggered, [this] {
        if (impl_->callbacks.on_reconnect) impl_->callbacks.on_reconnect();
    });
    impl_->refresh_action = impl_->menu->addAction(QStringLiteral("Refresh screen"));
    QObject::connect(impl_->refresh_action, &QAction::triggered, [this] {
        if (impl_->callbacks.on_refresh) impl_->callbacks.on_refresh();
    });
    impl_->stats_action = impl_->menu->addAction(QStringLiteral("Session details"));
    QObject::connect(impl_->stats_action, &QAction::triggered, [this] {
        if (!impl_->tray) return;
        const std::string text = impl_->callbacks.stats_text ? impl_->callbacks.stats_text() : "Session active";
        impl_->tray->showMessage(QStringLiteral("XGshell"), QString::fromStdString(text),
                                 QSystemTrayIcon::Information, 4000);
    });
    impl_->menu->addSeparator();
    impl_->quit_action = impl_->menu->addAction(QStringLiteral("Quit session"));
    QObject::connect(impl_->quit_action, &QAction::triggered, [this] {
        if (impl_->callbacks.on_quit) impl_->callbacks.on_quit();
    });

    impl_->tray = std::make_unique<QSystemTrayIcon>(make_tray_icon(TrayStatus::Connecting));
    impl_->tray->setToolTip(status_label(TrayStatus::Connecting));
    impl_->tray->setContextMenu(impl_->menu.get());
    impl_->tray->show();
}

TrayController::~TrayController() {
    if (impl_ && impl_->tray) impl_->tray->hide();
}

bool TrayController::active() const noexcept {
    return impl_ && impl_->tray != nullptr;
}

void TrayController::set_callbacks(TrayCallbacks callbacks) {
    if (!impl_) return;
    impl_->callbacks = std::move(callbacks);
}

void TrayController::set_status(TrayStatus status, std::string_view detail) {
    if (!impl_ || !impl_->tray) return;
    impl_->status = status;
    QString title = status_label(status);
    if (!detail.empty()) {
        title += QStringLiteral(" - ");
        title += QString::fromUtf8(detail.data(), static_cast<qsizetype>(detail.size()));
    }
    impl_->status_action->setText(title);
    impl_->tray->setIcon(make_tray_icon(status));
    impl_->tray->setToolTip(title);
}

void TrayController::set_scale_stretch(bool stretch) {
    if (!impl_ || !impl_->scale_stretch_action) return;
    if (impl_->scale_stretch_action->isChecked() != stretch) {
        const bool old = impl_->scale_stretch_action->blockSignals(true);
        impl_->scale_stretch_action->setChecked(stretch);
        impl_->scale_stretch_action->blockSignals(old);
    }
}

void TrayController::set_hud_visible(bool visible) {
    if (!impl_ || !impl_->hud_action) return;
    if (impl_->hud_action->isChecked() != visible) {
        const bool old = impl_->hud_action->blockSignals(true);
        impl_->hud_action->setChecked(visible);
        impl_->hud_action->blockSignals(old);
    }
}

}  // namespace xgshell::client
