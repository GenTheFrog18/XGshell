#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace xgshell::protocol {

enum class Role { Client, Server };
enum class MediaCodec : std::uint8_t { Raw = 0, Lz4 = 1, Zstd = 2, ZstdDelta = 3, Jpeg = 4 };

enum class Opcode : std::uint16_t {
    Hello = 0x0001, Select = 0x0002, HelloAck = 0x0003, Launch = 0x0004,
    Stage = 0x0005, Error = 0x0006, Stop = 0x0007, Exit = 0x0008,
    Ping = 0x0009, Pong = 0x000a,
    WindowCreate = 0x0010, WindowMeta = 0x0011, WindowGeometry = 0x0012,
    WindowDestroy = 0x0013, ManagedCount = 0x0014, SourceInvalidate = 0x0015,
    CursorState = 0x0016, WindowRequest = 0x0020, RefreshRequest = 0x0021,
    RequestState = 0x0022, ResyncRequired = 0x0023, Input = 0x0024, InputResult = 0x0025,
    Diagnostic = 0x0030, AppOutput = 0x0031,
    Offer = 0x0040, Admit = 0x0041, Reject = 0x0042, Chunk = 0x0043, End = 0x0044,
    Cancel = 0x0045, Abort = 0x0046, CreditReturn = 0x0047, Settled = 0x0048,
    AudioConfig = 0x0050, AudioFrame = 0x0051,
    ResumeToken = 0x0052, ResumeRequest = 0x0053, ResumeAck = 0x0054,
    QualityConfig = 0x0055,
};

enum class WireError {
    None, BadMagic, VersionMismatch, UnknownOpcode, UnsupportedFlags, WrongDirection,
    InvalidLength, InvalidPayload, InvalidState, IncompatibleCapabilities,
    InvalidProfile, Truncated, UnexpectedEof, MediaNotAdmitted,
    TransferState, TransferCredit, TransferResource,
};

const char* describe(WireError error);
bool valid_wire_text(std::string_view text);

constexpr std::uint64_t core_capabilities = 0x3f;
constexpr std::uint64_t lz4_capability = 0x40;
constexpr std::uint64_t pipelined_regions_capability = 0x100;
constexpr std::uint64_t zstd_capability = 0x200;
constexpr std::uint64_t fast_small_push_capability = 0x400;
constexpr std::uint64_t zstd_delta_capability = 0x800;
constexpr std::uint64_t audio_playback_capability = 0x1000;
constexpr std::uint64_t audio_mic_capability = 0x2000;
constexpr std::uint64_t video_jpeg_capability = 0x4000;
constexpr std::uint64_t session_resume_capability = 0x8000;
constexpr std::uint64_t optional_capabilities =
    lz4_capability | pipelined_regions_capability | zstd_capability |
    fast_small_push_capability | zstd_delta_capability |
    audio_playback_capability | audio_mic_capability |
    video_jpeg_capability | session_resume_capability;
constexpr std::uint32_t fast_small_push_max_encoded = 65536;
constexpr std::uint32_t fast_small_push_max_decoded = 524288;
constexpr std::uint32_t header_size = 16;
constexpr std::uint32_t chunk_prefix_size = 12;

struct Profile {
    std::uint32_t outer = 0;
    std::uint32_t axis = 0;
    std::uint32_t area = 0;
    std::uint32_t encoded = 0;
    std::uint32_t decoded = 0;
    std::uint32_t credit = 0;
    std::uint32_t chunk = 0;
    std::uint32_t regions = 0;
    std::uint32_t managed = 0;
    std::uint32_t ephemeral = 0;
    std::uint32_t offers = 0;
    std::uint32_t transfers = 0;
    std::uint32_t slots = 0;
};

constexpr Profile reference_profile{
    262144, 4096, 8294400, 33554432, 33554432, 2097152, 16384, 64, 16, 16, 32, 128, 1,
};

constexpr Profile goyshell_profile() noexcept {
    auto p = reference_profile;
    p.credit = 4U * 1024U * 1024U;
    p.chunk = 65536;
    p.slots = 24;
    return p;
}

bool valid_profile(const Profile& value);
bool profile_at_most(const Profile& value, const Profile& ceiling);
bool same_profile(const Profile& left, const Profile& right);
Profile minimum_profile(const Profile& left, const Profile& right);

struct Hello {
    std::uint64_t mandatory = core_capabilities;
    std::uint64_t supported = core_capabilities;
    Profile ceiling = reference_profile;
};

struct Selection {
    Hello client;
    std::uint64_t enabled = core_capabilities;
    Profile effective;
};

struct Acknowledgment {
    std::uint64_t enabled = core_capabilities;
    Profile effective;
};

struct LaunchRequest {
    std::uint64_t request = 0;
    bool absolute_path = false;
    bool app_output = false;
    bool debug = false;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::string executable;
    std::vector<std::string> arguments;
};

struct Header {
    Opcode opcode = Opcode::Error;
    std::uint32_t payload_size = 0;
};

struct ChunkPrefix {
    std::uint64_t transfer = 0;
    std::uint32_t offset = 0;
    std::uint32_t bytes = 0;
};

struct OfferRegion {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
};

struct ParsedOffer {
    std::uint64_t id = 0;
    std::uint8_t kind = 0;
    MediaCodec codec = MediaCodec::Raw;
    std::uint32_t encoded = 0;
    std::uint32_t decoded = 0;
    std::uint64_t source = 0;
    std::uint64_t epoch = 0;
    std::uint64_t generation = 0;
    std::uint64_t sequence = 0;
    std::uint64_t capture = 0;
    std::uint64_t request = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
    std::uint8_t format = 0;
    std::uint16_t hot_x = 0;
    std::uint16_t hot_y = 0;
    std::vector<OfferRegion> regions;
};

struct ParsedWindowMeta {
    std::uint64_t event = 0;
    std::uint64_t id = 0;
    std::uint64_t epoch = 0;
    std::uint8_t role = 0;
    std::uint8_t state = 0;
    std::uint16_t flags = 0;
    std::uint64_t owner = 0;
    std::uint64_t input_target = 0;
    std::string_view title;
    std::string_view wm_class;
};

struct ParsedWindowGeometry {
    std::uint64_t event = 0;
    std::uint64_t id = 0;
    std::uint64_t epoch = 0;
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::uint32_t root_width = 0;
    std::uint32_t root_height = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct ParsedSourceInvalidate {
    std::uint64_t event = 0;
    std::uint64_t id = 0;
    std::uint64_t old_epoch = 0;
    std::uint64_t new_epoch = 0;
    std::uint16_t reason = 0;
};

struct ParsedCursorState {
    std::uint64_t event = 0;
    std::uint64_t shape = 0;
    std::uint64_t context = 0;
    bool visible = false;
};

struct ParsedInput {
    std::uint64_t request = 0;
    std::uint64_t window = 0;
    std::uint64_t epoch = 0;
    std::uint64_t context = 0;
    std::uint8_t kind = 0;
    std::uint8_t space = 0;
    std::uint16_t mods = 0;
    std::int64_t x = 0;
    std::int64_t y = 0;
    std::uint64_t related_request = 0;
    std::uint16_t code = 0;
    std::uint32_t keysym = 0;
    std::uint32_t layout_group = 0;
    std::uint8_t key_flags = 0;
    std::int64_t dx = 0;
    std::int64_t dy = 0;
};

struct ParsedAudioConfig {
    std::uint8_t stream = 1; // 1=playback, 2=mic
    std::uint8_t mode = 1;   // 0=off, 1=opus, 2=lossless
    std::uint32_t sample_rate = 48000;
    std::uint8_t channels = 2;
    std::uint16_t frame_samples = 480;
    std::uint32_t bitrate = 160000;
};

struct ParsedAudioFrame {
    std::uint8_t stream = 1;
    std::uint8_t codec = 1; // 1=opus, 2=zstd_delta_pcm, 3=pcm16, 4=silence
    std::uint32_t sequence = 0;
    std::uint32_t timestamp = 0;
    std::uint16_t samples = 480;
    std::string_view payload;
};

struct ParsedResumeToken {
    std::array<std::uint8_t, 16> id{};
    std::array<std::uint8_t, 32> secret{};
    std::uint32_t keep_alive_seconds = 300;
};

struct ParsedResumeRequest {
    std::array<std::uint8_t, 16> id{};
    std::array<std::uint8_t, 32> secret{};
};

struct ParsedQualityConfig {
    std::uint8_t mode = 0; // 0=auto, 1=lossless, 2=video
    std::uint8_t jpeg_quality = 82;
    std::uint16_t settle_ms = 200;
};

std::string payload_for(const Hello& message);
std::string payload_for(const Selection& message);
std::string payload_for(const Acknowledgment& message);
std::string payload_for(const LaunchRequest& message);
std::string payload_for(const ParsedAudioConfig& message);
std::string payload_for(const ParsedAudioFrame& message);
std::string payload_for(const ParsedResumeToken& message);
std::string payload_for(const ParsedResumeRequest& message);
std::string payload_for(const ParsedQualityConfig& message);

WireError parse_hello(std::string_view bytes, Hello& result);
WireError parse_selection(std::string_view bytes, Selection& result);
WireError parse_ack(std::string_view bytes, Acknowledgment& result);
WireError parse_launch(std::string_view bytes, const Profile& profile, LaunchRequest& result);

[[nodiscard]] std::expected<ParsedAudioConfig, WireError> parse_audio_config(std::string_view payload);
[[nodiscard]] std::expected<ParsedAudioFrame, WireError> parse_audio_frame(std::string_view payload);
[[nodiscard]] std::expected<ParsedResumeToken, WireError> parse_resume_token(std::string_view payload);
[[nodiscard]] std::expected<ParsedResumeRequest, WireError> parse_resume_request(std::string_view payload);
[[nodiscard]] std::expected<ParsedQualityConfig, WireError> parse_quality_config(std::string_view payload);

[[nodiscard]] WireError validate_offer_payload(std::string_view payload, const Profile& profile,
                                               std::uint64_t enabled);
[[nodiscard]] std::expected<ParsedOffer, WireError> parse_offer(std::string_view payload,
                                                                const Profile& profile,
                                                                std::uint64_t enabled);
[[nodiscard]] std::expected<ParsedWindowMeta, WireError> parse_window_meta(std::string_view payload,
                                                                           const Profile& profile);
[[nodiscard]] std::expected<ParsedWindowGeometry, WireError> parse_window_geometry(std::string_view payload,
                                                                                   const Profile& profile);
[[nodiscard]] std::expected<ParsedSourceInvalidate, WireError> parse_source_invalidate(std::string_view payload);
[[nodiscard]] std::expected<ParsedCursorState, WireError> parse_cursor_state(std::string_view payload);
[[nodiscard]] std::expected<ParsedInput, WireError> parse_input(std::string_view payload);

WireError encode_frame(Opcode opcode, std::string_view payload, Role sender,
                       const Profile& profile, std::uint64_t enabled, std::string& frame);

struct FrameSink {
    std::function<WireError(const Header&)> header;
    std::function<WireError(const Header&, std::string_view)> frame;
    std::function<WireError(const ChunkPrefix&)> begin_chunk;
    std::function<WireError(std::string_view, bool last)> chunk_data;
};

class FrameReader {
public:
    FrameReader(Role sender, Profile profile, std::uint64_t enabled = core_capabilities);
    void negotiated(Profile profile, std::uint64_t enabled);
    WireError feed(std::string_view bytes, const FrameSink& sink);
    WireError finish();
    WireError error() const { return error_; }

private:
    WireError accept_header(const FrameSink& sink);
    WireError finish_payload(const FrameSink& sink);
    void reset_frame();

    Role sender_;
    Profile profile_;
    std::uint64_t enabled_;
    WireError error_ = WireError::None;
    std::array<char, header_size> header_bytes_{};
    std::array<char, chunk_prefix_size> chunk_prefix_{};
    std::size_t header_used_ = 0;
    std::size_t body_used_ = 0;
    Header header_;
    std::string payload_;
};

}  // namespace xgshell::protocol
