#pragma once

#include "xgshell/audio/audio_codec.hpp"
#include "xgshell/audio/audio_device.hpp"
#include "xgshell/protocol/block_codec.hpp"
#include "xgshell/protocol/jpeg_codec.hpp"
#include "xgshell/protocol/session_codec.hpp"

#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace xgshell::common {

inline protocol::Hello graphics_hello() {
    using namespace protocol;
    Hello result;
    result.ceiling = goyshell_profile();
    result.supported |= pipelined_regions_capability | fast_small_push_capability;
    if (lz4_available()) result.supported |= lz4_capability;
    if (zstd_available()) result.supported |= zstd_capability | zstd_delta_capability;
    return result;
}

inline protocol::Hello server_hello() {
    auto result = graphics_hello();
    if (audio::pulse_runtime_available())
        result.supported |= protocol::audio_playback_capability | protocol::audio_mic_capability;
    if (protocol::jpeg_available()) result.supported |= protocol::video_jpeg_capability;
    result.supported |= protocol::session_resume_capability;
    return result;
}

// Check only the standard per-user Pulse socket. Never start a daemon or open a stream.
inline bool audio_socket() {
    const auto* root = std::getenv("XDG_RUNTIME_DIR");
    const std::string path = (root && *root ? std::string(root) : "/run/user/" + std::to_string(geteuid()))
                             + "/pulse/native";
    sockaddr_un addr{};
    if (path.front() != '/' || path.size() >= sizeof(addr.sun_path)) return false;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size()+1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    const bool ok = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    close(fd);
    return ok;
}

inline bool audio_libraries() {
    return audio::pulse_runtime_available() && audio::opus_runtime_available();
}
} // namespace xgshell::common
