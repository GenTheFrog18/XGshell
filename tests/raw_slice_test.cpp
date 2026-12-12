#include "s01/local_worker.hpp"
#include "s01/capture_bridge.hpp"
#include "xgshell/s01/session_supervisor.hpp"

#include "protocol/bytes.hpp"

#include <X11/Xutil.h>
#undef None // Xlib's macro collides with the typed protocol result below.
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace xgshell::s01;
using namespace xgshell::s01::local;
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

int paint(const char* updates = nullptr) {
    auto* display = XOpenDisplay(nullptr);
    check(display != nullptr, "open the remote X11 display");
    const auto root = DefaultRootWindow(display);
    const auto window = XCreateSimpleWindow(display, root, 10, 10, 1100, 720, 0, 0, 0x1234de);
    XStoreName(display, window, "Test source");
    const auto protocol = XInternAtom(display, "WM_PROTOCOLS", False);
    auto close = XInternAtom(display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(display, window, &close, 1);
    XSelectInput(display, window, ExposureMask);
    XMapWindow(display, window);
    XFlush(display);
    unsigned step = 1;
    for (;;) {
        if (updates && XPending(display) == 0) {
            if (step <= 2 && fs::exists(fs::path(updates) / ("paint-" + std::to_string(step)))) {
                paint_update(display, window, updates, step++);
            }
            std::this_thread::sleep_for(5ms);
            continue;
        }
        XEvent event{};
        XNextEvent(display, &event);
        if (event.type == ClientMessage && event.xclient.message_type == protocol &&
            static_cast<Atom>(event.xclient.data.l[0]) == close) break;
    }
    XCloseDisplay(display);
    return 42; // Exact cooperative close outcome, distinct from forced termination.
}

Window find_local(Display* display, Window node, unsigned depth = 0) {
    if (depth > 8) return 0;
    char* title = nullptr;
    if (XFetchName(display, node, &title) && title) {
        const bool found = std::string_view(title) == "XGshell remote window";
        XFree(title);
        if (found) return node;
    }
    Window root, parent, *children = nullptr;
    unsigned count = 0;
    if (!XQueryTree(display, node, &root, &parent, &children, &count)) return 0;
    Window found = 0;
    for (unsigned i = 0; i < count && !found; ++i) found = find_local(display, children[i], depth + 1);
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
    launch.id = *make_id();
    launch.destination = mode;
    launch.request.request = 1;
    launch.request.absolute_path = true;
    launch.request.executable = mode == "no-image" ? "/bin/sleep" : self;
    if (mode == "positive" || updates) launch.request.arguments = {"--paint"};
    if (updates) launch.request.arguments.emplace_back(runtime);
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
        if (mode == "positive" || updates) {
            if (event.body[16] != 0) {
                Reader details(std::string_view(event.body).substr(17));
                const auto code = details.u16();
                std::cerr << "startup failed code=" << code << " detail=" << details.counted() << '\n';
            }
            check(event.body[16] == 0, "real first content startup ACK");
            std::unique_ptr<Display, decltype(&XCloseDisplay)> draw(XOpenDisplay(nullptr), XCloseDisplay);
            check(static_cast<bool>(draw), "inspect actual local X11 pixels");
            Window found = 0;
            bool exact = false;
            for (const auto until = Clock::now() + 3s; Clock::now() < until && !exact;) {
                found = find_local(draw.get(), DefaultRootWindow(draw.get()));
                exact = found && pixels_match(draw.get(), found);
                if (!exact) std::this_thread::sleep_for(25ms);
            }
            check(exact, "exact 1100x720 pixels across SSH");
            if (updates) {
                for (const auto* step : {"1", "2"}) {
                    const auto fixture = fs::path(runtime);
                    const auto source = fixture / (std::string("reference-") + step);
                    std::ofstream(fixture / (std::string("paint-") + step)).put('\n');
                    const auto until = Clock::now() + 6s;
                    while (!fs::exists(source) && Clock::now() < until) std::this_thread::sleep_for(15ms);
                    std::ifstream read(source, std::ios::binary);
                    const std::string remote{std::istreambuf_iterator<char>(read), {}};
                    check(remote.size() == 1100U * 720U * 3U, "complete independent reference");
                    while (Clock::now() < until && !pixels_match(draw.get(), found, remote)) {
                        std::this_thread::sleep_for(20ms);
                    }
                    check(pixels_match(draw.get(), found, remote), "visible damage converged to the remote reference");
                }
            }
            send_close(draw.get(), found);
            check(receive_until(*worker.terminal, event, Clock::now() + 7s) && event.kind == Kind::SessionEnded,
                  "native close led to typed remote outcome");
            Reader body(std::string_view(event.body).substr(16));
            body.u64();
            check(body.u16() == 1 && body.i32() == 42 && body.u8() == 0, "cooperative close result and cleanup");
        } else {
            check(event.body[16] == 1, "missing or invalid pixels cannot satisfy startup");
            // The invalid-image peer sends EXIT only after receiving a rejected settlement.
            // A transport failure or a timeout must not satisfy either negative case.
            Reader details(std::string_view(event.body).substr(17));
            const auto code = details.u16();
            const auto detail = details.counted();
            const bool confirmed = details.done() &&
                detail == "remote application exited before locally accepted content";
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
            const auto descriptor = raw_offer(window);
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
