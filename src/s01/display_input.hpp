#pragma once

#include "xgshell/s02/x11_window_observer.hpp"
#include <map>
#include <string_view>

namespace xgshell::s01 {

// Lives exclusively on the session's private Xlib connection.
class DisplayInput {
public:
    explicit DisplayInput(s02::X11WindowObserver& observer);
    ~DisplayInput();
    bool supported() const { return supported_; }
    void mark_disconnected() noexcept { connected_ = false; }
    unsigned apply(std::string_view payload, const s02::WindowRecord* target);
    bool release_window(std::uint64_t window_id);
    bool release_all();
private:
    struct Held { bool key; unsigned code; std::uint64_t window; };
    bool inject(Held held, bool down);
    Display* display_;
    Window root_;
    bool supported_;
    bool connected_ = true;
    std::map<std::uint64_t, Held> held_;
    std::int64_t horizontal_ = 0, vertical_ = 0;
};

} // namespace xgshell::s01
