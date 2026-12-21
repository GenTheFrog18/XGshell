#include "client/local_worker.hpp"
#include "server/capture_bridge.hpp"
#include "xgshell/server/session_supervisor.hpp"

#include "protocol/bytes.hpp"

#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xfixes.h>
#include <X11/keysym.h>
#undef None // Xlib's macro collides with the typed protocol result below.
#undef Status
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace xgshell::common;
using namespace xgshell::transport;
using namespace xgshell::server;
using namespace xgshell::client;
using namespace xgshell::protocol;

void check(bool result, const char* reason) {
    if (!result) throw std::runtime_error(reason);
}

SessionResources resources_for(const fs::path& path) {
    SessionResources resources;
    resources.runtime_directory = (path / "xgshell-qt").string();
    resources.xauthority = resources.runtime_directory + "/authority";
    resources.wm_config = resources.runtime_directory + "/openbox.xml";
    resources.private_wm_config = true;
    return resources;
}

struct Runtime {
    SessionSupervisor supervisor;
    explicit Runtime(const fs::path& path) : supervisor(resources_for(path)) {}
    ~Runtime() {
        if (supervisor.stop_ordered(1000, 1000).complete) supervisor.cleanup_owned_files();
    }
};

void paint_update(Display* display, Window window, const fs::path& directory, unsigned step) {
    const auto gc = XCreateGC(display, window, 0, nullptr);
    for (unsigned i = 0; i < (step == 1 ? 1U : 32U); ++i) {
        XSetForeground(display, gc, 0x701500 + i * 11);
        XFillRectangle(display, window, gc, step == 1 ? 1090 : 43 + i, step == 1 ? 710 : 51 + i, 10, 10);
        XFlush(display);
        if (step == 2) std::this_thread::sleep_for(3ms);
    }
    XFreeGC(display, gc);
    XSync(display, False);
    // The fixture reference comes from the application's X server, outside XGshell's capture path.
    auto* image = XGetImage(display, window, 0, 0, 1100, 720, AllPlanes, ZPixmap);
    check(image != nullptr, "read independent reference from the remote window");
    const auto name = "reference-" + std::to_string(step);
    std::ofstream reference(directory / (name + ".pending"), std::ios::binary);
    for (int y = 0; y < 720; ++y) {
        for (int x = 0; x < 1100; ++x) {
            const auto pixel = XGetPixel(image, x, y);
            const char rgb[] = {static_cast<char>(pixel >> 16), static_cast<char>(pixel >> 8), static_cast<char>(pixel)};
            reference.write(rgb, sizeof(rgb));
        }
    }
    XDestroyImage(image);
    reference.close();
    check(static_cast<bool>(reference), "write the remote reference");
    fs::rename(directory / (name + ".pending"), directory / name);
}

int paint(const char* updates = nullptr, bool interactive = false, bool grace = false) {
    auto* display = XOpenDisplay(nullptr);
    check(display != nullptr, "open the remote X11 display");
    const auto root = DefaultRootWindow(display);
    const auto window = XCreateSimpleWindow(display, root, 10, 10, 1100, 720, 0, 0, 0x1234de);
    XStoreName(display, window, "Test source");
    const auto protocol = XInternAtom(display, "WM_PROTOCOLS", False);
    auto close = XInternAtom(display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(display, window, &close, 1);
    XSelectInput(display, window, ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask |
                 ButtonReleaseMask | StructureNotifyMask);
    std::ofstream events;
    if (interactive) {
        events.open(fs::path(updates) / "events");
        const char pattern[8] = {1, 2, 4, 8, 16, 32, 64, 1};
        auto bits = XCreateBitmapFromData(display, window, pattern, 8, 8);
        XColor color{};
        auto cursor = XCreatePixmapCursor(display, bits, bits, &color, &color, 3, 5);
        XDefineCursor(display, window, cursor);
        XFreeCursor(display, cursor);
        XFreePixmap(display, bits);
    }
    XMapWindow(display, window);
    XFlush(display);
    unsigned step = 1, maps = 0;
    for (;;) {
        if (updates && !grace && XPending(display) == 0) {
            if (step <= 2 && fs::exists(fs::path(updates) / ("paint-" + std::to_string(step)))) {
                paint_update(display, window, updates, step++);
            }
            std::this_thread::sleep_for(5ms);
            continue;
        }
        XEvent event{};
        XNextEvent(display, &event);
        if (interactive) {
            if (event.type == KeyPress || event.type == KeyRelease) {
                events << (event.type == KeyPress ? "down " : "up ") << XLookupKeysym(&event.xkey, 0) << std::endl;
            }
            if (event.type == ButtonPress || event.type == ButtonRelease) {
                events << (event.type == ButtonPress ? "press " : "release ") << event.xbutton.button
                       << " " << event.xbutton.x << " " << event.xbutton.y << std::endl;
            }
            if (event.type == UnmapNotify) events << "iconic" << std::endl;
            if (event.type == MapNotify) events << "mapped " << ++maps << std::endl;
            if (event.type == ConfigureNotify) events << "size " << event.xconfigure.width << " " << event.xconfigure.height << std::endl;
        }
        if (event.type == ClientMessage && event.xclient.message_type == protocol &&
            static_cast<Atom>(event.xclient.data.l[0]) == close) {
            if (!grace) break;
            XDestroyWindow(display, window);
            XSync(display, False);
            if (!updates) {
                std::this_thread::sleep_for(600ms);
                return paint("second", false, true);
            }
            // Stay alive without a window until the session sends STOP.
            for (;;) pause();
        }
    }
    XCloseDisplay(display);
    return 42; // Exact cooperative close outcome, distinct from forced termination.
}

Window find_local(Display* display, Window node, unsigned depth = 0, Window exclude = 0,
                  std::string_view name = "Test source") {
    // Keep the fixture tree stable while a menu or dialog is being dismissed.
    struct Snapshot {
        Display* connection;
        ~Snapshot() { if (connection) { XUngrabServer(connection); XFlush(connection); } }
    } snapshot{depth == 0 ? display : nullptr};
    if (depth == 0) XGrabServer(display);
    if (depth > 8) return 0;
    char* title = nullptr;
    if (XFetchName(display, node, &title) && title) {
        XWindowAttributes info{};
        Window owner;
        const bool found = node != exclude && XGetWindowAttributes(display, node, &info) &&
            info.map_state == IsViewable && (name.empty() ? XGetTransientForHint(display, node, &owner) &&
            info.height < 90 : std::string_view(title) == name);
        XFree(title);
        if (found) return node;
    }
    Window root, parent, *children = nullptr;
    unsigned count = 0;
    if (!XQueryTree(display, node, &root, &parent, &children, &count)) return 0;
    Window found = 0;
    for (unsigned i = 0; i < count && !found; ++i) found = find_local(display, children[i], depth + 1, exclude, name);
    if (children) XFree(children);
    return found;
}

bool pixels_match(Display* display, Window window, std::string_view reference = {}) {
    XWindowAttributes attributes{};
    if (!XGetWindowAttributes(display, window, &attributes) || attributes.map_state != IsViewable ||
        attributes.width != 1100 || attributes.height != 720) return false;
    XImage* pixels = XGetImage(display, window, 0, 0, 1100, 720, AllPlanes, ZPixmap);
    if (!pixels) return false;
    bool match = true;
    for (int y = 0; y < 720 && match; ++y) {
        for (int x = 0; x < 1100; ++x) {
            const auto offset = (static_cast<std::size_t>(y) * 1100 + x) * 3;
            const auto* rgb = reference.empty() ? nullptr : reinterpret_cast<const unsigned char*>(reference.data() + offset);
            const auto expected = rgb ? rgb[0] * 65536UL + rgb[1] * 256UL + rgb[2] : 0x1234deUL;
            if ((XGetPixel(pixels, x, y) & 0xffffffUL) != expected) {
                match = false;
                break;
            }
        }
    }
    XDestroyImage(pixels);
    return match;
}

void send_close(Display* display, Window window) {
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = XInternAtom(display, "WM_PROTOCOLS", False);
    event.xclient.format = 32;
    event.xclient.data.l[0] = static_cast<long>(XInternAtom(display, "WM_DELETE_WINDOW", False));
    event.xclient.data.l[1] = CurrentTime;
    check(XSendEvent(display, window, False, 0, &event), "send local native close");
    XSync(display, False);
}

struct FixtureWorker {
    OwnedProcess owned;
    std::optional<Connection> terminal;
    FixtureWorker(const char* test, const char* config, const LaunchOptions& launch) {
        int pair[2];
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "create inherited pair");
        Fd here(pair[0]), there(pair[1]);
        owned.kind = ProcessKind::LocalWorker;
        owned.label = "fixture graphical worker";
        const auto log = Fd(::dup(STDERR_FILENO));
        check(spawn_child(owned, {test, "--worker", config}, {}, log.get(), there.get(), nullptr), "spawn graphical worker");
        there.reset();
        check(send_launch(here.get(), launch, Clock::now() + 5s), "send literal launch");
        terminal.emplace(std::move(here), true);
    }
    ~FixtureWorker() {
        terminal.reset();
        stop_child(owned, 300, 2000);
    }
};

SessionStats snapshot(const SessionId& id) {
    Directory directory;
    check(directory.open(false), "open private monitor directory");
    const auto due = Clock::now() + 2s;
    Connection link(directory.connect(id, due), true);
    Message reply{};
    SessionStats stats;
    check(link.send({Kind::StatsQuery, id_body(id)}) && flush_until(link, due) &&
          receive_until(link, reply, due) && read_stats(reply, id, stats), "live stats query");
    print_stats(std::cerr, id, stats, nullptr, true);
    return stats;
}

void exercise_input(Display* display, Window window, const fs::path& runtime, const SessionId& id) {
    auto wait_for = [&](std::string_view expected) {
        std::string observed;
        const auto end = Clock::now() + 5s;
        do {
            std::ifstream events(runtime / "events");
            std::ostringstream buf;
            buf << events.rdbuf();
            observed = buf.str();
            if (observed.find(expected) != std::string::npos) return;
            std::this_thread::sleep_for(20ms);
        } while (Clock::now() < end);
        std::cerr << "expected " << expected << " in " << observed << std::endl;
        throw std::runtime_error("missing remote input");
    };
    const auto root = DefaultRootWindow(display);
    int x, y;
    Window child;
    XTranslateCoordinates(display, window, root, 120, 90, &x, &y, &child);
    XSetInputFocus(display, window, RevertToParent, CurrentTime);
    XTestFakeMotionEvent(display, DefaultScreen(display), x, y, CurrentTime);
    XTestFakeButtonEvent(display, 1, True, CurrentTime);
    XTestFakeButtonEvent(display, 1, False, CurrentTime);
    XSync(display, False);
    wait_for("press 1 120 90\nrelease 1 120 90");
    XTestFakeButtonEvent(display, 4, True, CurrentTime);
    XTestFakeButtonEvent(display, 4, False, CurrentTime);
    XSync(display, False);
    wait_for("press 4 120 90\nrelease 4 120 90");
    bool hotspot = false;
    for (const auto end = Clock::now() + 3s; Clock::now() < end && !hotspot;) {
        auto* image = XFixesGetCursorImage(display);
        hotspot = image && image->xhot == 3 && image->yhot == 5;
        if (image) XFree(image);
        std::this_thread::sleep_for(20ms);
    }
    check(hotspot, "remote cursor hotspot on local desktop");
    const auto key = [&](KeySym symbol, bool down) {
        XTestFakeKeyEvent(display, XKeysymToKeycode(display, symbol), down, CurrentTime);
        XSync(display, False);
    };
    key(XK_a, true);
    key(XK_a, false);
    wait_for("down 97\nup 97");
    key(XK_b, true);
    wait_for("down 98");
    XSetInputFocus(display, root, RevertToParent, CurrentTime);
    XSync(display, False);
    wait_for("up 98");
    key(XK_b, false);
    XSetInputFocus(display, window, RevertToParent, CurrentTime);
    key(XK_Control_L, true);
    key(XK_Shift_L, true);
    key(XK_F5, true);
    key(XK_F5, false);
    key(XK_Shift_L, false);
    key(XK_Control_L, false);
    bool refreshed = false;
    for (const auto end = Clock::now() + 6s; Clock::now() < end;) {
        char* title = nullptr;
        if (XFetchName(display, window, &title) && title) {
            refreshed = std::string_view(title).find("image refreshed") != std::string_view::npos;
            XFree(title);
        }
        if (refreshed) break;
        std::this_thread::sleep_for(25ms);
    }
    check(refreshed, "manual refresh reached GUI commit");
    using S = SessionStats;
    auto measured = snapshot(id);
    for (const auto end = Clock::now() + 1s; !measured.times[S::Refresh].total && Clock::now() < end;)
        measured = snapshot(id);
    check(measured[S::Refreshes] == 1 && measured.times[S::Refresh].total == 1 &&
          measured[S::FirstCommit] > 0 && measured[S::FirstCommit] <= measured[S::Uptime] &&
          measured[S::Full] >= 2 && measured[S::Raw] >= 2 * 1100 * 720 * 3 &&
          measured[S::Received] >= measured[S::Encoded] && measured[S::Peak] >= measured[S::Reserved],
          "manual refresh matched one local commit");
    XResizeWindow(display, window, 601, 401);
    XSync(display, False);
    wait_for("size 601 401");
    std::this_thread::sleep_for(400ms);
    XIconifyWindow(display, window, DefaultScreen(display));
    XSync(display, False);
    wait_for("iconic");
    std::this_thread::sleep_for(3200ms); // Longer than the managed-window grace period.
    XMapRaised(display, window);
    XSync(display, False);
    wait_for("mapped 2");
    bool restored = false;
    // The WM may briefly park a restored window offscreen while reparenting it.
    auto stable_since = Clock::now();
    for (auto end = Clock::now() + 4s; Clock::now() < end && !restored;) {
        XGrabServer(display); // Do not race a WM unmap between the attribute and pixel reads.
        XWindowAttributes info{};
        XGetWindowAttributes(display, window, &info);
        XTranslateCoordinates(display, window, root, 0, 0, &x, &y, &child);
        if (info.map_state == IsViewable && info.width == 601 && info.height == 401 &&
            x >= 0 && y >= 0 && x + 601 <= 1280 && y + 401 <= 920) {
            auto* image = XGetImage(display, root, x, y, 601, 401, AllPlanes, ZPixmap);
            restored = image != nullptr;
            for (int py = 0; py < 401 && restored; ++py) {
                for (int px = 0; px < 601; ++px) {
                    if (XGetPixel(image, px, py) != 0x1234de) { restored = false; break; }
                }
            }
            if (image) XDestroyImage(image);
        }
        if (!restored) stable_since = Clock::now();
        if (Clock::now() - stable_since < 250ms) restored = false;
        XUngrabServer(display);
        XFlush(display);
        std::this_thread::sleep_for(20ms);
    }
    check(restored, "exact resized pixels after restore");
    XSetInputFocus(display, window, RevertToParent, CurrentTime);
    key(XK_c, true);
    key(XK_c, false);
    wait_for("down 99\nup 99");
}

void exercise_menu(Display* display, Window owner) {
    const Window root = DefaultRootWindow(display);
    auto wait_window = [&](Window exclude, bool dialog) {
        for (auto end = Clock::now() + 3s; Clock::now() < end;) {
            auto candidate = find_local(display, root, 0, exclude, dialog ? "Selected" : "");
            if (candidate) return candidate;
            std::this_thread::sleep_for(30ms);
        }
        throw std::runtime_error(dialog ? "nested action did not open dialog" :
                                 exclude ? "missing nested popup" : "missing overflow popup");
    };
    auto point = [&](Window target, bool click) {
        XWindowAttributes info{};
        check(XGetWindowAttributes(display, target, &info), "popup geometry");
        int x, y;
        Window child;
        XTranslateCoordinates(display, target, root, info.width / 2, info.height / 2, &x, &y, &child);
        XTestFakeMotionEvent(display, DefaultScreen(display), x, y, CurrentTime);
        if (click) {
            XTestFakeButtonEvent(display, 1, True, CurrentTime);
            XTestFakeButtonEvent(display, 1, False, CurrentTime);
        }
        XSync(display, False);
    };
    XSetInputFocus(display, owner, RevertToParent, CurrentTime);
    point(owner, true);
    auto menu = wait_window(0, false);
    auto tap = [&](KeySym symbol) {
        const auto code = XKeysymToKeycode(display, symbol);
        XTestFakeKeyEvent(display, code, True, CurrentTime);
        XTestFakeKeyEvent(display, code, False, CurrentTime);
        XSync(display, False);
        std::this_thread::sleep_for(100ms);
    };
    tap(XK_Down);
    tap(XK_Right);
    wait_window(menu, false);
    tap(XK_Escape);
    tap(XK_Escape);
    for (const auto end = Clock::now() + 3s; Clock::now() < end;) {
        if (!find_local(display, root, 0, 0, "")) break;
        std::this_thread::sleep_for(30ms);
    }
    check(!find_local(display, root, 0, 0, ""), "Escape dismissed both menu levels");
    point(owner, true);
    menu = wait_window(0, false);
    int x, y;
    Window child;
    XTranslateCoordinates(display, menu, owner, 0, 0, &x, &y, &child);
    check(x >= 300 && x <= 325, "popup extends past owner at remote anchor");
    point(menu, false);
    auto nested = wait_window(menu, false);
    point(nested, true);
    const auto dialog = wait_window(0, true);
    Window parent;
    check(XGetTransientForHint(display, dialog, &parent) && parent == owner, "transient dialog owner");
    send_close(display, dialog);
    for (const auto end = Clock::now() + 3s; Clock::now() < end;) {
        if (!find_local(display, root, 0, 0, "Selected") && !find_local(display, root, 0, 0, "")) return;
        std::this_thread::sleep_for(30ms);
    }
    throw std::runtime_error("dialog or popup was not dismissed");
}

void loopback(const char* self, const char* config, const char* runtime, std::string_view mode) {
    Runtime local(runtime);
    const auto& resources = local.supervisor.resources();
    check(local.supervisor.start_xvfb(1280, 920, 24) && local.supervisor.wait_for_x_ready(3000) &&
          local.supervisor.start_openbox() && local.supervisor.wait_for_wm_ready(3000), "local private Xvfb/Openbox");
    check(::setenv("DISPLAY", resources.display.c_str(), 1) == 0 &&
          ::setenv("XAUTHORITY", resources.xauthority.c_str(), 1) == 0 &&
          ::setenv("XDG_RUNTIME_DIR", runtime, 1) == 0 && ::setenv("XDG_CACHE_HOME", runtime, 1) == 0 &&
          ::setenv("HOME", runtime, 1) == 0, "use local fixture display");

    LaunchOptions launch;
    const bool updates = mode == "updates" || mode == "recovery";
    const bool menu = mode == "qtmenu" || mode == "gtkmenu";
    const bool grace = mode == "grace";
    const bool concurrent = mode.substr(0, 7) == "cohort-";
    const bool fault = mode.substr(0, 6) == "fault-";
    launch.detach = grace;
    launch.id = *make_id();
    launch.destination = mode;
    launch.request.request = 1;
    launch.request.absolute_path = true;
    launch.request.executable = mode == "no-image" ? "/bin/sleep" : self;
    if (mode == "positive" || updates || concurrent || fault) launch.request.arguments = {"--paint"};
    const auto build = fs::path(self).parent_path();
    if (mode == "qtmenu") launch.request.executable = build / "xgshell-menu-fixture";
    if (mode == "gtkmenu") {
        launch.request.executable = "/usr/bin/python3";
        launch.request.arguments = {(build / "menu_fixture.py").string()};
    }
    if (grace) launch.request.arguments = {"--grace"};
    if (updates || concurrent) launch.request.arguments.emplace_back(runtime);
    if (mode == "interactive") launch.request.arguments = {"--interactive", runtime};
    // Keep the windowless process alive through launch supervision, then let it exit normally.
    if (mode == "no-image") launch.request.arguments = {"0.5"};
    launch.request.width = 1280;
    launch.request.height = 920;
    launch.timing.first_content = 5s;
    {
        FixtureWorker worker(self, config, launch);
        Message event{};
        check(receive_until(*worker.terminal, event, Clock::now() + 12s) && event.kind == Kind::StartupResult &&
              matches_id(event.body, launch.id), "read typed startup verdict");
        if (menu || grace || concurrent || fault || mode == "positive" || updates || mode == "interactive") {
            if (event.body[16] != 0) {
                Reader details(std::string_view(event.body).substr(17));
                const auto code = details.u16();
                std::cerr << "startup failed code=" << code << " detail=" << details.counted() << '\n';
            }
            check(event.body[16] == 0, "real first content startup ACK");
            std::unique_ptr<Display, decltype(&XCloseDisplay)> draw(XOpenDisplay(nullptr), XCloseDisplay);
            check(static_cast<bool>(draw), "inspect actual local X11 pixels");
            // Let polling fail naturally if a fixture window retires mid-check.
            const auto default_x_error = XSetErrorHandler([](Display*, XErrorEvent* error) {
                if (error->error_code == BadWindow || error->error_code == BadMatch) return 0;
                std::cerr << "unexpected X11 fixture error " << +error->error_code << std::endl;
                std::abort();
            });
            struct RestoreXErrors {
                XErrorHandler previous;
                ~RestoreXErrors() { XSetErrorHandler(previous); }
            } restore_x_errors{default_x_error};
            Window found = 0;
            bool exact = false;
            for (const auto until = Clock::now() + 3s; Clock::now() < until && !exact;) {
                found = find_local(draw.get(), DefaultRootWindow(draw.get()));
                exact = found && (menu || pixels_match(draw.get(), found));
                if (!exact) std::this_thread::sleep_for(25ms);
            }
            check(exact, menu ? "mapped toolkit window" : "exact 1100x720 pixels across SSH");
            if (menu) exercise_menu(draw.get(), found);
            if (updates) {
                for (const auto* step : {"1", "2"}) {
                    const auto fixture = fs::path(runtime);
                    const auto source = fixture / (std::string("reference-") + step);
                    std::ofstream(fixture / (std::string("paint-") + step)).put('\n');
                    const auto until = Clock::now() + 6s;
                    while (!fs::exists(source) && Clock::now() < until) std::this_thread::sleep_for(15ms);
                    std::ifstream read(source, std::ios::binary);
                    std::ostringstream rbuf;
                    rbuf << read.rdbuf();
                    const std::string remote = rbuf.str();
                    check(remote.size() == 1100U * 720U * 3U, "complete independent reference");
                    while (Clock::now() < until && !pixels_match(draw.get(), found, remote)) {
                        std::this_thread::sleep_for(20ms);
                    }
                    check(pixels_match(draw.get(), found, remote), "visible damage converged to the remote reference");
                }
            }
            if (updates) {
                using S = SessionStats;
                const auto measured = snapshot(launch.id);
                check(measured[S::Full] >= 1 && measured[S::Region] >= 1 &&
                      measured[S::Full] + measured[S::Region] == measured.times[S::Commit].total &&
                      measured[S::Raw] > 1100 * 720 * 3 && measured[S::Raw] >= measured[S::Encoded],
                      "damage counted separately from full images");
                if (mode == "recovery") check(measured[S::Rejected] > 0, "missing rejection on sequence gap");
            }
            if (mode == "interactive") exercise_input(draw.get(), found, runtime, launch.id);
            if (grace) {
                worker.terminal.reset();
                Directory directory;
                check(directory.open(false), "detached worker published its endpoint");
                worker.terminal.emplace(directory.connect(launch.id, Clock::now() + 2s), true);
                auto& link = *worker.terminal;
                check(link.send({Kind::Attach, id_body(launch.id)}) && flush_until(link, Clock::now() + 2s),
                      "request attachment after real GUI startup");
                for (auto kind : {Kind::Accept, Kind::Status}) {
                    check(receive_until(link, event, Clock::now() + 2s) && event.kind == kind &&
                          matches_id(event.body, launch.id), "accepted attachment and status");
                }
                send_close(draw.get(), found);
                const auto old = found;
                for (const auto end = Clock::now() + 3s; Clock::now() < end;) {
                    std::this_thread::sleep_for(50ms);
                    found = find_local(draw.get(), DefaultRootWindow(draw.get()));
                    if (found && found != old && pixels_match(draw.get(), found)) break;
                }
                check(found && found != old && pixels_match(draw.get(), found), "new window during grace");
                std::this_thread::sleep_for(3100ms);
                check(pixels_match(draw.get(), found), "new window canceled previous grace");
            }
            if (concurrent) {
                const fs::path path(runtime);
                std::ofstream(path / "ready").put('\n');
                const auto until = Clock::now() + 15s;
                while (!fs::exists(path.parent_path() / "release-cohort") && Clock::now() < until) {
                    std::this_thread::sleep_for(20ms);
                }
                check(fs::exists(path.parent_path() / "release-cohort"), "cohort barrier released");
                const auto reference = path / "reference-1";
                const auto convergence = Clock::now() + 6s;
                while (!fs::exists(reference) && Clock::now() < convergence) std::this_thread::sleep_for(20ms);
                std::ifstream input(reference, std::ios::binary);
                std::ostringstream ibuf;
                ibuf << input.rdbuf();
                const std::string expected = ibuf.str();
                check(expected.size() == 1100U * 720U * 3U, "cohort received independent reference");
                while (Clock::now() < convergence && !pixels_match(draw.get(), found, expected)) {
                    std::this_thread::sleep_for(20ms);
                }
                check(pixels_match(draw.get(), found, expected), "cohort session converged to its own damage");
            }
            const auto closed = Clock::now();
            if (fault) std::ofstream(fs::path(runtime) / "cut").put('\n');
            else send_close(draw.get(), found);
            check(receive_until(*worker.terminal, event, Clock::now() + (fault ? 110s : 7s)) && event.kind == Kind::SessionEnded,
                  "native close led to typed remote outcome");
            Reader body(std::string_view(event.body).substr(16));
            body.u64();
            if (grace) check(Clock::now() - closed >= 3s, "last window preserved full grace");
            const auto kind = body.u16();
            const auto status = body.i32();
            const auto cleanup = body.u8();
            std::cerr << "exit kind=" << kind << " status=" << status << " cleanup=" << +cleanup << std::endl;
            if (fault) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - closed);
                check(kind == 3 && status == 0, "interruption ends in typed failure");
                check(elapsed >= 50s && elapsed <= 105s, "application watchdog ran within fixture window");
                std::cerr << mode << " terminal after " << elapsed.count() << "ms" << std::endl;
            } else {
                check(kind == (grace ? 2 : 1) && status == (grace || menu ? 0 : 42) && cleanup == 0,
                      "cooperative close result and cleanup");
            }
        } else {
            check(event.body[16] == 1, "missing or invalid pixels cannot satisfy startup");
            // Require explicit rejected settlement before EXIT because timeouts do not count as passing.
            Reader details(std::string_view(event.body).substr(17));
            const auto code = details.u16();
            const auto detail = details.counted();
            const bool confirmed = details.done() && (mode == "quota-refusal"
                ? code == 5 && detail == "local host resource budget unavailable"
                : detail == "remote application exited before locally accepted content");
            if (!confirmed) std::cerr << mode << " startup failed code=" << code << " detail=" << detail << '\n';
            check(confirmed,
                  "refusal confirms a protocol EXIT before content");
            const auto endpoint = fs::path(runtime) / "xgshell" / id_text(launch.id);
            check(!fs::exists(endpoint), "failed startup never published an IPC endpoint");
        }
    }
    const auto number = resources.display.substr(1);
    check(local.supervisor.stop_ordered(1000, 1000).complete && local.supervisor.cleanup_owned_files() &&
          !fs::exists("/tmp/.X" + number + "-lock") && !fs::exists("/tmp/.X11-unix/X" + number),
          "local graphics fixture cleaned up");
}

int invalid_server() {
    using namespace xgshell::protocol;
    for (int fd : {STDIN_FILENO, STDOUT_FILENO}) {
        check(::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK) == 0, "nonblocking negative fixture");
    }
    SessionController peer(Role::Server, Clock::now());
    ReservationPool pool(16U * 1024U * 1024U);
    bool refused = false;
    FrameSink sink;
    sink.frame = [&](const Header& header, std::string_view bytes) {
        if (header.opcode == Opcode::Settled) {
            Reader reader(bytes);
            reader.u64();
            reader.u32();
            refused = reader.u8() == static_cast<unsigned>(MediaOutcome::Rejected);
        }
        return WireError::None;
    };
    peer.enable_media(pool, std::move(sink));
    bool offered = false;
    for (const auto until = Clock::now() + 5s; Clock::now() < until;) {
        const auto now = Clock::now();
        char data[16384];
        const auto count = ::read(STDIN_FILENO, data, sizeof(data));
        if (count > 0) peer.receive({data, static_cast<std::size_t>(count)}, now);
        if (!offered && peer.launch()) {
            for (auto step : {3, 4, 5}) check(peer.report_stage(step, now), "fixture stage");
            CapturedWindow window;
            window.id = window.epoch = window.capture = window.managed = 1;
            window.width = window.height = 2;
            window.stride = 8;
            window.role = 1;
            window.format = 2;
            std::string bogus(16, '\0');
            bogus.front() = '\x7f'; // Invalid premultiplication under transparent alpha.
            const auto descriptor = image_offer(window);
            auto charge = pool.reserve(bogus.capacity());
            check(peer.publish(Opcode::WindowCreate, window_created(window), now) &&
                  peer.publish(Opcode::WindowGeometry, window_geometry(window), now) &&
                  peer.publish(Opcode::ManagedCount, window_count(window), now) &&
                  peer.offer(descriptor, std::move(charge), std::move(bogus), now), "offer invalid alpha fixture");
            offered = true;
        }
        if (offered && peer.outgoing().empty()) {
            const auto progress = peer.transfers()->progress(1);
            if (progress && progress->admitted && !progress->barrier) {
                if (progress->complete == 16) check(peer.media_control({Opcode::End, 1, 16}, now), "negative END");
                else peer.select_media(1, now);
            }
            if (refused && !peer.ended()) peer.report_exit({RemoteExitKind::Failure, 0, true}, now);
            if (peer.ended() && peer.outgoing().empty()) return refused ? 0 : 1;
        }
        if (const auto out = peer.outgoing(); !out.empty()) {
            const auto n = ::write(STDOUT_FILENO, out.data(), out.size());
            if (n > 0) peer.written(static_cast<std::size_t>(n), now);
        }
        std::this_thread::sleep_for(2ms);
    }
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--grace") {
            const auto child = fork();
            check(child >= 0, "launch fixture window owner");
            if (child > 0) {
                std::this_thread::sleep_for(150ms);
                return 17;
            }
            // The first window appears well after the original launcher exits.
            std::this_thread::sleep_for(750ms);
            return paint(nullptr, false, true);
        }
        if (argc == 3 && std::string_view(argv[1]) == "--interactive") return paint(argv[2], true);
        if (argc == 2 && std::string_view(argv[1]) == "--paint") return paint();
        if (argc == 3 && std::string_view(argv[1]) == "--paint") return paint(argv[2]);
        if (argc == 2 && std::string_view(argv[1]) == "--invalid-server") return invalid_server();
        if (argc == 3 && std::string_view(argv[1]) == "--worker") return worker_main(3, argv[2]);
        if (argc == 5 && std::string_view(argv[1]) == "--loopback") {
            loopback(argv[0], argv[2], argv[3], argv[4]);
            std::cout << argv[4] << " verified\n";
            return 0;
        }
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
    }
    return 1;
}
