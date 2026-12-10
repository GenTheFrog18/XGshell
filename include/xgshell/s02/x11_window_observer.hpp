#pragma once

#include "xgshell/s02/window_registry.hpp"

#include <X11/Xlib.h>

#include <memory>
#include <string>

namespace xgshell::s02 {

class X11WindowObserver {
public:
    static std::unique_ptr<X11WindowObserver> open(
        const char* display_name, EventSink sink = {});

    ~X11WindowObserver();

    X11WindowObserver(const X11WindowObserver&) = delete;
    X11WindowObserver& operator=(const X11WindowObserver&) = delete;

    // Initial inventory plus all currently queued X11 events. This does not
    // launch a display, WM, or application.
    void poll();
    void reconcile_all();

    bool request_close(LifetimeId lifetime_id) const;
    bool request_focus(LifetimeId lifetime_id) const;
    bool request_resize(LifetimeId lifetime_id, unsigned width,
                        unsigned height) const;

    Display* display() const { return display_; }
    Xid root() const { return root_; }
    const WindowRegistry& registry() const { return registry_; }

private:
    X11WindowObserver(Display* display, WindowRegistry registry);

    void intern_atoms();
    void process_event(const XEvent& event);
    void observe_window(Xid xid);
    WindowObservation read_observation(Xid xid) const;
    bool has_protocol(Xid xid, unsigned long protocol) const;

    Display* display_ = nullptr;
    Xid root_ = 0;
    WindowRegistry registry_;

    unsigned long atom_net_client_list_ = 0;
    unsigned long atom_net_wm_name_ = 0;
    unsigned long atom_utf8_string_ = 0;
    unsigned long atom_net_wm_window_type_ = 0;
    unsigned long atom_net_wm_window_type_normal_ = 0;
    unsigned long atom_net_wm_window_type_dialog_ = 0;
    unsigned long atom_net_wm_window_type_utility_ = 0;
    unsigned long atom_net_wm_window_type_toolbar_ = 0;
    unsigned long atom_net_wm_window_type_menu_ = 0;
    unsigned long atom_net_wm_window_type_popup_menu_ = 0;
    unsigned long atom_net_wm_window_type_dropdown_menu_ = 0;
    unsigned long atom_net_wm_window_type_tooltip_ = 0;
    unsigned long atom_net_wm_window_type_splash_ = 0;
    unsigned long atom_net_wm_window_type_dock_ = 0;
    unsigned long atom_net_wm_window_type_desktop_ = 0;
    unsigned long atom_net_wm_window_type_notification_ = 0;
    unsigned long atom_net_wm_state_ = 0;
    unsigned long atom_net_wm_state_modal_ = 0;
    unsigned long atom_wm_state_ = 0;
    unsigned long atom_wm_protocols_ = 0;
    unsigned long atom_wm_delete_window_ = 0;
    unsigned long atom_net_active_window_ = 0;
    int (*previous_error_handler_)(Display*, XErrorEvent*) = nullptr;
};

}  // namespace xgshell::s02
