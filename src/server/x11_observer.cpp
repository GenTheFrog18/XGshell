#include "xgshell/server/x11_observer.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iterator>
#include <poll.h>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace xgshell::server {
namespace {

template <typename T>
T read_prop(const unsigned char* data, unsigned long index = 0) noexcept {
    T value{};
    std::memcpy(&value, data + index * sizeof(T), sizeof(T));
    return value;
}

class X11Errors {
public:
    explicit X11Errors(Display* display, Xid target = 0)
        : display_(display), target_(target), previous_active_(active_),
          previous_(XSetErrorHandler(handle)) {
        active_ = this;
    }
    ~X11Errors() {
        XSetErrorHandler(previous_);
        active_ = previous_active_;
    }

    bool disappeared() const { return disappeared_; }
    bool failed() const { return error_.error_code != 0; }
    std::string failure(const char* operation) const {
        if (error_.error_code == 0) return {};
        char detail[256]{};
        XGetErrorText(display_, error_.error_code, detail, sizeof(detail));
        return std::string(operation) + ": " + detail + " (X11 request " +
               std::to_string(error_.request_code) + ")";
    }

private:
    static int handle(Display* display, XErrorEvent* error) {
        auto* scope = active_;
        if (!scope) return 0;
        if (display != scope->display_) {
            return scope->previous_ ? scope->previous_(display, error) : 0;
        }
        if (scope->target_ != 0 && error->resourceid == scope->target_ &&
            (error->error_code == BadWindow || error->error_code == BadDrawable)) {
            scope->disappeared_ = true;
        } else if (!scope->disappeared_ && scope->error_.error_code == 0) {
            scope->error_ = *error;
        }
        return 0;
    }

    static X11Errors* active_;
    Display* display_;
    Xid target_;
    X11Errors* previous_active_;
    XErrorHandler previous_;
    XErrorEvent error_{};
    bool disappeared_ = false;
};

X11Errors* X11Errors::active_ = nullptr;

class X11IoErrors {
public:
    explicit X11IoErrors(Display* display)
        : display_(display), previous_active_(active_), previous_(XSetIOErrorHandler(handle)) {
        active_ = this;
    }
    ~X11IoErrors() {
        XSetIOErrorHandler(previous_);
        active_ = previous_active_;
    }

private:
    static int handle(Display* display) {
        auto* scope = active_;
        if (scope && display != scope->display_ && scope->previous_) return scope->previous_(display);
        return 0;
    }

    static X11IoErrors* active_;
    Display* display_;
    X11IoErrors* previous_active_;
    XIOErrorHandler previous_;
};

X11IoErrors* X11IoErrors::active_ = nullptr;

bool transport_lost(Display* display) {
    pollfd socket{ConnectionNumber(display), 0, 0};
    int ready;
    do {
        ready = ::poll(&socket, 1, 0);
    } while (ready < 0 && errno == EINTR);
    return ready < 0 || (socket.revents & (POLLHUP | POLLERR | POLLNVAL));
}

constexpr std::size_t observation_budget = 64;
constexpr int event_budget = 256;
constexpr std::size_t pending_window_limit = 4096;

template <typename T>
class XFreeGuard {
public:
    explicit XFreeGuard(T* value) : value_(value) {}
    ~XFreeGuard() { if (value_) XFree(value_); }
    T* get() const { return value_; }
private:
    T* value_;
};

std::string bounded_text(const unsigned char* data, unsigned long count) {
    if (!data || count == 0) return {};
    const auto* begin = reinterpret_cast<const char*>(data);
    const std::size_t size = std::min<std::size_t>(count, 4096);
    return std::string(begin, begin + size);
}

}  // namespace

X11WindowObserver::X11WindowObserver(Display* display, WindowRegistry registry)
    : display_(display), registry_(std::move(registry)) {
    root_ = DefaultRootWindow(display_);
    // Flag disconnect without aborting so the server can stop children and clean up files.
    XSetIOErrorExitHandler(display_, [](Display*, void* data) {
        *static_cast<bool*>(data) = true;
    }, &connection_lost_);
    X11IoErrors io_errors(display_);
    X11Errors errors(display_);
    intern_atoms();
    XSelectInput(display_, static_cast<Window>(root_),
                 PropertyChangeMask | SubstructureNotifyMask);
    XSync(display_, False);
    failure_ = errors.failure("subscribe to X11 root events");
    if (connection_lost_) failure_ = "X11 display connection lost during setup";
}

std::unique_ptr<X11WindowObserver> X11WindowObserver::open(
    const char* display_name, EventSink sink, std::string* error) {
    Display* display = XOpenDisplay(display_name);
    if (!display) {
        if (error) *error = "cannot open X11 display";
        return nullptr;
    }
    auto observer = std::unique_ptr<X11WindowObserver>(
        new X11WindowObserver(display, WindowRegistry(std::move(sink))));
    if (!observer->failure_.empty()) {
        if (error) *error = observer->failure_;
        return nullptr;
    }
    return observer;
}

X11WindowObserver::~X11WindowObserver() {
    if (display_) {
        X11IoErrors io_errors(display_);
        XCloseDisplay(display_);
    }
}

void X11WindowObserver::intern_atoms() {
    static constexpr const char* names[] = {
        "_NET_CLIENT_LIST", "_NET_WM_NAME", "UTF8_STRING", "_NET_WM_WINDOW_TYPE",
        "_NET_WM_WINDOW_TYPE_NORMAL", "_NET_WM_WINDOW_TYPE_DIALOG", "_NET_WM_WINDOW_TYPE_UTILITY",
        "_NET_WM_WINDOW_TYPE_TOOLBAR", "_NET_WM_WINDOW_TYPE_MENU", "_NET_WM_WINDOW_TYPE_POPUP_MENU",
        "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", "_NET_WM_WINDOW_TYPE_COMBO", "_NET_WM_WINDOW_TYPE_DND",
        "_NET_WM_WINDOW_TYPE_TOOLTIP", "_NET_WM_WINDOW_TYPE_SPLASH", "_NET_WM_WINDOW_TYPE_DOCK",
        "_NET_WM_WINDOW_TYPE_DESKTOP", "_NET_WM_WINDOW_TYPE_NOTIFICATION", "_NET_WM_STATE",
        "_NET_WM_STATE_MODAL", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT",
        "_NET_WM_STATE_FULLSCREEN", "_NET_MOVERESIZE_WINDOW", "WM_STATE", "WM_PROTOCOLS",
        "WM_DELETE_WINDOW", "_NET_ACTIVE_WINDOW",
    };
    constexpr auto count = static_cast<int>(std::size(names));
    Atom atoms[count]{};
    // Batch all EWMH and ICCCM atoms in a single X11 round-trip.
    XInternAtoms(display_, const_cast<char**>(names), count, False, atoms);
    unsigned long* const targets[] = {
        &atom_net_client_list_, &atom_net_wm_name_, &atom_utf8_string_, &atom_net_wm_window_type_,
        &atom_net_wm_window_type_normal_, &atom_net_wm_window_type_dialog_,
        &atom_net_wm_window_type_utility_, &atom_net_wm_window_type_toolbar_,
        &atom_net_wm_window_type_menu_, &atom_net_wm_window_type_popup_menu_,
        &atom_net_wm_window_type_dropdown_menu_, &atom_net_wm_window_type_combo_,
        &atom_net_wm_window_type_dnd_, &atom_net_wm_window_type_tooltip_,
        &atom_net_wm_window_type_splash_, &atom_net_wm_window_type_dock_,
        &atom_net_wm_window_type_desktop_, &atom_net_wm_window_type_notification_,
        &atom_net_wm_state_, &atom_net_wm_state_modal_, &atom_net_wm_state_max_horz_,
        &atom_net_wm_state_max_vert_, &atom_net_wm_state_fullscreen_, &atom_net_moveresize_window_,
        &atom_wm_state_, &atom_wm_protocols_, &atom_wm_delete_window_, &atom_net_active_window_,
    };
    for (int i = 0; i < count; ++i) *targets[i] = atoms[i];
}

namespace {

template <typename Callback>
void for_property(Display* display, Window window, Atom property, Atom type,
                  Callback callback, long length = 1024, bool* malformed = nullptr) {
    Atom actual_type = None;
    int format = 0;
    unsigned long count = 0;
    unsigned long after = 0;
    unsigned char* data = nullptr;
    const int status = XGetWindowProperty(display, window, property, 0, length, False,
                                          type, &actual_type, &format, &count, &after, &data);
    XFreeGuard<unsigned char> guard(data);
    if (malformed) {
        *malformed = status != Success ||
                     (actual_type != None && (actual_type != type || format != 32));
    }
    if (status == Success && data && actual_type != None && format != 0 &&
        (type == AnyPropertyType || actual_type == type)) {
        callback(data, format, count, after);
    }
}

}  // namespace

std::optional<WindowObservation> X11WindowObserver::read_observation(Xid xid) {
    X11Errors errors(display_, xid);
    const auto read = [&]() -> std::optional<WindowObservation> {
        WindowObservation observation;
        observation.xid = xid;
        const Window window = static_cast<Window>(xid);
        const auto previous = registry_.find(xid);

        XWindowAttributes attributes{};
        if (!XGetWindowAttributes(display_, window, &attributes)) return {};
        observation.override_redirect = attributes.override_redirect != 0;
        observation.input_only = attributes.c_class == InputOnly;
        observation.in_client_list = clients_.count(xid) != 0;
        observation.mapped = attributes.map_state == IsViewable;
        // Ignore hidden WM helper windows until an unlisted override-redirect surface maps.
        if (observation.input_only ||
            (!previous && !observation.in_client_list &&
             (!observation.override_redirect || !observation.mapped))) return {};

        Window root_return = 0;
        Window parent_return = 0;
        Window* children = nullptr;
        unsigned child_count = 0;
        const Status have_parent = XQueryTree(display_, window, &root_return, &parent_return,
                                             &children, &child_count);
        XFreeGuard<Window> tree(children);
        if (!have_parent || root_return != root_) return {};
        observation.parent = parent_return;
        observation.root_child = parent_return == root_;
        if (!previous && !observation.in_client_list && !observation.root_child) return {};

        if (!previous) XSelectInput(display_, window, PropertyChangeMask | StructureNotifyMask);

        for_property(display_, window, atom_net_wm_window_type_, XA_ATOM,
                     [this, &observation](const unsigned char* data, int format, unsigned long count, unsigned long) {
                         if (format != 32 || count == 0) return;
                         for (unsigned long i = 0; i < count; ++i) {
                             const Atom type = read_prop<Atom>(data, i);
                             RemoteType mapped = RemoteType::Unknown;
                             if (type == atom_net_wm_window_type_normal_) mapped = RemoteType::Normal;
                             else if (type == atom_net_wm_window_type_dialog_) mapped = RemoteType::Dialog;
                             else if (type == atom_net_wm_window_type_utility_) mapped = RemoteType::Utility;
                             else if (type == atom_net_wm_window_type_toolbar_) mapped = RemoteType::Toolbar;
                             else if (type == atom_net_wm_window_type_menu_) mapped = RemoteType::Menu;
                             else if (type == atom_net_wm_window_type_popup_menu_) mapped = RemoteType::PopupMenu;
                             else if (type == atom_net_wm_window_type_dropdown_menu_) mapped = RemoteType::DropdownMenu;
                             else if (type == atom_net_wm_window_type_combo_) mapped = RemoteType::Combo;
                             else if (type == atom_net_wm_window_type_dnd_) mapped = RemoteType::Dnd;
                             else if (type == atom_net_wm_window_type_tooltip_) mapped = RemoteType::Tooltip;
                             else if (type == atom_net_wm_window_type_splash_) mapped = RemoteType::Splash;
                             else if (type == atom_net_wm_window_type_dock_) mapped = RemoteType::Dock;
                             else if (type == atom_net_wm_window_type_desktop_) mapped = RemoteType::Desktop;
                             else if (type == atom_net_wm_window_type_notification_) mapped = RemoteType::Notification;
                             if (mapped != RemoteType::Unknown) {
                                 observation.window_type = type;
                                 observation.type = mapped;
                                 return;
                             }
                         }
                         observation.window_type = read_prop<Atom>(data, 0);
                     }, 16);

        for_property(display_, window, atom_wm_state_, atom_wm_state_,
                     [&observation](const unsigned char* data, int format,
                                    unsigned long count, unsigned long) {
                         if (format != 32 || count < 1) return;
                         const auto state = read_prop<unsigned long>(data);
                         if (state == 0) observation.wm_state = WmState::Withdrawn;
                         else if (state == 1) observation.wm_state = WmState::Normal;
                         else if (state == 3) observation.wm_state = WmState::Iconic;
                     });

        // openbox can drop WM_STATE early so wait for unmap or reparent
        if (previous && !observation.in_client_list && attributes.map_state == IsUnmapped &&
            observation.wm_state == WmState::Unknown &&
            (withdrawal_hints_.count(xid) ||
             (observation.root_child && previous->observation.parent != root_))) {
            observation.wm_state = WmState::Withdrawn;
        }

        for_property(display_, window, XA_WM_TRANSIENT_FOR, XA_WINDOW,
                     [&observation, xid](const unsigned char* data, int format, unsigned long count, unsigned long) {
                         if (format == 32 && count == 1) {
                             const auto owner = read_prop<Window>(data);
                             if (owner != xid) observation.transient_for = owner;
                         }
                     }, 1);

        for_property(display_, window, atom_net_wm_state_, XA_ATOM,
                     [this, &observation](const unsigned char* data, int format,
                                          unsigned long count, unsigned long) {
                         if (format != 32) return;
                         for (unsigned long i = 0; i < count; ++i) {
                             if (read_prop<Atom>(data, i) == atom_net_wm_state_modal_) observation.modal = true;
                         }
                     });

        for_property(display_, window, XA_WM_CLASS, XA_STRING,
                     [&observation](const unsigned char* data, int format, unsigned long count, unsigned long) {
                         if (format != 8) return;
                         const auto* split = std::find(data, data + count, 0);
                         observation.wm_class = bounded_text(data, static_cast<unsigned long>(split - data));
                         if (split != data + count && split + 1 != data + count) {
                             const auto* end = std::find(split + 1, data + count, 0);
                             if (!observation.wm_class.empty()) observation.wm_class += '/';
                             observation.wm_class += bounded_text(split + 1, static_cast<unsigned long>(end - split - 1));
                         }
                     });

        for_property(display_, window, atom_net_wm_name_, atom_utf8_string_,
                     [&observation](const unsigned char* data, int format, unsigned long count, unsigned long) {
                         if (format == 8) observation.title = bounded_text(data, count);
                     });
        if (observation.title.empty()) {
            for_property(display_, window, XA_WM_NAME, XA_STRING,
                         [&observation](const unsigned char* data, int format, unsigned long count, unsigned long) {
                             if (format == 8) observation.title = bounded_text(data, count);
                         });
        }

        for_property(display_, window, atom_wm_protocols_, XA_ATOM,
                     [this, &observation](const unsigned char* data, int format,
                                         unsigned long count, unsigned long) {
                         if (format != 32) return;
                         for (unsigned long i = 0; i < count; ++i) {
                             if (read_prop<Atom>(data, i) == atom_wm_delete_window_) {
                                 observation.supports_delete = true;
                                 break;
                             }
                         }
                     });
        int x = 0;
        int y = 0;
        Window child = None;
        if (!XTranslateCoordinates(display_, window, static_cast<Window>(root_),
                                   0, 0, &x, &y, &child)) return {};
        observation.geometry = Rect{x, y, static_cast<unsigned>(attributes.width),
                                           static_cast<unsigned>(attributes.height)};
        return observation;
    };
    auto observation = read();
    failure_ = errors.failure("observe X11 window");
    if (errors.disappeared()) return {};
    return observation;
}

bool X11WindowObserver::refresh_client_list() {
    X11Errors errors(display_);
    std::set<Xid> current;
    bool truncated = false;
    bool malformed = false;
    for_property(display_, static_cast<Window>(root_), atom_net_client_list_, XA_WINDOW,
                 [&current, &truncated](const unsigned char* data, int format,
                                       unsigned long count, unsigned long after) {
                     truncated = after != 0;
                     if (format == 32) {
                         for (unsigned long i = 0; i < count; ++i) current.insert(read_prop<Window>(data, i));
                     }
                 }, static_cast<long>(pending_window_limit), &malformed);
    failure_ = errors.failure("read X11 client list");
    if (truncated) failure_ = "X11 client list exceeds observation limit";
    if (failure_.empty() && malformed) failure_ = "invalid X11 client list";
    if (!failure_.empty()) return false;
    std::set_symmetric_difference(current.begin(), current.end(), clients_.begin(), clients_.end(),
                                  std::inserter(dirty_, dirty_.begin()));
    clients_ = std::move(current);
    client_list_dirty_ = false;
    return true;
}

bool X11WindowObserver::discover_root_children() {
    X11Errors errors(display_);
    Window root = None;
    Window parent = None;
    Window* children = nullptr;
    unsigned count = 0;
    const Status ok = XQueryTree(display_, static_cast<Window>(root_), &root, &parent, &children, &count);
    XFreeGuard<Window> tree(children);
    failure_ = errors.failure("discover X11 root children");
    if (!ok && failure_.empty()) failure_ = "could not discover X11 root children";
    if (!failure_.empty()) return false;
    if (count > pending_window_limit) {
        failure_ = "X11 root inventory exceeds observation limit";
        return false;
    }
    if (count != 0) dirty_.insert(children, children + count);
    initial_inventory_ = false;
    return true;
}

void X11WindowObserver::process_event(const XEvent& event) {
    if (event.type >= LASTEvent) {
        if (extension_event_) extension_event_(event);
        if (cursor_event_) cursor_event_(event);
    }
    if (event.type == DestroyNotify) {
        if (event.xdestroywindow.send_event) return;
        const auto xid = static_cast<Xid>(event.xdestroywindow.window);
        dirty_.erase(xid);
        backing_changes_.erase(xid);
        withdrawal_hints_.erase(xid);
        unresolved_owners_.erase(xid);
        registry_.destroy(xid);
        return;
    }
    if (event.type == PropertyNotify && event.xproperty.window == root_) {
        if (event.xproperty.atom == atom_net_client_list_) client_list_dirty_ = true;
        return;
    }

    Xid xid = 0;
    switch (event.type) {
    case CreateNotify: xid = event.xcreatewindow.window; break;
    case MapNotify:
        xid = event.xmap.window;
        if (!event.xmap.send_event) {
            withdrawal_hints_.erase(xid);
            if (registry_.find(xid)) backing_changes_.insert(xid);
        }
        break;
    case UnmapNotify:
        xid = event.xunmap.window;
        if (!event.xunmap.send_event && registry_.find(xid)) backing_changes_.insert(xid);
        if (event.xunmap.send_event && event.xunmap.event == root_ && registry_.find(xid)) {
            withdrawal_hints_.insert(xid);
        }
        break;
    case ReparentNotify: xid = event.xreparent.window; break;
    case ConfigureNotify: {
        xid = event.xconfigure.window;
        const auto previous = event.xconfigure.send_event ? std::nullopt : registry_.find(xid);
        if (previous && (event.xconfigure.width != static_cast<int>(previous->observation.geometry.width) ||
                         event.xconfigure.height != static_cast<int>(previous->observation.geometry.height))) {
            backing_changes_.insert(xid);
        }
        break;
    }
    case PropertyNotify: xid = event.xproperty.window; break;
    default: break;
    }
    if (xid != 0 && xid != root_) dirty_.insert(xid);
}

bool X11WindowObserver::poll(std::string* error) {
    X11IoErrors io_errors(display_);
    const auto healthy = [&] {
        if (connection_lost_ || transport_lost(display_)) failure_ = "X11 display connection lost";
        if (!failure_.empty() && error) *error = failure_;
        return failure_.empty();
    };
    if (!healthy()) return false;

    const int queued = XEventsQueued(display_, QueuedAfterReading);
    for (int i = 0; i < std::min(queued, event_budget); ++i) {
        XEvent event{};
        XNextEvent(display_, &event);
        process_event(event);
    }
    // Handle queued destroys before sampling the current window behind an XID.
    if (dirty_.size() > pending_window_limit) failure_ = "X11 observation backlog exceeds limit";
    if (!healthy()) return false;
    if (XEventsQueued(display_, QueuedAlready) != 0) return true;
    if (client_list_dirty_ && !refresh_client_list()) return healthy();
    if (initial_inventory_ && !discover_root_children()) return healthy();
    if (dirty_.size() > pending_window_limit) failure_ = "X11 observation backlog exceeds limit";
    if (!healthy()) return false;
    if (dirty_.empty()) return true;

    std::vector<std::pair<Xid, std::optional<WindowObservation>>> sampled;
    for (auto it = dirty_.begin(); it != dirty_.end() && sampled.size() < observation_budget; ++it) {
        sampled.emplace_back(*it, read_observation(*it));
        if (!healthy()) return false;
    }
    // Apply any newly queued DestroyNotify before committing sampled observations.
    if (XEventsQueued(display_, QueuedAlready) != 0) return true;

    for (const auto& [xid, observation] : sampled) {
        dirty_.erase(xid);
        const bool backing_changed = backing_changes_.erase(xid) != 0;
        if (!observation) continue;
        if (observation->wm_state == WmState::Withdrawn) {
            withdrawal_hints_.erase(xid);
        }
        const auto owner = observation->transient_for;
        if (owner != 0 && !registry_.find(owner)) unresolved_owners_[xid] = owner;
        else unresolved_owners_.erase(xid);
        // Map or resize can replace window backing even if final bounds look unchanged.
        registry_.reconcile(*observation, backing_changed);
    }
    // Refresh waiting children once a previously missing transient owner appears.
    for (auto it = unresolved_owners_.begin(); it != unresolved_owners_.end();) {
        if (registry_.find(it->second)) {
            dirty_.insert(it->first);
            it = unresolved_owners_.erase(it);
        } else {
            ++it;
        }
    }
    return true;
}

std::optional<WindowRecord> X11WindowObserver::request_target(LifetimeId lifetime_id) {
    for (int pass = 0; pass < 4; ++pass) {
        if (!poll()) return {};
        if (!has_pending_updates()) return registry_.find_lifetime(lifetime_id);
    }
    return {};
}

bool X11WindowObserver::has_pending_updates() const {
    return initial_inventory_ || client_list_dirty_ || !dirty_.empty() ||
           XEventsQueued(display_, QueuedAlready) != 0;
}

X11Request X11WindowObserver::checked_request(Xid target, const std::function<void(Display*)>& operation,
                                              bool sync) {
    if (connection_lost_ || transport_lost(display_)) return X11Request::Disconnected;
    X11IoErrors io_errors(display_);
    X11Errors errors(display_, target);
    operation(display_);
    if (sync && !connection_lost_) XSync(display_, False);
    if (connection_lost_) return X11Request::Disconnected;
    if (errors.failed()) return X11Request::Failed;
    return errors.disappeared() ? X11Request::Unavailable : X11Request::Complete;
}

bool X11WindowObserver::request_close(LifetimeId lifetime_id) {
    const auto record = request_target(lifetime_id);
    if (!record) return false;
    const Xid xid = record->observation.xid;
    if (!record->observation.supports_delete) return false;
    X11IoErrors io_errors(display_);
    X11Errors errors(display_, xid);
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.window = static_cast<Window>(xid);
    event.xclient.message_type = static_cast<Atom>(atom_wm_protocols_);
    event.xclient.format = 32;
    event.xclient.data.l[0] = static_cast<long>(atom_wm_delete_window_);
    event.xclient.data.l[1] = CurrentTime;
    XSendEvent(display_, static_cast<Window>(xid), False,
               NoEventMask, &event);
    XSync(display_, False);
    failure_ = errors.failure("request X11 window operation");
    return failure_.empty() && !errors.disappeared() && !connection_lost_;
}

bool X11WindowObserver::request_focus(LifetimeId lifetime_id) {
    const auto record = request_target(lifetime_id);
    if (!record) return false;
    const Xid xid = record->observation.xid;
    X11IoErrors io_errors(display_);
    X11Errors errors(display_);
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.window = static_cast<Window>(xid);
    event.xclient.message_type = static_cast<Atom>(atom_net_active_window_);
    event.xclient.format = 32;
    event.xclient.data.l[0] = 1;  // application request, not a raw focus steal
    event.xclient.data.l[1] = CurrentTime;
    XSendEvent(display_, static_cast<Window>(root_), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XSync(display_, False);
    failure_ = errors.failure("request X11 window operation");
    return failure_.empty() && !errors.disappeared() && !connection_lost_;
}

bool X11WindowObserver::request_resize(LifetimeId lifetime_id, unsigned width,
                                       unsigned height) {
    const auto record = request_target(lifetime_id);
    if (!record) return false;
    const Xid xid = record->observation.xid;
    // X11 encodes client dimensions as unsigned 16-bit values.
    if (width == 0 || height == 0 || width > 65535 || height > 65535) return false;
    X11IoErrors io_errors(display_);
    X11Errors errors(display_, xid);
    const int screen = DefaultScreen(display_);
    const unsigned screen_w = static_cast<unsigned>(std::max(1, DisplayWidth(display_, screen)));
    const unsigned screen_h = static_cast<unsigned>(std::max(1, DisplayHeight(display_, screen)));
    width = std::clamp(width, 1U, screen_w);
    height = std::clamp(height, 1U, screen_h);

    // Honor ICCCM WM_NORMAL_HINTS (min/max bounds and terminal cell steps) before resizing.
    XSizeHints hints{};
    long supplied = 0;
    if (XGetWMNormalHints(display_, static_cast<Window>(xid), &hints, &supplied)) {
        if ((hints.flags & PMinSize) && hints.min_width > 0 && hints.min_height > 0) {
            width = std::max(width, static_cast<unsigned>(hints.min_width));
            height = std::max(height, static_cast<unsigned>(hints.min_height));
        }
        if ((hints.flags & PMaxSize) && hints.max_width > 0 && hints.max_height > 0) {
            width = std::min(width, static_cast<unsigned>(hints.max_width));
            height = std::min(height, static_cast<unsigned>(hints.max_height));
        }
        if ((hints.flags & PResizeInc) && hints.width_inc > 1 && hints.height_inc > 1) {
            const unsigned base_w = (hints.flags & PBaseSize) && hints.base_width >= 0
                ? static_cast<unsigned>(hints.base_width)
                : ((hints.flags & PMinSize) && hints.min_width > 0 ? static_cast<unsigned>(hints.min_width) : 0U);
            const unsigned base_h = (hints.flags & PBaseSize) && hints.base_height >= 0
                ? static_cast<unsigned>(hints.base_height)
                : ((hints.flags & PMinSize) && hints.min_height > 0 ? static_cast<unsigned>(hints.min_height) : 0U);
            if (width > base_w) {
                width = base_w + ((width - base_w) / static_cast<unsigned>(hints.width_inc)) *
                                 static_cast<unsigned>(hints.width_inc);
            }
            if (height > base_h) {
                height = base_h + ((height - base_h) / static_cast<unsigned>(hints.height_inc)) *
                                  static_cast<unsigned>(hints.height_inc);
            }
        }
        width = std::clamp(width, 1U, screen_w);
        height = std::clamp(height, 1U, screen_h);
    }

    const bool recenter =
        record->observation.geometry.x < 0 || record->observation.geometry.y < 0 ||
        static_cast<std::int64_t>(record->observation.geometry.x) + width > screen_w ||
        static_cast<std::int64_t>(record->observation.geometry.y) + height > screen_h;

    // Clear maximized and fullscreen states so Openbox honors programmatic resize requests cleanly.
    const auto clear_wm_state = [&](unsigned long a1, unsigned long a2) {
        if (!atom_net_wm_state_ || !a1) return;
        XEvent ev{};
        ev.xclient.type = ClientMessage;
        ev.xclient.window = static_cast<Window>(xid);
        ev.xclient.message_type = static_cast<Atom>(atom_net_wm_state_);
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = 0;
        ev.xclient.data.l[1] = static_cast<long>(a1);
        ev.xclient.data.l[2] = static_cast<long>(a2);
        ev.xclient.data.l[3] = 2;
        XSendEvent(display_, static_cast<Window>(root_), False,
                   SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    };
    clear_wm_state(atom_net_wm_state_max_horz_, atom_net_wm_state_max_vert_);
    clear_wm_state(atom_net_wm_state_fullscreen_, 0);

    if (atom_net_moveresize_window_) {
        XEvent mr{};
        mr.xclient.type = ClientMessage;
        mr.xclient.window = static_cast<Window>(xid);
        mr.xclient.message_type = static_cast<Atom>(atom_net_moveresize_window_);
        mr.xclient.format = 32;
        const long flags = (2L << 12) | (1L << 10) | (1L << 11) |
                           (recenter ? ((1L << 8) | (1L << 9)) : 0L) | 1L;
        mr.xclient.data.l[0] = flags;
        mr.xclient.data.l[1] = recenter ? 0L : static_cast<long>(record->observation.geometry.x);
        mr.xclient.data.l[2] = recenter ? 0L : static_cast<long>(record->observation.geometry.y);
        mr.xclient.data.l[3] = static_cast<long>(width);
        mr.xclient.data.l[4] = static_cast<long>(height);
        XSendEvent(display_, static_cast<Window>(root_), False,
                   SubstructureRedirectMask | SubstructureNotifyMask, &mr);
    }

    XWindowChanges changes{};
    changes.x = 0;
    changes.y = 0;
    changes.width = static_cast<int>(width);
    changes.height = static_cast<int>(height);
    const unsigned mask = static_cast<unsigned>(CWWidth | CWHeight | (recenter ? (CWX | CWY) : 0));
    XConfigureWindow(display_, static_cast<Window>(xid), mask, &changes);
    XSync(display_, False);
    failure_ = errors.failure("request X11 window operation");
    return failure_.empty() && !errors.disappeared() && !connection_lost_;
}

}  // namespace xgshell::server
