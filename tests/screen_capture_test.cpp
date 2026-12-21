#include "xgshell/server/session_supervisor.hpp"
#include "xgshell/server/screen_capture.hpp"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xrender.h>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>

namespace {
bool fail_attach = false;
unsigned refused_attaches = 0;
}

extern "C" Status __real_XShmAttach(Display*, XShmSegmentInfo*);
extern "C" Status __wrap_XShmAttach(Display* display, XShmSegmentInfo* segment) {
    if (!fail_attach) return __real_XShmAttach(display, segment);
    ++refused_attaches;
    return False;
}

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace xgshell::server;
using xgshell::protocol::ReservationPool;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Scratch {
    fs::path path;
    Scratch() {
        auto name = (fs::temp_directory_path() / "xgshell-capture-test.XXXXXX").string();
        check(::mkdtemp(name.data()) != nullptr, "create private fixture directory");
        path = name;
    }
    ~Scratch() { std::error_code error; fs::remove_all(path, error); }
};

xgshell::common::SessionResources resources_for(const fs::path& path) {
    xgshell::common::SessionResources resources;
    resources.runtime_directory = (path / "xgshell-display").string();
    resources.xauthority = resources.runtime_directory + "/authority";
    resources.wm_config = resources.runtime_directory + "/openbox.xml";
    resources.private_wm_config = true;
    return resources;
}

struct DisplaySession {
    xgshell::server::SessionSupervisor supervisor;
    explicit DisplaySession(const fs::path& path) : supervisor(resources_for(path)) {}
    ~DisplaySession() {
        if (supervisor.stop_ordered(1000, 1000).complete) supervisor.cleanup_owned_files();
    }
    void start() {
        check(supervisor.start_xvfb(640, 480, 24), "start private Xvfb");
        check(supervisor.wait_for_x_ready(3000), "authenticate private Xvfb");
        check(supervisor.start_openbox() && supervisor.wait_for_wm_ready(3000), "start private Openbox");
        check(::setenv("XAUTHORITY", supervisor.resources().xauthority.c_str(), 1) == 0,
              "authenticate test connections");
    }
    void stop() {
        const auto number = supervisor.resources().display.substr(1);
        check(supervisor.stop_ordered(1000, 1000).complete && supervisor.cleanup_owned_files(),
              "clean up owned display and runtime");
        check(!fs::exists("/tmp/.X" + number + "-lock") &&
              !fs::exists("/tmp/.X11-unix/X" + number), "owned Xvfb socket or lock remains");
    }
};

WindowRecord wait_window(X11WindowObserver& observer, Window window,
                         const std::function<bool(const WindowRecord&)>& wanted) {
    const auto until = std::chrono::steady_clock::now() + 3s;
    do {
        check(observer.poll(), "poll window registry");
        const auto record = observer.registry().find(window);
        if (record && wanted(*record) && !observer.has_pending_updates()) return *record;
        std::this_thread::sleep_for(10ms);
    } while (std::chrono::steady_clock::now() < until);
    throw std::runtime_error("missing expected window state");
}

CaptureResult take(FullCapture& capturer, const WindowRecord& record,
                   ReadPreference preference = ReadPreference::PreferSharedMemory) {
    const auto until = std::chrono::steady_clock::now() + 2s;
    do {
        auto result = capturer.capture(record.lifetime_id, record.geometry_epoch, preference);
        if (result.status != CaptureStatus::Busy) return result;
        std::this_thread::sleep_for(10ms);
    } while (std::chrono::steady_clock::now() < until);
    throw std::runtime_error("capture observer stayed busy");
}

class Painter {
public:
    explicit Painter(Display* display) : display_(display) {}
    void blocks(Window window, unsigned width, unsigned height, unsigned long first, unsigned long second) {
        GC gc = XCreateGC(display_, window, 0, nullptr);
        XSetForeground(display_, gc, first);
        XFillRectangle(display_, window, gc, 0, 0, width / 2, height);
        XSetForeground(display_, gc, second);
        XFillRectangle(display_, window, gc, width / 2, 0, width - width / 2, height);
        XFreeGC(display_, gc);
        XSync(display_, False);
    }
private:
    Display* display_;
};

void verify_pixels(const FullImage& image, const std::array<std::uint8_t, 4>& left,
                   const std::array<std::uint8_t, 4>& right, unsigned channels) {
    check(image.stride() == image.width() * channels &&
          image.pixels().size() == static_cast<std::size_t>(image.stride()) * image.height(), "tight output stride");
    for (unsigned y = 0; y < image.height(); ++y) {
        for (unsigned x = 0; x < image.width(); ++x) {
            const auto& expected = x < image.width() / 2 ? left : right;
            for (unsigned c = 0; c < channels; ++c) {
                check(image.pixels()[y * image.stride() + x * channels + c] == expected[c], "pixel mismatch");
            }
        }
    }
}

void capture_pixels(X11WindowObserver& observer, FullCapture& capturer, ReservationPool& pool,
                    Display* draw, bool no_shm) {
    const auto root = DefaultRootWindow(draw);
    Painter painter(draw);
    const auto window = XCreateSimpleWindow(draw, root, 60, 60, 131, 93, 2, 0, 0);
    XStoreName(draw, window, "capture fixture");
    XMapWindow(draw, window);
    XSync(draw, False);
    const auto normal = [](const WindowRecord& entry) { return entry.state == WindowState::Normal; };
    auto record = wait_window(observer, window, normal);
    check(capturer.track_damage(record.lifetime_id, record.geometry_epoch) == CaptureStatus::Captured,
          "register damage before the initial snapshot");

    const std::array<std::uint8_t, 4> red{166, 32, 16, 255}, blue{22, 58, 225, 255};
    painter.blocks(window, 131, 93, 0xa62010, 0x163ae1);
    auto first = take(capturer, record);
    check(first.image && first.image->lifetime() == record.lifetime_id &&
          first.image->epoch() == record.geometry_epoch && first.image->width() == 131 && first.image->height() == 93 &&
          first.image->format() == PixelFormat::Rgb24, "owned RGB frame identity and geometry");
    check(no_shm ? first.image->method() == ReadMethod::GetImage && first.image->fell_back()
                 : first.image->method() == ReadMethod::SharedMemory && !first.image->fell_back(),
          "exercise the expected actual X11 image path");
    verify_pixels(*first.image, red, blue, 3);

    // Exercise odd-width border-adjacent sparse updates across two back-to-back draws.
    for (const auto& rect : {Rect{126, 90, 5, 3}, Rect{0, 0, 3, 7}}) {
        const GC gc = XCreateGC(draw, window, 0, nullptr);
        XSetForeground(draw, gc, 0x3f206e);
        XFillRectangle(draw, window, gc, rect.x, rect.y, rect.width, rect.height);
        XFreeGC(draw, gc);
        XSync(draw, False);
        const auto until = std::chrono::steady_clock::now() + 2s;
        CaptureResult changed{CaptureStatus::Unchanged, {}};
        do {
            changed = capturer.capture_changes(record.lifetime_id, record.geometry_epoch);
            if (changed.image) break;
            check(changed.status == CaptureStatus::Unchanged || changed.status == CaptureStatus::Busy,
                  "damage capture reported a failure");
            std::this_thread::sleep_for(10ms);
        } while (std::chrono::steady_clock::now() < until);
        check(changed.image && changed.image->region() == rect && changed.image->stride() == rect.width * 3 &&
              changed.image->pixels().size() == rect.width * rect.height * 3, "sparse bounds in client coordinates");
        const std::array<std::uint8_t, 3> expected{0x3f, 0x20, 0x6e};
        for (std::size_t i = 0; i < changed.image->pixels().size(); ++i) {
            check(changed.image->pixels()[i] == expected[i % expected.size()], "sparse normalized pixels");
        }
    }

    // Two separate X11 draws in distant corners must stay separate instead of inflating to the full bounding box.
    {
        const GC gc = XCreateGC(draw, window, 0, nullptr);
        XSetForeground(draw, gc, 0x10a030);
        XFillRectangle(draw, window, gc, 0, 0, 10, 10);
        XSetForeground(draw, gc, 0x20b040);
        XFillRectangle(draw, window, gc, 120, 80, 10, 10);
        XFreeGC(draw, gc);
        XSync(draw, False);
        const auto until = std::chrono::steady_clock::now() + 2s;
        CaptureResult multi{CaptureStatus::Unchanged, {}};
        do {
            multi = capturer.capture_changes(record.lifetime_id, record.geometry_epoch);
            if (multi.image) break;
            std::this_thread::sleep_for(10ms);
        } while (std::chrono::steady_clock::now() < until);
        if (!multi.image || multi.image->regions().size() != 2 ||
            multi.image->pixels().size() != 2 * 10 * 10 * 3) {
            std::cerr << "multi regions=" << (multi.image ? multi.image->regions().size() : 0)
                      << " pixels=" << (multi.image ? multi.image->pixels().size() : 0);
            if (multi.image) {
                for (const auto& r : multi.image->regions()) {
                    std::cerr << " [" << r.x << "," << r.y << " " << r.width << "x" << r.height << "]";
                }
            }
            std::cerr << '\n';
            check(false, "disjoint damage preserves two compact rectangles");
        }
        const std::array<std::uint8_t, 3> first_rgb{0x10, 0xa0, 0x30};
        const std::array<std::uint8_t, 3> second_rgb{0x20, 0xb0, 0x40};
        for (std::size_t i = 0; i < 300; ++i) {
            check(multi.image->pixels()[i] == first_rgb[i % 3], "first disjoint rect pixels match");
            check(multi.image->pixels()[300 + i] == second_rgb[i % 3], "second disjoint rect pixels match");
        }
    }

    // Identical full-window repaint must emit zero frames (no false-positive browser flash).
    {
        painter.blocks(window, 131, 93, 0xa62010, 0x163ae1);
        auto baseline = take(capturer, record);
        check(static_cast<bool>(baseline.image), "capture fresh baseline before noop repaint");
        painter.blocks(window, 131, 93, 0xa62010, 0x163ae1);
        const auto until = std::chrono::steady_clock::now() + 300ms;
        while (std::chrono::steady_clock::now() < until) {
            auto noop = capturer.capture_changes(record.lifetime_id, record.geometry_epoch);
            check(!noop.image, "identical full-window repaint must not emit pixels");
            check(noop.status == CaptureStatus::Unchanged || noop.status == CaptureStatus::Busy,
                  "identical repaint reported unexpected status");
            std::this_thread::sleep_for(10ms);
        }
    }

    // Full-row clear where only one 8x16 glyph changed (xterm backspace) must trim to 8x16.
    {
        const GC gc = XCreateGC(draw, window, 0, nullptr);
        XSetForeground(draw, gc, 0xa62010);
        XFillRectangle(draw, window, gc, 10, 40, 55, 16);
        XSetForeground(draw, gc, 0x163ae1);
        XFillRectangle(draw, window, gc, 65, 40, 66, 16);
        XSetForeground(draw, gc, 0xf0e0d0);
        XFillRectangle(draw, window, gc, 10, 40, 8, 16);
        XFreeGC(draw, gc);
        XSync(draw, False);
        const auto until = std::chrono::steady_clock::now() + 2s;
        CaptureResult trimmed{CaptureStatus::Unchanged, {}};
        do {
            trimmed = capturer.capture_changes(record.lifetime_id, record.geometry_epoch);
            if (trimmed.image) break;
            std::this_thread::sleep_for(10ms);
        } while (std::chrono::steady_clock::now() < until);
        check(trimmed.image && trimmed.image->region() == Rect{10, 40, 8, 16},
              "xterm-style row clear must trim down to only the changed glyph");
    }

    // Full-window double-buffer blit with one 12x12 changed icon (browser case) must trim to 12x12.
    {
        painter.blocks(window, 131, 93, 0xa62010, 0x163ae1);
        auto baseline = take(capturer, record);
        check(static_cast<bool>(baseline.image), "baseline before browser blit test");
        painter.blocks(window, 131, 93, 0xa62010, 0x163ae1);
        const GC gc = XCreateGC(draw, window, 0, nullptr);
        XSetForeground(draw, gc, 0x33dd77);
        XFillRectangle(draw, window, gc, 20, 20, 12, 12);
        XFreeGC(draw, gc);
        XSync(draw, False);
        const auto until = std::chrono::steady_clock::now() + 2s;
        CaptureResult icon{CaptureStatus::Unchanged, {}};
        do {
            icon = capturer.capture_changes(record.lifetime_id, record.geometry_epoch);
            if (icon.image) break;
            std::this_thread::sleep_for(10ms);
        } while (std::chrono::steady_clock::now() < until);
        check(icon.image && icon.image->region() == Rect{20, 20, 12, 12},
              "browser-style full blit must emit only the exact changed 12x12 icon");
    }

    XSetWindowAttributes cover_attrs{};
    cover_attrs.override_redirect = True;
    cover_attrs.background_pixel = 0x11ff11;
    const auto& geometry = record.observation.geometry;
    Window cover = XCreateWindow(draw, root, geometry.x, geometry.y, 131, 93, 0,
        CopyFromParent, InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel, &cover_attrs);
    XMapRaised(draw, cover);
    XSync(draw, False);
    XImage* screen = XGetImage(draw, root, geometry.x + 10, geometry.y + 10, 1, 1, AllPlanes, ZPixmap);
    check(screen != nullptr, "sample the actual covering window from root");
    const auto covered = XGetPixel(screen, 0, 0);
    XDestroyImage(screen);
    check((covered & 0xffffffUL) == 0x11ff11, "opaque cover did not actually obscure source");
    painter.blocks(window, 131, 93, 0x163ae1, 0xa62010);
    auto hidden = take(capturer, record, ReadPreference::GetImageOnly);
    check(hidden.image && hidden.image->method() == ReadMethod::GetImage &&
          !hidden.image->fell_back() && hidden.image->serial() > first.image->serial(), "fresh conventional read");
    verify_pixels(*hidden.image, blue, red, 3);
    verify_pixels(*first.image, red, blue, 3); // A later capture cannot mutate an earlier result.
    check(pool.used() == first.image->pixels().size() + hidden.image->pixels().size(),
          "only published image reservations remain");
    XDestroyWindow(draw, cover);
    XResizeWindow(draw, window, 137, 103);
    XSync(draw, False);
    const auto resized = wait_window(observer, window, [&](const WindowRecord& entry) {
        return entry.observation.geometry.width == 137 && entry.observation.geometry.height == 103 &&
            entry.geometry_epoch > record.geometry_epoch;
    });
    check(resized.lifetime_id == record.lifetime_id, "resize changed window lifetime");
    check(take(capturer, record).status == CaptureStatus::Stale, "old epoch must never read the resized backing");
    painter.blocks(window, 137, 103, 0xa62010, 0x163ae1);
    auto refreshed = take(capturer, resized);
    check(refreshed.image && refreshed.image->epoch() == resized.geometry_epoch &&
          refreshed.image->width() == 137 && refreshed.image->height() == 103, "acquire a fresh backing after resize");
    verify_pixels(*refreshed.image, red, blue, 3);

    CaptureStatus status{};
    auto constrained = FullCapture::open(observer, ReservationPool(1024), status);
    check(constrained && take(*constrained, resized).status == CaptureStatus::ResourceLimit,
          "reject image when scratch plus output cannot be reserved");
    XDestroyWindow(draw, window);
    XSync(draw, False);
    check(take(capturer, resized).status == CaptureStatus::Stale, "destroyed lifetime was captured");
    verify_pixels(*first.image, red, blue, 3);
}

void capture_alpha(X11WindowObserver& observer, FullCapture& capturer, Display* draw) {
    XVisualInfo visual{};
    check(XMatchVisualInfo(draw, DefaultScreen(draw), 32, TrueColor, &visual), "32-bit fixture visual");
    const auto* render = XRenderFindVisualFormat(draw, visual.visual);
    check(render && render->direct.alphaMask == 255, "real alpha-bearing XRender visual");
    const auto root = DefaultRootWindow(draw);
    XSetWindowAttributes attributes{};
    attributes.override_redirect = True;
    attributes.colormap = XCreateColormap(draw, root, visual.visual, AllocNone);
    attributes.border_pixel = 0;
    attributes.background_pixel = 0;
    const auto popup = XCreateWindow(draw, root, 10, 10, 21, 13, 0, 32, InputOutput, visual.visual,
        CWOverrideRedirect | CWColormap | CWBorderPixel | CWBackPixel, &attributes);
    const auto type = XInternAtom(draw, "_NET_WM_WINDOW_TYPE", False);
    const auto popup_type = XInternAtom(draw, "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
    XChangeProperty(draw, popup, type, XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&popup_type), 1);
    XMapRaised(draw, popup);
    XSync(draw, False);
    const auto record = wait_window(observer, popup, [](const WindowRecord& entry) {
        return entry.role == WindowRole::Popup && entry.observation.mapped;
    });
    check(capturer.track(record.lifetime_id, record.geometry_epoch) == CaptureStatus::Captured, "track real popup");
    const auto& channel = render->direct;
    const auto pixel = (30UL << channel.red) | (60UL << channel.green) | (3UL << channel.blue) | (90UL << channel.alpha);
    Painter(draw).blocks(popup, 21, 13, 0, pixel);
    const auto frame = take(capturer, record);
    check(frame.image && frame.image->format() == PixelFormat::PremultipliedRgba32, "RGBA comes from actual alpha visual");
    verify_pixels(*frame.image, {0, 0, 0, 0}, {30, 60, 3, 90}, 4);

    // Coalesce an unmap/remap into one poll and verify the old epoch is fenced.
    XUnmapWindow(draw, popup);
    XMapRaised(draw, popup);
    XSync(draw, False);
    const auto restored = wait_window(observer, popup, [&](const WindowRecord& latest) {
        return latest.observation.mapped && latest.geometry_epoch > record.geometry_epoch;
    });
    check(restored.lifetime_id == record.lifetime_id && take(capturer, record).status == CaptureStatus::Stale,
          "coalesced remap failed to retire the old epoch");
    Painter(draw).blocks(popup, 21, 13, pixel, 0);
    const auto new_frame = take(capturer, restored);
    check(static_cast<bool>(new_frame.image), "capture after remap");
    verify_pixels(*new_frame.image, {30, 60, 3, 90}, {0, 0, 0, 0}, 4);
    XUnmapWindow(draw, popup);
    XSync(draw, False);
    const auto unavailable = take(capturer, restored);
    check(!unavailable.image && (unavailable.status == CaptureStatus::Unavailable ||
          unavailable.status == CaptureStatus::Stale), "unmapped surface must not publish");
    XDestroyWindow(draw, popup);
    XFreeColormap(draw, attributes.colormap);
    XSync(draw, False);
}

void capture_direct_color_and_unpremul_alpha(X11WindowObserver& observer, FullCapture& capturer, Display* draw) {
    const auto root = DefaultRootWindow(draw);
    XVisualInfo dc{};
    if (XMatchVisualInfo(draw, DefaultScreen(draw), 24, DirectColor, &dc)) {
        XSetWindowAttributes attrs{};
        attrs.override_redirect = True;
        attrs.colormap = XCreateColormap(draw, root, dc.visual, AllocAll);
        std::array<XColor, 256> ramp{};
        const auto* rfmt = XRenderFindVisualFormat(draw, dc.visual);
        check(rfmt && rfmt->type == PictTypeDirect, "DirectColor visual has direct XRender format");
        for (unsigned i = 0; i < 256U; ++i) {
            ramp[i].pixel = (static_cast<unsigned long>(i) << rfmt->direct.red) |
                            (static_cast<unsigned long>(i) << rfmt->direct.green) |
                            (static_cast<unsigned long>(i) << rfmt->direct.blue);
            ramp[i].red = ramp[i].green = ramp[i].blue = static_cast<unsigned short>(i * 257U);
            ramp[i].flags = DoRed | DoGreen | DoBlue;
        }
        XStoreColors(draw, attrs.colormap, ramp.data(), 256);
        attrs.border_pixel = 0;
        attrs.background_pixel = 0;
        const auto win = XCreateWindow(draw, root, 20, 20, 24, 16, 0, 24, InputOutput, dc.visual,
            CWOverrideRedirect | CWColormap | CWBorderPixel | CWBackPixel, &attrs);
        const auto type = XInternAtom(draw, "_NET_WM_WINDOW_TYPE", False);
        const auto popup_type = XInternAtom(draw, "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
        XChangeProperty(draw, win, type, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(&popup_type), 1);
        XMapRaised(draw, win);
        XSync(draw, False);
        const auto record = wait_window(observer, win, [](const WindowRecord& entry) {
            return entry.role == WindowRole::Popup && entry.observation.mapped;
        });
        check(capturer.track(record.lifetime_id, record.geometry_epoch) == CaptureStatus::Captured, "track DirectColor");
        const auto c1 = (180UL << rfmt->direct.red) | (40UL << rfmt->direct.green) | (90UL << rfmt->direct.blue);
        const auto c2 = (10UL << rfmt->direct.red) | (200UL << rfmt->direct.green) | (30UL << rfmt->direct.blue);
        Painter(draw).blocks(win, 24, 16, c1, c2);
        const auto frame = take(capturer, record);
        check(frame.image && frame.image->format() == PixelFormat::Rgb24, "DirectColor window captured as RGB24");
        verify_pixels(*frame.image, {180, 40, 90}, {10, 200, 30}, 3);
        XDestroyWindow(draw, win);
        XFreeColormap(draw, attrs.colormap);
        XSync(draw, False);
    }

    // Verify 32-bit OpenGL/video windows with zero alpha repair into legal opaque premultiplied RGBA.
    XVisualInfo v32{};
    if (XMatchVisualInfo(draw, DefaultScreen(draw), 32, TrueColor, &v32)) {
        const auto* rfmt = XRenderFindVisualFormat(draw, v32.visual);
        check(rfmt && rfmt->direct.alphaMask == 255, "32-bit format for alpha repair");
        XSetWindowAttributes attrs{};
        attrs.override_redirect = True;
        attrs.colormap = XCreateColormap(draw, root, v32.visual, AllocNone);
        attrs.border_pixel = 0;
        attrs.background_pixel = 0;
        const auto win = XCreateWindow(draw, root, 40, 40, 20, 14, 0, 32, InputOutput, v32.visual,
            CWOverrideRedirect | CWColormap | CWBorderPixel | CWBackPixel, &attrs);
        const auto type = XInternAtom(draw, "_NET_WM_WINDOW_TYPE", False);
        const auto popup_type = XInternAtom(draw, "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
        XChangeProperty(draw, win, type, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(&popup_type), 1);
        XMapRaised(draw, win);
        XSync(draw, False);
        const auto record = wait_window(observer, win, [](const WindowRecord& entry) {
            return entry.role == WindowRole::Popup && entry.observation.mapped;
        });
        check(capturer.track(record.lifetime_id, record.geometry_epoch) == CaptureStatus::Captured, "track 32-bit zero-alpha");
        const auto zero_a_px = (200UL << rfmt->direct.red) | (120UL << rfmt->direct.green) | (40UL << rfmt->direct.blue);
        Painter(draw).blocks(win, 20, 14, 0, zero_a_px);
        const auto frame = take(capturer, record);
        check(frame.image && frame.image->format() == PixelFormat::PremultipliedRgba32, "repaired 32-bit capture succeeds");
        verify_pixels(*frame.image, {0, 0, 0, 0}, {200, 120, 40, 255}, 4);
        XDestroyWindow(draw, win);
        XFreeColormap(draw, attrs.colormap);
        XSync(draw, False);
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Scratch scratch;
        const auto mode = argc == 2 ? std::string_view(argv[1]) : "";
        fail_attach = mode == "attach-failure";
        if (mode == "no-shm" || mode == "no-composite") {
            const auto wrapper = scratch.path / "Xvfb";
            std::ofstream(wrapper) << "#!/bin/sh\nexec /usr/bin/Xvfb \"$@\" -extension "
                                   << (mode == "no-shm" ? "MIT-SHM" : "Composite") << '\n';
            check(::chmod(wrapper.c_str(), 0700) == 0, "create fixture-only Xvfb wrapper");
            check(::setenv("PATH", (scratch.path.string() + ":/usr/bin:/bin").c_str(), 1) == 0, "use fixture Xvfb");
        }
        check(::setenv("HOME", scratch.path.c_str(), 1) == 0 &&
              ::setenv("XDG_CACHE_HOME", scratch.path.c_str(), 1) == 0, "keep test files in the workspace");
        DisplaySession display(scratch.path);
        display.start();
        const auto& name = display.supervisor.resources().display;
        {
            auto observer = X11WindowObserver::open(name.c_str());
            check(static_cast<bool>(observer), "open X11 observer");
            ReservationPool pool(16 * 1024 * 1024);
            CaptureStatus status{};
            auto capturer = FullCapture::open(*observer, pool, status);
            if (mode == "no-composite") {
                check(!capturer && status == CaptureStatus::Unsupported, "Composite is a mandatory capability");
            } else {
                check(static_cast<bool>(capturer), "required capture capabilities");
                check(capturer->capabilities().shared_memory == (mode != "no-shm"), "actual server MIT-SHM capability");
                std::unique_ptr<Display, decltype(&XCloseDisplay)> draw(XOpenDisplay(name.c_str()), XCloseDisplay);
                check(static_cast<bool>(draw), "open fixture application connection");
                capture_pixels(*observer, *capturer, pool, draw.get(), mode == "no-shm" || fail_attach);
                capture_alpha(*observer, *capturer, draw.get());
                capture_direct_color_and_unpremul_alpha(*observer, *capturer, draw.get());
                check(pool.used() == 0, "release all capture charges");
                check(!fail_attach || refused_attaches > 0, "the SHM failure fixture did not exercise attach");
            }
        }
        display.stop();
        std::cout << "Private display " << name << " capture mode " << (mode.empty() ? "default" : mode) << " verified\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
