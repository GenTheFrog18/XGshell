#pragma once

#include "xgshell/protocol/transfer.hpp"
#include "xgshell/server/x11_observer.hpp"

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace xgshell::server {

enum class CaptureStatus {
    Captured, Unavailable, Stale, Busy, ResourceLimit, Unsupported, X11Failure, Disconnected, Unchanged,
};
enum class PixelFormat { Rgb24, PremultipliedRgba32 };
enum class ReadMethod { SharedMemory, GetImage };
enum class ReadPreference { PreferSharedMemory, GetImageOnly };
enum class CaptureHint { Exact, VideoMotion };

struct CaptureLimits {
    unsigned axis = 4096;
    std::uint64_t area = 8294400;
    std::uint64_t image_bytes = 32 * 1024 * 1024;
    std::size_t sources = 32;
    unsigned max_regions = 64;
};

struct CaptureCapabilities {
    int composite_major = 0, composite_minor = 0;
    int damage_major = 0, damage_minor = 0;
    int fixes_major = 0, fixes_minor = 0;
    int shm_major = 0, shm_minor = 0;
    bool shared_memory = false;
};

class FullImage {
public:
    LifetimeId lifetime() const { return lifetime_; }
    std::uint64_t epoch() const { return epoch_; }
    std::uint64_t serial() const { return serial_; }
    unsigned width() const { return width_; }
    unsigned height() const { return height_; }
    unsigned stride() const { return stride_; }
    std::optional<Rect> region() const {
        return regions_.size() == 1 ? std::optional<Rect>(regions_.front()) : std::nullopt;
    }
    const std::vector<Rect>& regions() const { return regions_; }
    PixelFormat format() const { return format_; }
    ReadMethod method() const { return method_; }
    bool fell_back() const { return fallback_; }
    bool is_raw_bgrx32() const noexcept { return raw_bgrx32_; }
    std::span<const std::uint8_t> pixels() const noexcept { return {pixels_.get(), pixel_bytes_}; }

private:
    friend class FullCapture;
    protocol::Reservation reservation_;
    std::unique_ptr<std::uint8_t[]> pixels_;
    std::size_t pixel_bytes_ = 0;
    LifetimeId lifetime_ = 0;
    std::uint64_t epoch_ = 0, serial_ = 0;
    unsigned width_ = 0, height_ = 0, stride_ = 0;
    PixelFormat format_ = PixelFormat::Rgb24;
    ReadMethod method_ = ReadMethod::GetImage;
    bool fallback_ = false;
    bool raw_bgrx32_ = false;
    std::vector<Rect> regions_;
};

struct CaptureResult {
    CaptureStatus status;
    std::shared_ptr<const FullImage> image;
};

class FullCapture {
public:
    static std::unique_ptr<FullCapture> open(X11WindowObserver& observer,
        protocol::ReservationPool pool, CaptureStatus& status, CaptureLimits limits = {});
    ~FullCapture();
    FullCapture(const FullCapture&) = delete;
    FullCapture& operator=(const FullCapture&) = delete;

    const CaptureCapabilities& capabilities() const { return capabilities_; }
    int fixes_event_base() const { return fixes_event_; }
    CaptureStatus track(LifetimeId id, std::uint64_t epoch);
    CaptureStatus track_damage(LifetimeId id, std::uint64_t epoch);
    void forget(LifetimeId id);
    CaptureResult capture(LifetimeId id, std::uint64_t epoch,
                          ReadPreference preference = ReadPreference::PreferSharedMemory);
    CaptureResult capture_changes(LifetimeId id, std::uint64_t epoch,
                                  CaptureHint hint = CaptureHint::Exact);
    CaptureResult capture_region(LifetimeId id, std::uint64_t epoch, Rect rect);

private:
    struct ShmCache;
    FullCapture(X11WindowObserver& observer, protocol::ReservationPool pool, CaptureLimits limits);
    CaptureStatus current(LifetimeId id, std::uint64_t epoch, WindowRecord& record);
    CaptureStatus redirect(const WindowRecord& record);
    CaptureResult read(LifetimeId id, std::uint64_t epoch, ReadPreference preference,
                       bool changed_only, std::optional<Rect> forced_region = std::nullopt,
                       CaptureHint hint = CaptureHint::Exact);

    struct ShadowFrame {
        std::uint64_t epoch = 0;
        unsigned width = 0;
        unsigned height = 0;
        PixelFormat format = PixelFormat::Rgb24;
        bool raw_bgr32 = false;
        std::unique_ptr<std::uint8_t[]> pixels;
        std::size_t bytes = 0;
        std::uint64_t last_used = 0;
    };

    struct CachedPixmap {
        unsigned long pixmap = 0;
        std::uint64_t epoch = 0;
        unsigned width = 0;
        unsigned height = 0;
        unsigned inset = 0;
        unsigned depth = 0;
        unsigned long visual_id = 0;
        unsigned long colormap = 0;
        void* visual = nullptr;
    };

    struct Source {
        Xid xid = 0;
        int redirect_mode = 0;
        unsigned long damage = 0;
        bool changed = false;
        std::vector<Rect> deferred_rects;
        ShadowFrame shadow;
        CachedPixmap cached_pixmap;
    };

    void drop_pixmap(Source& source) noexcept;
    void drop_shadow(Source& source) noexcept;
    std::uint8_t* prepare_shadow_buffer(Source& source, std::size_t needed) noexcept;
    void store_shadow(Source& source, std::uint64_t epoch, unsigned width, unsigned height,
                      PixelFormat format, bool raw_bgr32, std::span<const std::uint8_t> pixels) noexcept;

    X11WindowObserver& observer_;
    protocol::ReservationPool pool_;
    CaptureLimits limits_;
    CaptureCapabilities capabilities_;
    std::unique_ptr<ShmCache> shm_cache_;
    std::map<LifetimeId, Source> redirected_;
    std::size_t shadow_bytes_used_ = 0;
    std::uint64_t shadow_tick_ = 0;
    int damage_event_ = 0;
    int fixes_event_ = 0;
    bool watching_damage_ = false;
    std::uint64_t serial_ = 0;
};

}  // namespace xgshell::server
