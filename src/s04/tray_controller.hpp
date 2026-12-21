#pragma once

#include "xgshell/s04/presentation.hpp"

#include <memory>
#include <string_view>

namespace xgshell::s04 {

class TrayController {
public:
    TrayController(bool has_audio, bool has_mic, bool stretch_mode = false);
    ~TrayController();
    TrayController(const TrayController&) = delete;
    TrayController& operator=(const TrayController&) = delete;

    [[nodiscard]] bool active() const noexcept;
    void set_callbacks(TrayCallbacks callbacks);
    void set_status(TrayStatus status, std::string_view detail);
    void set_scale_stretch(bool stretch);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace xgshell::s04
