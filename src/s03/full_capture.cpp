#include "xgshell/s03/full_capture.hpp"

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
    return (record.state == s02::WindowState::Normal || visible_popup) && record.role != s02::WindowRole::Unknown &&
        record.observation.mapped && !record.observation.input_only && !record.observation.wm_frame_or_internal;
}

bool fits(const s02::Rect& geometry, const CaptureLimits& limits) {
    return geometry.width > 0 && geometry.height > 0 &&
        geometry.width <= std::min(limits.axis, 65535U) && geometry.height <= std::min(limits.axis, 65535U) &&
        static_cast<std::uint64_t>(geometry.width) * geometry.height <= limits.area;
}

struct PixmapOwner {
    X11WindowObserver& observer;
    Pixmap value = 0;
    ~PixmapOwner() {
        if (value) observer.checked_request(value, [&](Display* d) { XFreePixmap(d, value); });
    }
};

struct ImageOwner {
    XImage* value = nullptr;
    ~ImageOwner() { if (value) XDestroyImage(value); }
};

struct SharedImage {
    X11WindowObserver& observer;
    ImageOwner image;
    XShmSegmentInfo segment{};
    bool attached = false, removed = false;
    explicit SharedImage(X11WindowObserver& display) : observer(display) { segment.shmid = -1; }
    ~SharedImage() {
        if (attached) observer.checked_request(0, [&](Display* d) { XShmDetach(d, &segment); });
        if (image.value) image.value->data = nullptr; // SysV storage is released with shmdt.
        if (segment.shmaddr) ::shmdt(segment.shmaddr);
        if (segment.shmid >= 0 && !removed) ::shmctl(segment.shmid, IPC_RMID, nullptr);
    }
    bool allocate(Visual* visual, unsigned depth, unsigned width, unsigned height,
                  std::size_t stride, std::size_t size) {
        image.value = XShmCreateImage(observer.display(), visual, depth, ZPixmap, nullptr,
                                      &segment, width, height);
        if (!image.value || image.value->bytes_per_line != static_cast<int>(stride)) return false;
        segment.shmid = ::shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
        if (segment.shmid < 0) return false;
        void* mapped = ::shmat(segment.shmid, nullptr, 0);
        if (mapped == reinterpret_cast<void*>(-1)) return false;
        segment.shmaddr = static_cast<char*>(mapped);
        image.value->data = segment.shmaddr;
        Bool ok = False;
        const auto result = observer.checked_request(0, [&](Display* d) { ok = XShmAttach(d, &segment); });
        attached = ok && result == X11Request::Complete;
        // Once the server has attached, mark the segment for automatic removal.
        // It survives until both mappings are gone, including on process exit.
        removed = ::shmctl(segment.shmid, IPC_RMID, nullptr) == 0;
        return attached && removed;
    }
};

struct Layout {
    std::array<unsigned, 4> shifts{};
    unsigned channels = 3;
    unsigned bpp = 0;
    std::size_t stride = 0;
};

std::optional<Layout> layout_for(Display* display, const XWindowAttributes& attr, unsigned width) {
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
    int count = 0;
    auto formats = std::unique_ptr<XPixmapFormatValues, decltype(&XFree)>(XListPixmapFormats(display, &count), XFree);
    if (!formats) return {};
    for (int i = 0; i < count; ++i) {
        const auto& candidate = formats.get()[i];
        if (candidate.depth != attr.depth) continue;
        const int bits = candidate.bits_per_pixel, pad = candidate.scanline_pad;
        if ((bits != 24 && bits != 32) || (pad != 8 && pad != 16 && pad != 32) ||
            (bits == 24 && occupied > 0xffffffU)) return {};
        layout.bpp = static_cast<unsigned>(bits);
        const auto row_bits = static_cast<std::uint64_t>(width) * bits;
        layout.stride = static_cast<std::size_t>(((row_bits + pad - 1) / pad) * pad / 8);
        return layout;
    }
    return {};
}

bool normalize(const XImage& raw, const Layout& layout, unsigned width, unsigned height,
               std::vector<std::uint8_t>& pixels) {
    if (!raw.data || raw.format != ZPixmap || raw.xoffset != 0 || raw.width != static_cast<int>(width) ||
        raw.height != static_cast<int>(height) || raw.bits_per_pixel != static_cast<int>(layout.bpp) ||
        raw.bytes_per_line != static_cast<int>(layout.stride) ||
        (raw.byte_order != LSBFirst && raw.byte_order != MSBFirst)) return false;
    const auto octets = layout.bpp / 8;
    std::size_t out = 0;
    for (unsigned y = 0; y < height; ++y) {
        auto* source = reinterpret_cast<const unsigned char*>(raw.data) + y * layout.stride;
        for (unsigned x = 0; x < width; ++x, source += octets) {
            std::uint32_t pixel = 0;
            for (unsigned b = 0; b < octets; ++b) {
                const auto at = raw.byte_order == LSBFirst ? b : octets - b - 1;
                pixel |= static_cast<std::uint32_t>(source[at]) << (8 * b);
            }
            for (unsigned c = 0; c < layout.channels; ++c) {
                pixels[out + c] = static_cast<std::uint8_t>(pixel >> layout.shifts[c]);
            }
            if (layout.channels == 4 &&
                std::max({pixels[out], pixels[out + 1], pixels[out + 2]}) > pixels[out + 3]) return false;
            out += layout.channels;
        }
    }
    return true;
}

}  // namespace

FullCapture::FullCapture(X11WindowObserver& observer, protocol::ReservationPool pool, CaptureLimits limits)
    : observer_(observer), pool_(std::move(pool)), limits_(limits) {}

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
            XFixesQueryExtension(d, &event, &error) &&
            XFixesQueryVersion(d, &caps.fixes_major, &caps.fixes_minor) && caps.fixes_major >= 2 &&
            XRenderQueryExtension(d, &event, &error);
        Bool pixmaps = False;
        caps.shared_memory = XShmQueryExtension(d) && XShmQueryVersion(d, &caps.shm_major, &caps.shm_minor, &pixmaps);
    });
    status = result != X11Request::Complete ? status_for(result)
        : required ? CaptureStatus::Captured : CaptureStatus::Unsupported;
    return status == CaptureStatus::Captured ? std::move(owner) : nullptr;
}

FullCapture::~FullCapture() {
    if (watching_damage_) observer_.on_extension_event({});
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
    // Destroying a window also releases its redirection. Do not touch a
    // replacement window that acquired the same numeric XID.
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
    const auto result = observer_.checked_request(source.xid, [&](Display* d) {
        source.damage = XDamageCreate(d, source.xid, XDamageReportNonEmpty);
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
    const auto xid = record.observation.xid;
    XWindowAttributes attr{};
    Status got = 0;
    auto request = observer_.checked_request(xid, [&](Display* d) { got = XGetWindowAttributes(d, xid, &attr); });
    if (request != X11Request::Complete) return {status_for(request), {}};
    if (!got || attr.map_state != IsViewable || attr.c_class != InputOutput) return {CaptureStatus::Unavailable, {}};
    const auto& geometry = record.observation.geometry;
    if (attr.width <= 0 || attr.height <= 0 || geometry.width != static_cast<unsigned>(attr.width) ||
        geometry.height != static_cast<unsigned>(attr.height) || attr.border_width < 0) return {CaptureStatus::Stale, {}};
    s02::Rect area_to_read{0, 0, geometry.width, geometry.height};
    const auto tracked = redirected_.find(id);
    if (tracked != redirected_.end() && tracked->second.damage) {
        auto& source = tracked->second;
        if (changed_only && !source.changed) return {CaptureStatus::Unchanged, {}};
        source.changed = false;
        XRectangle extent{};
        int count = 0;
        request = observer_.checked_request(source.xid, [&](Display* d) {
            if (!changed_only) {
                XDamageSubtract(d, source.damage, 0, 0);
                return;
            }
            const auto region = XFixesCreateRegion(d, nullptr, 0);
            // Clear before reading. New drawing will be reported again.
            // Fetch only the bounding rectangle, even for fragmented paint.
            XDamageSubtract(d, source.damage, 0, region);
            XFixesRegionExtents(d, region, region);
            auto rects = std::unique_ptr<XRectangle, decltype(&XFree)>(
                XFixesFetchRegion(d, region, &count), XFree);
            XFixesDestroyRegion(d, region);
            if (rects && count == 1) extent = *rects;
        });
        if (request != X11Request::Complete) return {status_for(request), {}};
        if (changed_only) {
            if (count == 0) return {CaptureStatus::Unchanged, {}};
            if (count != 1 || !extent.width || !extent.height) return {CaptureStatus::X11Failure, {}};
            const auto left = std::max<int>(0, extent.x), top = std::max<int>(0, extent.y);
            const auto right = std::min<int>(geometry.width, extent.x + extent.width);
            const auto bottom = std::min<int>(geometry.height, extent.y + extent.height);
            if (left >= right || top >= bottom) return {CaptureStatus::Unchanged, {}};
            area_to_read = {left, top, static_cast<unsigned>(right - left), static_cast<unsigned>(bottom - top)};
        }
    } else if (changed_only) {
        return {CaptureStatus::Unavailable, {}};
    }
    const auto width = area_to_read.width, height = area_to_read.height;
    const auto area = static_cast<std::uint64_t>(width) * height;
    if (attr.border_width > 32767) return {CaptureStatus::ResourceLimit, {}};

    std::optional<Layout> layout;
    request = observer_.checked_request(xid, [&](Display* d) { layout = layout_for(d, attr, width); });
    if (request != X11Request::Complete) return {status_for(request), {}};
    if (!layout) return {CaptureStatus::Unsupported, {}};
    const auto bytes = area * layout->channels;
    const auto scratch_bytes = static_cast<std::uint64_t>(layout->stride) * height;
    if (bytes > limits_.image_bytes || scratch_bytes > limits_.image_bytes ||
        bytes > std::numeric_limits<std::size_t>::max() || scratch_bytes > std::numeric_limits<std::size_t>::max() ||
        serial_ == std::numeric_limits<std::uint64_t>::max()) return {CaptureStatus::ResourceLimit, {}};
    auto output_charge = pool_.reserve(bytes);
    const auto scratch_charge = pool_.reserve(scratch_bytes);
    if (!output_charge || !scratch_charge) return {CaptureStatus::ResourceLimit, {}};

    state = redirect(record);
    if (state != CaptureStatus::Captured) return {state, {}};
    PixmapOwner pixmap{observer_};
    request = observer_.checked_request(xid, [&](Display* d) { pixmap.value = XCompositeNameWindowPixmap(d, xid); });
    if (request != X11Request::Complete || !pixmap.value) {
        // A failed asynchronous naming request may still return an unused XID.
        pixmap.value = 0;
        return {request == X11Request::Complete ? CaptureStatus::Unavailable : status_for(request), {}};
    }

    Window root = 0;
    int x = 0, y = 0;
    unsigned pw = 0, ph = 0, border = 0, depth = 0;
    request = observer_.checked_request(pixmap.value, [&](Display* d) {
        got = XGetGeometry(d, pixmap.value, &root, &x, &y, &pw, &ph, &border, &depth);
    });
    if (request != X11Request::Complete) return {status_for(request), {}};
    const auto inset = static_cast<unsigned>(attr.border_width);
    if (!got || root != observer_.root() || depth != static_cast<unsigned>(attr.depth) ||
        pw != geometry.width + 2 * inset || ph != geometry.height + 2 * inset) return {CaptureStatus::Stale, {}};

    const auto offset_x = area_to_read.x + inset;
    const auto offset_y = area_to_read.y + inset;

    auto image = std::make_shared<FullImage>();
    image->reservation_ = std::move(output_charge);
    image->pixels_.resize(static_cast<std::size_t>(bytes));
    bool copied = false;
    const bool prefer_shm = preference == ReadPreference::PreferSharedMemory;
    if (prefer_shm && capabilities_.shared_memory) {
        SharedImage shared(observer_);
        if (shared.allocate(attr.visual, depth, width, height, layout->stride, scratch_bytes)) {
            request = observer_.checked_request(pixmap.value, [&](Display* d) {
                got = XShmGetImage(d, pixmap.value, shared.image.value, offset_x, offset_y, AllPlanes);
            });
            if (request == X11Request::Complete && got) {
                copied = normalize(*shared.image.value, *layout, width, height, image->pixels_);
                if (!copied) return {CaptureStatus::Unsupported, {}};
                image->method_ = ReadMethod::SharedMemory;
            }
        }
    }
    if (!copied) {
        // Release SHM before allocating conventional XImage storage. One
        // scratch reservation covers either path, never both at once.
        ImageOwner raw;
        request = observer_.checked_request(pixmap.value, [&](Display* d) {
            raw.value = XGetImage(d, pixmap.value, offset_x, offset_y, width, height, AllPlanes, ZPixmap);
        });
        if (request != X11Request::Complete) return {status_for(request), {}};
        if (!raw.value) return {CaptureStatus::X11Failure, {}};
        if (!normalize(*raw.value, *layout, width, height, image->pixels_)) return {CaptureStatus::Unsupported, {}};
        image->fallback_ = prefer_shm;
    }
    // The X server can resize, unmap or recycle the window while pixels were
    // being read. Reconcile before handing an immutable buffer to the caller.
    s02::WindowRecord latest;
    state = current(id, epoch, latest);
    if (state != CaptureStatus::Captured) return {state, {}};
    if (latest.observation.xid != xid || latest.observation.geometry != geometry) return {CaptureStatus::Stale, {}};
    image->lifetime_ = id;
    image->epoch_ = epoch;
    image->serial_ = ++serial_;
    image->width_ = geometry.width;
    image->height_ = geometry.height;
    image->stride_ = width * layout->channels;
    if (changed_only) image->region_ = area_to_read;
    image->format_ = layout->channels == 4 ? PixelFormat::PremultipliedRgba32 : PixelFormat::Rgb24;
    return {CaptureStatus::Captured, std::move(image)};
} catch (const std::bad_alloc&) {
    return {CaptureStatus::ResourceLimit, {}};
}

}  // namespace xgshell::s03
