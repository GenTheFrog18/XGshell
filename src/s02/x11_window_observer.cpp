#include "xgshell/s02/x11_window_observer.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace xgshell::s02 {
namespace {

int expected_x11_error_handler(Display*, XErrorEvent*) {
    // Window destruction races are normal for an observer. The next
    // reconciliation reads current state and retires the lifetime if needed.
    return 0;
}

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
    previous_error_handler_ = XSetErrorHandler(expected_x11_error_handler);
    intern_atoms();
    XSelectInput(display_, static_cast<Window>(root_),
                 PropertyChangeMask | SubstructureNotifyMask | StructureNotifyMask);
    XSync(display_, False);
}

std::unique_ptr<X11WindowObserver> X11WindowObserver::open(
    const char* display_name, EventSink sink) {
    Display* display = XOpenDisplay(display_name);
    if (!display) return nullptr;
    return std::unique_ptr<X11WindowObserver>(
        new X11WindowObserver(display, WindowRegistry(std::move(sink))));
}

X11WindowObserver::~X11WindowObserver() {
    if (previous_error_handler_) XSetErrorHandler(previous_error_handler_);
    if (display_) XCloseDisplay(display_);
}

void X11WindowObserver::intern_atoms() {
    auto atom = [this](const char* name) {
        return XInternAtom(display_, name, False);
    };
    atom_net_client_list_ = atom("_NET_CLIENT_LIST");
    atom_net_wm_name_ = atom("_NET_WM_NAME");
    atom_utf8_string_ = atom("UTF8_STRING");
    atom_net_wm_window_type_ = atom("_NET_WM_WINDOW_TYPE");
    atom_net_wm_window_type_normal_ = atom("_NET_WM_WINDOW_TYPE_NORMAL");
    atom_net_wm_window_type_dialog_ = atom("_NET_WM_WINDOW_TYPE_DIALOG");
    atom_net_wm_window_type_utility_ = atom("_NET_WM_WINDOW_TYPE_UTILITY");
    atom_net_wm_window_type_toolbar_ = atom("_NET_WM_WINDOW_TYPE_TOOLBAR");
    atom_net_wm_window_type_menu_ = atom("_NET_WM_WINDOW_TYPE_MENU");
    atom_net_wm_window_type_popup_menu_ = atom("_NET_WM_WINDOW_TYPE_POPUP_MENU");
    atom_net_wm_window_type_dropdown_menu_ = atom("_NET_WM_WINDOW_TYPE_DROPDOWN_MENU");
    atom_net_wm_window_type_tooltip_ = atom("_NET_WM_WINDOW_TYPE_TOOLTIP");
    atom_net_wm_window_type_splash_ = atom("_NET_WM_WINDOW_TYPE_SPLASH");
    atom_net_wm_window_type_dock_ = atom("_NET_WM_WINDOW_TYPE_DOCK");
    atom_net_wm_window_type_desktop_ = atom("_NET_WM_WINDOW_TYPE_DESKTOP");
    atom_net_wm_window_type_notification_ = atom("_NET_WM_WINDOW_TYPE_NOTIFICATION");
    atom_net_wm_state_ = atom("_NET_WM_STATE");
    atom_net_wm_state_modal_ = atom("_NET_WM_STATE_MODAL");
    atom_wm_state_ = atom("WM_STATE");
    atom_wm_protocols_ = atom("WM_PROTOCOLS");
    atom_wm_delete_window_ = atom("WM_DELETE_WINDOW");
    atom_net_active_window_ = atom("_NET_ACTIVE_WINDOW");
}

namespace {

template <typename Callback>
void for_property(Display* display, Window window, Atom property, Atom type,
                  Callback callback) {
    Atom actual_type = None;
    int actual_format = 0;
    unsigned long item_count = 0;
    unsigned long bytes_after = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(display, window, property, 0, 256, False, type,
                           &actual_type, &actual_format, &item_count,
                           &bytes_after, &data) != Success) {
        return;
    }
    XFreeGuard<unsigned char> guard(data);
    if (!data || actual_format == 0 || actual_type == None) return;
    callback(data, actual_format, item_count);
}

}  // namespace

WindowObservation X11WindowObserver::read_observation(Xid xid) const {
    WindowObservation observation;
    observation.xid = xid;
    const Window window = static_cast<Window>(xid);

    XWindowAttributes attributes{};
    if (!XGetWindowAttributes(display_, window, &attributes)) {
        observation.wm_frame_or_internal = true;
        return observation;
    }
    observation.override_redirect = attributes.override_redirect != 0;
    observation.input_only = attributes.c_class == InputOnly;
    observation.root_child = false;

    Window root_return = 0;
    Window parent_return = 0;
    Window* children = nullptr;
    unsigned child_count = 0;
    if (XQueryTree(display_, window, &root_return, &parent_return, &children,
                   &child_count)) {
        observation.parent = parent_return;
        observation.root_child = parent_return == static_cast<Window>(root_);
        if (children) XFree(children);
    }

    std::set<Xid> client_list;
    for_property(display_, static_cast<Window>(root_), atom_net_client_list_, XA_WINDOW,
                 [&client_list](const unsigned char* data, int format,
                                unsigned long count) {
                     if (format != 32) return;
                     const auto* windows = reinterpret_cast<const unsigned long*>(data);
                     for (unsigned long i = 0; i < count; ++i) {
                         client_list.insert(static_cast<Xid>(windows[i]));
                     }
                 });
    observation.in_client_list = client_list.count(xid) != 0;

    std::vector<Atom> types;
    for_property(display_, window, atom_net_wm_window_type_, XA_ATOM,
                 [&types](const unsigned char* data, int format,
                          unsigned long count) {
                     if (format != 32) return;
                     const auto* atoms = reinterpret_cast<const Atom*>(data);
                     for (unsigned long i = 0; i < count; ++i) types.push_back(atoms[i]);
                 });
    if (!types.empty()) {
        observation.window_type = types.front();
        const Atom type = types.front();
        if (type == atom_net_wm_window_type_normal_) observation.type = RemoteType::Normal;
        else if (type == atom_net_wm_window_type_dialog_) observation.type = RemoteType::Dialog;
        else if (type == atom_net_wm_window_type_utility_) observation.type = RemoteType::Utility;
        else if (type == atom_net_wm_window_type_toolbar_) observation.type = RemoteType::Toolbar;
        else if (type == atom_net_wm_window_type_menu_) observation.type = RemoteType::Menu;
        else if (type == atom_net_wm_window_type_popup_menu_) observation.type = RemoteType::PopupMenu;
        else if (type == atom_net_wm_window_type_dropdown_menu_) observation.type = RemoteType::DropdownMenu;
        else if (type == atom_net_wm_window_type_tooltip_) observation.type = RemoteType::Tooltip;
        else if (type == atom_net_wm_window_type_splash_) observation.type = RemoteType::Splash;
        else if (type == atom_net_wm_window_type_dock_) observation.type = RemoteType::Dock;
        else if (type == atom_net_wm_window_type_desktop_) observation.type = RemoteType::Desktop;
        else if (type == atom_net_wm_window_type_notification_) observation.type = RemoteType::Notification;
    }

    for_property(display_, window, atom_wm_state_, AnyPropertyType,
                 [&observation](const unsigned char* data, int format,
                                unsigned long count) {
                     if (format != 32 || count < 1) return;
                     const auto state = reinterpret_cast<const unsigned long*>(data)[0];
                     if (state == 0) observation.wm_state = WmState::Withdrawn;
                     else if (state == 1) observation.wm_state = WmState::Normal;
                     else if (state == 3) observation.wm_state = WmState::Iconic;
                 });

    Window transient_for = 0;
    if (XGetTransientForHint(display_, window, &transient_for)) {
        observation.transient_for = transient_for;
    }

    for_property(display_, window, atom_net_wm_state_, XA_ATOM,
                 [this, &observation](const unsigned char* data, int format,
                                      unsigned long count) {
                     if (format != 32) return;
                     const auto* atoms = reinterpret_cast<const Atom*>(data);
                     for (unsigned long i = 0; i < count; ++i) {
                         if (atoms[i] == atom_net_wm_state_modal_) observation.modal = true;
                     }
                 });

    XClassHint class_hint{};
    if (XGetClassHint(display_, window, &class_hint)) {
        if (class_hint.res_class) observation.wm_class = class_hint.res_class;
        if (class_hint.res_name) {
            if (!observation.wm_class.empty()) observation.wm_class += "/";
            observation.wm_class += class_hint.res_name;
        }
        if (class_hint.res_name) XFree(class_hint.res_name);
        if (class_hint.res_class) XFree(class_hint.res_class);
    }

    for_property(display_, window, atom_net_wm_name_, atom_utf8_string_,
                 [&observation](const unsigned char* data, int, unsigned long count) {
                     observation.title = bounded_text(data, count);
                 });
    if (observation.title.empty()) {
        char* fetched = nullptr;
        if (XFetchName(display_, window, &fetched) && fetched) {
            observation.title = bounded_text(reinterpret_cast<unsigned char*>(fetched),
                                             std::strlen(fetched));
            XFree(fetched);
        }
    }

    Window geometry_root = 0;
    int x = 0;
    int y = 0;
    unsigned width = 0;
    unsigned height = 0;
    unsigned border = 0;
    unsigned depth = 0;
    if (XGetGeometry(display_, window, &geometry_root, &x, &y, &width, &height,
                     &border, &depth)) {
        observation.geometry = Rect{x, y, width, height};
    }

    observation.supports_delete = has_protocol(xid, atom_wm_delete_window_);
    observation.wm_frame_or_internal =
        observation.input_only ||
        (!observation.in_client_list && !observation.override_redirect &&
         observation.root_child);
    return observation;
}

bool X11WindowObserver::has_protocol(Xid xid, unsigned long protocol) const {
    Atom* protocols = nullptr;
    int count = 0;
    const bool present = XGetWMProtocols(display_, static_cast<Window>(xid),
                                         &protocols, &count) != 0 && protocols &&
                         std::find(protocols, protocols + count,
                                   static_cast<Atom>(protocol)) != protocols + count;
    if (protocols) XFree(protocols);
    return present;
}

void X11WindowObserver::observe_window(Xid xid) {
    if (xid == 0 || xid == root_) return;
    const WindowObservation observation = read_observation(xid);
    if (!observation.wm_frame_or_internal) {
        XSelectInput(display_, static_cast<Window>(xid),
                     PropertyChangeMask | StructureNotifyMask);
        registry_.reconcile(observation);
    }
}

void X11WindowObserver::reconcile_all() {
    std::vector<Window> clients;
    for_property(display_, static_cast<Window>(root_), atom_net_client_list_, XA_WINDOW,
                 [&clients](const unsigned char* data, int format,
                            unsigned long count) {
                     if (format != 32) return;
                     const auto* windows = reinterpret_cast<const Window*>(data);
                     clients.insert(clients.end(), windows, windows + count);
                 });
    for (Window client : clients) observe_window(static_cast<Xid>(client));

    Window tree_root = 0;
    Window tree_parent = 0;
    Window* children = nullptr;
    unsigned child_count = 0;
    if (XQueryTree(display_, static_cast<Window>(root_), &tree_root, &tree_parent,
                   &children, &child_count)) {
        for (unsigned i = 0; i < child_count; ++i) {
            const Window child = children[i];
            const WindowObservation observation = read_observation(static_cast<Xid>(child));
            if (observation.override_redirect) observe_window(static_cast<Xid>(child));
        }
        if (children) XFree(children);
    }
    XSync(display_, False);
}

void X11WindowObserver::process_event(const XEvent& event) {
    if (event.type == DestroyNotify) {
        registry_.destroy(static_cast<Xid>(event.xdestroywindow.window));
        return;
    }
    if (event.type == PropertyNotify &&
        static_cast<Xid>(event.xproperty.window) == root_ &&
        event.xproperty.atom == atom_net_client_list_) {
        reconcile_all();
        return;
    }

    Xid xid = 0;
    switch (event.type) {
    case CreateNotify: xid = event.xcreatewindow.window; break;
    case MapNotify: xid = event.xmap.window; break;
    case UnmapNotify: xid = event.xunmap.window; break;
    case ReparentNotify: xid = event.xreparent.window; break;
    case ConfigureNotify: xid = event.xconfigure.window; break;
    case PropertyNotify: xid = event.xproperty.window; break;
    default: break;
    }
    if (xid != 0) observe_window(xid);
}

void X11WindowObserver::poll() {
    reconcile_all();
    while (XPending(display_) > 0) {
        XEvent event{};
        XNextEvent(display_, &event);
        process_event(event);
    }
}

bool X11WindowObserver::request_close(LifetimeId lifetime_id) const {
    const auto record = registry_.find_lifetime(lifetime_id);
    if (!record) return false;
    const Xid xid = record->observation.xid;
    if (!has_protocol(xid, atom_wm_delete_window_)) return false;
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.window = static_cast<Window>(xid);
    event.xclient.message_type = static_cast<Atom>(atom_wm_protocols_);
    event.xclient.format = 32;
    event.xclient.data.l[0] = static_cast<long>(atom_wm_delete_window_);
    event.xclient.data.l[1] = CurrentTime;
    XSendEvent(display_, static_cast<Window>(xid), False,
               NoEventMask, &event);
    XFlush(display_);
    return true;
}

bool X11WindowObserver::request_focus(LifetimeId lifetime_id) const {
    const auto record = registry_.find_lifetime(lifetime_id);
    if (!record) return false;
    const Xid xid = record->observation.xid;
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.window = static_cast<Window>(xid);
    event.xclient.message_type = static_cast<Atom>(atom_net_active_window_);
    event.xclient.format = 32;
    event.xclient.data.l[0] = 1;  // application request, not a raw focus steal
    event.xclient.data.l[1] = CurrentTime;
    XSendEvent(display_, static_cast<Window>(root_), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(display_);
    return true;
}

bool X11WindowObserver::request_resize(LifetimeId lifetime_id, unsigned width,
                                       unsigned height) const {
    const auto record = registry_.find_lifetime(lifetime_id);
    if (!record) return false;
    const Xid xid = record->observation.xid;
    XWindowChanges changes{};
    changes.width = static_cast<int>(width);
    changes.height = static_cast<int>(height);
    XConfigureWindow(display_, static_cast<Window>(xid), CWWidth | CWHeight,
                     &changes);
    XFlush(display_);
    return true;
}

}  // namespace xgshell::s02
