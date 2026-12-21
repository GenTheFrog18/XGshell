#include "server/session_resume.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace xgshell::common;
using namespace xgshell::server;
using namespace xgshell::protocol;
namespace fs = std::filesystem;

void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

struct TempRuntime {
    fs::path dir;
    TempRuntime() {
        auto pattern = (fs::temp_directory_path() / "xgshell-resume-test.XXXXXX").string();
        check(::mkdtemp(pattern.data()) != nullptr, "create temp runtime dir");
        dir = pattern;
        check(::setenv("XDG_RUNTIME_DIR", dir.c_str(), 1) == 0, "set XDG_RUNTIME_DIR");
    }
    ~TempRuntime() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

void test_constant_time_and_handover() {
    TempRuntime env;
    ResumeListener listener;
    check(listener.open(300) && listener.active(), "open private 0700/0600 resume listener");

    const auto tok = listener.token();
    auto bad_secret = tok.secret;
    bad_secret[0] ^= 0xFFU;
    check(constant_time_equal(tok.secret, tok.secret), "constant_time_equal matches same secret");
    check(!constant_time_equal(tok.secret, bad_secret), "constant_time_equal rejects modified secret");

    Selection sel{};
    sel.client.supported = core_capabilities | session_resume_capability;
    sel.enabled = core_capabilities | session_resume_capability;
    sel.effective = reference_profile;

    int pair_in[2]{-1, -1}, pair_out[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair_in) == 0 &&
          ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair_out) == 0, "create test socketpairs");

    // 1. Reject wrong secret without leaking FDs.
    std::thread bad_client([&] {
        const bool ok = handover_resume_session({tok.id, bad_secret}, sel, pair_in[0], pair_out[0]);
        check(!ok, "wrong resume secret must fail");
    });
    std::optional<ResumedHandover> bad_res;
    for (int i = 0; i < 40 && !bad_res; ++i) {
        bad_res = listener.try_accept();
        if (!bad_res) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    bad_client.join();
    check(!bad_res.has_value() && listener.active(), "rejected bad secret once without closing");

    // 2. Accept valid secret + verify live SCM_RIGHTS FD handover works end-to-end.
    bool handed = false;
    std::thread good_client([&] {
        handed = handover_resume_session({tok.id, tok.secret}, sel, pair_in[0], pair_out[0]);
    });
    std::optional<ResumedHandover> accepted;
    for (int i = 0; i < 100 && !accepted; ++i) {
        accepted = listener.try_accept();
        if (!accepted) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    good_client.join();
    check(handed && accepted.has_value() && accepted->in_fd && accepted->out_fd, "SCM_RIGHTS FD handover succeeded");

    const char ping[] = "ping-resumed";
    check(::write(pair_in[1], ping, sizeof(ping)) == static_cast<ssize_t>(sizeof(ping)), "write to peer");
    char got[sizeof(ping)]{};
    check(::read(accepted->in_fd.get(), got, sizeof(got)) == static_cast<ssize_t>(sizeof(got)) &&
          std::memcmp(got, ping, sizeof(ping)) == 0, "read over handed-off FD");

    // 3. Rate limit locks out listener after 3 consecutive bad secrets (CWE-307).
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::thread attacker([&] {
            (void)handover_resume_session({tok.id, bad_secret}, sel, pair_in[0], pair_out[0]);
        });
        for (int i = 0; i < 40; ++i) {
            if (listener.try_accept()) break;
            if (!listener.active()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        attacker.join();
    }
    check(!listener.active(), "resume listener closes after 3 bad attempts");

    for (int fd : {pair_in[0], pair_in[1], pair_out[0], pair_out[1]}) ::close(fd);
}

}  // namespace

int main() {
    try {
        test_constant_time_and_handover();
        std::cout << "Session resume SCM_RIGHTS handover and brute-force lockout passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
