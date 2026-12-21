#pragma once

#include "xgshell/client/presentation.hpp"

#include <memory>
#include <string_view>

namespace xgshell::client {

class TrayController {
public:
    TrayController(bool has_audio, bool has_mic, bool stretch_mode = false, bool hud_visible = false);
    ~TrayController();
    TrayController(const TrayController&) = delete;
    TrayController& operator=(const TrayController&) = delete;

    [[nodiscard]] bool active() const noexcept;
    void set_callbacks(TrayCallbacks callbacks);
    void set_status(TrayStatus status, std::string_view detail);
    void set_scale_stretch(bool stretch);
    void set_hud_visible(bool visible);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace xgshell::client
