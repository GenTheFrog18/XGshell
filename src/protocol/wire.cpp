#include "xgshell/protocol/wire.hpp"
#include "bytes.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace xgshell::protocol {
namespace {

constexpr auto version = std::uint16_t{1};
constexpr std::uint32_t max_launch = 131606;

constexpr std::uint32_t Profile::* profile_fields[] = {
    &Profile::outer, &Profile::axis, &Profile::area, &Profile::encoded, &Profile::decoded,
    &Profile::credit, &Profile::chunk, &Profile::regions, &Profile::managed, &Profile::ephemeral,
    &Profile::offers, &Profile::transfers, &Profile::slots,
};

enum class Direction { Client, Server, Both };

struct Shape {
    Opcode opcode;
    Direction sender;
    std::uint32_t minimum;
    std::uint32_t maximum;
};

// Reject bad directions, unknown opcodes, and oversized frames before buffering bytes.
constexpr Shape shapes[] = {
    {Opcode::Hello, Direction::Server, 72, 72},
    {Opcode::Select, Direction::Client, 132, 132},
    {Opcode::HelloAck, Direction::Server, 64, 64},
    {Opcode::Launch, Direction::Client, 23, max_launch},
    {Opcode::Stage, Direction::Server, 12, 12},
    {Opcode::Error, Direction::Both, 14, 4110},
    {Opcode::Stop, Direction::Client, 12, 12},
    {Opcode::Exit, Direction::Server, 16, 16},
    {Opcode::Ping, Direction::Both, 16, 16},
    {Opcode::Pong, Direction::Both, 16, 16},
    {Opcode::WindowCreate, Direction::Server, 70, 8262},
    {Opcode::WindowMeta, Direction::Server, 70, 8262},
    {Opcode::WindowGeometry, Direction::Server, 48, 48},
    {Opcode::WindowDestroy, Direction::Server, 24, 24},
    {Opcode::ManagedCount, Direction::Server, 12, 12},
    {Opcode::SourceInvalidate, Direction::Server, 34, 34},
    {Opcode::CursorState, Direction::Server, 25, 25},
    {Opcode::WindowRequest, Direction::Client, 33, 33},
    {Opcode::RefreshRequest, Direction::Client, 24, 24},
    {Opcode::RequestState, Direction::Server, 11, 11},
    {Opcode::ResyncRequired, Direction::Client, 26, 26},
    {Opcode::Input, Direction::Client, 44, 63},
    {Opcode::InputResult, Direction::Server, 11, 11},
    {Opcode::Diagnostic, Direction::Both, 3, 4099},
    {Opcode::AppOutput, Direction::Server, 4, 4099},
    {Opcode::Offer, Direction::Server, 53, 1351},
    {Opcode::Admit, Direction::Client, 8, 8},
    {Opcode::Reject, Direction::Client, 10, 10},
    {Opcode::Chunk, Direction::Server, 13, 65548},
    {Opcode::End, Direction::Server, 12, 12},
    {Opcode::Cancel, Direction::Client, 10, 10},
    {Opcode::Abort, Direction::Server, 14, 14},
    {Opcode::CreditReturn, Direction::Client, 12, 12},
    {Opcode::Settled, Direction::Client, 15, 15},
    {Opcode::AudioConfig, Direction::Both, 13, 13},
    {Opcode::AudioFrame, Direction::Both, 14, 8206},
    {Opcode::ResumeToken, Direction::Server, 52, 52},
    {Opcode::ResumeRequest, Direction::Client, 48, 48},
    {Opcode::ResumeAck, Direction::Server, 4, 4},
    {Opcode::QualityConfig, Direction::Client, 4, 4},
};

WireError check_header(Header header, Role sender, const Profile& profile) {
    const auto found = std::find_if(std::begin(shapes), std::end(shapes), [&](const Shape& shape) {
        return shape.opcode == header.opcode;
    });
    if (found == std::end(shapes)) return WireError::UnknownOpcode;
    if ((found->sender == Direction::Client && sender != Role::Client) ||
        (found->sender == Direction::Server && sender != Role::Server)) return WireError::WrongDirection;
    if (header.payload_size < found->minimum || header.payload_size > found->maximum ||
        header.payload_size > profile.outer) return WireError::InvalidLength;
    if (header.opcode == Opcode::Chunk && header.payload_size - chunk_prefix_size > profile.chunk) {
        return WireError::InvalidLength;
    }
    return WireError::None;
}

void put_profile(std::string& out, const Profile& profile) {
    for (const auto field : profile_fields) append(out, profile.*field);
}

Profile get_profile(Reader& reader) {
    Profile profile;
    for (const auto field : profile_fields) profile.*field = reader.u32();
    return profile;
}

bool advertised(const Hello& hello) {
    constexpr auto understood = core_capabilities | optional_capabilities;
    constexpr auto audio = std::uint64_t{0x80};
    return (hello.mandatory & core_capabilities) == core_capabilities &&
           (hello.mandatory & ~hello.supported) == 0 &&
           (hello.mandatory & ~understood) == 0 && !(hello.supported & audio);
}

bool selectable(std::uint64_t mask) {
    return (mask & core_capabilities) == core_capabilities &&
           !(mask & ~(core_capabilities | optional_capabilities));
}

bool in_range(std::uint64_t value, std::uint64_t least, std::uint64_t most) {
    return least <= value && value <= most;
}

bool dimensions(std::uint32_t width, std::uint32_t height, const Profile& profile) {
    return in_range(width, 1, profile.axis) && in_range(height, 1, profile.axis) &&
           static_cast<std::uint64_t>(width) * height <= profile.area;
}

bool valid_arg(std::string_view value) {
    return value.size() <= 16384 && value.find('\0') == std::string_view::npos;
}

bool valid_executable(std::string_view executable, bool absolute) {
    if (executable.empty() || !valid_arg(executable)) return false;
    for (const unsigned char byte : executable) {
        if (byte < 0x20 || byte == 0x7f) return false;
    }
    if (!absolute) {
        return executable != "." && executable != ".." &&
               executable.find('/') == std::string_view::npos;
    }
    if (executable.front() != '/' || executable.back() == '/') return false;
    std::size_t pos = 1;
    while (pos < executable.size()) {
        const auto slash = executable.find('/', pos);
        const auto part = slash == std::string_view::npos
            ? executable.substr(pos) : executable.substr(pos, slash - pos);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return true;
}

bool valid_text(std::string_view text) {
    if (text.size() > 4096) return false;
    std::size_t i = 0;
    while (i < text.size()) {
        const auto first = static_cast<unsigned char>(text[i++]);
        if (first == 0) return false;
        if (first < 0x80) continue;
        unsigned extra = 0;
        if (in_range(first, 0xc2, 0xdf)) extra = 1;
        else if (in_range(first, 0xe0, 0xef)) extra = 2;
        else if (in_range(first, 0xf0, 0xf4)) extra = 3;
        else return false;
        if (extra > text.size() - i) return false;
        const auto next = static_cast<unsigned char>(text[i]);
        // Reject overlong UTF-8, surrogates, and code points past U+10FFFF.
        if ((first == 0xe0 && next < 0xa0) || (first == 0xed && next > 0x9f) ||
            (first == 0xf0 && next < 0x90) || (first == 0xf4 && next > 0x8f)) return false;
        for (unsigned j = 0; j < extra; ++j) {
            if (!in_range(static_cast<unsigned char>(text[i++]), 0x80, 0xbf)) return false;
        }
    }
    return true;
}

void put_counted(std::string& bytes, std::string_view field) {
    append(bytes, static_cast<std::uint16_t>(field.size()));
    bytes.append(field);
}

struct Rect {
    std::int64_t x;
    std::int64_t y;
    std::uint32_t width;
    std::uint32_t height;
};

Rect get_rect(Reader& reader) {
    return {reader.i32(), reader.i32(), reader.u32(), reader.u32()};
}

bool overlaps(const Rect& a, const Rect& b) {
    return a.x < b.x + b.width && b.x < a.x + a.width &&
           a.y < b.y + b.height && b.y < a.y + a.height;
}

bool positive_ids(Reader& reader, unsigned count) {
    while (count-- != 0) {
        if (reader.u64() == 0) return false;
    }
    return true;
}

bool valid_window_meta(Reader& reader, const Profile& profile) {
    if (!positive_ids(reader, 3)) return false;
    const auto role = reader.u8();
    const auto state = reader.u8();
    const auto flags = reader.u16();
    reader.u64(); // optional owner
    reader.u64(); // optional input target
    const auto anchor = get_rect(reader);
    reader.i32(); // stacking order
    const auto grab = reader.u8();
    const auto reserved = reader.u8();
    return in_range(role, 1, 9) && in_range(state, 1, 4) && !(flags & ~0x0f) &&
           (!(flags & 4) || (role <= 5 && state <= 2)) && grab <= 4 && reserved == 0 &&
           ((anchor.x == 0 && anchor.y == 0 && anchor.width == 0 && anchor.height == 0) ||
            dimensions(anchor.width, anchor.height, profile)) &&
           valid_text(reader.counted()) && valid_text(reader.counted());
}

bool valid_input(Reader& reader) {
    const auto request = reader.u64();
    const auto window = reader.u64();
    const auto epoch = reader.u64();
    const auto context = reader.u64();
    const auto kind = reader.u8();
    const auto space = reader.u8();
    const auto mods = reader.u16();
    const auto x = reader.i32();
    const auto y = reader.i32();
    if (request == 0 || !in_range(kind, 1, 8) || space > 3 || (mods & ~0x7f) ||
        (space == 0 && (x != 0 || y != 0))) return false;
    if (!(kind == 8 && window == 0 && epoch == 0 && context == 0) &&
        (window == 0 || epoch == 0 || context == 0)) return false;
    if ((kind <= 3 || kind == 8) && space != 0) return false;
    if ((kind == 4 || kind == 5 || kind == 7) && space == 0) return false;
    switch (kind) {
    case 1:
    case 2: {
        const auto press = reader.u64();
        return press != 0 && (kind != 1 || press == request) &&
               reader.u16() != 0 && reader.u32() != 0 && reader.u32() != 0 && reader.u8() <= 3;
    }
    case 3: return reader.u64() != 0;
    case 5: return reader.u64() == request && in_range(reader.u16(), 1, 32);
    case 6: return reader.u64() != 0 && in_range(reader.u16(), 1, 32);
    case 7: reader.i32(); reader.i32(); return true;
    default: return true;
    }
}

bool valid_offer(Reader& reader, const Profile& profile, std::uint64_t enabled,
                 ParsedOffer* out = nullptr) {
    const auto id = reader.u64();
    if (id == 0) return false;
    const auto kind = reader.u8();
    const auto codec = reader.u8();
    const auto reserved = reader.u16();
    const auto encoded = reader.u32();
    const auto decoded = reader.u32();
    const bool codec_ok = codec == 0 ||
        (codec == 1 && (enabled & lz4_capability)) ||
        (codec == 2 && (enabled & zstd_capability)) ||
        (codec == 3 && (enabled & zstd_delta_capability)) ||
        (codec == 4 && (enabled & video_jpeg_capability) && kind != 3);
    if (!in_range(kind, 1, 3) || !codec_ok ||
        reserved != 0 || !in_range(encoded, 1, profile.encoded) ||
        !in_range(decoded, 1, profile.decoded) || (codec == 0 && encoded != decoded)) return false;
    if (out) {
        *out = ParsedOffer{};
        out->id = id;
        out->kind = kind;
        out->codec = static_cast<MediaCodec>(codec);
        out->encoded = encoded;
        out->decoded = decoded;
    }
    if (kind == 3) {
        const auto source = reader.u64();
        const auto capture = reader.u64();
        if (!source || !capture) return false;
        const auto width = reader.u32();
        const auto height = reader.u32();
        const auto stride = reader.u32();
        const auto hot_x = reader.u16();
        const auto hot_y = reader.u16();
        const auto format = reader.u8();
        if (!in_range(width, 1, 256) || !in_range(height, 1, 256) || stride != width * 4 ||
            static_cast<std::uint64_t>(stride) * height != decoded ||
            hot_x >= width || hot_y >= height || format != 2) return false;
        if (out) {
            out->source = source;
            out->capture = capture;
            out->width = width;
            out->height = height;
            out->stride = stride;
            out->hot_x = hot_x;
            out->hot_y = hot_y;
            out->format = format;
        }
        return true;
    }
    const auto source = reader.u64();
    const auto epoch = reader.u64();
    const auto generation = reader.u64();
    const auto sequence = reader.u64();
    const auto capture = reader.u64();
    if (!source || !epoch || !generation || (sequence == 0) != (kind == 1) || !capture) return false;
    const auto request = kind == 1 ? reader.u64() : 0;
    const auto width = reader.u32();
    const auto height = reader.u32();
    if (!dimensions(width, height, profile)) return false;
    if (out) {
        out->source = source;
        out->epoch = epoch;
        out->generation = generation;
        out->sequence = sequence;
        out->capture = capture;
        out->request = request;
        out->width = width;
        out->height = height;
    }
    if (kind == 1) {
        const auto stride = reader.u32();
        const auto format = reader.u8();
        if (!in_range(format, 1, 2) || (codec == 4 && format != 1) ||
            stride != width * (format + 2U) ||
            static_cast<std::uint64_t>(stride) * height != decoded) return false;
        if (out) {
            out->stride = stride;
            out->format = format;
        }
        return true;
    }
    const auto format = reader.u8();
    const auto count = reader.u16();
    if (!in_range(format, 1, 2) || (codec == 4 && format != 1) || !in_range(count, 1, profile.regions)) return false;
    if (out) {
        out->format = format;
        out->regions.reserve(count);
    }
    std::array<Rect, 64> rectangles{};
    std::uint64_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto rect = get_rect(reader);
        const auto stride = reader.u32();
        if (rect.x < 0 || rect.y < 0 || rect.width == 0 || rect.height == 0 ||
            rect.x + rect.width > width || rect.y + rect.height > height ||
            stride != rect.width * (format + 2U)) return false;
        for (unsigned j = 0; j < i; ++j) {
            if (overlaps(rect, rectangles[j])) return false;
        }
        rectangles[i] = rect;
        if (out) {
            out->regions.push_back({static_cast<std::uint32_t>(rect.x), static_cast<std::uint32_t>(rect.y),
                                    rect.width, rect.height, stride});
        }
        total += static_cast<std::uint64_t>(stride) * rect.height;
        if (total > decoded) return false;
    }
    return total == decoded;
}

bool media_prefix(std::string_view bytes, std::uint32_t length, const Profile& profile,
                  ChunkPrefix& prefix) {
    Reader reader(bytes);
    prefix = {reader.u64(), reader.u32(), length};
    return reader.done() && prefix.transfer != 0 && length != 0 &&
           prefix.offset <= profile.encoded && length <= profile.encoded - prefix.offset;
}

WireError decode_launch(std::string_view bytes, const Profile& profile, LaunchRequest* result) {
    Reader reader(bytes);
    const auto request = reader.u64();
    const auto mode = reader.u8();
    const auto flags = reader.u8();
    const auto count = reader.u16();
    const auto width = reader.u32();
    const auto height = reader.u32();
    const auto executable = reader.counted();
    if (request == 0 || mode > 1 || (flags & ~3) || count > 256 ||
        !dimensions(width, height, profile) || !valid_executable(executable, mode == 1)) {
        return WireError::InvalidPayload;
    }
    std::array<std::string_view, 256> arguments{};
    auto total = executable.size();
    for (unsigned i = 0; i < count; ++i) {
        const auto arg = reader.counted();
        if (!valid_arg(arg) || arg.size() > 131072 - total) return WireError::InvalidPayload;
        total += arg.size();
        arguments[i] = arg;
    }
    if (!reader.done()) return WireError::InvalidPayload;
    if (result) {
        *result = LaunchRequest{request, mode == 1, (flags & 1) != 0, (flags & 2) != 0,
                                width, height, std::string(executable), {}};
        result->arguments.assign(arguments.begin(), arguments.begin() + count);
    }
    return WireError::None;
}

bool valid_control(Opcode opcode, Reader& reader, const Profile& profile, std::uint64_t enabled) {
    switch (opcode) {
    case Opcode::Stage:
        return positive_ids(reader, 1) && in_range(reader.u16(), 3, 5) && reader.u16() == 0;
    case Opcode::Error:
        reader.u64(); // optional related request
        return in_range(reader.u16(), 1, 7) && in_range(reader.u16(), 1, 13) &&
               valid_text(reader.counted());
    case Opcode::Stop:
        return positive_ids(reader, 1) && in_range(reader.u16(), 1, 4) && reader.u16() == 0;
    case Opcode::Exit: {
        reader.u64(); // optional stop request
        const auto outcome = reader.u16();
        const auto result = reader.i32();
        return in_range(outcome, 1, 3) && (outcome == 1 ? result >= -64 && result <= 255 : result == 0) &&
               reader.u8() <= 1 && reader.u8() == 0;
    }
    case Opcode::Ping:
    case Opcode::Pong:
        return positive_ids(reader, 2);
    case Opcode::WindowCreate:
    case Opcode::WindowMeta:
        return valid_window_meta(reader, profile);
    case Opcode::WindowGeometry: {
        if (!positive_ids(reader, 3)) return false;
        const auto root = get_rect(reader);
        const auto width = reader.u32();
        const auto height = reader.u32();
        return dimensions(width, height, profile) && dimensions(root.width, root.height, profile);
    }
    case Opcode::WindowDestroy:
    case Opcode::RefreshRequest:
        return positive_ids(reader, 3);
    case Opcode::ManagedCount:
        return positive_ids(reader, 1) && reader.u32() <= profile.managed;
    case Opcode::SourceInvalidate: {
        if (!positive_ids(reader, 2)) return false;
        const auto old = reader.u64();
        const auto next = reader.u64();
        return old != 0 && next > old && next - old == 1 && in_range(reader.u16(), 1, 5);
    }
    case Opcode::CursorState:
        if (!positive_ids(reader, 1)) return false;
        reader.u64(); // optional shape
        reader.u64(); // optional context
        return reader.u8() <= 1;
    case Opcode::WindowRequest: {
        if (!positive_ids(reader, 3)) return false;
        const auto kind = reader.u8();
        const auto width = reader.u32();
        const auto height = reader.u32();
        return in_range(kind, 1, 5) && (kind == 2 ? dimensions(width, height, profile)
                                                : width == 0 && height == 0);
    }
    case Opcode::RequestState:
    case Opcode::InputResult: {
        if (!positive_ids(reader, 1)) return false;
        const auto state = reader.u8();
        const auto code = reader.u16();
        const bool rejected = opcode == Opcode::RequestState ? state >= 3 : state == 2;
        return in_range(state, 1, 4) && code <= 9 && (!rejected || code != 0);
    }
    case Opcode::ResyncRequired:
        if (!positive_ids(reader, 2)) return false;
        reader.u64(); // optional generation
        return in_range(reader.u16(), 1, 5);
    case Opcode::Input:
        return valid_input(reader);
    case Opcode::Diagnostic:
        return in_range(reader.u8(), 1, 3) && valid_text(reader.counted());
    case Opcode::AppOutput: {
        const auto stream = reader.u8();
        const auto output = reader.counted();
        return in_range(stream, 1, 2) && in_range(output.size(), 1, 4096);
    }
    case Opcode::Offer:
        return valid_offer(reader, profile, enabled);
    case Opcode::Admit:
        return positive_ids(reader, 1);
    case Opcode::Reject:
    case Opcode::Cancel:
        return positive_ids(reader, 1) && in_range(reader.u16(), 1, 7);
    case Opcode::End:
    case Opcode::CreditReturn:
        return positive_ids(reader, 1) && in_range(reader.u32(), 1, profile.encoded);
    case Opcode::Abort:
        return positive_ids(reader, 1) && reader.u32() <= profile.encoded &&
               in_range(reader.u16(), 1, 7);
    case Opcode::Settled: {
        if (!positive_ids(reader, 1) || reader.u32() > profile.encoded) return false;
        const auto outcome = reader.u8();
        const auto reason = reader.u16();
        return in_range(outcome, 1, 3) && (outcome == 1 ? reason == 0 : in_range(reason, 1, 7));
    }
    case Opcode::AudioConfig: {
        const auto stream = reader.u8();
        const auto mode = reader.u8();
        const auto rate = reader.u32();
        const auto ch = reader.u8();
        const auto samples = reader.u16();
        const auto bitrate = reader.u32();
        const bool cap_ok = (stream == 1 && (enabled & audio_playback_capability)) ||
                            (stream == 2 && (enabled & audio_mic_capability));
        return cap_ok && mode <= 2 && rate == 48000 && in_range(ch, 1, 2) &&
               (samples == 240 || samples == 480 || samples == 960) &&
               (mode != 1 || in_range(bitrate, 16000, 510000));
    }
    case Opcode::AudioFrame: {
        const auto stream = reader.u8();
        const auto codec = reader.u8();
        reader.u32(); // sequence
        reader.u32(); // timestamp
        const auto samples = reader.u16();
        const auto body = reader.counted();
        const bool cap_ok = (stream == 1 && (enabled & audio_playback_capability)) ||
                            (stream == 2 && (enabled & audio_mic_capability));
        return cap_ok && in_range(codec, 1, 4) && in_range(samples, 1, 960) &&
               body.size() <= 8192 && (codec == 4 ? body.empty() : !body.empty());
    }
    case Opcode::ResumeToken: {
        if (!(enabled & session_resume_capability)) return false;
        const auto id = reader.take(16);
        const auto secret = reader.take(32);
        const auto keep_alive = reader.u32();
        return id.size() == 16 && secret.size() == 32 && in_range(keep_alive, 1, 3600);
    }
    case Opcode::ResumeRequest: {
        if (!(enabled & session_resume_capability)) return false;
        const auto id = reader.take(16);
        const auto secret = reader.take(32);
        return id.size() == 16 && secret.size() == 32;
    }
    case Opcode::ResumeAck: {
        if (!(enabled & session_resume_capability)) return false;
        const auto ok = reader.u8();
        const auto reserved = reader.u8();
        reader.u16(); // status code
        return ok <= 1 && reserved == 0;
    }
    case Opcode::QualityConfig: {
        if (!(enabled & video_jpeg_capability)) return false;
        const auto mode = reader.u8();
        const auto quality = reader.u8();
        const auto settle_ms = reader.u16();
        return mode <= 2 && in_range(quality, 40, 95) && in_range(settle_ms, 50, 2000);
    }
    default:
        return false;
    }
}

WireError check_payload(Opcode opcode, std::string_view payload, const Profile& profile,
                        std::uint64_t enabled) {
    switch (opcode) {
    case Opcode::Hello: { Hello hello; return parse_hello(payload, hello); }
    case Opcode::Select: { Selection selection; return parse_selection(payload, selection); }
    case Opcode::HelloAck: { Acknowledgment ack; return parse_ack(payload, ack); }
    case Opcode::Launch:
        return decode_launch(payload, profile, nullptr);
    case Opcode::Chunk: {
        ChunkPrefix prefix;
        return media_prefix(payload.substr(0, chunk_prefix_size),
                            static_cast<std::uint32_t>(payload.size()) - chunk_prefix_size,
                            profile, prefix) ? WireError::None : WireError::InvalidPayload;
    }
    default:
        Reader reader(payload);
        return valid_control(opcode, reader, profile, enabled) && reader.done()
            ? WireError::None : WireError::InvalidPayload;
    }
}

}  // namespace

bool valid_wire_text(std::string_view text) { return valid_text(text); }

const char* describe(WireError error) {
    switch (error) {
    case WireError::None: return "no error";
    case WireError::BadMagic: return "invalid frame signature";
    case WireError::VersionMismatch: return "unsupported wire version";
    case WireError::UnknownOpcode: return "unknown opcode";
    case WireError::UnsupportedFlags: return "unsupported envelope flags";
    case WireError::WrongDirection: return "opcode sent in the wrong direction";
    case WireError::InvalidLength: return "invalid payload length";
    case WireError::InvalidPayload: return "invalid payload field";
    case WireError::InvalidState: return "opcode invalid in current state";
    case WireError::IncompatibleCapabilities: return "incompatible mandatory capabilities";
    case WireError::InvalidProfile: return "invalid protocol limits profile";
    case WireError::Truncated: return "truncated frame at EOF";
    case WireError::UnexpectedEof: return "EOF before terminal frame";
    case WireError::MediaNotAdmitted: return "no reserved staging for media chunk";
    case WireError::TransferState: return "invalid media transfer state";
    case WireError::TransferCredit: return "invalid media credit or prefix";
    case WireError::TransferResource: return "insufficient or retained media reservation";
    }
    return "unknown wire error";
}

bool valid_profile(const Profile& profile) {
    auto limits = reference_profile;
    limits.credit = 4U * 1024U * 1024U;
    limits.chunk = 64U * 1024U;
    limits.slots = limits.offers;
    for (const auto field : profile_fields) {
        if (profile.*field == 0 || profile.*field > limits.*field) return false;
    }
    // Even the largest permitted structured launch must fit control framing.
    return profile.outer >= max_launch && profile.chunk <= profile.outer - chunk_prefix_size &&
           profile.chunk <= profile.credit && profile.slots <= profile.offers &&
           profile.offers <= profile.transfers &&
           profile.area <= static_cast<std::uint64_t>(profile.axis) * profile.axis;
}

bool profile_at_most(const Profile& value, const Profile& ceiling) {
    for (const auto field : profile_fields) {
        if (value.*field > ceiling.*field) return false;
    }
    return true;
}

bool same_profile(const Profile& left, const Profile& right) {
    return profile_at_most(left, right) && profile_at_most(right, left);
}

Profile minimum_profile(const Profile& left, const Profile& right) {
    Profile result;
    for (const auto field : profile_fields) result.*field = std::min(left.*field, right.*field);
    return result;
}

std::string payload_for(const Hello& message) {
    std::string out;
    append(out, version);
    append(out, version);
    append(out, message.mandatory);
    append(out, message.supported);
    put_profile(out, message.ceiling);
    return out;
}

std::string payload_for(const Selection& message) {
    std::string out;
    append(out, version);
    append(out, std::uint16_t{0});
    append(out, message.client.mandatory);
    append(out, message.client.supported);
    append(out, message.enabled);
    put_profile(out, message.client.ceiling);
    put_profile(out, message.effective);
    return out;
}

std::string payload_for(const Acknowledgment& message) {
    std::string out;
    append(out, version);
    append(out, std::uint16_t{0});
    append(out, message.enabled);
    put_profile(out, message.effective);
    return out;
}

std::string payload_for(const LaunchRequest& message) {
    if (message.arguments.size() > 256 || !valid_arg(message.executable)) return {};
    auto total = message.executable.size();
    for (const auto& arg : message.arguments) {
        if (!valid_arg(arg) || arg.size() > 131072 - total) return {};
        total += arg.size();
    }
    std::string out;
    append(out, message.request);
    append(out, std::uint8_t(message.absolute_path));
    append(out, std::uint8_t((message.app_output ? 1 : 0) | (message.debug ? 2 : 0)));
    append(out, static_cast<std::uint16_t>(message.arguments.size()));
    append(out, message.width);
    append(out, message.height);
    put_counted(out, message.executable);
    for (const auto& arg : message.arguments) put_counted(out, arg);
    return out;
}

std::string payload_for(const ParsedAudioConfig& message) {
    std::string out;
    out.reserve(13);
    append(out, message.stream);
    append(out, message.mode);
    append(out, message.sample_rate);
    append(out, message.channels);
    append(out, message.frame_samples);
    append(out, message.bitrate);
    return out;
}

std::string payload_for(const ParsedAudioFrame& message) {
    if (message.payload.size() > 8192) return {};
    std::string out;
    out.reserve(14 + message.payload.size());
    append(out, message.stream);
    append(out, message.codec);
    append(out, message.sequence);
    append(out, message.timestamp);
    append(out, message.samples);
    put_counted(out, message.payload);
    return out;
}

std::string payload_for(const ParsedResumeToken& message) {
    std::string out;
    out.reserve(52);
    out.append(reinterpret_cast<const char*>(message.id.data()), message.id.size());
    out.append(reinterpret_cast<const char*>(message.secret.data()), message.secret.size());
    append(out, message.keep_alive_seconds);
    return out;
}

std::string payload_for(const ParsedResumeRequest& message) {
    std::string out;
    out.reserve(48);
    out.append(reinterpret_cast<const char*>(message.id.data()), message.id.size());
    out.append(reinterpret_cast<const char*>(message.secret.data()), message.secret.size());
    return out;
}

std::string payload_for(const ParsedQualityConfig& message) {
    std::string out;
    out.reserve(4);
    append(out, message.mode);
    append(out, message.jpeg_quality);
    append(out, message.settle_ms);
    return out;
}

std::expected<ParsedAudioConfig, WireError> parse_audio_config(std::string_view payload) {
    Reader reader(payload);
    ParsedAudioConfig out;
    out.stream = reader.u8();
    out.mode = reader.u8();
    out.sample_rate = reader.u32();
    out.channels = reader.u8();
    out.frame_samples = reader.u16();
    out.bitrate = reader.u32();
    const bool ok = reader.done() && in_range(out.stream, 1, 2) && out.mode <= 2 &&
        out.sample_rate == 48000 && in_range(out.channels, 1, 2) &&
        (out.frame_samples == 240 || out.frame_samples == 480 || out.frame_samples == 960) &&
        (out.mode != 1 || in_range(out.bitrate, 16000, 510000));
    if (!ok) return std::unexpected(WireError::InvalidPayload);
    return out;
}

std::expected<ParsedAudioFrame, WireError> parse_audio_frame(std::string_view payload) {
    Reader reader(payload);
    ParsedAudioFrame out;
    out.stream = reader.u8();
    out.codec = reader.u8();
    out.sequence = reader.u32();
    out.timestamp = reader.u32();
    out.samples = reader.u16();
    out.payload = reader.counted();
    const bool ok = reader.done() && in_range(out.stream, 1, 2) && in_range(out.codec, 1, 4) &&
        in_range(out.samples, 1, 960) && out.payload.size() <= 8192 &&
        (out.codec == 4 ? out.payload.empty() : !out.payload.empty());
    if (!ok) return std::unexpected(WireError::InvalidPayload);
    return out;
}

std::expected<ParsedResumeToken, WireError> parse_resume_token(std::string_view payload) {
    Reader reader(payload);
    const auto id = reader.take(16);
    const auto secret = reader.take(32);
    const auto keep_alive = reader.u32();
    if (!reader.done() || id.size() != 16 || secret.size() != 32 || !in_range(keep_alive, 1, 3600)) {
        return std::unexpected(WireError::InvalidPayload);
    }
    ParsedResumeToken out;
    std::copy_n(id.data(), 16, reinterpret_cast<char*>(out.id.data()));
    std::copy_n(secret.data(), 32, reinterpret_cast<char*>(out.secret.data()));
    out.keep_alive_seconds = keep_alive;
    return out;
}

std::expected<ParsedResumeRequest, WireError> parse_resume_request(std::string_view payload) {
    Reader reader(payload);
    const auto id = reader.take(16);
    const auto secret = reader.take(32);
    if (!reader.done() || id.size() != 16 || secret.size() != 32) {
        return std::unexpected(WireError::InvalidPayload);
    }
    ParsedResumeRequest out;
    std::copy_n(id.data(), 16, reinterpret_cast<char*>(out.id.data()));
    std::copy_n(secret.data(), 32, reinterpret_cast<char*>(out.secret.data()));
    return out;
}

std::expected<ParsedQualityConfig, WireError> parse_quality_config(std::string_view payload) {
    Reader reader(payload);
    ParsedQualityConfig out;
    out.mode = reader.u8();
    out.jpeg_quality = reader.u8();
    out.settle_ms = reader.u16();
    if (!reader.done() || out.mode > 2 || !in_range(out.jpeg_quality, 40, 95) ||
        !in_range(out.settle_ms, 50, 2000)) {
        return std::unexpected(WireError::InvalidPayload);
    }
    return out;
}

WireError parse_hello(std::string_view bytes, Hello& result) {
    Reader reader(bytes);
    const auto minimum = reader.u16();
    const auto maximum = reader.u16();
    Hello next{reader.u64(), reader.u64(), get_profile(reader)};
    if (!reader.done()) return WireError::InvalidPayload;
    if (minimum != version || maximum != version) return WireError::VersionMismatch;
    if (!advertised(next)) return WireError::IncompatibleCapabilities;
    if (!valid_profile(next.ceiling)) return WireError::InvalidProfile;
    result = next;
    return WireError::None;
}

WireError parse_selection(std::string_view bytes, Selection& result) {
    Reader reader(bytes);
    const auto core = reader.u16();
    const auto reserved = reader.u16();
    Selection next;
    next.client.mandatory = reader.u64();
    next.client.supported = reader.u64();
    next.enabled = reader.u64();
    next.client.ceiling = get_profile(reader);
    next.effective = get_profile(reader);
    if (!reader.done() || reserved != 0) return WireError::InvalidPayload;
    if (core != version) return WireError::VersionMismatch;
    if (!advertised(next.client) || !selectable(next.enabled) ||
        (next.enabled & ~next.client.supported) || (next.client.mandatory & ~next.enabled)) {
        return WireError::IncompatibleCapabilities;
    }
    if (!valid_profile(next.client.ceiling) || !valid_profile(next.effective) ||
        !profile_at_most(next.effective, next.client.ceiling)) return WireError::InvalidProfile;
    result = next;
    return WireError::None;
}

WireError parse_ack(std::string_view bytes, Acknowledgment& result) {
    Reader reader(bytes);
    const auto core = reader.u16();
    const auto reserved = reader.u16();
    Acknowledgment next{reader.u64(), get_profile(reader)};
    if (!reader.done() || reserved != 0) return WireError::InvalidPayload;
    if (core != version) return WireError::VersionMismatch;
    if (!selectable(next.enabled)) return WireError::IncompatibleCapabilities;
    if (!valid_profile(next.effective)) return WireError::InvalidProfile;
    result = next;
    return WireError::None;
}

WireError parse_launch(std::string_view bytes, const Profile& profile, LaunchRequest& result) {
    return decode_launch(bytes, profile, &result);
}

WireError validate_offer_payload(std::string_view payload, const Profile& profile, std::uint64_t enabled) {
    if (!valid_profile(profile)) return WireError::InvalidProfile;
    if (payload.size() < 53 || payload.size() > 1351 || payload.size() > profile.outer) {
        return WireError::InvalidLength;
    }
    Reader reader(payload);
    return valid_offer(reader, profile, enabled) && reader.done()
        ? WireError::None : WireError::InvalidPayload;
}

std::expected<ParsedOffer, WireError> parse_offer(std::string_view payload, const Profile& profile,
                                                  std::uint64_t enabled) {
    if (!valid_profile(profile)) return std::unexpected(WireError::InvalidProfile);
    if (payload.size() < 53 || payload.size() > 1351 || payload.size() > profile.outer) {
        return std::unexpected(WireError::InvalidLength);
    }
    Reader reader(payload);
    ParsedOffer out;
    if (!valid_offer(reader, profile, enabled, &out) || !reader.done()) {
        return std::unexpected(WireError::InvalidPayload);
    }
    return out;
}

std::expected<ParsedWindowMeta, WireError> parse_window_meta(std::string_view payload, const Profile& profile) {
    Reader reader(payload);
    ParsedWindowMeta out;
    out.event = reader.u64();
    out.id = reader.u64();
    out.epoch = reader.u64();
    out.role = reader.u8();
    out.state = reader.u8();
    out.flags = reader.u16();
    out.owner = reader.u64();
    out.input_target = reader.u64();
    const auto anchor = get_rect(reader);
    reader.i32();
    const auto grab = reader.u8();
    const auto reserved = reader.u8();
    out.title = reader.counted();
    out.wm_class = reader.counted();
    const bool valid = out.event && out.id && out.epoch && in_range(out.role, 1, 9) &&
        in_range(out.state, 1, 4) && !(out.flags & ~0x0f) &&
        (!(out.flags & 4) || (out.role <= 5 && out.state <= 2)) && grab <= 4 && reserved == 0 &&
        ((anchor.x == 0 && anchor.y == 0 && anchor.width == 0 && anchor.height == 0) ||
         dimensions(anchor.width, anchor.height, profile)) &&
        valid_text(out.title) && valid_text(out.wm_class) && reader.done();
    if (!valid) return std::unexpected(WireError::InvalidPayload);
    return out;
}

std::expected<ParsedWindowGeometry, WireError> parse_window_geometry(std::string_view payload,
                                                                     const Profile& profile) {
    Reader reader(payload);
    ParsedWindowGeometry out;
    out.event = reader.u64();
    out.id = reader.u64();
    out.epoch = reader.u64();
    const auto root = get_rect(reader);
    out.x = static_cast<std::int32_t>(root.x);
    out.y = static_cast<std::int32_t>(root.y);
    out.root_width = root.width;
    out.root_height = root.height;
    out.width = reader.u32();
    out.height = reader.u32();
    if (!out.event || !out.id || !out.epoch || !dimensions(out.width, out.height, profile) ||
        !dimensions(out.root_width, out.root_height, profile) || !reader.done()) {
        return std::unexpected(WireError::InvalidPayload);
    }
    return out;
}

std::expected<ParsedSourceInvalidate, WireError> parse_source_invalidate(std::string_view payload) {
    Reader reader(payload);
    ParsedSourceInvalidate out;
    out.event = reader.u64();
    out.id = reader.u64();
    out.old_epoch = reader.u64();
    out.new_epoch = reader.u64();
    out.reason = reader.u16();
    if (!out.event || !out.id || !out.old_epoch || out.new_epoch <= out.old_epoch ||
        out.new_epoch - out.old_epoch != 1 || !in_range(out.reason, 1, 5) || !reader.done()) {
        return std::unexpected(WireError::InvalidPayload);
    }
    return out;
}

std::expected<ParsedCursorState, WireError> parse_cursor_state(std::string_view payload) {
    Reader reader(payload);
    ParsedCursorState out;
    out.event = reader.u64();
    out.shape = reader.u64();
    out.context = reader.u64();
    const auto visible = reader.u8();
    if (!out.event || visible > 1 || !reader.done()) return std::unexpected(WireError::InvalidPayload);
    out.visible = visible != 0;
    return out;
}

std::expected<ParsedInput, WireError> parse_input(std::string_view payload) {
    Reader reader(payload);
    ParsedInput out;
    out.request = reader.u64();
    out.window = reader.u64();
    out.epoch = reader.u64();
    out.context = reader.u64();
    out.kind = reader.u8();
    out.space = reader.u8();
    out.mods = reader.u16();
    out.x = reader.i32();
    out.y = reader.i32();
    if (out.request == 0 || !in_range(out.kind, 1, 8) || out.space > 3 || (out.mods & ~0x7f) ||
        (out.space == 0 && (out.x != 0 || out.y != 0))) return std::unexpected(WireError::InvalidPayload);
    if (!(out.kind == 8 && out.window == 0 && out.epoch == 0 && out.context == 0) &&
        (out.window == 0 || out.epoch == 0 || out.context == 0)) {
        return std::unexpected(WireError::InvalidPayload);
    }
    if ((out.kind <= 3 || out.kind == 8) && out.space != 0) return std::unexpected(WireError::InvalidPayload);
    if ((out.kind == 4 || out.kind == 5 || out.kind == 7) && out.space == 0) {
        return std::unexpected(WireError::InvalidPayload);
    }
    switch (out.kind) {
    case 1:
    case 2:
        out.related_request = reader.u64();
        out.code = reader.u16();
        out.keysym = reader.u32();
        out.layout_group = reader.u32();
        out.key_flags = reader.u8();
        if (!out.related_request || (out.kind == 1 && out.related_request != out.request) ||
            !out.code || !out.keysym || !out.layout_group || out.key_flags > 3) {
            return std::unexpected(WireError::InvalidPayload);
        }
        break;
    case 3:
        out.related_request = reader.u64();
        if (!out.related_request) return std::unexpected(WireError::InvalidPayload);
        break;
    case 5:
        out.related_request = reader.u64();
        out.code = reader.u16();
        if (out.related_request != out.request || !in_range(out.code, 1, 32)) {
            return std::unexpected(WireError::InvalidPayload);
        }
        break;
    case 6:
        out.related_request = reader.u64();
        out.code = reader.u16();
        if (!out.related_request || !in_range(out.code, 1, 32)) {
            return std::unexpected(WireError::InvalidPayload);
        }
        break;
    case 7:
        out.dx = reader.i32();
        out.dy = reader.i32();
        break;
    default:
        break;
    }
    if (!reader.done()) return std::unexpected(WireError::InvalidPayload);
    return out;
}

WireError encode_frame(Opcode opcode, std::string_view payload, Role sender,
                       const Profile& profile, std::uint64_t enabled, std::string& frame) {
    if (!valid_profile(profile)) return WireError::InvalidProfile;
    if (payload.size() > profile.outer) return WireError::InvalidLength;
    const Header header{opcode, static_cast<std::uint32_t>(payload.size())};
    if (const auto error = check_header(header, sender, profile); error != WireError::None) return error;
    if (const auto error = check_payload(opcode, payload, profile, enabled); error != WireError::None) return error;
    std::string built("XGSH");
    built.reserve(header_size + payload.size());
    append(built, version);
    append(built, static_cast<std::uint16_t>(opcode));
    append(built, std::uint32_t{0});
    append(built, header.payload_size);
    built.append(payload);
    frame = std::move(built);
    return WireError::None;
}

FrameReader::FrameReader(Role sender, Profile profile, std::uint64_t enabled)
    : sender_(sender), profile_(profile), enabled_(enabled) {
    if (!valid_profile(profile_)) error_ = WireError::InvalidProfile;
}

void FrameReader::negotiated(Profile profile, std::uint64_t enabled) {
    if (!valid_profile(profile)) {
        error_ = WireError::InvalidProfile;
        return;
    }
    profile_ = profile;
    enabled_ = enabled;
}

WireError FrameReader::accept_header(const FrameSink& sink) {
    Reader reader(std::string_view(header_bytes_.data(), header_bytes_.size()));
    if (reader.take(4) != "XGSH") return WireError::BadMagic;
    if (reader.u16() != version) return WireError::VersionMismatch;
    header_.opcode = static_cast<Opcode>(reader.u16());
    if (reader.u32() != 0) return WireError::UnsupportedFlags;
    header_.payload_size = reader.u32();
    if (const auto error = check_header(header_, sender_, profile_); error != WireError::None) return error;
    if (sink.header) {
        if (const auto error = sink.header(header_); error != WireError::None) return error;
    }
    if (header_.opcode != Opcode::Chunk) payload_.reserve(header_.payload_size);
    return WireError::None;
}

WireError FrameReader::finish_payload(const FrameSink& sink) {
    const auto error = check_payload(header_.opcode, payload_, profile_, enabled_);
    if (error != WireError::None) return error;
    return sink.frame ? sink.frame(header_, payload_) : WireError::None;
}

void FrameReader::reset_frame() {
    header_used_ = 0;
    body_used_ = 0;
    payload_.clear();
}

WireError FrameReader::feed(std::string_view bytes, const FrameSink& sink) {
    while (!bytes.empty() && error_ == WireError::None) {
        if (header_used_ < header_size) {
            const auto size = std::min(header_size - header_used_, bytes.size());
            std::copy_n(bytes.begin(), size, header_bytes_.begin() + header_used_);
            bytes.remove_prefix(size);
            header_used_ += size;
            if (header_used_ == header_size) error_ = accept_header(sink);
            continue;
        }
        if (header_.opcode == Opcode::Chunk && body_used_ < chunk_prefix_size) {
            const auto size = std::min(chunk_prefix_size - body_used_, bytes.size());
            std::copy_n(bytes.begin(), size, chunk_prefix_.begin() + body_used_);
            bytes.remove_prefix(size);
            body_used_ += size;
            if (body_used_ == chunk_prefix_size) {
                ChunkPrefix prefix;
                if (!media_prefix({chunk_prefix_.data(), chunk_prefix_size},
                                  header_.payload_size - chunk_prefix_size, profile_, prefix)) {
                    error_ = WireError::InvalidPayload;
                } else {
                    // Never buffer chunk bytes in the codec before transfer admission.
                    error_ = sink.begin_chunk && sink.chunk_data
                        ? sink.begin_chunk(prefix) : WireError::MediaNotAdmitted;
                }
            }
            continue;
        }
        const auto size = std::min(header_.payload_size - body_used_, bytes.size());
        const auto piece = bytes.substr(0, size);
        bytes.remove_prefix(size);
        body_used_ += size;
        const bool last = body_used_ == header_.payload_size;
        if (header_.opcode == Opcode::Chunk) {
            error_ = sink.chunk_data ? sink.chunk_data(piece, last) : WireError::MediaNotAdmitted;
        } else {
            payload_.append(piece);
            if (last) error_ = finish_payload(sink);
        }
        if (last && error_ == WireError::None) reset_frame();
    }
    return error_;
}

WireError FrameReader::finish() {
    if (error_ == WireError::None && header_used_ != 0) error_ = WireError::Truncated;
    return error_;
}

}  // namespace xgshell::protocol
