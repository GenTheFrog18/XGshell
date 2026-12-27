#include "xgshell/server/session_supervisor.hpp"
#include "xgshell/client/presentation.hpp"

#include <QApplication>
#include <QImage>
#include <QTimer>
#include <QWidget>
#include <QWindow>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>

#if defined(__SANITIZE_ADDRESS__)
// Mesa GLX keeps one-time display tables allocated until process teardown.
extern "C" const char* __lsan_default_suppressions() {
    return "leak:libGLX_mesa\nleak:libEGL_mesa\n";
}
#endif

namespace {

using namespace xgshell::client;
using namespace xgshell::protocol;
namespace fs = std::filesystem;
using xgshell::common::SessionResources;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Scratch {
    fs::path dir;
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "xgshell-qt-test.XXXXXX").string();
        check(::mkdtemp(pattern.data()) != nullptr, "make private GUI test directory");
        dir = pattern;
        check(::setenv("HOME", dir.c_str(), 1) == 0 &&
              ::setenv("XDG_RUNTIME_DIR", dir.c_str(), 1) == 0 &&
              ::setenv("XDG_CACHE_HOME", dir.c_str(), 1) == 0, "keep Qt runtime in fixture directory");
    }
    ~Scratch() { std::error_code error; fs::remove_all(dir, error); }
};

SessionResources resources_for(const fs::path& path) {
    SessionResources resources;
    resources.runtime_directory = (path / "xgshell-display").string();
    resources.xauthority = resources.runtime_directory + "/authority";
    resources.wm_config = resources.runtime_directory + "/openbox.xml";
    resources.private_wm_config = true;
    return resources;
}

struct PrivateDisplay {
    xgshell::server::SessionSupervisor owner;
    explicit PrivateDisplay(const fs::path& path) : owner(resources_for(path)) {}
    ~PrivateDisplay() {
        if (owner.stop_ordered(1000, 1000).complete) owner.cleanup_owned_files();
    }
    void start() {
        check(owner.start_xvfb(640, 480, 24) && owner.wait_for_x_ready(3000), "start authenticated private display");
        check(owner.start_openbox() && owner.wait_for_wm_ready(3000), "start private WM");
        check(::setenv("DISPLAY", owner.resources().display.c_str(), 1) == 0 &&
              ::setenv("XAUTHORITY", owner.resources().xauthority.c_str(), 1) == 0, "use owned fixture display");
    }
    void stop() {
        const auto num = owner.resources().display.substr(1);
        check(owner.stop_ordered(1000, 1000).complete && owner.cleanup_owned_files(), "clean private display");
        check(!fs::exists("/tmp/.X" + num + "-lock") && !fs::exists("/tmp/.X11-unix/X" + num),
              "owned Qt display left behind an X11 path");
    }
};

constexpr SessionIdentity session{1, 9};
constexpr SessionIdentity other{2, 7};

FullFrame rgb(Lifetime id, std::uint64_t epoch = 1, std::uint64_t generation = 1, std::uint64_t capture = 1) {
    return {session, id, epoch, generation, 0, capture, 0, 3, 2, 9};
}

QWidget* widget(Presentation& client, Lifetime id) {
    const auto native = client.native_window(id);
    check(native && *native != 0, "native X11 widget identity");
    auto* result = QWidget::find(static_cast<WId>(*native));
    check(result && result->isWindow() && result->windowHandle(), "native top-level widget");
    return result;
}

std::string rgb_bytes(unsigned char red, unsigned char green, unsigned char blue) {
    std::string pixels;
    for (unsigned i = 0; i < 6; ++i) {
        pixels.push_back(static_cast<char>(red));
        pixels.push_back(static_cast<char>(green));
        pixels.push_back(static_cast<char>(blue));
    }
    return pixels;
}

CommittedFull put(Presentation& client, const FullFrame& frame, std::string_view bytes) {
    const auto planned = client.prepare(frame);
    check(planned.status == PresentStatus::Accepted && planned.permit, "reserve native backing before data");
    return client.commit(planned.permit, bytes);
}

QImage painted(QWidget& window) {
    QImage pixels(window.size(), QImage::Format_RGBA8888_Premultiplied);
    pixels.fill(Qt::transparent);
    window.render(&pixels);
    return pixels;
}

void verify_native() {
    PresentStatus status{};
    ReservationPool pool(128);
    auto client = Presentation::open(session, reference_profile, pool, status);
    check(client && status == PresentStatus::Accepted, "open X11 presentation owner");
    check(client->announce({1, 1, SurfaceRole::Normal, 0, true, "First application"}) == PresentStatus::Accepted &&
          client->announce({2, 1, SurfaceRole::Dialog, 1, true, "Independent dialog"}) == PresentStatus::Accepted &&
          client->announce({3, 1, SurfaceRole::Popup, 1, false, "Ephemeral"}) == PresentStatus::Accepted,
          "create independent windows");
    auto* first = widget(*client, 1);
    auto* dialog = widget(*client, 2);
    auto* popup = widget(*client, 3);
    check(first != dialog && first->winId() != dialog->winId() && !first->isVisible() &&
          dialog->windowHandle()->transientParent() == first->windowHandle(), "native transient is independently owned");
    check(client->prepare(rgb(1)).status == PresentStatus::Invalid, "widget alone is not image readiness");
    for (Lifetime id : {1, 2, 3}) {
        check(client->geometry(id, 1, 3, 2) == PresentStatus::Accepted, "establish observed geometry");
    }

    auto alpha = rgb(3);
    alpha.format = FullFrame::Format::PremultipliedRgba32;
    alpha.stride = 12;
    auto bogus = std::string(24, '\0');
    bogus[0] = '\x10';
    check(put(*client, alpha, bogus).status == PresentStatus::Invalid && !popup->isVisible(),
          "reject channels brighter than their alpha");
    std::string pixels;
    for (unsigned i = 0; i < 6; ++i) pixels.append("\x15\x33\x01\x66", 4);
    const auto nonqualifying = put(*client, alpha, pixels);
    check(nonqualifying.status == PresentStatus::Accepted && !nonqualifying.first && popup->isVisible(),
          "real popup image must not satisfy startup");
    const auto rgba = painted(*popup);
    check(std::string_view(reinterpret_cast<const char*>(rgba.constBits()), 4) ==
          std::string_view(pixels.data(), 4), "paint exact premultiplied channels");

    auto pending = client->prepare(rgb(1));
    check(pending.permit && pending.permit->reservation().bytes() == 24, "charge aligned Qt storage");
    PresentStatus wrong = PresentStatus::Accepted;
    std::thread decoder([&] {
        wrong = client->commit(pending.permit, rgb_bytes(20, 30, 40)).status;
    });
    decoder.join();
    check(wrong == PresentStatus::WrongThread && !first->isVisible(), "decoder must not commit GUI state");
    auto foreign = Presentation::open(other, reference_profile, pool, status);
    check(foreign && foreign->commit(pending.permit, rgb_bytes(20, 30, 40)).status == PresentStatus::WrongSession,
          "reject another session's permit");

    auto bytes = rgb_bytes(20, 30, 40);
    const auto accepted = client->commit(pending.permit, bytes);
    check(accepted.status == PresentStatus::Accepted && accepted.first &&
          accepted.first->id == 1 && accepted.first->epoch == 1 && accepted.first->session == session &&
          first->isVisible(), "first-content event follows actual GUI commit");
    check(client->commit(pending.permit, bytes).status == PresentStatus::Stale, "permit is single use");
    pending.permit.reset();
    bytes.assign(bytes.size(), '\0');
    check(painted(*first).pixelColor(0, 0) == QColor(20, 30, 40), "GUI keeps a persistent copy after decoded bytes change");
    first->resize(9, 9);
    const auto scaled = painted(*first);
    check(scaled.pixelColor(0, 0) == QColor(Qt::black) && scaled.pixelColor(4, 4) == QColor(20, 30, 40),
          "letterbox maintains source aspect ratio");
    const auto next = put(*client, rgb(2), rgb_bytes(90, 10, 50));
    check(next.status == PresentStatus::Accepted && !next.first && dialog->isVisible(),
          "second qualifying window does not repeat first content");
    auto old_epoch = client->prepare(rgb(2, 1, 2, 2));
    check(static_cast<bool>(old_epoch.permit), "retain decoded work through an epoch change");
    check(client->geometry(2, 2, 3, 2) == PresentStatus::Accepted, "advance epoch at unchanged dimensions");
    check(client->commit(old_epoch.permit, bytes).status == PresentStatus::Stale, "old epoch cannot repaint");
    old_epoch.permit.reset();
    check(put(*client, rgb(2, 2, 1, 3), rgb_bytes(90, 10, 50)).status == PresentStatus::Accepted,
          "new epoch accepts its new baseline");
    check(client->prepare(rgb(2, 2, 1, 4)).status == PresentStatus::Stale, "generation cannot regress");
    auto canceled = client->prepare(rgb(2, 2, 2, 4));
    check(canceled.permit && client->cancel(canceled.permit) == PresentStatus::Accepted &&
          client->commit(canceled.permit, bytes).status == PresentStatus::Stale, "cancellation retires exact permit");
    canceled.permit.reset();
    check(client->expect_refresh(2, 2, 17) == PresentStatus::Accepted &&
          client->prepare(rgb(2, 2, 2, 4)).status == PresentStatus::Stale, "require correlated refresh full");
    auto refreshed = rgb(2, 2, 2, 4);
    refreshed.request = 17;
    check(put(*client, refreshed, rgb_bytes(5, 10, 15)).status == PresentStatus::Accepted, "commit matching refresh");
    auto region = rgb(2, 2, 2, 5);
    region.stride = 0;
    region.sequence = 2;
    region.regions = {{2, 1, 1, 1, 3}};
    check(client->prepare(region).status == PresentStatus::Stale, "region sequence gap is rejected before admission");
    region.sequence = 1;
    check(put(*client, region, std::string("\x31\x23\x12", 3)).status == PresentStatus::Accepted &&
          painted(*dialog).pixelColor(2, 1) == QColor(0x31, 0x23, 0x12) &&
          painted(*dialog).pixelColor(0, 0) == QColor(5, 10, 15), "apply only the accepted rectangle");
    check(put(*client, rgb(2, 2, 3, 6), rgb_bytes(40, 50, 60)).status == PresentStatus::Accepted,
          "new full replaces the old generation");
    region.capture = 7;
    region.sequence = 2;
    check(client->prepare(region).status == PresentStatus::Stale &&
          painted(*dialog).pixelColor(2, 1) == QColor(40, 50, 60), "old-generation region cannot repaint");
    check(client->withdraw(3, 2) == PresentStatus::Accepted && !popup->isVisible() &&
          client->prepare(alpha).status == PresentStatus::Stale, "withdrawn source is fenced");
    Surface extreme_owner{1, 1, SurfaceRole::Normal, 0, true, "Owner", 1, -2000000000, 2000000000, false, true};
    Surface extreme_popup{3, 2, SurfaceRole::Popup, 1, false, "Popup", 2, 2000000000, -2000000000, false, true};
    client->update_surface(extreme_owner);
    client->update_surface(extreme_popup);
    check(client->destroy(1) == PresentStatus::Accepted && !client->native_window(1) &&
          dialog->isVisible() && !dialog->windowHandle()->transientParent(), "dialog survives owner teardown");
    check(client->announce({1, 3, SurfaceRole::Normal, 0, true, {}}) == PresentStatus::Stale,
          "destroyed lifetime is terminal");
    foreign.reset();
    client.reset();
    check(pool.used() == 0, "destroy widgets and release all retained reservations");
}

void verify_damage() {
    PresentStatus status{};
    auto client = Presentation::open(session, reference_profile, ReservationPool(1024 * 1024), status, true);
    check(client && client->announce({1, 1, SurfaceRole::Normal, 0, true, "Damage"}) == PresentStatus::Accepted &&
          client->geometry(1, 1, 100, 60) == PresentStatus::Accepted, "enable local highlights");
    auto* window = widget(*client, 1);
    const auto wait = [](int ms) {
        QEventLoop loop;
        QTimer::singleShot(ms, Qt::PreciseTimer, &loop, &QEventLoop::quit);
        loop.exec();
    };
    // Identical black pixels must still flash. Expiry must restore exactly black.
    FullFrame full{session, 1, 1, 1, 0, 1, 0, 100, 60, 300};
    const std::string black(18000, 0);
    check(put(*client, full, black).first.has_value(), "initial image");
    const auto tint = painted(*window).pixelColor(50, 30);
    check(tint.red() == 0 && tint.blue() == 0 && tint.green() >= 64 && tint.green() <= 89,
          "translucent green full commit");
    wait(270);
    check(painted(*window).pixelColor(50, 30) == QColor(Qt::black), "idle expiry restores backing");
    window->resize(200, 160);
    wait(40);
    auto region = full;
    region.capture = 2;
    region.sequence = 1;
    region.regions = {{10, 10, 20, 10, 60}, {70, 10, 10, 10, 30}};
    const std::string bytes(900, 0);
    check(put(*client, region, "short").status == PresentStatus::Invalid, "reject incomplete region");
    auto permit = client->prepare(region).permit;
    check(client->cancel(permit) == PresentStatus::Accepted &&
          client->commit(permit, bytes).status == PresentStatus::Stale, "canceled permit");
    permit = client->prepare(region).permit;
    check(client->commit(permit, bytes, [] { return false; }).status == PresentStatus::Stale &&
          painted(*window).pixelColor(30, 50) == QColor(Qt::black), "no flash after final veto");
    check(put(*client, region, bytes).status == PresentStatus::Accepted, "two regions");
    auto image = painted(*window);
    check(image.pixelColor(30, 50) == tint && image.pixelColor(150, 50) == tint &&
          image.pixelColor(30, 30) == QColor(Qt::black) && image.pixelColor(60, 50) == QColor(Qt::black) &&
          image.pixelColor(20, 40).green() > tint.green(), "scaled rectangles and letterbox offset");
    wait(110);
    region.regions = {{20, 10, 30, 10, 90}};
    ++region.sequence;
    ++region.capture;
    check(put(*client, region, bytes).status == PresentStatus::Accepted, "overlap");
    image = painted(*window);
    check(image.pixelColor(30, 50) == tint && image.pixelColor(50, 50) == tint &&
          image.pixelColor(90, 50) == tint, "overlap has constant opacity");
    wait(135);
    image = painted(*window);
    check(image.pixelColor(30, 50) == QColor(Qt::black) && image.pixelColor(50, 50) == tint,
          "older highlight expires independently");
    window->resize(220, 180);
    check(painted(*window).pixelColor(50, 50) == QColor(Qt::black), "resize clears marks");
    for (int i = 0; i < 600; ++i) {
        ++region.sequence;
        ++region.capture;
        check(put(*client, region, bytes).status == PresentStatus::Accepted, "rapid commits");
    }
    check(painted(*window).pixelColor(65, 60) == tint, "latest marks survive bounded burst");
    check(client->set_damage(false) && painted(*window).pixelColor(65, 60) == QColor(Qt::black),
          "disable clears tint immediately");
    for (int i=0;i<50;++i) check(client->set_damage(false) && client->set_damage(true), "rapid toggle");
    check(painted(*window).pixelColor(65, 60) == QColor(Qt::black), "no historical highlight");
    full.generation = 2;
    full.capture = region.capture + 1;
    full.request = 17;
    check(client->expect_refresh(1, 1, 17) == PresentStatus::Accepted &&
          put(*client, full, black).status == PresentStatus::Accepted, "full refresh");
    image = painted(*window);
    check(image.pixelColor(210, 120) == tint && image.pixelColor(100, 5) == QColor(Qt::black),
          "refresh fills only content");
    check(client->geometry(1, 2, 100, 60) == PresentStatus::Accepted &&
          painted(*window).pixelColor(50, 30) == QColor(Qt::black), "epoch invalidation");
    full.epoch = 2;
    full.request = 0;
    ++full.capture;
    check(put(*client, full, black).status == PresentStatus::Accepted, "new epoch");
    window->resize(75, 75);
    region.epoch = 2;
    region.generation = full.generation;
    region.sequence = 1;
    region.capture = full.capture + 1;
    region.regions = {{99, 59, 1, 1, 3}};
    check(put(*client, region, "abc").status == PresentStatus::Accepted, "subpixel update");
    image = painted(*window);
    check(image.pixelColor(74, 59).green() > 120 && image.pixelColor(74, 60) == QColor(Qt::black),
          "last source pixel maps inside a fractionally scaled viewport");
    check(client->destroy(1) == PresentStatus::Accepted, "destroy highlighted widget");
    wait(240); // No outstanding callback may retain the destroyed window.
}

void verify_budget() {
    PresentStatus status{};
    ReservationPool pool(47);
    auto client = Presentation::open(session, reference_profile, pool, status);
    check(client && client->announce({1, 1, SurfaceRole::Normal, 0, true, {}}) == PresentStatus::Accepted &&
          client->geometry(1, 1, 3, 2) == PresentStatus::Accepted, "prepare bounded window");
    check(put(*client, rgb(1), rgb_bytes(7, 8, 9)).status == PresentStatus::Accepted && pool.used() == 24,
          "keep one charged backing");
    check(client->prepare(rgb(1, 1, 2, 2)).status == PresentStatus::Resource &&
          painted(*widget(*client, 1)).pixelColor(0, 0) == QColor(7, 8, 9),
          "allocation failure retains last complete frame");
}

void verify_pipelining_and_popup_update() {
    PresentStatus status{};
    ReservationPool pool(4096);
    auto client = Presentation::open(session, goyshell_profile(), pool, status);
    check(client && status == PresentStatus::Accepted, "open multi-slot presentation owner");
    check(client->set_damage(true), "enable before popup creation");
    check(client->announce({1, 1, SurfaceRole::Normal, 0, true, "Host"}) == PresentStatus::Accepted &&
          client->announce({2, 1, SurfaceRole::Popup, 1, false, "Menu"}) == PresentStatus::Accepted,
          "announce host and popup");
    check(client->geometry(1, 1, 3, 2) == PresentStatus::Accepted &&
          client->geometry(2, 1, 3, 2) == PresentStatus::Accepted, "set geometries");
    check(put(*client, rgb(1), rgb_bytes(10, 20, 30)).status == PresentStatus::Accepted &&
          put(*client, rgb(2), rgb_bytes(40, 50, 60)).status == PresentStatus::Accepted,
          "present initial frames");
    auto* host = widget(*client, 1);
    auto* popup = widget(*client, 2);
    check(popup->isVisible(), "popup visible after initial commit");
    check(painted(*popup).pixelColor(1, 1) != QColor(40, 50, 60) && client->set_damage(false) &&
          painted(*popup).pixelColor(1, 1) == QColor(40, 50, 60), "future popup inherits and clears tint");
    // Updating live popup metadata must not hide an already visible popup.
    client->update_surface({2, 1, SurfaceRole::Popup, 1, false, "Menu updated", 10, 20, true});
    check(popup->isVisible(), "live popup remains visible after metadata update");

    auto r1 = rgb(1, 1, 1, 2);
    r1.stride = 0;
    r1.sequence = 1;
    r1.regions = {{0, 0, 1, 1, 3}};
    auto r2 = rgb(1, 1, 1, 3);
    r2.stride = 0;
    r2.sequence = 2;
    r2.regions = {{2, 1, 1, 1, 3}};
    auto r_gap = rgb(1, 1, 1, 4);
    r_gap.stride = 0;
    r_gap.sequence = 4;
    r_gap.regions = {{1, 0, 1, 1, 3}};

    auto p1 = client->prepare(r1);
    auto p2 = client->prepare(r2);
    check(p1.status == PresentStatus::Accepted && p1.permit &&
          p2.status == PresentStatus::Accepted && p2.permit, "prepare two pipelined regions");
    check(client->prepare(r_gap).status == PresentStatus::Stale, "reject sequence gap in pipeline");
    check(client->commit(p2.permit, std::string("\x77\x88\x99", 3)).status == PresentStatus::Stale,
          "forbid out-of-order pipelined commit");
    check(client->commit(p1.permit, std::string("\x11\x22\x33", 3)).status == PresentStatus::Accepted &&
          client->commit(p2.permit, std::string("\x77\x88\x99", 3)).status == PresentStatus::Accepted,
          "commit pipelined regions in FIFO order");
    const auto img = painted(*host);
    check(img.pixelColor(0, 0) == QColor(0x11, 0x22, 0x33) &&
          img.pixelColor(2, 1) == QColor(0x77, 0x88, 0x99) &&
          img.pixelColor(1, 0) == QColor(10, 20, 30), "both pipelined updates applied");

    auto r3 = r1;
    r3.sequence = 3;
    r3.capture = 4;
    auto r4 = r2;
    r4.sequence = 4;
    r4.capture = 5;
    auto p3 = client->prepare(r3);
    auto p4 = client->prepare(r4);
    check(p3.status == PresentStatus::Accepted && p4.status == PresentStatus::Accepted,
          "prepare second pipelined pair");
    check(client->cancel(p3.permit) == PresentStatus::Accepted, "cancel earlier pipelined region");
    check(client->commit(p4.permit, std::string("\xaa\xbb\xcc", 3)).status == PresentStatus::Stale,
          "canceling earlier region invalidates dependent later region");

    // Verify popup focus/click-through, flicker-free resize, and stretch mode toggle.
    check(client->announce({3, 1, SurfaceRole::Tooltip, 1, false, "Hover tip", 2, 12, 8}) == PresentStatus::Accepted &&
          client->geometry(3, 1, 3, 2) == PresentStatus::Accepted, "announce hover tooltip");
    auto* tip = widget(*client, 3);
    check(tip->windowFlags().testFlag(Qt::WindowTransparentForInput),
          "tooltip must stay transparent for input so it never steals toolbar clicks");
    check(popup->focusPolicy() == Qt::NoFocus && popup->windowFlags().testFlag(Qt::WindowStaysOnTopHint),
          "popup menu must float on top without stealing focus from main window");
    client->set_scale_mode(ScaleMode::Stretch);
    client->set_scale_mode(ScaleMode::Auto);
    const auto before_resize = painted(*host).pixelColor(1, 0);
    check(client->geometry(1, 2, 3, 2) == PresentStatus::Accepted, "advance host epoch for resize");
    check(painted(*host).pixelColor(1, 0) == before_resize,
          "active resize epoch keeps previous frame visible instead of flashing black");
    check(client->announce({4, 1, SurfaceRole::Normal, 0, true, "Desktop App"}) == PresentStatus::Accepted &&
          client->geometry(4, 1, 640, 480) == PresentStatus::Accepted, "announce desktop-sized window");
    auto* desktop = widget(*client, 4);
    check(desktop->minimumSize() == QSize(160, 120) && desktop->maximumSize() == QSize(640, 480),
          "normal desktop window enforces 160x120 floor and current display ceiling");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Scratch scratch;
        const bool invalid = argc == 2 && std::string_view(argv[1]) == "non-xcb";
        std::unique_ptr<PrivateDisplay> display;
        if (!invalid) {
            display = std::make_unique<PrivateDisplay>(scratch.dir);
            display->start();
        }
        check(::setenv("QT_QPA_PLATFORM", invalid ? "offscreen" : "xcb", 1) == 0, "select test QPA backend");
        {
            QApplication app(argc, argv);
            if (invalid) {
                PresentStatus status{};
                check(!Presentation::open(session, reference_profile, ReservationPool(128), status) &&
                      status == PresentStatus::Platform, "reject unsupported Qt platform");
            } else {
                verify_native();
                verify_budget();
                verify_damage();
                verify_pipelining_and_popup_update();
                {
                    PresentStatus gpu_status{};
                    PresentationOptions gpu_opts;
                    gpu_opts.renderer = RendererMode::Gpu;
                    gpu_opts.enable_tray = true;
                    gpu_opts.has_audio = true;
                    gpu_opts.has_mic = true;
                    ReservationPool gpu_pool(1024);
                    auto gpu_client = Presentation::open(session, reference_profile, gpu_pool, gpu_status, gpu_opts);
                    check(gpu_client && gpu_status == PresentStatus::Accepted, "open GPU presentation mode");
                    check(gpu_client->announce({1, 1, SurfaceRole::Normal, 0, true, "GPU Window"}) == PresentStatus::Accepted,
                          "announce GPU window");
                    check(gpu_client->geometry(1, 1, 3, 2) == PresentStatus::Accepted, "GPU window geometry");
                    const auto committed = put(*gpu_client, rgb(1), rgb_bytes(44, 88, 132));
                    check(committed.status == PresentStatus::Accepted && committed.first.has_value(),
                          "commit full frame on GPU widget");
                    gpu_client->set_tray_status(TrayStatus::Reconnecting, "retry 1");
                    gpu_client->set_connection_banner("reconnecting");
                    gpu_client->set_connection_banner({});
                    gpu_client->set_hud_visible(true);
                    gpu_client->update_hud({TrayStatus::Connected, "GPU", 2.0, 60.0, 0.08, 128.0});
                    gpu_client->set_hud_visible(false);
                }
            }
        }
        if (display) display->stop();
        std::cout << "Qt presentation " << (invalid ? "platform gate" : "native xcb") << " verified\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
