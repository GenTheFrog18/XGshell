#pragma once

#include "xgshell/protocol/transfer.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace xgshell::client {

struct RegionRect {
    unsigned x, y, width, height, stride;
};

using SessionIdentity = std::array<std::uint8_t, 16>;
using Lifetime = std::uint64_t;

enum class SurfaceRole { Normal, Dialog, Tool, Popup, Tooltip, Splash };
enum class PresentStatus { Accepted, WrongThread, WrongSession, Stale, Invalid, Busy, Resource, Platform };
enum class RendererMode : std::uint8_t { Auto = 0, Gpu = 1, Cpu = 2 };
enum class ScaleMode : std::uint8_t { Auto = 0, Stretch = 1 };
enum class TrayStatus : std::uint8_t { Connecting = 0, Connected = 1, Reconnecting = 2, Error = 3 };

struct HudMetrics {
    TrayStatus health = TrayStatus::Connected;
    std::string renderer = "CPU";
    double ping_ms = -1.0;
    double updates_per_sec = 0.0;
    double frame_ms = 0.0;
    double rx_kib_s = 0.0;
};

struct PresentationOptions {
    bool show_damage = false;
    bool show_hud = false;
    RendererMode renderer = RendererMode::Auto;
    ScaleMode scale_mode = ScaleMode::Auto;
    bool enable_tray = true;
    bool has_audio = false;
    bool has_mic = false;
};

struct TrayCallbacks {
    std::function<void(bool muted)> on_audio_mute;
    std::function<void(bool muted)> on_mic_mute;
    std::function<void(bool stretch)> on_scale_stretch;
    std::function<void(bool visible)> on_hud_toggle;
    std::function<void()> on_reconnect;
    std::function<void()> on_refresh;
    std::function<void()> on_quit;
    std::function<std::string()> stats_text;
};

struct Surface {
    Lifetime id = 0;
    std::uint64_t epoch = 0;
    SurfaceRole role = SurfaceRole::Normal;
    Lifetime owner = 0;
    bool counted = false;
    std::string title;
    std::uint64_t context = 0;
    int x = 0, y = 0;
    bool modal = false;
    bool active = true;
};

enum class ActionKind {
    KeyDown = 1, Repeat, KeyUp, Motion, ButtonDown, ButtonUp, Scroll, ReleaseAll,
    Activate, Resize, Refresh, Close, Minimize, Restore
};

struct Action {
    Lifetime id = 0;
    std::uint64_t epoch = 0, context = 0;
    ActionKind kind = ActionKind::Motion;
    unsigned code = 0, symbol = 0, mods = 0, space = 0;
    int x = 0, y = 0, dx = 0, dy = 0;
};

struct FullFrame {
    SessionIdentity session{};
    Lifetime id = 0;
    std::uint64_t epoch = 0;
    std::uint64_t generation = 0;
    std::uint64_t sequence = 0;
    std::uint64_t capture = 0;
    std::uint64_t request = 0;
    unsigned width = 0, height = 0, stride = 0;
    // The v1 full-frame formats are packed RGB24 and premultiplied RGBA32.
    enum class Format { Rgb24, PremultipliedRgba32 } format = Format::Rgb24;
    std::vector<RegionRect> regions{};
};

struct FirstContent {
    SessionIdentity session{};
    Lifetime id = 0;
    std::uint64_t epoch = 0;
    std::chrono::steady_clock::time_point accepted{};
};

class FullPermit {
public:
    const FullFrame& frame() const { return frame_; }
    const protocol::Reservation& reservation() const { return reservation_; }
private:
    friend class Presentation;
    FullPermit(FullFrame frame, protocol::Reservation reservation);
    FullFrame frame_;
    protocol::Reservation reservation_;
};

struct PreparedFull {
    PresentStatus status = PresentStatus::Invalid;
    std::shared_ptr<const FullPermit> permit;
};

struct CommittedFull {
    PresentStatus status = PresentStatus::Invalid;
    std::optional<FirstContent> first;
};

// Own and call Presentation strictly on the Qt GUI thread.
class Presentation {
public:
    static std::unique_ptr<Presentation> open(SessionIdentity session, protocol::Profile profile,
        protocol::ReservationPool pool, PresentStatus& status, bool show_damage = false);
    static std::unique_ptr<Presentation> open(SessionIdentity session, protocol::Profile profile,
        protocol::ReservationPool pool, PresentStatus& status, PresentationOptions options);
    ~Presentation();
    Presentation(const Presentation&) = delete;
    Presentation& operator=(const Presentation&) = delete;

    [[nodiscard]] bool using_gpu() const;
    [[nodiscard]] std::string renderer_name() const;
    void set_tray_callbacks(TrayCallbacks callbacks);
    void set_tray_status(TrayStatus status, std::string_view detail = {});
    void set_connection_banner(std::string_view banner);
    void set_scale_mode(ScaleMode mode);
    bool set_damage(bool visible);
    void set_hud_visible(bool visible);
    [[nodiscard]] bool hud_visible() const;
    void update_hud(const HudMetrics& metrics);

    PresentStatus announce(const Surface& surface);
    PresentStatus geometry(Lifetime id, std::uint64_t epoch, unsigned width, unsigned height);
    PresentStatus withdraw(Lifetime id, std::uint64_t epoch);
    PresentStatus destroy(Lifetime id);
    PresentStatus expect_refresh(Lifetime id, std::uint64_t epoch, std::uint64_t request);
    bool prepare_cursor(std::uint64_t shape, unsigned width, unsigned height, unsigned x, unsigned y,
                        std::string_view bytes, protocol::Reservation charge);
    void show_cursor(std::uint64_t shape, bool visible);
    void on_action(std::function<void(Action)> send);
    void update_surface(const Surface& surface);
    void refresh_result(Lifetime id, bool accepted);
    void on_close(std::function<void(Lifetime, std::uint64_t)> request);

    PreparedFull prepare(const FullFrame& frame);
    PresentStatus cancel(const std::shared_ptr<const FullPermit>& permit);
    // Copies immutable pixels into a charged QImage and reports first content once.
    CommittedFull commit(const std::shared_ptr<const FullPermit>& permit, std::string_view bytes,
                         const std::function<bool()>& still_current = {});
    std::optional<std::uintptr_t> native_window(Lifetime id) const;

private:
    struct State;
    explicit Presentation(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

}  // namespace xgshell::client
