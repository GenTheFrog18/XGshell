#include "protocol/bytes.hpp"
#include "s01/display_input.hpp"
#include <X11/extensions/XTest.h>
#include <algorithm>
#include <cstdlib>

namespace xgshell::s01 {

DisplayInput::DisplayInput(s02::X11WindowObserver& observer)
    : display_(observer.display()), root_(observer.root()) {
    int event, error, major, minor;
    supported_ = XTestQueryExtension(display_, &event, &error, &major, &minor);
}

DisplayInput::~DisplayInput() {
    if (connected_) release_all();
}

bool DisplayInput::inject(Held held, bool down) {
    if (!connected_) return false;
    return held.key ? XTestFakeKeyEvent(display_, held.code, down, CurrentTime)
                    : XTestFakeButtonEvent(display_, held.code, down, CurrentTime);
}

bool DisplayInput::release_window(std::uint64_t window_id) {
    if (!connected_) {
        held_.clear();
        return false;
    }
    bool ok = true;
    bool released = false;
    for (auto it = held_.begin(); it != held_.end();) {
        if (it->second.window != window_id) {
            ++it;
            continue;
        }
        if (!inject(it->second, false)) ok = false;
        released = true;
        it = held_.erase(it);
    }
    if (released) XFlush(display_);
    return ok;
}

bool DisplayInput::release_all() {
    if (!connected_) {
        held_.clear();
        horizontal_ = vertical_ = 0;
        return false;
    }
    bool ok = true;
    for (auto it = held_.rbegin(); it != held_.rend(); ++it) {
        if (!inject(it->second, false)) ok = false;
    }
    held_.clear();
    horizontal_ = vertical_ = 0;
    XFlush(display_);
    return ok;
}

unsigned DisplayInput::apply(std::string_view payload, const s02::WindowRecord* target) {
    const auto parsed = protocol::parse_input(payload);
    if (!parsed) return 2;
    const auto& in = *parsed;
    const auto x = static_cast<int>(in.x >> 16);
    const auto y = static_cast<int>(in.y >> 16);
    if (in.kind == 8) return release_all() ? 3 : 0;
    if (in.kind == 3 || in.kind == 6) {
        const auto old = held_.find(in.related_request);
        if (old == held_.end()) return 4;
        if (old->second.key != (in.kind == 3) || !inject(old->second, false)) return 0;
        held_.erase(old);
        return 1;
    }
    if (!target || !target->observation.mapped) return 2;
    const auto xid = target->observation.xid;
    if (in.kind <= 2) {
        const auto code = XKeysymToKeycode(display_, in.keysym);
        if (!code) return 2;
        if (target->role != s02::WindowRole::Popup) {
            Window focus;
            int revert;
            XGetInputFocus(display_, &focus, &revert);
            for (int depth = 0; focus != xid && depth < 16; ++depth) {
                if (focus == None || focus == PointerRoot || focus == root_) return 2;
                Window root, parent, *children = nullptr;
                unsigned count = 0;
                if (!XQueryTree(display_, focus, &root, &parent, &children, &count)) return 2;
                if (children) XFree(children);
                focus = parent;
            }
            if (focus != xid) return 2;
        }
        if (in.kind == 2) {
            auto old = held_.find(in.related_request);
            if (old == held_.end() || !old->second.key || old->second.code != code) return 4;
            return inject(old->second, false) && inject(old->second, true) ? 1 : 2;
        }
        for (const auto& item : held_) if (item.second.key && item.second.code == code) return 2;
        if (!inject({true, code, in.window}, true)) return 2;
        held_.emplace(in.request, Held{true, code, in.window});
        return 1;
    }
    if (in.space != 2 && in.space != 3) return 2;
    const auto& geometry = target->observation.geometry;
    const bool dragging = std::any_of(held_.begin(), held_.end(), [](const auto& item) { return !item.second.key; });
    if (!(dragging && in.kind == 4) && (x < 0 || y < 0 || static_cast<unsigned>(x) >= geometry.width ||
                                      static_cast<unsigned>(y) >= geometry.height)) return 2;
    int rx, ry;
    Window child;
    if (!XTranslateCoordinates(display_, xid, root_, x, y, &rx, &ry, &child)) return 2;
    const int screen = DefaultScreen(display_);
    const int screen_w = std::max(1, DisplayWidth(display_, screen));
    const int screen_h = std::max(1, DisplayHeight(display_, screen));
    if (!dragging && (rx < 0 || ry < 0 || rx >= screen_w || ry >= screen_h)) return 2;
    // Raise ordinary managed windows (and their Openbox frame) on click when occluded in Xvfb.
    if (!dragging && in.kind == 5 && target->counted) {
        Window node = root_;
        for (int depth = 0; node && node != xid && depth < 16; ++depth) {
            int local_x, local_y;
            if (!XTranslateCoordinates(display_, root_, node, rx, ry, &local_x, &local_y, &child)) break;
            node = child;
        }
        if (node != xid) {
            Window top = xid;
            for (int depth = 0; depth < 8; ++depth) {
                Window qroot = None, parent = None, *children = nullptr;
                unsigned count = 0;
                if (!XQueryTree(display_, top, &qroot, &parent, &children, &count)) break;
                if (children) XFree(children);
                if (!parent || parent == root_) break;
                top = parent;
            }
            XRaiseWindow(display_, top);
            if (top != xid) XRaiseWindow(display_, xid);
        }
    }
    if (!XTestFakeMotionEvent(display_, screen, rx, ry, CurrentTime)) return 2;
    if (in.kind == 4) return 1;
    if (in.kind == 5) {
        unsigned char mapping[256];
        if (in.code > XGetPointerMapping(display_, mapping, 256)) return 2;
        for (const auto& item : held_) if (!item.second.key && item.second.code == in.code) return 2;
        if (!inject({false, in.code, in.window}, true)) return 2;
        held_.emplace(in.request, Held{false, in.code, in.window});
        return 1;
    }
    if (in.dx < -16 * 65536 || in.dx > 16 * 65536 || in.dy < -16 * 65536 || in.dy > 16 * 65536) return 2;
    auto scroll = [&](std::int64_t& remainder, std::int64_t amount, unsigned positive, unsigned negative) {
        remainder += amount;
        while (std::abs(remainder) >= 65536) {
            Held wheel{false, remainder > 0 ? positive : negative, in.window};
            if (!inject(wheel, true) || !inject(wheel, false)) return false;
            remainder += remainder > 0 ? -65536 : 65536;
        }
        return true;
    };
    return scroll(horizontal_, in.dx, 7, 6) && scroll(vertical_, in.dy, 4, 5) ? 1 : 0;
}

} // namespace xgshell::s01
