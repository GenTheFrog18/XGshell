#include "common/terminal_ui.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace xgshell::common {
namespace {

std::atomic<bool> g_no_color{false};

bool env_blocks_color() noexcept {
    if (const char* nc = std::getenv("NO_COLOR"); nc && *nc != '\0') return true;
    if (const char* term = std::getenv("TERM"); term && std::strcmp(term, "dumb") == 0) return true;
    return false;
}

}  // namespace

void set_color_disabled(bool disabled) noexcept {
    g_no_color.store(disabled, std::memory_order_release);
}

bool color_enabled(int fd) noexcept {
    if (g_no_color.load(std::memory_order_acquire) || env_blocks_color()) return false;
    return fd >= 0 && ::isatty(fd) == 1;
}

const char* ansi(Tone tone, bool enabled) noexcept {
    if (!enabled) return "";
    switch (tone) {
    case Tone::Reset: return "\x1b[0m";
    case Tone::Bold: return "\x1b[1m";
    case Tone::Dim: return "\x1b[2m";
    case Tone::Green: return "\x1b[32m";
    case Tone::Cyan: return "\x1b[36m";
    case Tone::Yellow: return "\x1b[33m";
    case Tone::Red: return "\x1b[31m";
    }
    return "";
}

void print_status(std::ostream& out, int fd, Tone badge_tone,
                  std::string_view badge, std::string_view message) {
    const bool c = color_enabled(fd);
    out << ansi(Tone::Bold, c) << ansi(badge_tone, c) << badge << ansi(Tone::Reset, c)
        << ' ' << message << '\n' << std::flush;
}

void print_error(std::ostream& out, int fd, std::string_view summary,
                 std::string_view fix_hint) {
    const bool c = color_enabled(fd);
    out << ansi(Tone::Bold, c) << ansi(Tone::Red, c) << "error:" << ansi(Tone::Reset, c)
        << ' ' << summary << '\n';
    const std::string_view hint = fix_hint.empty() ? hint_for_error(summary) : fix_hint;
    if (!hint.empty()) {
        out << ansi(Tone::Dim, c) << "  hint:" << ansi(Tone::Reset, c) << ' ' << hint << '\n';
    }
    out << std::flush;
}

void print_debug_line(std::ostream& out, int fd, std::string_view source,
                      std::string_view text) {
    const bool c = color_enabled(fd);
    out << ansi(Tone::Dim, c) << '[' << source << ']' << ansi(Tone::Reset, c) << ' ';
    for (const unsigned char byte : text) {
        out << (byte >= 32 && byte <= 126 ? static_cast<char>(byte) : '?');
    }
    out << '\n' << std::flush;
}

std::string_view hint_for_error(std::string_view detail) noexcept {
    if (detail.find("known-hosts") != detail.npos || detail.find("trust") != detail.npos) {
        return "Connect once with `ssh DEST` to save the server key in ~/.ssh/known_hosts.";
    }
    if (detail.find("proxy") != detail.npos || detail.find("OpenSSH") != detail.npos) {
        return "Run `ssh -G DEST` and disable forwarding, proxy, or custom commands for that host.";
    }
    if (detail.find("SSH stream closed") != detail.npos) {
        return "Check key-based login and run with `--debug` to see SSH output.";
    }
    if (detail.find("DISPLAY") != detail.npos || detail.find("WAYLAND") != detail.npos) {
        return "Run xgshell inside your graphical desktop terminal.";
    }
    if (detail.find("timed out waiting for the first") != detail.npos) {
        return "Make sure the remote program opens a window, or pass `--wait-forever`.";
    }
    if (detail.find("session not found") != detail.npos) {
        return "Check the session ID and run under the same Linux user.";
    }
    return {};
}

}  // namespace xgshell::common
