#pragma once

#include "xgshell/server/window_registry.hpp"

#include <X11/Xlib.h>

#include <memory>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <utility>

namespace xgshell::server {

enum class X11Request { Complete, Unavailable, Failed, Disconnected };

class X11WindowObserver {
public:
    static std::unique_ptr<X11WindowObserver> open(
        const char* display_name, EventSink sink = {}, std::string* error = nullptr);

    ~X11WindowObserver();

    X11WindowObserver(const X11WindowObserver&) = delete;
    X11WindowObserver& operator=(const X11WindowObserver&) = delete;

    // One initial inventory, then only event-driven observations.
    bool poll(std::string* error = nullptr);
    bool has_pending_updates() const;
    void on_extension_event(std::function<void(const XEvent&)> handler) { extension_event_ = std::move(handler); }
    void on_cursor_event(std::function<void(const XEvent&)> handler) { cursor_event_ = std::move(handler); }

    bool request_close(LifetimeId lifetime_id);
    bool request_focus(LifetimeId lifetime_id);
    bool request_resize(LifetimeId lifetime_id, unsigned width,
                        unsigned height);

    Display* display() const { return display_; }
    Xid root() const { return root_; }
    const WindowRegistry& registry() const { return registry_; }
    // Use on the observer's Xlib owner only. Pass sync=false only when operation ends with an Xlib reply.
    X11Request checked_request(Xid target, const std::function<void(Display*)>& operation, bool sync = true);

private:
    X11WindowObserver(Display* display, WindowRegistry registry);

    void intern_atoms();
    void process_event(const XEvent& event);
    bool refresh_client_list();
    bool discover_root_children();
    std::optional<WindowObservation> read_observation(Xid xid);
    std::optional<WindowRecord> request_target(LifetimeId lifetime_id);

    Display* display_ = nullptr;
    Xid root_ = 0;
    WindowRegistry registry_;
    std::set<Xid> clients_;
    std::set<Xid> dirty_;
    std::set<Xid> backing_changes_;
    std::set<Xid> withdrawal_hints_;
    std::map<Xid, Xid> unresolved_owners_;
    bool initial_inventory_ = true;
    bool client_list_dirty_ = true;
    bool connection_lost_ = false;
    std::string failure_;
    std::function<void(const XEvent&)> extension_event_;
    std::function<void(const XEvent&)> cursor_event_;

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
    unsigned long atom_net_wm_window_type_combo_ = 0;
    unsigned long atom_net_wm_window_type_dnd_ = 0;
    unsigned long atom_net_wm_window_type_tooltip_ = 0;
    unsigned long atom_net_wm_window_type_splash_ = 0;
    unsigned long atom_net_wm_window_type_dock_ = 0;
    unsigned long atom_net_wm_window_type_desktop_ = 0;
    unsigned long atom_net_wm_window_type_notification_ = 0;
    unsigned long atom_net_wm_state_ = 0;
    unsigned long atom_net_wm_state_modal_ = 0;
    unsigned long atom_net_wm_state_max_horz_ = 0;
    unsigned long atom_net_wm_state_max_vert_ = 0;
    unsigned long atom_net_wm_state_fullscreen_ = 0;
    unsigned long atom_net_moveresize_window_ = 0;
    unsigned long atom_wm_state_ = 0;
    unsigned long atom_wm_protocols_ = 0;
    unsigned long atom_wm_delete_window_ = 0;
    unsigned long atom_net_active_window_ = 0;
};

}  // namespace xgshell::server
