#pragma once

#include <cstdint>
#include <cstddef>
#include <functional>
#include <string>

namespace xgshell::server {

using Xid = std::uint64_t;
using AtomId = std::uint64_t;
using LifetimeId = std::uint64_t;

enum class WmState {
    Unknown,
    Withdrawn,
    Normal,
    Iconic,
};

enum class RemoteType {
    Unknown,
    Normal,
    Dialog,
    Utility,
    Toolbar,
    Menu,
    PopupMenu,
    DropdownMenu,
    Combo,
    Dnd,
    Tooltip,
    Splash,
    Dock,
    Desktop,
    Notification,
};

enum class WindowRole {
    Unknown,
    Normal,
    Dialog,
    Utility,
    Toolbar,
    TearOffMenu,
    Popup,
    Tooltip,
    Splash,
};

enum class WindowState {
    Discovered,
    Normal,
    Iconic,
    Withdrawn,
    Destroyed,
};

enum class SemanticEventKind {
    WindowCreate,
    WindowMetadata,
    WindowGeometry,
    WindowRoleChanged,
    WindowStateChanged,
    ManagedCountChanged,
    PopupCreate,
    PopupUpdate,
    PopupDismiss,
    CaptureInvalidate,
    WindowDestroy,
};

struct Rect {
    int x = 0;
    int y = 0;
    unsigned width = 0;
    unsigned height = 0;

    friend bool operator==(const Rect& left, const Rect& right) {
        return left.x == right.x && left.y == right.y &&
               left.width == right.width && left.height == right.height;
    }
    friend bool operator!=(const Rect& left, const Rect& right) {
        return !(left == right);
    }
};

struct WindowObservation {
    Xid xid = 0;
    Xid parent = 0;
    Xid transient_for = 0;
    AtomId window_type = 0;
    RemoteType type = RemoteType::Unknown;
    WmState wm_state = WmState::Unknown;
    Rect geometry{};
    std::string title;
    std::string wm_class;
    bool in_client_list = false;
    bool root_child = false;
    bool override_redirect = false;
    bool input_only = false;
    bool modal = false;
    bool supports_delete = false;
    bool wm_frame_or_internal = false;
    bool mapped = true;
};

struct WindowRecord {
    LifetimeId lifetime_id = 0;
    WindowObservation observation{};
    WindowRole role = WindowRole::Unknown;
    WindowState state = WindowState::Discovered;
    bool counted = false;
    std::uint64_t geometry_epoch = 0;
};

struct SemanticEvent {
    SemanticEventKind kind = SemanticEventKind::WindowMetadata;
    LifetimeId lifetime_id = 0;
    WindowRecord record{};
    std::size_t managed_count = 0;
    std::string reason;
};

using EventSink = std::function<void(const SemanticEvent&)>;

std::string to_string(RemoteType value);
std::string to_string(WindowRole value);
std::string to_string(WindowState value);
std::string to_string(SemanticEventKind value);

}  // namespace xgshell::server
