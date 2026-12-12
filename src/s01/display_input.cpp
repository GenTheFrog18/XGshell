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

DisplayInput::~DisplayInput() { release_all(); }

bool DisplayInput::inject(Held held, bool down) {
    return held.key ? XTestFakeKeyEvent(display_, held.code, down, CurrentTime)
                    : XTestFakeButtonEvent(display_, held.code, down, CurrentTime);
}

bool DisplayInput::release_all() {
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
    protocol::Reader fields(payload);
    const auto request = fields.u64();
    fields.take(24);
    const auto kind = fields.u8(), space = fields.u8();
    fields.u16();
    const int x = fields.i32() >> 16, y = fields.i32() >> 16;
    // A release references the original injected press, even after withdrawal.
    if (kind == 8) return release_all() ? 3 : 0;
    if (kind == 3 || kind == 6) {
        const auto old = held_.find(fields.u64());
        if (old == held_.end()) return 4;
        if (old->second.key != (kind == 3) || !inject(old->second, false)) return 0;
        held_.erase(old);
        return 1;
    }
    if (!target || !target->observation.mapped) return 2;
    const auto xid = target->observation.xid;
    if (kind <= 2) {
        const auto press = fields.u64();
        fields.u16();
        const auto code = XKeysymToKeycode(display_, fields.u32());
        Window focus;
        int revert;
        XGetInputFocus(display_, &focus, &revert);
        // GTK can focus a child proxy. Only accept a focus chain rooted
        // in this client, never an unrelated active top-level window.
        for (int depth = 0; focus != xid && depth < 16; ++depth) {
            if (focus == None || focus == PointerRoot || focus == root_) return 2;
            Window root, parent, *children = nullptr;
            unsigned count = 0;
            if (!XQueryTree(display_, focus, &root, &parent, &children, &count)) return 2;
            if (children) XFree(children);
            focus = parent;
        }
        if (!code || focus != xid) return 2;
        if (kind == 2) {
            auto old = held_.find(press);
            if (old == held_.end() || !old->second.key || old->second.code != code) return 4;
            return inject(old->second, true) ? 1 : 2;
        }
        for (const auto& item : held_) if (item.second.key && item.second.code == code) return 2;
        if (!inject({true, code}, true)) return 2;
        held_.emplace(request, Held{true, code});
        return 1;
    }
    if (space != 2 && space != 3) return 2;
    const auto& geometry = target->observation.geometry;
    const bool dragging = std::any_of(held_.begin(), held_.end(), [](const auto& item) { return !item.second.key; });
    if (!(dragging && kind == 4) && (x < 0 || y < 0 || static_cast<unsigned>(x) >= geometry.width ||
                                   static_cast<unsigned>(y) >= geometry.height)) return 2;
    int rx, ry;
    Window child;
    if (!XTranslateCoordinates(display_, xid, root_, x, y, &rx, &ry, &child)) return 2;
    if (!dragging) {
        // Walk from root to the actual topmost client through the WM frame.
        Window node = root_;
        for (int depth = 0; node && node != xid && depth < 16; ++depth) {
            int local_x, local_y;
            if (!XTranslateCoordinates(display_, root_, node, rx, ry, &local_x, &local_y, &child)) return 2;
            node = child;
        }
        if (node != xid) return 2;
    }
    if (!XTestFakeMotionEvent(display_, DefaultScreen(display_), rx, ry, CurrentTime)) return 2;
    if (kind == 4) return 1;
    if (kind == 5) {
        fields.u64();
        const auto button = fields.u16();
        unsigned char mapping[256];
        if (button > XGetPointerMapping(display_, mapping, 256)) return 2;
        for (const auto& item : held_) if (!item.second.key && item.second.code == button) return 2;
        if (!inject({false, button}, true)) return 2;
        held_.emplace(request, Held{false, button});
        return 1;
    }
    const auto dx = fields.i32(), dy = fields.i32();
    if (std::abs(std::int64_t{dx}) > 16 * 65536 || std::abs(std::int64_t{dy}) > 16 * 65536) return 2;
    auto scroll = [&](std::int64_t& remainder, int amount, unsigned positive, unsigned negative) {
        remainder += amount;
        while (std::abs(remainder) >= 65536) {
            Held wheel{false, remainder > 0 ? positive : negative};
            if (!inject(wheel, true) || !inject(wheel, false)) return false;
            remainder += remainder > 0 ? -65536 : 65536;
        }
        return true;
    };
    return scroll(horizontal_, dx, 7, 6) && scroll(vertical_, dy, 4, 5) ? 1 : 0;
}

} // namespace xgshell::s01
