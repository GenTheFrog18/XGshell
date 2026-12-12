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
    unsigned apply(std::string_view payload, const s02::WindowRecord* target);
    bool release_all();
private:
    struct Held { bool key; unsigned code; };
    bool inject(Held held, bool down);
    Display* display_;
    Window root_;
    bool supported_;
    std::map<std::uint64_t, Held> held_;
    std::int64_t horizontal_ = 0, vertical_ = 0;
};

} // namespace xgshell::s01
