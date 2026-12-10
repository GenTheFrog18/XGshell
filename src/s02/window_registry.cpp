#include "xgshell/s02/window_registry.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace xgshell::s02 {

std::string to_string(RemoteType value) {
    switch (value) {
    case RemoteType::Unknown: return "UNKNOWN";
    case RemoteType::Normal: return "NORMAL";
    case RemoteType::Dialog: return "DIALOG";
    case RemoteType::Utility: return "UTILITY";
    case RemoteType::Toolbar: return "TOOLBAR";
    case RemoteType::Menu: return "MENU";
    case RemoteType::PopupMenu: return "POPUP_MENU";
    case RemoteType::DropdownMenu: return "DROPDOWN_MENU";
    case RemoteType::Tooltip: return "TOOLTIP";
    case RemoteType::Splash: return "SPLASH";
    case RemoteType::Dock: return "DOCK";
    case RemoteType::Desktop: return "DESKTOP";
    case RemoteType::Notification: return "NOTIFICATION";
    }
    return "UNKNOWN";
}

std::string to_string(WindowRole value) {
    switch (value) {
    case WindowRole::Unknown: return "UNKNOWN";
    case WindowRole::Normal: return "NORMAL";
    case WindowRole::Dialog: return "DIALOG";
    case WindowRole::Utility: return "UTILITY";
    case WindowRole::Toolbar: return "TOOLBAR";
    case WindowRole::TearOffMenu: return "TEAR_OFF_MENU";
    case WindowRole::Popup: return "POPUP";
    case WindowRole::Tooltip: return "TOOLTIP";
    case WindowRole::Splash: return "SPLASH";
    }
    return "UNKNOWN";
}

std::string to_string(WindowState value) {
    switch (value) {
    case WindowState::Discovered: return "DISCOVERED";
    case WindowState::Normal: return "NORMAL";
    case WindowState::Iconic: return "ICONIC";
    case WindowState::Withdrawn: return "WITHDRAWN";
    case WindowState::Destroyed: return "DESTROYED";
    }
    return "DISCOVERED";
}

std::string to_string(SemanticEventKind value) {
    switch (value) {
    case SemanticEventKind::WindowCreate: return "WINDOW_CREATE";
    case SemanticEventKind::WindowMetadata: return "WINDOW_METADATA";
    case SemanticEventKind::WindowGeometry: return "WINDOW_GEOMETRY";
    case SemanticEventKind::WindowRoleChanged: return "WINDOW_ROLE_CHANGED";
    case SemanticEventKind::WindowStateChanged: return "WINDOW_STATE_CHANGED";
    case SemanticEventKind::ManagedCountChanged: return "MANAGED_COUNT_CHANGED";
    case SemanticEventKind::PopupCreate: return "POPUP_CREATE";
    case SemanticEventKind::PopupUpdate: return "POPUP_UPDATE";
    case SemanticEventKind::PopupDismiss: return "POPUP_DISMISS";
    case SemanticEventKind::CaptureInvalidate: return "CAPTURE_INVALIDATE";
    case SemanticEventKind::WindowDestroy: return "WINDOW_DESTROY";
    }
    return "WINDOW_METADATA";
}

WindowRegistry::WindowRegistry(EventSink sink) : sink_(std::move(sink)) {}

WindowRole WindowRegistry::classify(const WindowObservation& observation) {
    if (observation.wm_frame_or_internal || observation.input_only) {
        return WindowRole::Unknown;
    }

    if (observation.override_redirect) {
        switch (observation.type) {
        case RemoteType::PopupMenu:
        case RemoteType::DropdownMenu:
            return WindowRole::Popup;
        case RemoteType::Tooltip:
            return WindowRole::Tooltip;
        default:
            // A root-level untyped or contradictory override-redirect window
            // remains uncounted until independent corroboration exists.
            return WindowRole::Unknown;
        }
    }

    if (!observation.in_client_list) {
        return WindowRole::Unknown;
    }

    switch (observation.type) {
    case RemoteType::Dialog: return WindowRole::Dialog;
    case RemoteType::Utility: return WindowRole::Utility;
    case RemoteType::Toolbar: return WindowRole::Toolbar;
    case RemoteType::Menu: return WindowRole::TearOffMenu;
    case RemoteType::Splash: return WindowRole::Splash;
    case RemoteType::Dock:
    case RemoteType::Desktop:
    case RemoteType::Notification:
        return WindowRole::Unknown;
    case RemoteType::Unknown:
    case RemoteType::Normal:
    case RemoteType::PopupMenu:
    case RemoteType::DropdownMenu:
    case RemoteType::Tooltip:
        return WindowRole::Normal;
    }
    return WindowRole::Unknown;
}

WindowState WindowRegistry::state_for(const WindowObservation& observation,
                                      WindowRole role) {
    if (role == WindowRole::Unknown || role == WindowRole::Popup ||
        role == WindowRole::Tooltip || role == WindowRole::Splash) {
        return WindowState::Discovered;
    }
    switch (observation.wm_state) {
    case WmState::Iconic: return WindowState::Iconic;
    case WmState::Withdrawn: return WindowState::Withdrawn;
    case WmState::Normal: return WindowState::Normal;
    case WmState::Unknown:
        // A mapped client without WM_STATE metadata is provisional. Keep it
        // visible to diagnostics but do not silently count it as managed.
        return WindowState::Discovered;
    }
    return WindowState::Discovered;
}

bool WindowRegistry::is_counted(WindowRole role, WindowState state) {
    const bool eligible = role == WindowRole::Normal || role == WindowRole::Dialog ||
                          role == WindowRole::Utility || role == WindowRole::Toolbar ||
                          role == WindowRole::TearOffMenu;
    return eligible && (state == WindowState::Normal || state == WindowState::Iconic);
}

void WindowRegistry::emit(SemanticEventKind kind, const WindowRecord& record,
                          std::string reason) {
    if (!sink_) {
        return;
    }
    sink_(SemanticEvent{kind, record.lifetime_id, record, managed_count_,
                        std::move(reason)});
}

void WindowRegistry::emit_count_change(const WindowRecord& record,
                                       std::string reason) {
    emit(SemanticEventKind::ManagedCountChanged, record, std::move(reason));
}

void WindowRegistry::reconcile(const WindowObservation& observed) {
    auto observation = observed;
    if (observation.wm_frame_or_internal || observation.xid == 0) {
        return;
    }

    const auto detached = detached_owners_.find(observation.xid);
    if (detached != detached_owners_.end() && detached->second != observation.transient_for) {
        detached_owners_.erase(detached);
    }
    const Xid owner = observation.transient_for;
    if (owner != 0 &&
        (detached_owners_.count(observation.xid) || (retired_.count(owner) && !live_.count(owner)))) {
        detached_owners_[observation.xid] = owner;
        observation.transient_for = 0;
    }

    auto it = live_.find(observation.xid);
    if (it == live_.end()) {
        WindowRecord record;
        record.lifetime_id = next_lifetime_id_++;
        record.observation = observation;
        record.role = classify(observation);
        record.state = state_for(observation, record.role);
        record.counted = is_counted(record.role, record.state);
        live_.emplace(observation.xid, record);
        if (record.counted) {
            ++managed_count_;
        }
        emit(SemanticEventKind::WindowCreate, record, "new X11 lifetime");
        if (record.role == WindowRole::Popup || record.role == WindowRole::Tooltip) {
            emit(SemanticEventKind::PopupCreate, record, "transient surface discovered");
        }
        if (record.counted) {
            emit_count_change(record, "new eligible managed window");
        }
        return;
    }

    WindowRecord next = it->second;
    const WindowObservation old_observation = next.observation;
    const WindowRole old_role = next.role;
    const WindowState old_state = next.state;
    const bool old_counted = next.counted;
    const Rect old_geometry = next.observation.geometry;
    next.observation = observation;
    next.role = classify(observation);
    next.state = state_for(observation, next.role);
    // Missing WM_STATE during a property/reparent race is not proof of
    // withdrawal. Preserve a previously counted live state until a later
    // observation supplies explicit contrary evidence.
    if (observation.wm_state == WmState::Unknown &&
        (old_state == WindowState::Normal || old_state == WindowState::Iconic) &&
        next.role == old_role) {
        next.state = old_state;
    }
    next.counted = is_counted(next.role, next.state);
    if (old_geometry != next.observation.geometry) {
        ++next.geometry_epoch;
    }
    it->second = next;

    if (old_role != next.role) {
        emit(SemanticEventKind::WindowRoleChanged, next,
             "reconciled X11 role evidence");
    }
    if (old_state != next.state) {
        emit(SemanticEventKind::WindowStateChanged, next,
             "reconciled WM state");
    }
    if (old_geometry != next.observation.geometry) {
        emit(SemanticEventKind::WindowGeometry, next,
             "observed geometry changed");
    }
    if (next.role == WindowRole::Popup || next.role == WindowRole::Tooltip) {
        if (old_role != next.role || old_geometry != next.observation.geometry ||
            old_observation.title != next.observation.title ||
            old_observation.transient_for != next.observation.transient_for ||
            old_observation.modal != next.observation.modal) {
            emit(SemanticEventKind::PopupUpdate, next, "popup metadata changed");
        }
    }
    if (old_counted != next.counted) {
        if (next.counted) {
            ++managed_count_;
        } else if (managed_count_ > 0) {
            --managed_count_;
        }
        emit_count_change(next, next.counted ? "window became eligible"
                                             : "window left eligible set");
    }
    if (old_counted && !next.counted) {
        emit(SemanticEventKind::CaptureInvalidate, next,
             "window no longer has a counted lifecycle role");
    }
    const bool metadata_changed =
        old_observation.title != next.observation.title ||
        old_observation.wm_class != next.observation.wm_class ||
        old_observation.type != next.observation.type ||
        old_observation.transient_for != next.observation.transient_for ||
        old_observation.modal != next.observation.modal ||
        old_observation.supports_delete != next.observation.supports_delete;
    if (metadata_changed) {
        emit(SemanticEventKind::WindowMetadata, next, "window metadata changed");
    }
}

void WindowRegistry::destroy(Xid xid, std::string reason) {
    auto it = live_.find(xid);
    if (it == live_.end()) {
        return;
    }
    WindowRecord record = it->second;
    const bool was_counted = record.counted;
    if (was_counted && managed_count_ > 0) {
        --managed_count_;
    }
    record.state = WindowState::Destroyed;
    record.counted = false;
    retired_[xid] = record;
    live_.erase(it);
    detached_owners_.erase(xid);
    std::vector<WindowRecord> detached;
    for (auto& [child_xid, child] : live_) {
        if (child.observation.transient_for != xid) continue;
        detached_owners_[child_xid] = xid;
        child.observation.transient_for = 0;
        detached.push_back(child);
    }
    emit(SemanticEventKind::CaptureInvalidate, record, "destroyed lifetime");
    emit(SemanticEventKind::WindowDestroy, record, std::move(reason));
    if (was_counted) {
        emit_count_change(record, "destroyed managed window");
    }
    for (const auto& child : detached) {
        emit(SemanticEventKind::WindowMetadata, child, "transient owner destroyed");
        if (child.role == WindowRole::Popup || child.role == WindowRole::Tooltip) {
            emit(SemanticEventKind::PopupUpdate, child, "transient owner destroyed");
        }
    }
}

std::optional<WindowRecord> WindowRegistry::find(Xid xid) const {
    const auto it = live_.find(xid);
    if (it == live_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<WindowRecord> WindowRegistry::find_lifetime(
    LifetimeId lifetime_id) const {
    for (const auto& [xid, record] : live_) {
        (void)xid;
        if (record.lifetime_id == lifetime_id) return record;
    }
    return std::nullopt;
}

std::vector<WindowRecord> WindowRegistry::live_records() const {
    std::vector<WindowRecord> result;
    result.reserve(live_.size());
    for (const auto& [xid, record] : live_) {
        (void)xid;
        result.push_back(record);
    }
    return result;
}

}  // namespace xgshell::s02
