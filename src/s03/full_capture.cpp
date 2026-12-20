#include "xgshell/s03/full_capture.hpp"
#include "xgshell/s03/damage_planner.hpp"

#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrender.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <sys/shm.h>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <tmmintrin.h>
#endif

namespace xgshell::s03 {
namespace {

using s02::X11Request;
using s02::X11WindowObserver;

CaptureStatus status_for(X11Request result) {
    switch (result) {
    case X11Request::Complete: return CaptureStatus::Captured;
    case X11Request::Unavailable: return CaptureStatus::Stale;
    case X11Request::Failed: return CaptureStatus::X11Failure;
    case X11Request::Disconnected: return CaptureStatus::Disconnected;
    }
    return CaptureStatus::X11Failure;
}

bool eligible(const s02::WindowRecord& record) {
    const bool visible_popup = record.state == s02::WindowState::Discovered &&
        (record.role == s02::WindowRole::Popup || record.role == s02::WindowRole::Tooltip ||
         record.role == s02::WindowRole::Splash);
    return (record.state == s02::WindowState::Normal || visible_popup) &&
        record.role != s02::WindowRole::Unknown &&
        record.observation.mapped && !record.observation.input_only &&
        !record.observation.wm_frame_or_internal;
}

bool fits(const s02::Rect& geometry, const CaptureLimits& limits) {
    return geometry.width > 0 && geometry.height > 0 &&
        geometry.width <= std::min(limits.axis, 65535U) &&
        geometry.height <= std::min(limits.axis, 65535U) &&
        static_cast<std::uint64_t>(geometry.width) * geometry.height <= limits.area;
}

struct PixmapOwner {
    X11WindowObserver& observer;
    Pixmap value = 0;
    ~PixmapOwner() {
        if (!value) return;
        observer.checked_request(value, [&](Display* d) {
            XFreePixmap(d, value);
            XFlush(d);
        }, false);
    }
};

struct ImageOwner {
    XImage* value = nullptr;
    bool external_data = false;
    ~ImageOwner() {
        if (value) {
            if (external_data) value->data = nullptr;
            XDestroyImage(value);
        }
    }
};

struct Layout {
    std::array<unsigned, 4> shifts{};
    unsigned channels = 3;
    unsigned bpp = 0;
    unsigned scanline_pad = 32;
};

std::size_t stride_for(const Layout& layout, unsigned width) noexcept {
    const auto row_bits = static_cast<std::uint64_t>(width) * layout.bpp;
    return static_cast<std::size_t>(((row_bits + layout.scanline_pad - 1) / layout.scanline_pad) *
                                    layout.scanline_pad / 8);
}

struct PixmapFormat {
    int depth = 0;
    unsigned bpp = 0;
    unsigned scanline_pad = 32;
};

std::optional<Layout> layout_for(Display* display, const XWindowAttributes& attr,
                                 const std::vector<PixmapFormat>& formats) {
    if (!attr.visual || attr.visual->c_class != TrueColor || (attr.depth != 24 && attr.depth != 32)) return {};
    const auto* format = XRenderFindVisualFormat(display, attr.visual);
    if (!format || format->type != PictTypeDirect || format->depth != attr.depth) return {};
    const auto& direct = format->direct;
    Layout layout;
    if (direct.alphaMask != 0) {
        if (direct.alphaMask != 255 || attr.depth != 32) return {};
        layout.channels = 4;
    }
    const short shifts[] = {direct.red, direct.green, direct.blue, direct.alpha};
    const short masks[] = {direct.redMask, direct.greenMask, direct.blueMask, direct.alphaMask};
    std::uint32_t occupied = 0;
    for (unsigned i = 0; i < layout.channels; ++i) {
        if (masks[i] != 255 || shifts[i] < 0 || shifts[i] > 24) return {};
        layout.shifts[i] = static_cast<unsigned>(shifts[i]);
        const auto mask = 255U << layout.shifts[i];
        if (occupied & mask) return {};
        occupied |= mask;
    }
    if ((255UL << layout.shifts[0]) != attr.visual->red_mask ||
        (255UL << layout.shifts[1]) != attr.visual->green_mask ||
        (255UL << layout.shifts[2]) != attr.visual->blue_mask) return {};
    for (const auto& candidate : formats) {
        if (candidate.depth != attr.depth) continue;
        if (candidate.bpp == 24 && occupied > 0xffffffU) return {};
        layout.bpp = candidate.bpp;
        layout.scanline_pad = candidate.scanline_pad;
        return layout;
    }
    return {};
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("ssse3")))
void bgrx32_to_rgb24_ssse3(const std::uint8_t* src_base, std::size_t raw_stride,
                           unsigned width, unsigned height, std::uint8_t* dst) noexcept {
    const __m128i mask = _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    for (unsigned y = 0; y < height; ++y) {
        const auto* src = src_base + y * raw_stride;
        unsigned x = 0;
        for (; x + 8 <= width; x += 8, src += 32, dst += 24) {
            __m128i v0, v1;
            std::memcpy(&v0, src, 16);
            std::memcpy(&v1, src + 16, 16);
            const __m128i rgb0 = _mm_shuffle_epi8(v0, mask);
            const __m128i rgb1 = _mm_shuffle_epi8(v1, mask);
            const __m128i out0 = _mm_or_si128(rgb0, _mm_slli_si128(rgb1, 12));
            const auto out1 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(rgb1, 4)));
            std::memcpy(dst, &out0, 16);
            std::memcpy(dst + 16, &out1, 8);
        }
        for (; x + 4 <= width; x += 4, src += 16, dst += 12) {
            __m128i v;
            std::memcpy(&v, src, 16);
            const __m128i rgb = _mm_shuffle_epi8(v, mask);
            const auto lo = static_cast<std::uint64_t>(_mm_cvtsi128_si64(rgb));
            const auto hi = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(rgb, 8)));
            std::memcpy(dst, &lo, 8);
            std::memcpy(dst + 8, &hi, 4);
        }
        for (; x < width; ++x, src += 4, dst += 3) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
        }
    }
}

__attribute__((target("ssse3")))
bool bgra32_to_rgba32_ssse3(const std::uint8_t* src_base, std::size_t raw_stride,
                            unsigned width, unsigned height, std::uint8_t* dst) noexcept {
    const __m128i swap_mask = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    const __m128i alpha_mask = _mm_setr_epi8(3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
    for (unsigned y = 0; y < height; ++y) {
        const auto* src = src_base + y * raw_stride;
        unsigned x = 0;
        for (; x + 4 <= width; x += 4, src += 16, dst += 16) {
            __m128i v;
            std::memcpy(&v, src, 16);
            const __m128i rgba = _mm_shuffle_epi8(v, swap_mask);
            const __m128i alphas = _mm_shuffle_epi8(rgba, alpha_mask);
            const __m128i mx = _mm_max_epu8(rgba, alphas);
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(mx, alphas)) != 0xFFFF) return false;
            std::memcpy(dst, &rgba, 16);
        }
        for (; x < width; ++x, src += 4, dst += 4) {
            const std::uint8_t r = src[2], g = src[1], b = src[0], a = src[3];
            if (std::max({r, g, b}) > a) return false;
            dst[0] = r;
            dst[1] = g;
            dst[2] = b;
            dst[3] = a;
        }
    }
    return true;
}
#endif

bool normalize_into(const XImage& raw, const Layout& layout, unsigned width, unsigned height,
                    std::size_t raw_stride, std::uint8_t* dst) {
    if (!raw.data || raw.format != ZPixmap || raw.xoffset != 0 || raw.width != static_cast<int>(width) ||
        raw.height != static_cast<int>(height) || raw.bits_per_pixel != static_cast<int>(layout.bpp) ||
        raw.bytes_per_line != static_cast<int>(raw_stride) ||
        (raw.byte_order != LSBFirst && raw.byte_order != MSBFirst)) return false;

    // Fast path for native little-endian BGRX32/BGRA32 used by standard Xvfb visuals.
    const bool fast_bgr32 = raw.byte_order == LSBFirst && layout.bpp == 32 &&
        layout.shifts[0] == 16 && layout.shifts[1] == 8 && layout.shifts[2] == 0 &&
        (layout.channels == 3 || layout.shifts[3] == 24);
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (fast_bgr32) {
        static const bool has_ssse3 = __builtin_cpu_supports("ssse3");
        if (has_ssse3) {
            const auto* src = reinterpret_cast<const std::uint8_t*>(raw.data);
            if (layout.channels == 3) {
                bgrx32_to_rgb24_ssse3(src, raw_stride, width, height, dst);
                return true;
            }
            return bgra32_to_rgba32_ssse3(src, raw_stride, width, height, dst);
        }
    }
#endif
    if (fast_bgr32 && layout.channels == 3) {
        for (unsigned y = 0; y < height; ++y) {
            const auto* src = reinterpret_cast<const std::uint8_t*>(raw.data) + y * raw_stride;
            for (unsigned x = 0; x < width; ++x, src += 4, dst += 3) {
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
            }
        }
        return true;
    }
    if (fast_bgr32 && layout.channels == 4) {
        for (unsigned y = 0; y < height; ++y) {
            const auto* src = reinterpret_cast<const std::uint8_t*>(raw.data) + y * raw_stride;
            for (unsigned x = 0; x < width; ++x, src += 4, dst += 4) {
                const std::uint8_t r = src[2], g = src[1], b = src[0], a = src[3];
                if (std::max({r, g, b}) > a) return false;
                dst[0] = r;
                dst[1] = g;
                dst[2] = b;
                dst[3] = a;
            }
        }
        return true;
    }

    const auto octets = layout.bpp / 8;
    for (unsigned y = 0; y < height; ++y) {
        const auto* source = reinterpret_cast<const unsigned char*>(raw.data) + y * raw_stride;
        for (unsigned x = 0; x < width; ++x, source += octets, dst += layout.channels) {
            std::uint32_t pixel = 0;
            for (unsigned b = 0; b < octets; ++b) {
                const auto at = raw.byte_order == LSBFirst ? b : octets - b - 1;
                pixel |= static_cast<std::uint32_t>(source[at]) << (8 * b);
            }
            for (unsigned c = 0; c < layout.channels; ++c) {
                dst[c] = static_cast<std::uint8_t>(pixel >> layout.shifts[c]);
            }
            if (layout.channels == 4 &&
                std::max({dst[0], dst[1], dst[2]}) > dst[3]) return false;
        }
    }
    return true;
}

}  // namespace

// Reuses one attached SysV shared-memory buffer across frames to avoid per-frame shmget/XShmAttach churn.
struct FullCapture::ShmCache {
    X11WindowObserver& observer;
    XShmSegmentInfo segment{};
    std::size_t capacity = 0;
    bool attached = false;
    bool removed = false;
    XserverRegion damage_region = 0;
    std::vector<PixmapFormat> formats;
    std::map<std::pair<VisualID, int>, std::optional<Layout>> layouts;

    explicit ShmCache(X11WindowObserver& display) : observer(display) { segment.shmid = -1; }
    ~ShmCache() {
        if (damage_region) {
            observer.checked_request(0, [&](Display* d) { XFixesDestroyRegion(d, damage_region); });
            damage_region = 0;
        }
        release();
    }

    void release() {
        if (attached) observer.checked_request(0, [&](Display* d) { XShmDetach(d, &segment); });
        attached = false;
        if (segment.shmaddr) ::shmdt(segment.shmaddr);
        segment.shmaddr = nullptr;
        if (segment.shmid >= 0 && !removed) ::shmctl(segment.shmid, IPC_RMID, nullptr);
        segment.shmid = -1;
        removed = false;
        capacity = 0;
    }

    bool ensure(std::size_t needed, std::size_t cap_limit) {
        if (needed == 0 || needed > cap_limit) return false;
        if (attached && capacity >= needed) return true;
        release();
        const std::size_t alloc_size = std::min(cap_limit, std::max<std::size_t>(needed, 65536));
        segment.shmid = ::shmget(IPC_PRIVATE, alloc_size, IPC_CREAT | 0600);
        if (segment.shmid < 0) return false;
        void* mapped = ::shmat(segment.shmid, nullptr, 0);
        if (mapped == reinterpret_cast<void*>(-1)) {
            ::shmctl(segment.shmid, IPC_RMID, nullptr);
            segment.shmid = -1;
            return false;
        }
        segment.shmaddr = static_cast<char*>(mapped);
        segment.readOnly = False;
        Bool ok = False;
        const auto result = observer.checked_request(0, [&](Display* d) { ok = XShmAttach(d, &segment); });
        attached = ok && result == X11Request::Complete;
        removed = ::shmctl(segment.shmid, IPC_RMID, nullptr) == 0;
        if (!attached || !removed) {
            release();
            return false;
        }
        capacity = alloc_size;
        return true;
    }
};

FullCapture::FullCapture(X11WindowObserver& observer, protocol::ReservationPool pool, CaptureLimits limits)
    : observer_(observer), pool_(std::move(pool)), limits_(limits),
      shm_cache_(std::make_unique<ShmCache>(observer)) {}

std::unique_ptr<FullCapture> FullCapture::open(X11WindowObserver& observer, protocol::ReservationPool pool,
                                               CaptureStatus& status, CaptureLimits limits) {
    auto owner = std::unique_ptr<FullCapture>(new FullCapture(observer, std::move(pool), limits));
    auto& caps = owner->capabilities_;
    bool required = false;
    const auto result = observer.checked_request(0, [&](Display* d) {
        int event = 0, error = 0;
        required = XCompositeQueryExtension(d, &event, &error) &&
            XCompositeQueryVersion(d, &caps.composite_major, &caps.composite_minor) &&
            (caps.composite_major > 0 || caps.composite_minor >= 2) &&
            XDamageQueryExtension(d, &owner->damage_event_, &error) &&
            XDamageQueryVersion(d, &caps.damage_major, &caps.damage_minor) && caps.damage_major >= 1 &&
            XFixesQueryExtension(d, &owner->fixes_event_, &error) &&
            XFixesQueryVersion(d, &caps.fixes_major, &caps.fixes_minor) && caps.fixes_major >= 2 &&
            XRenderQueryExtension(d, &event, &error);
        if (required) owner->shm_cache_->damage_region = XFixesCreateRegion(d, nullptr, 0);
        Bool pixmaps = False;
        caps.shared_memory = XShmQueryExtension(d) && XShmQueryVersion(d, &caps.shm_major, &caps.shm_minor, &pixmaps);
        int fmt_count = 0;
        auto fmts = std::unique_ptr<XPixmapFormatValues, decltype(&XFree)>(XListPixmapFormats(d, &fmt_count), XFree);
        if (fmts) {
            for (int i = 0; i < fmt_count; ++i) {
                const int bits = fmts.get()[i].bits_per_pixel;
                const int pad = fmts.get()[i].scanline_pad;
                if ((bits == 24 || bits == 32) && (pad == 8 || pad == 16 || pad == 32)) {
                    owner->shm_cache_->formats.push_back(
                        {fmts.get()[i].depth, static_cast<unsigned>(bits), static_cast<unsigned>(pad)});
                }
            }
        }
    });
    status = result != X11Request::Complete ? status_for(result)
        : required ? CaptureStatus::Captured : CaptureStatus::Unsupported;
    return status == CaptureStatus::Captured ? std::move(owner) : nullptr;
}

FullCapture::~FullCapture() {
    if (watching_damage_) observer_.on_extension_event({});
    shm_cache_.reset();
    while (!redirected_.empty()) forget(redirected_.begin()->first);
}

void FullCapture::forget(s02::LifetimeId id) {
    const auto found = redirected_.find(id);
    if (found == redirected_.end()) return;
    const auto source = found->second;
    const auto xid = source.xid;
    redirected_.erase(found);
    if (source.damage) observer_.checked_request(source.damage, [&](Display* d) { XDamageDestroy(d, source.damage); });
    const auto current = observer_.registry().find(xid);
    if (current && current->lifetime_id == id) {
        observer_.checked_request(xid, [&](Display* d) { XCompositeUnredirectWindow(d, xid, CompositeRedirectAutomatic); });
    }
}

CaptureStatus FullCapture::current(s02::LifetimeId id, std::uint64_t epoch, s02::WindowRecord& record) {
    if (!observer_.poll()) return CaptureStatus::X11Failure;
    if (observer_.has_pending_updates()) return CaptureStatus::Busy;
    for (auto it = redirected_.begin(); it != redirected_.end();) {
        const auto current = observer_.registry().find(it->second.xid);
        const auto id_to_check = (it++)->first;
        if (!current || current->lifetime_id != id_to_check) forget(id_to_check);
    }
    const auto latest = observer_.registry().find_lifetime(id);
    if (!latest || latest->geometry_epoch != epoch) return CaptureStatus::Stale;
    if (!eligible(*latest)) return CaptureStatus::Unavailable;
    if (!fits(latest->observation.geometry, limits_)) {
        forget(id);
        return CaptureStatus::ResourceLimit;
    }
    record = *latest;
    return CaptureStatus::Captured;
}

CaptureStatus FullCapture::redirect(const s02::WindowRecord& record) {
    const auto id = record.lifetime_id;
    if (redirected_.count(id)) return CaptureStatus::Captured;
    if (redirected_.size() >= limits_.sources) return CaptureStatus::ResourceLimit;
    const auto xid = record.observation.xid;
    auto tracked = redirected_.emplace(id, Source{xid});
    const auto result = observer_.checked_request(xid, [&](Display* d) {
        XCompositeRedirectWindow(d, xid, CompositeRedirectAutomatic);
    });
    if (result != X11Request::Complete) redirected_.erase(tracked.first);
    return status_for(result);
}

CaptureStatus FullCapture::track(s02::LifetimeId id, std::uint64_t epoch) {
    s02::WindowRecord record;
    const auto state = current(id, epoch, record);
    return state == CaptureStatus::Captured ? redirect(record) : state;
}

CaptureStatus FullCapture::track_damage(s02::LifetimeId id, std::uint64_t epoch) {
    const auto status = track(id, epoch);
    if (status != CaptureStatus::Captured) return status;
    auto& source = redirected_.at(id);
    if (source.damage) return CaptureStatus::Captured;
    // DeltaRectangles keeps exact disjoint regions in Xorg; NonEmpty collapses to a bounding box.
    const auto result = observer_.checked_request(source.xid, [&](Display* d) {
        source.damage = XDamageCreate(d, source.xid, XDamageReportDeltaRectangles);
    });
    if (result != X11Request::Complete) {
        source.damage = 0;
        return status_for(result);
    }
    if (watching_damage_) return CaptureStatus::Captured;
    observer_.on_extension_event([this](const XEvent& event) {
        if (event.type != damage_event_ + XDamageNotify) return;
        XDamageNotifyEvent notification{};
        static_assert(sizeof(notification) <= sizeof(event));
        std::memcpy(&notification, &event, sizeof(notification));
        for (auto& item : redirected_) {
            if (item.second.damage == notification.damage) item.second.changed = true;
        }
    });
    watching_damage_ = true;
    return CaptureStatus::Captured;
}

CaptureResult FullCapture::capture(s02::LifetimeId id, std::uint64_t epoch, ReadPreference preference) {
    return read(id, epoch, preference, false);
}

CaptureResult FullCapture::capture_changes(s02::LifetimeId id, std::uint64_t epoch) {
    return read(id, epoch, ReadPreference::PreferSharedMemory, true);
}

CaptureResult FullCapture::read(s02::LifetimeId id, std::uint64_t epoch, ReadPreference preference,
                                bool changed_only) try {
    s02::WindowRecord record;
    auto state = current(id, epoch, record);
    if (state != CaptureStatus::Captured) return {state, {}};
    const auto tracked = redirected_.find(id);
    if (changed_only) {
        if (tracked == redirected_.end() || !tracked->second.damage) return {CaptureStatus::Unavailable, {}};
        if (!tracked->second.changed) return {CaptureStatus::Unchanged, {}};
    }
    const auto xid = record.observation.xid;
    const auto& geometry = record.observation.geometry;
    XWindowAttributes attr{};
    Status got = 0;
    std::vector<s02::Rect> raw_rects;
    bool clear_damage = tracked != redirected_.end() && tracked->second.damage;
    auto request = observer_.checked_request(xid, [&](Display* d) {
        if (clear_damage && !changed_only) {
            tracked->second.changed = false;
            XDamageSubtract(d, tracked->second.damage, 0, 0);
        }
        got = XGetWindowAttributes(d, xid, &attr);
        if (!changed_only || !got || attr.map_state != IsViewable || attr.c_class != InputOutput ||
            attr.width <= 0 || attr.height <= 0 || geometry.width != static_cast<unsigned>(attr.width) ||
            geometry.height != static_cast<unsigned>(attr.height) || attr.border_width < 0) return;
        tracked->second.changed = false;
        const auto region = shm_cache_->damage_region;
        XDamageSubtract(d, tracked->second.damage, 0, region);
        int count = 0;
        auto rects = std::unique_ptr<XRectangle, decltype(&XFree)>(XFixesFetchRegion(d, region, &count), XFree);
        if (rects && count > 0) {
            raw_rects.reserve(static_cast<std::size_t>(count));
            for (int i = 0; i < count; ++i) {
                raw_rects.push_back({rects.get()[i].x, rects.get()[i].y,
                                     rects.get()[i].width, rects.get()[i].height});
            }
        }
    }, false);
    if (request != X11Request::Complete) return {status_for(request), {}};
    if (!got || attr.map_state != IsViewable || attr.c_class != InputOutput) return {CaptureStatus::Unavailable, {}};
    if (attr.width <= 0 || attr.height <= 0 || geometry.width != static_cast<unsigned>(attr.width) ||
        geometry.height != static_cast<unsigned>(attr.height) || attr.border_width < 0) return {CaptureStatus::Stale, {}};

    std::vector<s02::Rect> areas;
    if (changed_only) {
        DamageMergePolicy policy;
        policy.max_regions = limits_.max_regions;
        const auto plan = plan_damage(raw_rects, geometry.width, geometry.height, policy);
        if (plan.kind == DamagePlan::Kind::Empty) return {CaptureStatus::Unchanged, {}};
        areas = plan.rects;
    } else {
        areas.push_back({0, 0, geometry.width, geometry.height});
    }
    if (attr.border_width > 32767) return {CaptureStatus::ResourceLimit, {}};

    std::optional<Layout> layout;
    if (!attr.visual) return {CaptureStatus::Unsupported, {}};
    const auto key = std::make_pair(attr.visual->visualid, attr.depth);
    if (const auto cached = shm_cache_->layouts.find(key); cached != shm_cache_->layouts.end()) {
        layout = cached->second;
    } else {
        request = observer_.checked_request(xid, [&](Display* d) {
            layout = layout_for(d, attr, shm_cache_->formats);
        });
        if (request != X11Request::Complete) return {status_for(request), {}};
        if (shm_cache_->layouts.size() < 32) shm_cache_->layouts.emplace(key, layout);
    }
    if (!layout) return {CaptureStatus::Unsupported, {}};

    std::uint64_t total_bytes = 0;
    std::uint64_t max_scratch = 0;
    for (const auto& area : areas) {
        const auto area_bytes = static_cast<std::uint64_t>(area.width) * area.height * layout->channels;
        const auto rect_scratch = static_cast<std::uint64_t>(stride_for(*layout, area.width)) * area.height;
        total_bytes += area_bytes;
        max_scratch = std::max(max_scratch, rect_scratch);
    }
    if (total_bytes == 0 || total_bytes > limits_.image_bytes || max_scratch > limits_.image_bytes ||
        total_bytes > std::numeric_limits<std::size_t>::max() ||
        max_scratch > std::numeric_limits<std::size_t>::max() ||
        serial_ == std::numeric_limits<std::uint64_t>::max()) return {CaptureStatus::ResourceLimit, {}};
    auto output_charge = pool_.reserve(total_bytes);
    const auto scratch_charge = pool_.reserve(max_scratch);
    if (!output_charge || !scratch_charge) return {CaptureStatus::ResourceLimit, {}};

    state = redirect(record);
    if (state != CaptureStatus::Captured) return {state, {}};
    PixmapOwner pixmap{observer_};
    Window root = 0;
    int x = 0, y = 0;
    unsigned pw = 0, ph = 0, border = 0, depth = 0;
    got = 0;
    request = observer_.checked_request(xid, [&](Display* d) {
        pixmap.value = XCompositeNameWindowPixmap(d, xid);
        if (pixmap.value) got = XGetGeometry(d, pixmap.value, &root, &x, &y, &pw, &ph, &border, &depth);
    }, false);
    if (request != X11Request::Complete || !pixmap.value) {
        if (request != X11Request::Complete) pixmap.value = 0;
        return {request == X11Request::Complete ? CaptureStatus::Unavailable : status_for(request), {}};
    }
    const auto inset = static_cast<unsigned>(attr.border_width);
    if (!got || root != observer_.root() || depth != static_cast<unsigned>(attr.depth) ||
        pw != geometry.width + 2 * inset || ph != geometry.height + 2 * inset) return {CaptureStatus::Stale, {}};

    auto image = std::make_shared<FullImage>();
    image->reservation_ = std::move(output_charge);
    image->pixel_bytes_ = static_cast<std::size_t>(total_bytes);
    image->pixels_ = std::make_unique_for_overwrite<std::uint8_t[]>(image->pixel_bytes_);

    const bool prefer_shm = preference == ReadPreference::PreferSharedMemory;
    bool use_shm = prefer_shm && capabilities_.shared_memory &&
                   shm_cache_->ensure(static_cast<std::size_t>(max_scratch),
                                      static_cast<std::size_t>(limits_.image_bytes));
    std::size_t write_offset = 0;
    bool used_shm = false;
    bool fell_back = false;

    for (const auto& area : areas) {
        const auto raw_stride = stride_for(*layout, area.width);
        const auto offset_x = static_cast<int>(area.x + inset);
        const auto offset_y = static_cast<int>(area.y + inset);
        auto* dst = image->pixels_.get() + write_offset;
        bool copied = false;
        if (use_shm) {
            ImageOwner shm_img{XShmCreateImage(observer_.display(), attr.visual, depth, ZPixmap,
                                               shm_cache_->segment.shmaddr, &shm_cache_->segment,
                                               area.width, area.height), true};
            if (shm_img.value && shm_img.value->bytes_per_line == static_cast<int>(raw_stride)) {
                request = observer_.checked_request(pixmap.value, [&](Display* d) {
                    got = XShmGetImage(d, pixmap.value, shm_img.value, offset_x, offset_y, AllPlanes);
                }, false);
                if (request == X11Request::Complete && got) {
                    if (!normalize_into(*shm_img.value, *layout, area.width, area.height, raw_stride, dst)) {
                        return {CaptureStatus::Unsupported, {}};
                    }
                    copied = true;
                    used_shm = true;
                }
            }
            if (!copied) use_shm = false;
        }
        if (!copied) {
            ImageOwner raw;
            request = observer_.checked_request(pixmap.value, [&](Display* d) {
                raw.value = XGetImage(d, pixmap.value, offset_x, offset_y, area.width, area.height, AllPlanes, ZPixmap);
            }, false);
            if (request != X11Request::Complete) return {status_for(request), {}};
            if (!raw.value) return {CaptureStatus::X11Failure, {}};
            if (!normalize_into(*raw.value, *layout, area.width, area.height, raw_stride, dst)) {
                return {CaptureStatus::Unsupported, {}};
            }
            if (prefer_shm) fell_back = true;
        }
        write_offset += static_cast<std::size_t>(area.width) * area.height * layout->channels;
    }

    s02::WindowRecord latest;
    state = current(id, epoch, latest);
    if (state != CaptureStatus::Captured) return {state, {}};
    if (latest.observation.xid != xid || latest.observation.geometry != geometry) return {CaptureStatus::Stale, {}};

    image->lifetime_ = id;
    image->epoch_ = epoch;
    image->serial_ = ++serial_;
    image->width_ = geometry.width;
    image->height_ = geometry.height;
    image->stride_ = areas.size() == 1 ? areas.front().width * layout->channels : 0;
    if (changed_only) image->regions_ = std::move(areas);
    image->format_ = layout->channels == 4 ? PixelFormat::PremultipliedRgba32 : PixelFormat::Rgb24;
    image->method_ = used_shm && !fell_back ? ReadMethod::SharedMemory : ReadMethod::GetImage;
    image->fallback_ = fell_back;
    return {CaptureStatus::Captured, std::move(image)};
} catch (const std::bad_alloc&) {
    return {CaptureStatus::ResourceLimit, {}};
}

}  // namespace xgshell::s03
