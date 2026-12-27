#include "xgshell/client/presentation.hpp"
#include "client/debug_hud.hpp"
#include "client/gpu_canvas.hpp"
#include "client/tray_controller.hpp"

#include <QApplication>
#include <QMenu>
#include <QPointer>
#include <QRegion>
#include <QScreen>
#include <QShortcut>
#include <QTimer>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QCloseEvent>
#include <QImage>
#include <QPainter>
#include <QPen>
#include <QThread>
#include <QVariant>
#include <QWidget>
#include <QWindow>
#include <QtGlobal>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <utility>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

namespace xgshell::client {
namespace {

bool supported_platform() {
    const auto name = QGuiApplication::platformName();
    return name == QStringLiteral("xcb") || name.startsWith(QStringLiteral("wayland"));
}

bool is_wayland_platform() {
    return QGuiApplication::platformName().startsWith(QStringLiteral("wayland"));
}

bool gui_owner() {
    auto* app = qobject_cast<QApplication*>(QCoreApplication::instance());
    return app && QThread::currentThread() == app->thread();
}

bool ordinary(SurfaceRole role) {
    return role == SurfaceRole::Normal || role == SurfaceRole::Dialog || role == SurfaceRole::Tool;
}

Qt::WindowFlags flags(SurfaceRole role) {
    switch (role) {
    case SurfaceRole::Normal: return Qt::Window;
    case SurfaceRole::Dialog: return Qt::Dialog;
    case SurfaceRole::Tool: return Qt::Tool;
    case SurfaceRole::Popup:
        return Qt::Tool | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus | Qt::WindowStaysOnTopHint;
    case SurfaceRole::Tooltip:
        return Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus |
               Qt::WindowTransparentForInput | Qt::WindowStaysOnTopHint;
    case SurfaceRole::Splash:
        return Qt::Tool | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus;
    }
    return Qt::Window;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
__attribute__((target("avx2")))
void rgb24_row_to_rgb32_avx2(const unsigned char* src, unsigned char* dst, unsigned width) noexcept {
    const __m256i mask = _mm256_setr_epi8(
        2, 1, 0, -1, 5, 4, 3, -1, 8, 7, 6, -1, 11, 10, 9, -1,
        2, 1, 0, -1, 5, 4, 3, -1, 8, 7, 6, -1, 11, 10, 9, -1);
    const __m256i alpha = _mm256_set1_epi32(static_cast<int>(0xFF000000U));
    unsigned x = 0;
    // True 256-bit AVX2 unpack: 16 RGB24 pixels -> 64 RGBA/RGB32 bytes per iteration.
    for (; x + 18 <= width; x += 16, src += 48, dst += 64) {
        __m128i a0, a1, b0, b1;
        std::memcpy(&a0, src, 16);
        std::memcpy(&a1, src + 12, 16);
        std::memcpy(&b0, src + 24, 16);
        std::memcpy(&b1, src + 36, 16);
        const __m256i v0 = _mm256_inserti128_si256(_mm256_castsi128_si256(a0), a1, 1);
        const __m256i v1 = _mm256_inserti128_si256(_mm256_castsi128_si256(b0), b1, 1);
        const __m256i o0 = _mm256_or_si256(_mm256_shuffle_epi8(v0, mask), alpha);
        const __m256i o1 = _mm256_or_si256(_mm256_shuffle_epi8(v1, mask), alpha);
        std::memcpy(dst, &o0, 32);
        std::memcpy(dst + 32, &o1, 32);
    }
    for (; x < width; ++x, src += 3, dst += 4) {
        const QRgb px = qRgb(src[0], src[1], src[2]);
        std::memcpy(dst, &px, 4);
    }
}

__attribute__((target("ssse3")))
void rgb24_row_to_rgb32_ssse3(const unsigned char* src, unsigned char* dst, unsigned width) noexcept {
    const __m128i mask = _mm_setr_epi8(2, 1, 0, -1, 5, 4, 3, -1, 8, 7, 6, -1, 11, 10, 9, -1);
    const __m128i alpha = _mm_set1_epi32(static_cast<int>(0xFF000000U));
    unsigned x = 0;
    // Keep 16-byte loads strictly inside the 3-byte-per-pixel input row.
    for (; x + 6 <= width; x += 4, src += 12, dst += 16) {
        __m128i v;
        std::memcpy(&v, src, 16);
        const __m128i out = _mm_or_si128(_mm_shuffle_epi8(v, mask), alpha);
        std::memcpy(dst, &out, 16);
    }
    for (; x < width; ++x, src += 3, dst += 4) {
        const QRgb px = qRgb(src[0], src[1], src[2]);
        std::memcpy(dst, &px, 4);
    }
}

__attribute__((target("avx2")))
void rgba32_row_to_argb32_avx2(const unsigned char* src, unsigned char* dst, unsigned width) noexcept {
    const __m256i mask = _mm256_setr_epi8(
        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    unsigned x = 0;
    for (; x + 8 <= width; x += 8, src += 32, dst += 32) {
        __m256i v;
        std::memcpy(&v, src, 32);
        const __m256i out = _mm256_shuffle_epi8(v, mask);
        std::memcpy(dst, &out, 32);
    }
    for (; x < width; ++x, src += 4, dst += 4) {
        dst[0] = src[2];
        dst[1] = src[1];
        dst[2] = src[0];
        dst[3] = src[3];
    }
}

__attribute__((target("ssse3")))
void rgba32_row_to_argb32_ssse3(const unsigned char* src, unsigned char* dst, unsigned width) noexcept {
    const __m128i mask = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    unsigned x = 0;
    for (; x + 4 <= width; x += 4, src += 16, dst += 16) {
        __m128i v;
        std::memcpy(&v, src, 16);
        const __m128i out = _mm_shuffle_epi8(v, mask);
        std::memcpy(dst, &out, 16);
    }
    for (; x < width; ++x, src += 4, dst += 4) {
        dst[0] = src[2];
        dst[1] = src[1];
        dst[2] = src[0];
        dst[3] = src[3];
    }
}
#endif

void rgb24_rect_to_rgb32(const unsigned char* src, std::size_t src_stride,
                         unsigned char* dst, std::size_t dst_stride,
                         unsigned width, unsigned height) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    static const bool has_ssse3 = __builtin_cpu_supports("ssse3");
    if (has_avx2) {
        for (unsigned y = 0; y < height; ++y) {
            rgb24_row_to_rgb32_avx2(src + y * src_stride, dst + y * dst_stride, width);
        }
        return;
    }
    if (has_ssse3) {
        for (unsigned y = 0; y < height; ++y) {
            rgb24_row_to_rgb32_ssse3(src + y * src_stride, dst + y * dst_stride, width);
        }
        return;
    }
#endif
    for (unsigned y = 0; y < height; ++y) {
        const auto* s = src + y * src_stride;
        auto* d = dst + y * dst_stride;
        for (unsigned x = 0; x < width; ++x, s += 3, d += 4) {
            const QRgb px = qRgb(s[0], s[1], s[2]);
            std::memcpy(d, &px, 4);
        }
    }
}

void rgba32_rect_to_argb32(const unsigned char* src, std::size_t src_stride,
                           unsigned char* dst, std::size_t dst_stride,
                           unsigned width, unsigned height) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    static const bool has_ssse3 = __builtin_cpu_supports("ssse3");
    if (has_avx2) {
        for (unsigned y = 0; y < height; ++y) {
            rgba32_row_to_argb32_avx2(src + y * src_stride, dst + y * dst_stride, width);
        }
        return;
    }
    if (has_ssse3) {
        for (unsigned y = 0; y < height; ++y) {
            rgba32_row_to_argb32_ssse3(src + y * src_stride, dst + y * dst_stride, width);
        }
        return;
    }
#endif
    for (unsigned y = 0; y < height; ++y) {
        const auto* s = src + y * src_stride;
        auto* d = dst + y * dst_stride;
        for (unsigned x = 0; x < width; ++x, s += 4, d += 4) {
            const QRgb px = qRgba(s[0], s[1], s[2], s[3]);
            std::memcpy(d, &px, 4);
        }
    }
}

struct Backing {
    protocol::Reservation charge;
    QImage image;
};

// Lightweight GPU-aware outlines for --damage-overlay with mark deduplication.
class DamageHighlights {
public:
    DamageHighlights(QWidget& owner, std::function<void(const QRegion&)> invalidate)
        : invalidate_(std::move(invalidate)) {
        timer_.setSingleShot(true);
        timer_.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timer_, &QTimer::timeout, &owner, [this] {
            const auto now = Clock::now();
            QRegion dirty;
            while (!marks_.empty() && marks_.front().until <= now) {
                dirty += marks_.front().area.adjusted(-1, -1, 1, 1);
                marks_.pop_front();
            }
            if (!dirty.isEmpty()) {
                cache_dirty_ = true;
                if (invalidate_) invalidate_(dirty);
            }
            if (!marks_.empty()) arm();
        });
    }

    [[nodiscard]] bool active() const noexcept { return !marks_.empty(); }

    void clear() {
        const bool had = !marks_.empty();
        timer_.stop();
        marks_.clear();
        fill_cache_ = {};
        border_cache_ = {};
        cache_dirty_ = false;
        if (had && invalidate_) invalidate_(QRegion());
    }

    void add(QRect viewport, QSize image, const std::vector<RegionRect>& regions) {
        if (regions.empty()) {
            timer_.stop();
            marks_.clear();
            fill_cache_ = {};
            border_cache_ = {};
            cache_dirty_ = false;
        }
        if (viewport.isEmpty() || image.isEmpty()) return;
        const auto now = Clock::now();
        while (!marks_.empty() && marks_.front().until <= now) marks_.pop_front();
        const auto until = now + lifetime;
        auto push_mark = [&](const QRect& box) {
            // Refresh matching rects in place so 60 fps video stays at 1 mark instead of 512.
            for (auto it = marks_.begin(); it != marks_.end(); ++it) {
                if (it->area == box) {
                    marks_.erase(it);
                    break;
                }
            }
            if (marks_.size() >= max_marks) marks_.pop_front();
            marks_.push_back({box, until});
        };
        if (regions.empty()) {
            push_mark(viewport);
        } else {
            std::vector<QRect> boxes;
            boxes.reserve(regions.size());
            for (const auto& r : regions) {
                const auto left = qint64(r.x) * viewport.width() / image.width();
                const auto top = qint64(r.y) * viewport.height() / image.height();
                const auto right = (qint64(r.x + r.width) * viewport.width() - 1) / image.width();
                const auto bottom = (qint64(r.y + r.height) * viewport.height() - 1) / image.height();
                const QRect area = QRect(QPoint(static_cast<int>(left), static_cast<int>(top)),
                                         QPoint(static_cast<int>(right), static_cast<int>(bottom)))
                                       .translated(viewport.topLeft());
                if (!boxes.empty() && boxes.back().left() == area.left() &&
                    boxes.back().right() == area.right() && boxes.back().bottom() + 2 >= area.top()) {
                    boxes.back() = boxes.back().united(area);
                } else {
                    boxes.push_back(area);
                }
            }
            for (const auto& box : boxes) push_mark(box);
        }
        cache_dirty_ = true;
        if (!timer_.isActive()) arm();
    }

    void paint(QPainter& painter) const {
        if (marks_.empty()) return;
        if (cache_dirty_) {
            fill_cache_ = {};
            for (const auto& mark : marks_) fill_cache_ |= mark.area;
            if (marks_.size() <= 16U) {
                const auto inside = fill_cache_.translated(1, 0) & fill_cache_.translated(-1, 0) &
                                    fill_cache_.translated(0, 1) & fill_cache_.translated(0, -1);
                border_cache_ = fill_cache_ - inside;
            } else {
                border_cache_ = {};
            }
            cache_dirty_ = false;
        }
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        for (const auto& area : fill_cache_) painter.fillRect(area, QColor(0, 255, 0, 76));
        if (!border_cache_.isEmpty()) {
            for (const auto& area : border_cache_) painter.fillRect(area, QColor(0, 255, 0, 120));
        } else {
            painter.setPen(QPen(QColor(0, 255, 0, 140), 1));
            painter.setBrush(Qt::NoBrush);
            for (const auto& mark : marks_) painter.drawRect(mark.area.adjusted(0, 0, -1, -1));
        }
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds lifetime{200};
    static constexpr std::size_t max_marks = 48;
    struct Mark { QRect area; Clock::time_point until; };
    std::deque<Mark> marks_;
    mutable QRegion fill_cache_;
    mutable QRegion border_cache_;
    mutable bool cache_dirty_ = false;
    std::function<void(const QRegion&)> invalidate_;
    QTimer timer_;

    void arm() {
        const auto delay = std::chrono::ceil<std::chrono::milliseconds>(marks_.front().until - Clock::now());
        timer_.start(std::max(delay, std::chrono::milliseconds(1)));
    }
};

class SurfaceWidget final : public QWidget {
public:
    SurfaceWidget(SurfaceRole role, bool show_damage, bool show_hud, bool use_gpu, ScaleMode scale_mode,
                  protocol::Profile profile, std::function<void()> close)
        : QWidget(nullptr, flags(role)), hud_visible_(show_hud), scale_mode_(scale_mode), profile_(profile),
          close_(std::move(close)) {
        set_damage(show_damage);
        setAttribute(Qt::WA_NativeWindow);
        setAttribute(Qt::WA_ShowWithoutActivating);
        if (!ordinary(role)) {
            setAttribute(Qt::WA_TranslucentBackground);
            setFocusPolicy(Qt::NoFocus);
        } else {
            setAttribute(Qt::WA_OpaquePaintEvent);
            setAttribute(Qt::WA_NoSystemBackground);
            if (use_gpu) {
                gpu_ = new GpuCanvas(this, false);
                gpu_->setGeometry(rect());
                gpu_->set_overlay_painter(
                    [this](QPainter& painter) {
                        if (damage_) damage_->paint(painter);
                        if (hud_visible_) paint_debug_hud(painter, rect(), hud_metrics_);
                    },
                    [this] { return (damage_ && damage_->active()) || hud_visible_; });
                gpu_->set_fallback_handler([this] {
                    if (gpu_) {
                        gpu_->hide();
                        gpu_active_ = false;
                        update();
                    }
                });
                gpu_active_ = true;
            }
        }
    }
    void clear(bool suppress) {
        if (damage_) damage_->clear();
        if (refreshing_) refresh_status("refresh canceled", false);
        if (suppress && !isMinimized()) hide();
        // Keep the last frame stretched during active resizes to avoid black flashing.
        if (suppress) {
            Backing previous;
            std::swap(backing_, previous);
            if (gpu_active_ && gpu_) gpu_->clear_frame();
            else update();
        } else {
            if (gpu_active_ && gpu_) gpu_->update();
            else update();
        }
    }
    void accept(Backing content) {
        // Swap charge and QImage together so old pixels stay charged until freed.
        std::swap(backing_, content);
        remote_size_ = backing_.image.size();
        if (!initial_size_) {
            const qreal dpr = std::max<qreal>(1.0, devicePixelRatioF());
            QSize initial(std::max(1, static_cast<int>(std::lround(remote_size_.width() / dpr))),
                          std::max(1, static_cast<int>(std::lround(remote_size_.height() / dpr))));
            if (ordinary(target_.role)) {
                if (const QScreen* sc = screen() ? screen() : QGuiApplication::primaryScreen()) {
                    const QSize avail = sc->availableGeometry().size();
                    if (!avail.isEmpty()) {
                        initial = initial.boundedTo(avail);
                    }
                }
            }
            resize(initial);
            apply_size_bounds(static_cast<unsigned>(remote_size_.width()),
                              static_cast<unsigned>(remote_size_.height()));
            initial_size_ = true;
        } else {
            apply_size_bounds(static_cast<unsigned>(remote_size_.width()),
                              static_cast<unsigned>(remote_size_.height()));
        }
        if (!ordinary(target_.role) && anchor_) apply_anchor_geometry();
        if (!isVisible()) show();
        if (damage_) damage_->add(viewport(), backing_.image.size(), {});
        if (gpu_active_ && gpu_) {
            gpu_->setGeometry(rect());
            gpu_->set_frame(&backing_.image, true, {});
        } else {
            update();
        }
    }
    const protocol::Reservation& charge() const { return backing_.charge; }
    QImage* reusable_image(int w, int h, QImage::Format fmt) noexcept {
        if (backing_.image.isNull() || backing_.image.width() != w ||
            backing_.image.height() != h || backing_.image.format() != fmt) {
            return nullptr;
        }
        return &backing_.image;
    }
    void notify_full_inplace() {
        remote_size_ = backing_.image.size();
        if (!ordinary(target_.role) && anchor_) apply_anchor_geometry();
        if (!isVisible()) show();
        if (damage_) damage_->add(viewport(), backing_.image.size(), {});
        if (gpu_active_ && gpu_) {
            gpu_->setGeometry(rect());
            gpu_->set_frame(&backing_.image, true, {});
        } else {
            update();
        }
    }
    QSize image_size() const noexcept { return backing_.image.size(); }
    QSize remote_size() const noexcept { return remote_size_; }
    void apply(const FullFrame& frame, std::string_view bytes, unsigned channels) {
        const auto box = viewport();
        const auto img_size = backing_.image.size();
        QRegion dirty;
        const bool single = frame.regions.size() == 1;
        QRect single_dirty;
        const std::size_t dst_stride = static_cast<std::size_t>(backing_.image.bytesPerLine());
        for (const auto& rect : frame.regions) {
            auto* target = backing_.image.scanLine(static_cast<int>(rect.y)) + static_cast<std::size_t>(rect.x) * 4U;
            const auto* src = reinterpret_cast<const unsigned char*>(bytes.data());
            if (channels == 3) {
                rgb24_rect_to_rgb32(src, rect.stride, target, dst_stride, rect.width, rect.height);
            } else {
                rgba32_rect_to_argb32(src, rect.stride, target, dst_stride, rect.width, rect.height);
            }
            bytes.remove_prefix(static_cast<std::size_t>(rect.stride) * rect.height);
            if (!box.isEmpty() && !img_size.isEmpty()) {
                const auto left = qint64(rect.x) * box.width() / img_size.width();
                const auto top = qint64(rect.y) * box.height() / img_size.height();
                const auto right = (qint64(rect.x + rect.width) * box.width() - 1) / img_size.width();
                const auto bottom = (qint64(rect.y + rect.height) * box.height() - 1) / img_size.height();
                const QRect r = QRect(QPoint(static_cast<int>(left), static_cast<int>(top)),
                                      QPoint(static_cast<int>(right), static_cast<int>(bottom)))
                                    .translated(box.topLeft()).adjusted(-2, -2, 2, 2);
                if (single) single_dirty = r;
                else dirty += r;
            }
        }
        if (damage_) damage_->add(box, img_size, frame.regions);
        if (gpu_active_ && gpu_) {
            gpu_->set_frame(&backing_.image, false, frame.regions);
        } else if (single && !single_dirty.isEmpty()) {
            update(single_dirty);
        } else if (!dirty.isEmpty()) {
            update(dirty);
        } else {
            update();
        }
    }
    void set_banner(std::string_view banner) {
        banner_ = std::string(banner);
        if (banner_.empty()) {
            setWindowTitle(QString::fromUtf8(target_.title.data(), static_cast<qsizetype>(target_.title.size())));
        } else {
            setWindowTitle(QString::fromUtf8(target_.title.data(), static_cast<qsizetype>(target_.title.size())) +
                           QStringLiteral(" - ") +
                           QString::fromUtf8(banner_.data(), static_cast<qsizetype>(banner_.size())));
        }
    }
    void set_scale_mode(ScaleMode mode) {
        scale_mode_ = mode;
        if (stretch_action_) {
            const bool old = stretch_action_->blockSignals(true);
            stretch_action_->setChecked(mode == ScaleMode::Stretch);
            stretch_action_->blockSignals(old);
        }
        if (mode == ScaleMode::Auto && ordinary(target_.role) && initial_size_) {
            schedule_remote_resize();
        }
        if (gpu_active_ && gpu_) gpu_->update();
        else update();
    }
    void set_damage(bool show_damage) {
        if (show_damage == bool(damage_)) return;
        if (show_damage) {
            damage_ = std::make_unique<DamageHighlights>(*this, [this](const QRegion& dirty) {
                if (gpu_active_ && gpu_) gpu_->update();
                else if (dirty.isEmpty()) update();
                else update(dirty);
            });
        } else {
            damage_->clear();
            damage_.reset();
        }
    }

    void set_hud_visible(bool visible) {
        hud_visible_ = visible;
        if (hud_action_) {
            const bool old = hud_action_->blockSignals(true);
            hud_action_->setChecked(visible);
            hud_action_->blockSignals(old);
        }
        if (gpu_active_ && gpu_) gpu_->update();
        else update();
    }
    void set_hud_metrics(const HudMetrics& metrics) {
        hud_metrics_ = metrics;
        if (!hud_visible_) return;
        if (gpu_active_ && gpu_) gpu_->update();
        else update();
    }
    void anchor_to(SurfaceWidget* owner, QPoint offset) {
        if (anchor_) anchor_->removeEventFilter(this);
        anchor_ = owner;
        offset_ = offset;
        if (anchor_) {
            anchor_->installEventFilter(this);
            apply_anchor_geometry();
        }
    }
    void apply_anchor_geometry() {
        SurfaceWidget* const owner = anchor_.data();
        if (!owner) return;
        const QRect owner_vp = owner->viewport();
        const QSize owner_ref = !owner->image_size().isEmpty() ? owner->image_size() : owner->remote_size();
        QPoint local_pt = offset_;
        double sx = 1.0, sy = 1.0;
        if (!owner_vp.isEmpty() && owner_ref.width() > 0 && owner_ref.height() > 0) {
            sx = static_cast<double>(owner_vp.width()) / owner_ref.width();
            sy = static_cast<double>(owner_vp.height()) / owner_ref.height();
            local_pt = QPoint(owner_vp.left() + static_cast<int>(std::lround(offset_.x() * sx)),
                              owner_vp.top() + static_cast<int>(std::lround(offset_.y() * sy)));
        } else {
            const qreal dpr = std::max<qreal>(1.0, owner->devicePixelRatioF());
            sx = sy = 1.0 / dpr;
            local_pt = QPoint(static_cast<int>(std::lround(offset_.x() * sx)),
                              static_cast<int>(std::lround(offset_.y() * sy)));
        }
        if (remote_size_.width() > 0 && remote_size_.height() > 0) {
            const QSize scaled(std::max(1, static_cast<int>(std::lround(remote_size_.width() * sx))),
                               std::max(1, static_cast<int>(std::lround(remote_size_.height() * sy))));
            if (size() != scaled) resize(scaled);
        }
        if (is_wayland_platform()) {
            if (QWindow* win = windowHandle()) {
                win->setProperty("_q_waylandPopupAnchorRect", QRect(local_pt, QSize(1, 1)));
                win->setProperty("_q_waylandPopupAnchor", QVariant::fromValue(Qt::TopEdge | Qt::LeftEdge));
                win->setProperty("_q_waylandPopupGravity", QVariant::fromValue(Qt::BottomEdge | Qt::RightEdge));
                win->setProperty("_q_waylandPopupConstraintAdjustment", 15);
            }
        } else {
            move(owner->mapToGlobal(local_pt));
        }
    }
    bool eventFilter(QObject* object, QEvent* event) override {
        if (object == anchor_ && (event->type() == QEvent::Move || event->type() == QEvent::Resize)) {
            apply_anchor_geometry();
        }
        return QWidget::eventFilter(object, event);
    }
    void set_target(const Surface& surface, std::function<void(Action)> send,
                    std::function<void(ScaleMode)> on_scale_change = {},
                    std::function<void(bool)> on_hud_toggle = {}) {
        target_ = surface;
        send_ = std::move(send);
        on_scale_change_ = std::move(on_scale_change);
        on_hud_toggle_ = std::move(on_hud_toggle);
        setMouseTracking(true);
        setFocusPolicy(ordinary(surface.role) ? Qt::StrongFocus : Qt::NoFocus);
        if (menu_ || !ordinary(surface.role)) return;
        menu_ = new QMenu(this);
        auto* refresh = menu_->addAction("Refresh screen");
        refresh->setAutoRepeat(false);
        refresh->setShortcut(QKeySequence("Ctrl+Shift+F5"));
        addAction(refresh);
        connect(refresh, &QAction::triggered, this, [this] {
            if (refreshing_) return;
            refresh_status("refresh pending", true);
            post(ActionKind::Refresh);
        });
        stretch_action_ = menu_->addAction("Zoom to fit window");
        stretch_action_->setCheckable(true);
        stretch_action_->setChecked(scale_mode_ == ScaleMode::Stretch);
        connect(stretch_action_, &QAction::toggled, this, [this](bool stretch) {
            const auto mode = stretch ? ScaleMode::Stretch : ScaleMode::Auto;
            if (on_scale_change_) on_scale_change_(mode);
            else set_scale_mode(mode);
        });
        hud_action_ = menu_->addAction("Show debug HUD");
        hud_action_->setCheckable(true);
        hud_action_->setChecked(hud_visible_);
        hud_action_->setShortcut(QKeySequence("Ctrl+Alt+D"));
        addAction(hud_action_);
        connect(hud_action_, &QAction::toggled, this, [this](bool visible) {
            if (on_hud_toggle_) on_hud_toggle_(visible);
            else set_hud_visible(visible);
        });
        auto* open = new QShortcut(QKeySequence("Ctrl+Alt+M"), this);
        connect(open, &QShortcut::activated, this, [this] { menu_->popup(mapToGlobal(QPoint(0, 0))); });
        connect_screen_watcher();
    }
    void connect_screen_watcher() {
        if (screen_connected_ || !ordinary(target_.role)) return;
        QWindow* win = windowHandle();
        if (!win) return;
        screen_connected_ = true;
        auto bind_screen = [this](QScreen* sc) {
            QObject::disconnect(dpi_conn_);
            QObject::disconnect(geom_conn_);
            if (!sc) return;
            dpi_conn_ = connect(sc, &QScreen::logicalDotsPerInchChanged, this, [this](qreal) {
                refresh_size_bounds();
                if (gpu_active_ && gpu_) gpu_->update();
                if (scale_mode_ == ScaleMode::Auto && initial_size_) schedule_remote_resize();
            });
            geom_conn_ = connect(sc, &QScreen::geometryChanged, this, [this](const QRect&) {
                refresh_size_bounds();
                if (scale_mode_ == ScaleMode::Auto && initial_size_) schedule_remote_resize();
            });
        };
        bind_screen(win->screen());
        connect(win, &QWindow::screenChanged, this, [this, bind_screen](QScreen* sc) {
            bind_screen(sc);
            refresh_size_bounds();
            if (gpu_active_ && gpu_) gpu_->update();
            if (scale_mode_ == ScaleMode::Auto && initial_size_) schedule_remote_resize();
        });
    }
    void refresh_status(const QString& message, bool pending) {
        refreshing_ = pending;
        setWindowTitle(QString::fromStdString(target_.title) + " - " + message);
    }
    QSize current_screen_logical() const {
        if (const QScreen* sc = screen() ? screen() : QGuiApplication::primaryScreen()) {
            const QSize cur = sc->geometry().size();
            if (!cur.isEmpty()) return cur;
        }
        return {};
    }
    void refresh_size_bounds() {
        if (!remote_size_.isEmpty()) {
            apply_size_bounds(static_cast<unsigned>(remote_size_.width()),
                              static_cast<unsigned>(remote_size_.height()));
        }
    }
    void apply_size_bounds(unsigned remote_w, unsigned remote_h) {
        if (!ordinary(target_.role) || !remote_w || !remote_h) return;
        const qreal dpr = std::max<qreal>(1.0, devicePixelRatioF());
        const int logical_w = std::max(1, static_cast<int>(std::lround(remote_w / dpr)));
        const int logical_h = std::max(1, static_cast<int>(std::lround(remote_h / dpr)));
        // Floor normal desktop apps at 160x120 so windows can never be crushed into a 1-pixel line.
        if (logical_w >= 160 && logical_h >= 120) {
            min_logical_w_ = std::max(min_logical_w_, 160);
            min_logical_h_ = std::max(min_logical_h_, 120);
        }
        const int min_w = std::max(1, min_logical_w_);
        const int min_h = std::max(1, min_logical_h_);
        // Cap max window size to the current display resolution so it never inflates to 4K.
        const int profile_cap = static_cast<int>(std::floor(profile_.axis / dpr));
        int max_w = profile_cap;
        int max_h = profile_cap;
        if (const QSize cur = current_screen_logical(); !cur.isEmpty()) {
            max_w = std::min(max_w, cur.width());
            max_h = std::min(max_h, cur.height());
        }
        max_w = std::max(min_w, max_w);
        max_h = std::max(min_h, max_h);
        if (minimumWidth() != min_w || minimumHeight() != min_h) setMinimumSize(min_w, min_h);
        if (maximumWidth() != max_w || maximumHeight() != max_h) setMaximumSize(max_w, max_h);
    }
    void fit_remote(unsigned width, unsigned height) {
        remote_size_ = QSize(static_cast<int>(width), static_cast<int>(height));
        if (!ordinary(target_.role)) {
            if (anchor_) apply_anchor_geometry();
            else resize(remote_size_);
            return;
        }
        apply_size_bounds(width, height);
        if (!initial_size_) return;
        if (scale_mode_ == ScaleMode::Stretch || isMaximized() || isFullScreen()) return;
        if (std::chrono::steady_clock::now() < suppress_fit_until_) return;
        const qreal dpr = std::max<qreal>(1.0, devicePixelRatioF());
        const QSize target_logical(std::max(minimumWidth(), static_cast<int>(std::lround(width / dpr))),
                                   std::max(minimumHeight(), static_cast<int>(std::lround(height / dpr))));
        if (std::abs(target_logical.width() - this->width()) <= 4 &&
            std::abs(target_logical.height() - this->height()) <= 4) return;
        resize(target_logical);
    }
    void post(ActionKind kind) {
        if (send_) send_({target_.id, target_.epoch, target_.context, kind});
    }
    QRect viewport() const {
        if (backing_.image.isNull()) return {};
        const auto fitted = backing_.image.size().scaled(size(), Qt::KeepAspectRatio);
        return QRect(QPoint((width() - fitted.width()) / 2, (height() - fitted.height()) / 2), fitted);
    }
    void key(QKeyEvent* event, ActionKind kind) {
        if (!send_ || !event->nativeScanCode() || !event->nativeVirtualKey()) return;
        if (event->isAutoRepeat()) {
            if (kind == ActionKind::KeyUp) return;
            kind = ActionKind::Repeat;
        }
        Action action{target_.id, target_.epoch, target_.context, kind};
        action.code = event->nativeScanCode();
        action.symbol = event->nativeVirtualKey();
        action.mods = modifiers(event);
        send_(action);
    }
    static unsigned modifiers(QInputEvent* event) {
        const auto mods = event->modifiers();
        return (mods.testFlag(Qt::ShiftModifier) ? 1 : 0) | (mods.testFlag(Qt::ControlModifier) ? 2 : 0) |
               (mods.testFlag(Qt::AltModifier) ? 4 : 0) | (mods.testFlag(Qt::MetaModifier) ? 8 : 0) |
               (mods.testFlag(Qt::GroupSwitchModifier) ? 64 : 0);
    }
    void pointer(QSinglePointEvent* event, ActionKind kind, QPoint wheel = {}) {
        if (!send_ || backing_.image.isNull()) return;
        const auto box = viewport();
        if (box.isEmpty()) return;
        const auto pos = event->position() - box.topLeft();
        const bool inside = pos.x() >= 0 && pos.y() >= 0 && pos.x() < box.width() && pos.y() < box.height();
        if (!inside && kind != ActionKind::ButtonUp && !(kind == ActionKind::Motion && event->buttons())) return;
        Action action{target_.id, target_.epoch, target_.context, kind};
        action.space = ordinary(target_.role) ? 2 : 3;
        action.x = static_cast<int>(std::clamp(pos.x() * backing_.image.width() / box.width(), -32767., 32767.) * 65536);
        action.y = static_cast<int>(std::clamp(pos.y() * backing_.image.height() / box.height(), -32767., 32767.) * 65536);
        action.mods = modifiers(event);
        if (kind == ActionKind::ButtonDown || kind == ActionKind::ButtonUp) {
            switch (event->button()) {
            case Qt::LeftButton: action.code = 1; break;
            case Qt::MiddleButton: action.code = 2; break;
            case Qt::RightButton: action.code = 3; break;
            case Qt::BackButton: action.code = 8; break;
            case Qt::ForwardButton: action.code = 9; break;
            default: return;
            }
        }
        action.dx = std::clamp(wheel.x(), -1920, 1920) * 65536 / 120;
        action.dy = std::clamp(wheel.y(), -1920, 1920) * 65536 / 120;
        send_(action);
    }
    void keyPressEvent(QKeyEvent* event) override { key(event, ActionKind::KeyDown); }
    void keyReleaseEvent(QKeyEvent* event) override { key(event, ActionKind::KeyUp); }
    void mousePressEvent(QMouseEvent* event) override { pointer(event, ActionKind::ButtonDown); }
    void mouseDoubleClickEvent(QMouseEvent* event) override { pointer(event, ActionKind::ButtonDown); }
    void mouseReleaseEvent(QMouseEvent* event) override { pointer(event, ActionKind::ButtonUp); }
    void mouseMoveEvent(QMouseEvent* event) override { pointer(event, ActionKind::Motion); }
    void wheelEvent(QWheelEvent* event) override { pointer(event, ActionKind::Scroll, event->angleDelta()); }
    void focusOutEvent(QFocusEvent*) override {
        if (ordinary(target_.role)) post(ActionKind::ReleaseAll);
    }
    void focusInEvent(QFocusEvent*) override { if (ordinary(target_.role)) post(ActionKind::Activate); }
    QSize target_remote_size() const {
        const qreal dpr = std::max<qreal>(1.0, devicePixelRatioF());
        const unsigned floor_w = static_cast<unsigned>(std::max<long>(1, std::lround(std::max(1, minimumWidth()) * dpr)));
        const unsigned floor_h = static_cast<unsigned>(std::max<long>(1, std::lround(std::max(1, minimumHeight()) * dpr)));
        unsigned w = static_cast<unsigned>(std::max<long>(floor_w, std::lround(width() * dpr)));
        unsigned h = static_cast<unsigned>(std::max<long>(floor_h, std::lround(height() * dpr)));
        unsigned cap_w = profile_.axis;
        unsigned cap_h = profile_.axis;
        if (const QSize cur = current_screen_logical(); !cur.isEmpty()) {
            cap_w = std::min(cap_w, static_cast<unsigned>(std::max<long>(1, std::lround(cur.width() * dpr))));
            cap_h = std::min(cap_h, static_cast<unsigned>(std::max<long>(1, std::lround(cur.height() * dpr))));
        }
        w = std::min(w, std::max(floor_w, cap_w));
        h = std::min(h, std::max(floor_h, cap_h));
        const auto area = static_cast<std::uint64_t>(w) * h;
        if (area > profile_.area && area > 0) {
            const double ratio = std::sqrt(static_cast<double>(profile_.area) / static_cast<double>(area));
            w = std::max(1U, static_cast<unsigned>(std::floor(w * ratio)));
            h = std::max(1U, static_cast<unsigned>(std::floor(h * ratio)));
        }
        return QSize(static_cast<int>(w), static_cast<int>(h));
    }
    void schedule_remote_resize() {
        if (!send_ || !initial_size_ || !ordinary(target_.role) || scale_mode_ == ScaleMode::Stretch) return;
        const QSize desired = target_remote_size();
        if (desired == remote_size_) return;
        suppress_fit_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(450);
        if (!resize_timer_) {
            resize_timer_ = new QTimer(this);
            resize_timer_->setSingleShot(true);
            connect(resize_timer_, &QTimer::timeout, this, [this] {
                if (scale_mode_ == ScaleMode::Stretch || !isVisible() || isMinimized()) return;
                const QSize req = target_remote_size();
                if (req == remote_size_) return;
                suppress_fit_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(450);
                Action request{target_.id, target_.epoch, target_.context, ActionKind::Resize};
                request.x = req.width();
                request.y = req.height();
                send_(request);
                // Re-sync local size if the remote app clamped to its own WM_NORMAL_HINTS minimum.
                QTimer::singleShot(500, this, [this] {
                    if (!remote_size_.isEmpty() && std::chrono::steady_clock::now() >= suppress_fit_until_) {
                        fit_remote(static_cast<unsigned>(remote_size_.width()),
                                   static_cast<unsigned>(remote_size_.height()));
                    }
                });
            });
        }
        resize_timer_->start(40);
    }
    void changeEvent(QEvent* event) override {
        QWidget::changeEvent(event);
        if (!ordinary(target_.role)) return;
#if defined(QT_VERSION) && (QT_VERSION >= 0x060600)
        if (event->type() == QEvent::DevicePixelRatioChange) {
            refresh_size_bounds();
            if (gpu_active_ && gpu_) gpu_->update();
            schedule_remote_resize();
            return;
        }
#endif
        if (event->type() != QEvent::WindowStateChange) return;
        const auto previous = static_cast<QWindowStateChangeEvent*>(event)->oldState();
        if (previous.testFlag(Qt::WindowMinimized) != isMinimized()) {
            post(isMinimized() ? ActionKind::Minimize : ActionKind::Restore);
        }
    }
    void resizeEvent(QResizeEvent*) override {
        if (gpu_active_ && gpu_) gpu_->setGeometry(rect());
        if (damage_) damage_->clear();
        schedule_remote_resize();
    }
protected:
    void closeEvent(QCloseEvent* event) override {
        // The remote application decides whether to close, including prompts.
        event->ignore();
        if (close_) close_();
    }
    void paintEvent(QPaintEvent* event) override {
        if (gpu_active_ && gpu_ && !gpu_->failed()) return;
        QPainter painter(this);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        const Qt::GlobalColor bg = testAttribute(Qt::WA_TranslucentBackground) ? Qt::transparent : Qt::black;
        if (backing_.image.isNull()) {
            painter.fillRect(event->rect(), bg);
            return;
        }
        const auto box = viewport();
        if (box == rect() && box.size() == backing_.image.size()) {
            for (const auto& dirty : event->region()) {
                painter.drawImage(dirty.topLeft(), backing_.image, dirty);
            }
        } else {
            for (const auto& bar : QRegion(event->rect()) - QRegion(box)) {
                painter.fillRect(bar, bg);
            }
            painter.setClipRegion(event->region());
            const auto src_size = backing_.image.size();
            const qreal dpr = std::max<qreal>(1.0, devicePixelRatioF());
            const QSize phys_box(std::max(1, static_cast<int>(std::lround(box.width() * dpr))),
                                 std::max(1, static_cast<int>(std::lround(box.height() * dpr))));
            const bool integer_scale = src_size.width() > 0 && src_size.height() > 0 &&
                phys_box.width() >= src_size.width() && phys_box.height() >= src_size.height() &&
                (phys_box.width() % src_size.width()) == 0 && (phys_box.height() % src_size.height()) == 0;
            painter.setRenderHint(QPainter::SmoothPixmapTransform,
                                  phys_box != src_size && !integer_scale);
            painter.drawImage(box, backing_.image);
        }
        if (damage_) damage_->paint(painter);
        if (hud_visible_ && ordinary(target_.role)) paint_debug_hud(painter, rect(), hud_metrics_);
    }
private:
    std::unique_ptr<DamageHighlights> damage_;
    GpuCanvas* gpu_ = nullptr;
    bool gpu_active_ = false;
    bool hud_visible_ = false;
    HudMetrics hud_metrics_;
    ScaleMode scale_mode_ = ScaleMode::Auto;
    protocol::Profile profile_{};
    std::string banner_;
    QPointer<SurfaceWidget> anchor_;
    QPoint offset_;
    Surface target_;
    std::function<void(Action)> send_;
    std::function<void(ScaleMode)> on_scale_change_;
    std::function<void(bool)> on_hud_toggle_;
    QMenu* menu_ = nullptr;
    QAction* stretch_action_ = nullptr;
    QAction* hud_action_ = nullptr;
    QTimer* resize_timer_ = nullptr;
    QMetaObject::Connection dpi_conn_;
    QMetaObject::Connection geom_conn_;
    bool screen_connected_ = false;
    QSize remote_size_;
    int min_logical_w_ = 1;
    int min_logical_h_ = 1;
    std::chrono::steady_clock::time_point suppress_fit_until_{};
    bool refreshing_ = false;
    Backing backing_;
    bool initial_size_ = false;
    std::function<void()> close_;
};

unsigned channels(FullFrame::Format format) {
    switch (format) {
    case FullFrame::Format::Rgb24: return 3;
    case FullFrame::Format::PremultipliedRgba32: return 4;
    }
    return 0;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
bool premultiplied_avx2(const unsigned char* bytes, std::size_t size) noexcept {
    const __m256i alpha_mask = _mm256_setr_epi8(
        3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15,
        3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
    std::size_t i = 0;
    for (; i + 32 <= size; i += 32) {
        __m256i v;
        std::memcpy(&v, bytes + i, 32);
        const __m256i alphas = _mm256_shuffle_epi8(v, alpha_mask);
        const __m256i mx = _mm256_max_epu8(v, alphas);
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(mx, alphas)) != -1) return false;
    }
    for (; i + 4 <= size; i += 4) {
        if (std::max({bytes[i], bytes[i + 1], bytes[i + 2]}) > bytes[i + 3]) return false;
    }
    return true;
}

__attribute__((target("ssse3")))
bool premultiplied_ssse3(const unsigned char* bytes, std::size_t size) noexcept {
    const __m128i alpha_mask = _mm_setr_epi8(3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
    std::size_t i = 0;
    for (; i + 16 <= size; i += 16) {
        __m128i v;
        std::memcpy(&v, bytes + i, 16);
        const __m128i alphas = _mm_shuffle_epi8(v, alpha_mask);
        const __m128i mx = _mm_max_epu8(v, alphas);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(mx, alphas)) != 0xFFFF) return false;
    }
    for (; i + 4 <= size; i += 4) {
        if (std::max({bytes[i], bytes[i + 1], bytes[i + 2]}) > bytes[i + 3]) return false;
    }
    return true;
}
#endif

bool premultiplied(std::string_view data) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(data.data());
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) return premultiplied_avx2(bytes, data.size());
    static const bool has_ssse3 = __builtin_cpu_supports("ssse3");
    if (has_ssse3) return premultiplied_ssse3(bytes, data.size());
#endif
    for (std::size_t i = 0; i < data.size(); i += 4) {
        if (std::max({bytes[i], bytes[i + 1], bytes[i + 2]}) > bytes[i + 3]) return false;
    }
    return true;
}

std::uint64_t payload_size(const FullFrame& frame) {
    if (frame.regions.empty()) return static_cast<std::uint64_t>(frame.stride) * frame.height;
    std::uint64_t bytes = 0;
    for (const auto& rect : frame.regions) bytes += static_cast<std::uint64_t>(rect.stride) * rect.height;
    return bytes;
}

}  // namespace

struct Presentation::State {
    struct Entry {
        Surface surface;
        std::unique_ptr<SurfaceWidget> widget;
        std::deque<std::weak_ptr<const FullPermit>> pending;
        unsigned width = 0, height = 0;
        std::uint64_t generation = 0, sequence = 0, capture = 0, refresh = 0;
        FullFrame::Format format{};
        bool active = true;

        void prune_pending() {
            while (!pending.empty() && pending.front().expired()) pending.pop_front();
        }
        bool has_pending() {
            prune_pending();
            return !pending.empty();
        }
    };

    State(SessionIdentity id, protocol::Profile limits, protocol::ReservationPool budget)
        : session(id), profile(limits), pool(std::move(budget)) {}

    void fence(Entry& entry, std::uint64_t epoch, bool active) {
        entry.surface.epoch = epoch;
        entry.active = active;
        entry.width = entry.height = 0;
        entry.generation = entry.sequence = entry.refresh = 0;
        entry.pending.clear();
        entry.widget->clear(!active);
    }

    PresentStatus check(const FullFrame& frame, const Entry& entry, std::uint64_t expected_sequence,
                        std::uint64_t min_capture) const {
        if (frame.session != session) return PresentStatus::WrongSession;
        const bool region = !frame.regions.empty();
        if (!entry.active || entry.surface.epoch != frame.epoch || frame.capture <= min_capture ||
            frame.request != entry.refresh) return PresentStatus::Stale;
        if (region ? (!entry.generation || frame.generation != entry.generation || frame.format != entry.format ||
                      frame.request || !frame.sequence || frame.sequence != expected_sequence)
                   : frame.generation <= entry.generation) return PresentStatus::Stale;
        if (entry.surface.role == SurfaceRole::Popup || entry.surface.role == SurfaceRole::Tooltip) {
            const auto owner = entries.find(entry.surface.owner);
            if (owner == entries.end() || !owner->second.active) return PresentStatus::Stale;
        }
        const auto members = channels(frame.format);
        if (!members || !entry.width || frame.width != entry.width || frame.height != entry.height) {
            return PresentStatus::Invalid;
        }
        if (!region && (frame.sequence || frame.stride != frame.width * members)) return PresentStatus::Invalid;
        if (frame.regions.size() > profile.regions) return PresentStatus::Invalid;
        for (const auto& rect : frame.regions) {
            if (!rect.width || !rect.height || rect.x >= frame.width || rect.y >= frame.height ||
                rect.width > frame.width - rect.x || rect.height > frame.height - rect.y ||
                rect.stride != rect.width * members) return PresentStatus::Invalid;
        }
        if (payload_size(frame) > profile.decoded) return PresentStatus::Invalid;
        return PresentStatus::Accepted;
    }

    SessionIdentity session;
    protocol::Profile profile;
    protocol::ReservationPool pool;
    std::map<Lifetime, Entry> entries;
    Lifetime newest = 0;
    struct Cursor {
        protocol::Reservation charge;
        std::uint64_t shape = 0;
        QCursor cursor;
    };
    Cursor pending_cursor, active_cursor;
    bool first_reported = false;
    bool show_damage = false;
    bool show_hud = false;
    bool use_gpu = false;
    HudMetrics hud_metrics;
    ScaleMode scale_mode = ScaleMode::Auto;
    std::string renderer_name = "cpu";
    std::unique_ptr<TrayController> tray;
    std::function<void(Action)> send;
    std::function<void(Lifetime, std::uint64_t)> close;

    void reanchor_popup(Entry& entry) {
        if (ordinary(entry.surface.role)) return;
        const auto owner = entries.find(entry.surface.owner);
        if (owner != entries.end() && entry.surface.owner != entry.surface.id) {
            auto& parent = *owner->second.widget;
            entry.widget->windowHandle()->setTransientParent(parent.windowHandle());
            const auto& anchor = owner->second.surface;
            const auto dx = std::clamp<std::int64_t>(
                static_cast<std::int64_t>(entry.surface.x) - static_cast<std::int64_t>(anchor.x), -32768, 32768);
            const auto dy = std::clamp<std::int64_t>(
                static_cast<std::int64_t>(entry.surface.y) - static_cast<std::int64_t>(anchor.y), -32768, 32768);
            entry.widget->anchor_to(&parent, QPoint(static_cast<int>(dx), static_cast<int>(dy)));
        } else {
            entry.widget->anchor_to(nullptr, {});
            entry.widget->windowHandle()->setTransientParent(nullptr);
        }
    }
};

FullPermit::FullPermit(FullFrame frame, protocol::Reservation reservation)
    : frame_(std::move(frame)), reservation_(std::move(reservation)) {}

Presentation::Presentation(std::unique_ptr<State> state) : state_(std::move(state)) {}
Presentation::~Presentation() {
    if (!gui_owner()) qFatal("XGshell presentation must be destroyed on the QApplication thread");
}

std::unique_ptr<Presentation> Presentation::open(SessionIdentity session, protocol::Profile profile,
                                                  protocol::ReservationPool pool, PresentStatus& status,
                                                  bool show_damage) {
    PresentationOptions options;
    options.show_damage = show_damage;
    options.enable_tray = false;
    return open(session, profile, std::move(pool), status, options);
}

std::unique_ptr<Presentation> Presentation::open(SessionIdentity session, protocol::Profile profile,
                                                  protocol::ReservationPool pool, PresentStatus& status,
                                                  PresentationOptions options) {
    if (!gui_owner()) {
        status = PresentStatus::WrongThread;
        return {};
    }
    if (!supported_platform()) {
        status = PresentStatus::Platform;
        return {};
    }
    if (!protocol::valid_profile(profile) ||
        std::none_of(session.begin(), session.end(), [](std::uint8_t byte) { return byte != 0; })) {
        status = PresentStatus::Invalid;
        return {};
    }
    status = PresentStatus::Accepted;
    auto state = std::make_unique<State>(session, profile, std::move(pool));
    state->show_damage = options.show_damage;
    state->show_hud = options.show_hud;
    state->scale_mode = options.scale_mode;
    if (options.renderer != RendererMode::Cpu) {
        const bool require_hw = options.renderer == RendererMode::Auto;
        const auto probe = probe_opengl_renderer(require_hw);
        if ((options.renderer == RendererMode::Auto && probe.hardware) ||
            (options.renderer == RendererMode::Gpu && probe.available)) {
            state->use_gpu = true;
            state->renderer_name = probe.renderer.empty() ? "opengl" : ("opengl:" + probe.renderer);
        }
    }
    state->hud_metrics.renderer = state->use_gpu ? "GPU" : "CPU";
    if (options.enable_tray) {
        state->tray = std::make_unique<TrayController>(
            options.has_audio, options.has_mic, options.scale_mode == ScaleMode::Stretch, options.show_hud);
    }
    return std::unique_ptr<Presentation>(new Presentation(std::move(state)));
}

bool Presentation::using_gpu() const {
    return state_ && state_->use_gpu;
}

std::string Presentation::renderer_name() const {
    return state_ ? state_->renderer_name : "cpu";
}

void Presentation::set_tray_callbacks(TrayCallbacks callbacks) {
    if (gui_owner() && state_ && state_->tray) state_->tray->set_callbacks(std::move(callbacks));
}

void Presentation::set_tray_status(TrayStatus status, std::string_view detail) {
    if (gui_owner() && state_ && state_->tray) state_->tray->set_status(status, detail);
}

void Presentation::set_connection_banner(std::string_view banner) {
    if (!gui_owner() || !state_) return;
    for (auto& [_, entry] : state_->entries) {
        if (ordinary(entry.surface.role) && entry.widget) entry.widget->set_banner(banner);
    }
}

void Presentation::set_scale_mode(ScaleMode mode) {
    if (!gui_owner() || !state_) return;
    state_->scale_mode = mode;
    if (state_->tray) state_->tray->set_scale_stretch(mode == ScaleMode::Stretch);
    for (auto& [_, entry] : state_->entries) {
        if (ordinary(entry.surface.role) && entry.widget) entry.widget->set_scale_mode(mode);
    }
}

bool Presentation::hud_visible() const {
    return state_ && state_->show_hud;
}

bool Presentation::set_damage(bool visible) {
    if (!gui_owner() || !state_) return false;
    for (auto& [_, entry] : state_->entries)
        if (entry.widget) entry.widget->set_damage(visible);
    state_->show_damage = visible;
    return true;
}

void Presentation::set_hud_visible(bool visible) {
    if (!gui_owner() || !state_) return;
    state_->show_hud = visible;
    if (state_->tray) state_->tray->set_hud_visible(visible);
    for (auto& [_, entry] : state_->entries) {
        if (ordinary(entry.surface.role) && entry.widget) entry.widget->set_hud_visible(visible);
    }
}

void Presentation::update_hud(const HudMetrics& metrics) {
    if (!gui_owner() || !state_) return;
    state_->hud_metrics = metrics;
    for (auto& [_, entry] : state_->entries) {
        if (ordinary(entry.surface.role) && entry.widget) entry.widget->set_hud_metrics(metrics);
    }
}

PresentStatus Presentation::announce(const Surface& surface) {
    if (!gui_owner()) return PresentStatus::WrongThread;
    if (!surface.id || surface.id <= state_->newest || !surface.epoch) return PresentStatus::Stale;
    if (surface.owner == surface.id || (surface.counted && !ordinary(surface.role)) ||
        !protocol::valid_wire_text(surface.title)) return PresentStatus::Invalid;
    const auto normal = ordinary(surface.role);
    const auto count = std::count_if(state_->entries.begin(), state_->entries.end(),
        [normal](const auto& item) { return ordinary(item.second.surface.role) == normal; });
    if (count >= (normal ? state_->profile.managed : state_->profile.ephemeral)) return PresentStatus::Resource;

    State::Entry entry;
    entry.surface = surface;
    entry.widget = std::make_unique<SurfaceWidget>(
        surface.role, state_->show_damage, state_->show_hud, state_->use_gpu, state_->scale_mode, state_->profile, [this, id = surface.id] {
        const auto found = state_->entries.find(id);
        if (found != state_->entries.end() && found->second.active && found->second.generation && state_->close) {
            state_->close(id, found->second.surface.epoch);
        }
    });
    auto on_scale = [this](ScaleMode mode) { set_scale_mode(mode); };
    auto on_hud = [this](bool visible) { set_hud_visible(visible); };
    entry.widget->set_target(surface, state_->send, on_scale, on_hud);
    entry.widget->set_hud_metrics(state_->hud_metrics);
    entry.widget->setCursor(state_->active_cursor.cursor);
    entry.widget->setWindowTitle(QString::fromUtf8(surface.title.data(), static_cast<qsizetype>(surface.title.size())));
    if (!entry.widget->winId() || !entry.widget->windowHandle()) return PresentStatus::Platform;
    entry.widget->connect_screen_watcher();
    if (const auto owner = state_->entries.find(surface.owner); owner != state_->entries.end()) {
        entry.widget->windowHandle()->setTransientParent(owner->second.widget->windowHandle());
    }
    auto [inserted, _] = state_->entries.emplace(surface.id, std::move(entry));
    state_->reanchor_popup(inserted->second);
    state_->newest = surface.id;
    return PresentStatus::Accepted;
}

bool Presentation::prepare_cursor(std::uint64_t shape, unsigned width, unsigned height, unsigned x, unsigned y,
                                  std::string_view bytes, protocol::Reservation charge) {
    if (!gui_owner() || !shape || shape <= state_->active_cursor.shape || width > 256 || height > 256 ||
        x >= width || y >= height || bytes.size() != width * height * 4 || !premultiplied(bytes) ||
        !state_->pool.owns(charge) || charge.bytes() < bytes.size()) return false;
    const QImage image(reinterpret_cast<const uchar*>(bytes.data()), width, height,
                       QImage::Format_RGBA8888_Premultiplied);
    auto pixmap = QPixmap::fromImage(image);
    if (pixmap.isNull()) return false;
    state_->pending_cursor = {std::move(charge), shape, QCursor(pixmap, x, y)};
    return true;
}

void Presentation::show_cursor(std::uint64_t shape, bool visible) {
    if (!gui_owner()) return;
    if (shape && shape == state_->pending_cursor.shape) {
        state_->active_cursor = std::exchange(state_->pending_cursor, State::Cursor{});
    } else if (!shape || shape != state_->active_cursor.shape) {
        state_->active_cursor = {};
    }
    for (auto& item : state_->entries) {
        item.second.widget->setCursor(visible ? state_->active_cursor.cursor : QCursor(Qt::BlankCursor));
    }
}

void Presentation::on_action(std::function<void(Action)> send) {
    if (gui_owner()) state_->send = std::move(send);
}

void Presentation::update_surface(const Surface& surface) {
    if (!gui_owner()) return;
    auto found = state_->entries.find(surface.id);
    if (found == state_->entries.end()) return;
    auto& entry = found->second;
    if (surface.epoch < entry.surface.epoch) return;
    if (surface.epoch > entry.surface.epoch) state_->fence(entry, surface.epoch, true);
    entry.active = surface.active;
    entry.surface = surface;
    entry.widget->set_target(surface, state_->send,
                             [this](ScaleMode mode) { set_scale_mode(mode); },
                             [this](bool visible) { set_hud_visible(visible); });
    entry.widget->setWindowTitle(QString::fromStdString(surface.title));
    if (ordinary(surface.role)) {
        auto owner = state_->entries.find(surface.owner);
        if (owner != state_->entries.end() && surface.owner != surface.id) {
            entry.widget->windowHandle()->setTransientParent(owner->second.widget->windowHandle());
        } else {
            entry.widget->windowHandle()->setTransientParent(nullptr);
        }
        for (auto& [child_id, child] : state_->entries) {
            if (child_id != surface.id && child.surface.owner == surface.id && !ordinary(child.surface.role)) {
                state_->reanchor_popup(child);
            }
        }
    } else {
        state_->reanchor_popup(entry);
    }
}

void Presentation::refresh_result(Lifetime id, bool accepted) {
    if (!gui_owner()) return;
    auto it = state_->entries.find(id);
    if (it == state_->entries.end()) return;
    it->second.refresh = 0;
    it->second.widget->refresh_status(accepted ? "image refreshed" : "refresh failed", false);
}

void Presentation::on_close(std::function<void(Lifetime, std::uint64_t)> request) {
    if (gui_owner()) state_->close = std::move(request);
}

PresentStatus Presentation::geometry(Lifetime id, std::uint64_t epoch, unsigned width, unsigned height) {
    if (!gui_owner()) return PresentStatus::WrongThread;
    const auto found = state_->entries.find(id);
    if (found == state_->entries.end() || epoch < found->second.surface.epoch) return PresentStatus::Stale;
    const auto& profile = state_->profile;
    if (!width || !height || width > profile.axis || height > profile.axis ||
        static_cast<std::uint64_t>(width) * height > profile.area) return PresentStatus::Invalid;
    auto& entry = found->second;
    if (epoch == entry.surface.epoch && !entry.active) return PresentStatus::Stale;
    if (epoch > entry.surface.epoch) state_->fence(entry, epoch, true);
    if (entry.width && (entry.width != width || entry.height != height)) return PresentStatus::Invalid;
    if (entry.width != width || entry.height != height) entry.widget->fit_remote(width, height);
    entry.width = width;
    entry.height = height;
    state_->reanchor_popup(entry);
    return PresentStatus::Accepted;
}

PresentStatus Presentation::withdraw(Lifetime id, std::uint64_t epoch) {
    if (!gui_owner()) return PresentStatus::WrongThread;
    const auto found = state_->entries.find(id);
    if (found == state_->entries.end() || epoch <= found->second.surface.epoch) return PresentStatus::Stale;
    state_->fence(found->second, epoch, false);
    for (auto& [child_id, entry] : state_->entries) {
        if (child_id != id && entry.surface.owner == id && !ordinary(entry.surface.role)) {
            state_->fence(entry, entry.surface.epoch, false);
        }
    }
    return PresentStatus::Accepted;
}

PresentStatus Presentation::destroy(Lifetime id) {
    if (!gui_owner()) return PresentStatus::WrongThread;
    const auto found = state_->entries.find(id);
    if (found == state_->entries.end()) return PresentStatus::Stale;
    for (auto& [child_id, entry] : state_->entries) {
        if (child_id != id && entry.surface.owner == id) {
            entry.surface.owner = 0;
            entry.widget->anchor_to(nullptr, {});
            entry.widget->windowHandle()->setTransientParent(nullptr);
            if (!ordinary(entry.surface.role)) state_->fence(entry, entry.surface.epoch, false);
        }
    }
    state_->entries.erase(found);
    return PresentStatus::Accepted;
}

PresentStatus Presentation::expect_refresh(Lifetime id, std::uint64_t epoch, std::uint64_t request) {
    if (!gui_owner()) return PresentStatus::WrongThread;
    const auto found = state_->entries.find(id);
    if (found == state_->entries.end() || found->second.surface.epoch != epoch || !found->second.active) {
        return PresentStatus::Stale;
    }
    if (!request) return PresentStatus::Invalid;
    auto& entry = found->second;
    if (entry.refresh || entry.has_pending()) return PresentStatus::Busy;
    entry.refresh = request;
    return PresentStatus::Accepted;
}

PreparedFull Presentation::prepare(const FullFrame& frame) try {
    if (!gui_owner()) return {PresentStatus::WrongThread, {}};
    if (frame.session != state_->session) return {PresentStatus::WrongSession, {}};
    const auto found = state_->entries.find(frame.id);
    if (found == state_->entries.end()) return {PresentStatus::Stale, {}};
    auto& entry = found->second;
    entry.prune_pending();
    const bool region = !frame.regions.empty();
    std::uint64_t expected_seq = entry.sequence + 1;
    std::uint64_t min_capture = entry.capture;
    if (!entry.pending.empty()) {
        if (!region || entry.pending.size() >= state_->profile.slots) return {PresentStatus::Busy, {}};
        const auto tail = entry.pending.back().lock();
        if (!tail || tail->frame().regions.empty()) return {PresentStatus::Busy, {}};
        expected_seq = tail->frame().sequence + 1;
        min_capture = tail->frame().capture;
    }
    const auto status = state_->check(frame, entry, expected_seq, min_capture);
    if (status != PresentStatus::Accepted) return {status, {}};

    // Store opaque frames in native 32-bit RGB32 so XCB blits without per-paint conversion.
    const auto backing_bytes = static_cast<std::uint64_t>(frame.width) * 4U * frame.height;
    auto charge = frame.regions.empty() ? state_->pool.reserve(backing_bytes) : entry.widget->charge();
    if (!charge && frame.regions.empty() && entry.generation == 0) {
        // Release stale pre-resize preview backing if the memory pool is tight.
        entry.widget->clear(true);
        charge = state_->pool.reserve(backing_bytes);
    }
    if (!charge) return {PresentStatus::Resource, {}};
    auto permit = std::shared_ptr<const FullPermit>(new FullPermit(frame, std::move(charge)));
    entry.pending.push_back(permit);
    return {PresentStatus::Accepted, std::move(permit)};
} catch (const std::bad_alloc&) {
    return {PresentStatus::Resource, {}};
}

PresentStatus Presentation::cancel(const std::shared_ptr<const FullPermit>& permit) {
    if (!gui_owner()) return PresentStatus::WrongThread;
    if (!permit) return PresentStatus::Invalid;
    if (permit->frame().session != state_->session) return PresentStatus::WrongSession;
    const auto found = state_->entries.find(permit->frame().id);
    if (found == state_->entries.end()) return PresentStatus::Stale;
    auto& queue = found->second.pending;
    auto it = std::find_if(queue.begin(), queue.end(), [&](const auto& w) { return w.lock() == permit; });
    if (it == queue.end()) return PresentStatus::Stale;
    // Canceling a region invalidates any later pipelined regions that depended on it.
    queue.erase(it, queue.end());
    return PresentStatus::Accepted;
}

CommittedFull Presentation::commit(const std::shared_ptr<const FullPermit>& permit, std::string_view bytes,
                                   const std::function<bool()>& still_current) {
    if (!gui_owner()) return {PresentStatus::WrongThread, {}};
    if (!permit) return {PresentStatus::Invalid, {}};
    const auto& frame = permit->frame();
    if (frame.session != state_->session) return {PresentStatus::WrongSession, {}};
    const auto found = state_->entries.find(frame.id);
    if (found == state_->entries.end()) return {PresentStatus::Stale, {}};
    auto& entry = found->second;
    entry.prune_pending();
    if (entry.pending.empty() || entry.pending.front().lock() != permit) return {PresentStatus::Stale, {}};
    const auto status = state_->check(frame, entry, entry.sequence + 1, entry.capture);
    if (status != PresentStatus::Accepted) return {status, {}};
    entry.pending.pop_front();
    const bool alpha = frame.format == FullFrame::Format::PremultipliedRgba32;
    if (bytes.size() != payload_size(frame) ||
        (alpha && !premultiplied(bytes))) {
        entry.pending.clear();
        return {PresentStatus::Invalid, {}};
    }

    if (!frame.regions.empty()) {
        if (still_current && !still_current()) {
            entry.pending.clear();
            return {PresentStatus::Stale, {}};
        }
        entry.widget->apply(frame, bytes, channels(frame.format));
        entry.sequence = frame.sequence;
        entry.capture = frame.capture;
        return {PresentStatus::Accepted, {}};
    }

    const QImage::Format target_fmt = alpha ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32;
    if (QImage* existing = entry.widget->reusable_image(
            static_cast<int>(frame.width), static_cast<int>(frame.height), target_fmt)) {
        if (still_current && !still_current()) return {PresentStatus::Stale, {}};
        const auto* src = reinterpret_cast<const unsigned char*>(bytes.data());
        const auto dst_stride = static_cast<std::size_t>(existing->bytesPerLine());
        if (alpha) {
            rgba32_rect_to_argb32(src, frame.stride, existing->bits(), dst_stride, frame.width, frame.height);
        } else {
            rgb24_rect_to_rgb32(src, frame.stride, existing->bits(), dst_stride, frame.width, frame.height);
        }
        entry.generation = frame.generation;
        entry.sequence = 0;
        entry.format = frame.format;
        entry.capture = frame.capture;
        entry.refresh = 0;
        entry.widget->notify_full_inplace();
        if (!state_->first_reported && entry.surface.counted && ordinary(entry.surface.role) &&
            entry.widget->isVisible() && entry.widget->windowHandle()) {
            state_->first_reported = true;
            return {PresentStatus::Accepted, FirstContent{state_->session, frame.id, frame.epoch,
                                                          std::chrono::steady_clock::now()}};
        }
        return {PresentStatus::Accepted, {}};
    }

    Backing next{permit->reservation(), QImage(static_cast<int>(frame.width), static_cast<int>(frame.height), target_fmt)};
    if (next.image.isNull() || static_cast<std::uint64_t>(next.image.sizeInBytes()) != next.charge.bytes()) {
        return {PresentStatus::Resource, {}};
    }
    const auto* src = reinterpret_cast<const unsigned char*>(bytes.data());
    const auto dst_stride = static_cast<std::size_t>(next.image.bytesPerLine());
    if (alpha) {
        rgba32_rect_to_argb32(src, frame.stride, next.image.bits(), dst_stride, frame.width, frame.height);
    } else {
        rgb24_rect_to_rgb32(src, frame.stride, next.image.bits(), dst_stride, frame.width, frame.height);
    }

    // GUI thread commits atomically without re-entering the event loop.
    if (still_current && !still_current()) return {PresentStatus::Stale, {}};
    entry.generation = frame.generation;
    entry.sequence = 0;
    entry.format = frame.format;
    entry.capture = frame.capture;
    entry.refresh = 0;
    entry.widget->accept(std::move(next));
    if (!state_->first_reported && entry.surface.counted && ordinary(entry.surface.role) &&
        entry.widget->isVisible() && entry.widget->windowHandle()) {
        state_->first_reported = true;
        return {PresentStatus::Accepted, FirstContent{state_->session, frame.id, frame.epoch,
                                                      std::chrono::steady_clock::now()}};
    }
    return {PresentStatus::Accepted, {}};
}

std::optional<std::uintptr_t> Presentation::native_window(Lifetime id) const {
    if (!gui_owner()) return {};
    const auto found = state_->entries.find(id);
    if (found == state_->entries.end()) return {};
    return static_cast<std::uintptr_t>(found->second.widget->winId());
}

}  // namespace xgshell::client
