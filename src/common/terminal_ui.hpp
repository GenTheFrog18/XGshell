#pragma once

#include <ostream>
#include <string_view>

namespace xgshell::common {

enum class Tone { Reset, Bold, Dim, Green, Cyan, Yellow, Red };

// Respects isatty, NO_COLOR (no-color.org), TERM=dumb, and --no-color per clig.dev.
void set_color_disabled(bool disabled) noexcept;
[[nodiscard]] bool color_enabled(int fd) noexcept;
[[nodiscard]] const char* ansi(Tone tone, bool enabled) noexcept;

void print_status(std::ostream& out, int fd, Tone badge_tone,
                  std::string_view badge, std::string_view message);
void print_error(std::ostream& out, int fd, std::string_view summary,
                 std::string_view fix_hint = {});
void print_debug_line(std::ostream& out, int fd, std::string_view source,
                      std::string_view text);

// Maps raw technical failure text to a clear next-step suggestion when known.
[[nodiscard]] std::string_view hint_for_error(std::string_view detail) noexcept;

}  // namespace xgshell::common
