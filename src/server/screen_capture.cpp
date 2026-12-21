#include "xgshell/server/screen_capture.hpp"
#include "xgshell/server/damage_planner.hpp"
#include "xgshell/server/pixel_diff.hpp"

#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrender.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <sys/shm.h>
#include <tuple>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

namespace xgshell::server {
namespace {

CaptureStatus status_for(X11Request result) {
    switch (result) {
    case X11Request::Complete: return CaptureStatus::Captured;
    case X11Request::Unavailable: return CaptureStatus::Stale;
    case X11Request::Failed: return CaptureStatus::X11Failure;
    case X11Request::Disconnected: return CaptureStatus::Disconnected;
    }
    return CaptureStatus::X11Failure;
}

bool eligible(const WindowRecord& record) {
    const bool visible_popup = record.state == WindowState::Discovered &&
        (record.role == WindowRole::Popup || record.role == WindowRole::Tooltip ||
         record.role == WindowRole::Splash);
    return (record.state == WindowState::Normal || visible_popup) &&
        record.role != WindowRole::Unknown &&
        record.observation.mapped && !record.observation.input_only &&
        !record.observation.wm_frame_or_internal;
}

bool fits(const Rect& geometry, const CaptureLimits& limits) {
    return geometry.width > 0 && geometry.height > 0 &&
        geometry.width <= std::min(limits.axis, 65535U) &&
        geometry.height <= std::min(limits.axis, 65535U) &&
        static_cast<std::uint64_t>(geometry.width) * geometry.height <= limits.area;
}

struct PixmapOwner {
    X11WindowObserver& observer;
    Pixmap value = 0;
    ~PixmapOwner() {
        if (!value) return;
        observer.checked_request(value, [&](Display* d) {
            XFreePixmap(d, value);
            XFlush(d);
        }, false);
    }
};

struct ImageOwner {
    XImage* value = nullptr;
    bool external_data = false;
    ~ImageOwner() {
        if (value) {
            if (external_data) value->data = nullptr;
            XDestroyImage(value);
        }
    }
};

struct Layout {
    std::array<unsigned, 4> shifts{};
    unsigned channels = 3;
    unsigned bpp = 0;
    unsigned scanline_pad = 32;
    bool has_lut = false;
    std::array<std::uint8_t, 256> lut_r{};
    std::array<std::uint8_t, 256> lut_g{};
    std::array<std::uint8_t, 256> lut_b{};
};

std::size_t stride_for(const Layout& layout, unsigned width) noexcept {
    const auto row_bits = static_cast<std::uint64_t>(width) * layout.bpp;
    return static_cast<std::size_t>(((row_bits + layout.scanline_pad - 1) / layout.scanline_pad) *
                                    layout.scanline_pad / 8);
}

struct PixmapFormat {
    int depth = 0;
    unsigned bpp = 0;
    unsigned scanline_pad = 32;
};

std::optional<Layout> layout_for(Display* display, const XWindowAttributes& attr,
                                 const std::vector<PixmapFormat>& formats) {
    if (!attr.visual || (attr.depth != 24 && attr.depth != 32)) return {};
    if (attr.visual->c_class != TrueColor && attr.visual->c_class != DirectColor) return {};
    const auto* format = XRenderFindVisualFormat(display, attr.visual);
    if (!format || format->type != PictTypeDirect || format->depth != attr.depth) return {};
    const auto& direct = format->direct;
    Layout layout;
    if (direct.alphaMask != 0) {
        if (direct.alphaMask != 255 || attr.depth != 32) return {};
        layout.channels = 4;
    }
    const short shifts[] = {direct.red, direct.green, direct.blue, direct.alpha};
    const short masks[] = {direct.redMask, direct.greenMask, direct.blueMask, direct.alphaMask};
    std::uint32_t occupied = 0;
    for (unsigned i = 0; i < layout.channels; ++i) {
        if (masks[i] != 255 || shifts[i] < 0 || shifts[i] > 24) return {};
        layout.shifts[i] = static_cast<unsigned>(shifts[i]);
        const auto mask = 255U << layout.shifts[i];
        if (occupied & mask) return {};
        occupied |= mask;
    }
    if ((255UL << layout.shifts[0]) != attr.visual->red_mask ||
        (255UL << layout.shifts[1]) != attr.visual->green_mask ||
        (255UL << layout.shifts[2]) != attr.visual->blue_mask) return {};
    // Read DirectColor colormap once and keep the fast path for identity ramps.
    if (attr.visual->c_class == DirectColor && attr.colormap != None) {
        std::array<XColor, 256> entries{};
        for (unsigned i = 0; i < 256U; ++i) {
            entries[i].pixel = (static_cast<unsigned long>(i) << layout.shifts[0]) |
                               (static_cast<unsigned long>(i) << layout.shifts[1]) |
                               (static_cast<unsigned long>(i) << layout.shifts[2]);
        }
        if (XQueryColors(display, attr.colormap, entries.data(), 256)) {
            bool non_identity = false;
            for (unsigned i = 0; i < 256U; ++i) {
                layout.lut_r[i] = static_cast<std::uint8_t>(entries[i].red >> 8);
                layout.lut_g[i] = static_cast<std::uint8_t>(entries[i].green >> 8);
                layout.lut_b[i] = static_cast<std::uint8_t>(entries[i].blue >> 8);
                if (layout.lut_r[i] != i || layout.lut_g[i] != i || layout.lut_b[i] != i) non_identity = true;
            }
            layout.has_lut = non_identity;
        }
    }
    for (const auto& candidate : formats) {
        if (candidate.depth != attr.depth) continue;
        if (candidate.bpp == 24 && occupied > 0xffffffU) return {};
        layout.bpp = candidate.bpp;
        layout.scanline_pad = candidate.scanline_pad;
        return layout;
    }
    return {};
}

// Repairs non-premultiplied 32-bit pixels (such as OpenGL/video windows with zero alpha) into legal premultiplied RGBA.
inline std::uint8_t sanitize_premul_alpha(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) noexcept {
    const std::uint8_t peak = std::max({r, g, b});
    if (peak <= a) return a;
    return a == 0U ? std::uint8_t{255} : peak;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
void bgrx32_to_rgb24_avx2(const std::uint8_t* src_base, std::size_t raw_stride,
                          unsigned width, unsigned height, std::uint8_t* dst) noexcept {
    const __m256i mask = _mm256_setr_epi8(
        2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1,
        2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    for (unsigned y = 0; y < height; ++y) {
        const auto* src = src_base + y * raw_stride;
        unsigned x = 0;
        for (; x + 8 <= width; x += 8, src += 32, dst += 24) {
            __m256i v;
            std::memcpy(&v, src, 32);
            const __m256i shuf = _mm256_shuffle_epi8(v, mask);
            const __m128i lo = _mm256_castsi256_si128(shuf);
            const __m128i hi = _mm256_extracti128_si256(shuf, 1);
            const __m128i out0 = _mm_or_si128(lo, _mm_slli_si128(hi, 12));
            const auto out1 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(hi, 4)));
            std::memcpy(dst, &out0, 16);
            std::memcpy(dst + 16, &out1, 8);
        }
        for (; x < width; ++x, src += 4, dst += 3) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
        }
    }
}

__attribute__((target("avx2")))
void bgrx32_to_rgb24_with_shadow_avx2(const std::uint8_t* __restrict src_base, std::size_t raw_stride,
                                      unsigned width, unsigned height,
                                      std::uint8_t* __restrict dst,
                                      std::uint8_t* __restrict shadow_dst) noexcept {
    const __m256i mask = _mm256_setr_epi8(
        2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1,
        2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    const bool large_frame = static_cast<std::uint64_t>(width) * height * 3U >= (4ULL * 1024 * 1024);
    bool streamed = false;
    for (unsigned y = 0; y < height; ++y) {
        const auto* src = src_base + y * raw_stride;
        auto* sh = shadow_dst + static_cast<std::size_t>(y) * width * 4U;
        const bool sh_nt = ((reinterpret_cast<std::uintptr_t>(sh) & 31U) == 0);
        const bool dst_nt = large_frame && ((reinterpret_cast<std::uintptr_t>(dst) & 31U) == 0);
        unsigned x = 0;
        for (; x + 32 <= width; x += 32, src += 128, dst += 96, sh += 128) {
            __m256i v0, v1, v2, v3;
            std::memcpy(&v0, src, 32);
            std::memcpy(&v1, src + 32, 32);
            std::memcpy(&v2, src + 64, 32);
            std::memcpy(&v3, src + 96, 32);
            if (sh_nt) {
                _mm256_stream_si256(static_cast<__m256i*>(static_cast<void*>(sh)), v0);
                _mm256_stream_si256(static_cast<__m256i*>(static_cast<void*>(sh + 32)), v1);
                _mm256_stream_si256(static_cast<__m256i*>(static_cast<void*>(sh + 64)), v2);
                _mm256_stream_si256(static_cast<__m256i*>(static_cast<void*>(sh + 96)), v3);
                streamed = true;
            } else {
                std::memcpy(sh, &v0, 32);
                std::memcpy(sh + 32, &v1, 32);
                std::memcpy(sh + 64, &v2, 32);
                std::memcpy(sh + 96, &v3, 32);
            }
            const __m256i s0 = _mm256_shuffle_epi8(v0, mask);
            const __m256i s1 = _mm256_shuffle_epi8(v1, mask);
            const __m256i s2 = _mm256_shuffle_epi8(v2, mask);
            const __m256i s3 = _mm256_shuffle_epi8(v3, mask);
            const __m128i h0 = _mm256_extracti128_si256(s0, 1);
            const __m128i h1 = _mm256_extracti128_si256(s1, 1);
            const __m128i h2 = _mm256_extracti128_si256(s2, 1);
            const __m128i h3 = _mm256_extracti128_si256(s3, 1);
            const __m128i a0 = _mm_or_si128(_mm256_castsi256_si128(s0), _mm_slli_si128(h0, 12));
            const __m128i b0 = _mm_srli_si128(h0, 4);
            const __m128i a1 = _mm_or_si128(_mm256_castsi256_si128(s1), _mm_slli_si128(h1, 12));
            const __m128i b1 = _mm_srli_si128(h1, 4);
            const __m128i a2 = _mm_or_si128(_mm256_castsi256_si128(s2), _mm_slli_si128(h2, 12));
            const __m128i b2 = _mm_srli_si128(h2, 4);
            const __m128i a3 = _mm_or_si128(_mm256_castsi256_si128(s3), _mm_slli_si128(h3, 12));
            const __m128i b3 = _mm_srli_si128(h3, 4);
            const __m256i o0 = _mm256_inserti128_si256(_mm256_castsi128_si256(a0), _mm_unpacklo_epi64(b0, a1), 1);
            const __m256i o1 = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_alignr_epi8(b1, a1, 8)), a2, 1);
            const __m256i o2 = _mm256_inserti128_si256(
                _mm256_castsi128_si256(_mm_unpacklo_epi64(b2, a3)), _mm_alignr_epi8(b3, a3, 8), 1);
            if (dst_nt) {
                _mm256_stream_si256(static_cast<__m256i*>(static_cast<void*>(dst)), o0);
                _mm256_stream_si256(static_cast<__m256i*>(static_cast<void*>(dst + 32)), o1);
                _mm256_stream_si256(static_cast<__m256i*>(static_cast<void*>(dst + 64)), o2);
                streamed = true;
            } else {
                std::memcpy(dst, &o0, 32);
                std::memcpy(dst + 32, &o1, 32);
                std::memcpy(dst + 64, &o2, 32);
            }
        }
        for (; x + 8 <= width; x += 8, src += 32, dst += 24, sh += 32) {
            __m256i v;
            std::memcpy(&v, src, 32);
            if (sh_nt) {
                _mm256_stream_si256(static_cast<__m256i*>(static_cast<void*>(sh)), v);
                streamed = true;
            } else {
                std::memcpy(sh, &v, 32);
            }
            const __m256i shuf = _mm256_shuffle_epi8(v, mask);
            const __m128i lo = _mm256_castsi256_si128(shuf);
            const __m128i hi = _mm256_extracti128_si256(shuf, 1);
            const __m128i out0 = _mm_or_si128(lo, _mm_slli_si128(hi, 12));
            const auto out1 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(hi, 4)));
            std::memcpy(dst, &out0, 16);
            std::memcpy(dst + 16, &out1, 8);
        }
        for (; x < width; ++x, src += 4, dst += 3, sh += 4) {
            std::memcpy(sh, src, 4);
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
        }
    }
    if (streamed) _mm_sfence();
}

__attribute__((target("avx2")))
bool bgra32_to_rgba32_avx2(const std::uint8_t* src_base, std::size_t raw_stride,
                           unsigned width, unsigned height, std::uint8_t* dst) noexcept {
    const __m256i swap_mask = _mm256_setr_epi8(
        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    const __m256i alpha_mask = _mm256_setr_epi8(
        3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15,
        3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
    for (unsigned y = 0; y < height; ++y) {
        const auto* src = src_base + y * raw_stride;
        unsigned x = 0;
        for (; x + 8 <= width; x += 8, src += 32, dst += 32) {
            __m256i v;
            std::memcpy(&v, src, 32);
            const __m256i rgba = _mm256_shuffle_epi8(v, swap_mask);
            const __m256i alphas = _mm256_shuffle_epi8(rgba, alpha_mask);
            const __m256i mx = _mm256_max_epu8(rgba, alphas);
            std::memcpy(dst, &rgba, 32);
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(mx, alphas)) != -1) {
                for (unsigned k = 0; k < 8U; ++k) {
                    dst[k * 4U + 3U] = sanitize_premul_alpha(
                        dst[k * 4U], dst[k * 4U + 1U], dst[k * 4U + 2U], dst[k * 4U + 3U]);
                }
            }
        }
        for (; x < width; ++x, src += 4, dst += 4) {
            const std::uint8_t r = src[2], g = src[1], b = src[0];
            dst[0] = r;
            dst[1] = g;
            dst[2] = b;
            dst[3] = sanitize_premul_alpha(r, g, b, src[3]);
        }
    }
    return true;
}

__attribute__((target("ssse3")))
void bgrx32_to_rgb24_ssse3(const std::uint8_t* src_base, std::size_t raw_stride,
                           unsigned width, unsigned height, std::uint8_t* dst) noexcept {
    const __m128i mask = _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    for (unsigned y = 0; y < height; ++y) {
        const auto* src = src_base + y * raw_stride;
        unsigned x = 0;
        for (; x + 8 <= width; x += 8, src += 32, dst += 24) {
            __m128i v0, v1;
            std::memcpy(&v0, src, 16);
            std::memcpy(&v1, src + 16, 16);
            const __m128i rgb0 = _mm_shuffle_epi8(v0, mask);
            const __m128i rgb1 = _mm_shuffle_epi8(v1, mask);
            const __m128i out0 = _mm_or_si128(rgb0, _mm_slli_si128(rgb1, 12));
            const auto out1 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(rgb1, 4)));
            std::memcpy(dst, &out0, 16);
            std::memcpy(dst + 16, &out1, 8);
        }
        for (; x + 4 <= width; x += 4, src += 16, dst += 12) {
            __m128i v;
            std::memcpy(&v, src, 16);
            const __m128i rgb = _mm_shuffle_epi8(v, mask);
            const auto lo = static_cast<std::uint64_t>(_mm_cvtsi128_si64(rgb));
            const auto hi = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(rgb, 8)));
            std::memcpy(dst, &lo, 8);
            std::memcpy(dst + 8, &hi, 4);
        }
        for (; x < width; ++x, src += 4, dst += 3) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
        }
    }
}

__attribute__((target("ssse3")))
bool bgra32_to_rgba32_ssse3(const std::uint8_t* src_base, std::size_t raw_stride,
                            unsigned width, unsigned height, std::uint8_t* dst) noexcept {
    const __m128i swap_mask = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    const __m128i alpha_mask = _mm_setr_epi8(3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
    for (unsigned y = 0; y < height; ++y) {
        const auto* src = src_base + y * raw_stride;
        unsigned x = 0;
        for (; x + 4 <= width; x += 4, src += 16, dst += 16) {
            __m128i v;
            std::memcpy(&v, src, 16);
            const __m128i rgba = _mm_shuffle_epi8(v, swap_mask);
            const __m128i alphas = _mm_shuffle_epi8(rgba, alpha_mask);
            const __m128i mx = _mm_max_epu8(rgba, alphas);
            std::memcpy(dst, &rgba, 16);
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(mx, alphas)) != 0xFFFF) {
                for (unsigned k = 0; k < 4U; ++k) {
                    dst[k * 4U + 3U] = sanitize_premul_alpha(
                        dst[k * 4U], dst[k * 4U + 1U], dst[k * 4U + 2U], dst[k * 4U + 3U]);
                }
            }
        }
        for (; x < width; ++x, src += 4, dst += 4) {
            const std::uint8_t r = src[2], g = src[1], b = src[0];
            dst[0] = r;
            dst[1] = g;
            dst[2] = b;
            dst[3] = sanitize_premul_alpha(r, g, b, src[3]);
        }
    }
    return true;
}
#endif

bool normalize_into(const XImage& raw, const Layout& layout, unsigned width, unsigned height,
                    std::size_t raw_stride, std::uint8_t* dst) {
    if (!raw.data || raw.format != ZPixmap || raw.xoffset != 0 || raw.width != static_cast<int>(width) ||
        raw.height != static_cast<int>(height) || raw.bits_per_pixel != static_cast<int>(layout.bpp) ||
        raw.bytes_per_line != static_cast<int>(raw_stride) ||
        (raw.byte_order != LSBFirst && raw.byte_order != MSBFirst)) return false;

    // Fast path for native little-endian BGRX32/BGRA32 used by standard Xvfb TrueColor and identity DirectColor visuals.
    const bool fast_bgr32 = !layout.has_lut && raw.byte_order == LSBFirst && layout.bpp == 32 &&
        layout.shifts[0] == 16 && layout.shifts[1] == 8 && layout.shifts[2] == 0 &&
        (layout.channels == 3 || layout.shifts[3] == 24);
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (fast_bgr32) {
        static const bool has_avx2 = __builtin_cpu_supports("avx2");
        static const bool has_ssse3 = __builtin_cpu_supports("ssse3");
        const auto* src = reinterpret_cast<const std::uint8_t*>(raw.data);
        if (has_avx2) {
            if (layout.channels == 3) {
                bgrx32_to_rgb24_avx2(src, raw_stride, width, height, dst);
                return true;
            }
            return bgra32_to_rgba32_avx2(src, raw_stride, width, height, dst);
        }
        if (has_ssse3) {
            if (layout.channels == 3) {
                bgrx32_to_rgb24_ssse3(src, raw_stride, width, height, dst);
                return true;
            }
            return bgra32_to_rgba32_ssse3(src, raw_stride, width, height, dst);
        }
    }
#endif
    if (fast_bgr32 && layout.channels == 3) {
        for (unsigned y = 0; y < height; ++y) {
            const auto* src = reinterpret_cast<const std::uint8_t*>(raw.data) + y * raw_stride;
            for (unsigned x = 0; x < width; ++x, src += 4, dst += 3) {
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
            }
        }
        return true;
    }
    if (fast_bgr32 && layout.channels == 4) {
        for (unsigned y = 0; y < height; ++y) {
            const auto* src = reinterpret_cast<const std::uint8_t*>(raw.data) + y * raw_stride;
            for (unsigned x = 0; x < width; ++x, src += 4, dst += 4) {
                const std::uint8_t r = src[2], g = src[1], b = src[0];
                dst[0] = r;
                dst[1] = g;
                dst[2] = b;
                dst[3] = sanitize_premul_alpha(r, g, b, src[3]);
            }
        }
        return true;
    }

    const auto octets = layout.bpp / 8;
    for (unsigned y = 0; y < height; ++y) {
        const auto* source = reinterpret_cast<const unsigned char*>(raw.data) + y * raw_stride;
        for (unsigned x = 0; x < width; ++x, source += octets, dst += layout.channels) {
            std::uint32_t pixel = 0;
            for (unsigned b = 0; b < octets; ++b) {
                const auto at = raw.byte_order == LSBFirst ? b : octets - b - 1;
                pixel |= static_cast<std::uint32_t>(source[at]) << (8 * b);
            }
            for (unsigned c = 0; c < layout.channels; ++c) {
                dst[c] = static_cast<std::uint8_t>(pixel >> layout.shifts[c]);
            }
            if (layout.has_lut) {
                dst[0] = layout.lut_r[dst[0]];
                dst[1] = layout.lut_g[dst[1]];
                dst[2] = layout.lut_b[dst[2]];
            }
            if (layout.channels == 4) {
                dst[3] = sanitize_premul_alpha(dst[0], dst[1], dst[2], dst[3]);
            }
        }
    }
    return true;
}

struct NormalizedPatch {
    Rect rect;
    std::size_t offset = 0;
};

bool rect_contains(const Rect& outer, const Rect& inner) noexcept {
    return inner.x >= outer.x && inner.y >= outer.y &&
           static_cast<std::int64_t>(inner.x) + inner.width <= static_cast<std::int64_t>(outer.x) + outer.width &&
           static_cast<std::int64_t>(inner.y) + inner.height <= static_cast<std::int64_t>(outer.y) + outer.height;
}

void pack_rect_from_patches(const Rect& dst_rect, std::uint8_t* dst,
                            const std::uint8_t* shadow, unsigned frame_w, unsigned channels,
                            const std::uint8_t* scratch, std::span<const NormalizedPatch> patches) noexcept {
    const std::size_t dst_stride = static_cast<std::size_t>(dst_rect.width) * channels;
    for (const auto& patch : patches) {
        if (rect_contains(patch.rect, dst_rect)) {
            const std::size_t src_stride = static_cast<std::size_t>(patch.rect.width) * channels;
            const std::size_t x_off = static_cast<std::size_t>(dst_rect.x - patch.rect.x) * channels;
            const auto* base = scratch + patch.offset;
            for (unsigned row = 0; row < dst_rect.height; ++row) {
                const unsigned sy = static_cast<unsigned>(dst_rect.y - patch.rect.y) + row;
                std::memcpy(dst + static_cast<std::size_t>(row) * dst_stride,
                            base + static_cast<std::size_t>(sy) * src_stride + x_off, dst_stride);
            }
            return;
        }
    }
    const std::size_t shadow_stride = static_cast<std::size_t>(frame_w) * channels;
    const std::size_t shadow_x = static_cast<std::size_t>(dst_rect.x) * channels;
    for (unsigned row = 0; row < dst_rect.height; ++row) {
        const unsigned sy = static_cast<unsigned>(dst_rect.y) + row;
        std::memcpy(dst + static_cast<std::size_t>(row) * dst_stride,
                    shadow + static_cast<std::size_t>(sy) * shadow_stride + shadow_x, dst_stride);
    }
    for (const auto& patch : patches) {
        const int ox0 = std::max(dst_rect.x, patch.rect.x);
        const int oy0 = std::max(dst_rect.y, patch.rect.y);
        const int ox1 = std::min(dst_rect.x + static_cast<int>(dst_rect.width),
                                 patch.rect.x + static_cast<int>(patch.rect.width));
        const int oy1 = std::min(dst_rect.y + static_cast<int>(dst_rect.height),
                                 patch.rect.y + static_cast<int>(patch.rect.height));
        if (ox0 >= ox1 || oy0 >= oy1) continue;
        const std::size_t copy_bytes = static_cast<std::size_t>(ox1 - ox0) * channels;
        const std::size_t src_stride = static_cast<std::size_t>(patch.rect.width) * channels;
        const std::size_t src_x = static_cast<std::size_t>(ox0 - patch.rect.x) * channels;
        const std::size_t dst_x = static_cast<std::size_t>(ox0 - dst_rect.x) * channels;
        const auto* base = scratch + patch.offset;
        for (int y = oy0; y < oy1; ++y) {
            const auto sy = static_cast<std::size_t>(y - patch.rect.y);
            const auto dy = static_cast<std::size_t>(y - dst_rect.y);
            std::memcpy(dst + dy * dst_stride + dst_x, base + sy * src_stride + src_x, copy_bytes);
        }
    }
}

bool normalize_bgr32_rect(const std::uint8_t* src_base, std::size_t raw_stride,
                          unsigned width, unsigned height, unsigned channels, std::uint8_t* dst) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    static const bool has_ssse3 = __builtin_cpu_supports("ssse3");
    if (has_avx2) {
        if (channels == 3) {
            bgrx32_to_rgb24_avx2(src_base, raw_stride, width, height, dst);
            return true;
        }
        return bgra32_to_rgba32_avx2(src_base, raw_stride, width, height, dst);
    }
    if (has_ssse3) {
        if (channels == 3) {
            bgrx32_to_rgb24_ssse3(src_base, raw_stride, width, height, dst);
            return true;
        }
        return bgra32_to_rgba32_ssse3(src_base, raw_stride, width, height, dst);
    }
#endif
    if (channels == 3) {
        for (unsigned y = 0; y < height; ++y) {
            const auto* src = src_base + y * raw_stride;
            for (unsigned x = 0; x < width; ++x, src += 4, dst += 3) {
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
            }
        }
        return true;
    }
    for (unsigned y = 0; y < height; ++y) {
        const auto* src = src_base + y * raw_stride;
        for (unsigned x = 0; x < width; ++x, src += 4, dst += 4) {
            const std::uint8_t r = src[2], g = src[1], b = src[0];
            dst[0] = r;
            dst[1] = g;
            dst[2] = b;
            dst[3] = sanitize_premul_alpha(r, g, b, src[3]);
        }
    }
    return true;
}

void copy_bgr32_rect_to_shadow(std::uint8_t* shadow, unsigned frame_w, const Rect& dst_rect,
                               const std::uint8_t* src_base, std::size_t src_stride,
                               int src_origin_x, int src_origin_y) noexcept {
    const std::size_t shadow_stride = static_cast<std::size_t>(frame_w) * 4U;
    const std::size_t row_bytes = static_cast<std::size_t>(dst_rect.width) * 4U;
    if (dst_rect.x == 0 && src_origin_x == 0 && dst_rect.width == frame_w && src_stride == shadow_stride) {
        const auto dy = static_cast<std::size_t>(dst_rect.y);
        const auto sy = static_cast<std::size_t>(dst_rect.y - src_origin_y);
        std::memcpy(shadow + dy * shadow_stride, src_base + sy * src_stride, row_bytes * dst_rect.height);
        return;
    }
    const std::size_t dst_x = static_cast<std::size_t>(dst_rect.x) * 4U;
    const std::size_t src_x = static_cast<std::size_t>(dst_rect.x - src_origin_x) * 4U;
    for (unsigned row = 0; row < dst_rect.height; ++row) {
        const auto dy = static_cast<std::size_t>(dst_rect.y) + row;
        const auto sy = static_cast<std::size_t>(dst_rect.y - src_origin_y) + row;
        std::memcpy(shadow + dy * shadow_stride + dst_x, src_base + sy * src_stride + src_x, row_bytes);
    }
}

bool pack_bgr32_rect_from_patches(const Rect& dst_rect, std::uint8_t* dst,
                                  const std::uint8_t* shadow, unsigned frame_w, unsigned channels,
                                  const std::uint8_t* scratch, std::span<const NormalizedPatch> patches) noexcept {
    for (const auto& patch : patches) {
        if (rect_contains(patch.rect, dst_rect)) {
            const std::size_t src_stride = static_cast<std::size_t>(patch.rect.width) * 4U;
            const auto* src = scratch + patch.offset +
                static_cast<std::size_t>(dst_rect.y - patch.rect.y) * src_stride +
                static_cast<std::size_t>(dst_rect.x - patch.rect.x) * 4U;
            return normalize_bgr32_rect(src, src_stride, dst_rect.width, dst_rect.height, channels, dst);
        }
    }
    const std::size_t shadow_stride = static_cast<std::size_t>(frame_w) * 4U;
    const auto* shadow_src = shadow + static_cast<std::size_t>(dst_rect.y) * shadow_stride +
                             static_cast<std::size_t>(dst_rect.x) * 4U;
    if (!normalize_bgr32_rect(shadow_src, shadow_stride, dst_rect.width, dst_rect.height, channels, dst)) {
        return false;
    }
    const std::size_t dst_stride = static_cast<std::size_t>(dst_rect.width) * channels;
    for (const auto& patch : patches) {
        const int ox0 = std::max(dst_rect.x, patch.rect.x);
        const int oy0 = std::max(dst_rect.y, patch.rect.y);
        const int ox1 = std::min(dst_rect.x + static_cast<int>(dst_rect.width),
                                 patch.rect.x + static_cast<int>(patch.rect.width));
        const int oy1 = std::min(dst_rect.y + static_cast<int>(dst_rect.height),
                                 patch.rect.y + static_cast<int>(patch.rect.height));
        if (ox0 >= ox1 || oy0 >= oy1) continue;
        const auto w = static_cast<unsigned>(ox1 - ox0);
        const std::size_t src_stride = static_cast<std::size_t>(patch.rect.width) * 4U;
        const std::size_t src_x = static_cast<std::size_t>(ox0 - patch.rect.x) * 4U;
        const std::size_t dst_x = static_cast<std::size_t>(ox0 - dst_rect.x) * channels;
        const auto* base = scratch + patch.offset;
        for (int y = oy0; y < oy1; ++y) {
            const auto sy = static_cast<std::size_t>(y - patch.rect.y);
            const auto dy = static_cast<std::size_t>(y - dst_rect.y);
            if (!normalize_bgr32_rect(base + sy * src_stride + src_x, src_stride, w, 1, channels,
                                      dst + dy * dst_stride + dst_x)) {
                return false;
            }
        }
    }
    return true;
}

void apply_bgr32_patches_to_shadow(std::uint8_t* shadow, unsigned frame_w,
                                   const std::uint8_t* scratch, std::span<const NormalizedPatch> patches) noexcept {
    for (const auto& patch : patches) {
        const std::size_t src_stride = static_cast<std::size_t>(patch.rect.width) * 4U;
        copy_bgr32_rect_to_shadow(shadow, frame_w, patch.rect, scratch + patch.offset, src_stride,
                                  patch.rect.x, patch.rect.y);
    }
}

void apply_packed_to_shadow(std::uint8_t* shadow, unsigned frame_w, unsigned channels,
                            std::span<const Rect> rects, std::span<const std::uint8_t> packed) noexcept {
    const std::size_t shadow_stride = static_cast<std::size_t>(frame_w) * channels;
    std::size_t offset = 0;
    for (const auto& r : rects) {
        const std::size_t row_bytes = static_cast<std::size_t>(r.width) * channels;
        const std::size_t x_off = static_cast<std::size_t>(r.x) * channels;
        for (unsigned row = 0; row < r.height; ++row) {
            const auto sy = static_cast<std::size_t>(r.y) + row;
            std::memcpy(shadow + sy * shadow_stride + x_off, packed.data() + offset, row_bytes);
            offset += row_bytes;
        }
    }
}

}  // namespace

// reuse one shared-memory buffer across frames
struct FullCapture::ShmCache {
    X11WindowObserver& observer;
    XShmSegmentInfo segment{};
    std::size_t capacity = 0;
    bool attached = false;
    bool removed = false;
    XserverRegion damage_region = 0;
    std::vector<PixmapFormat> formats;
    std::map<std::tuple<VisualID, int, Colormap>, std::optional<Layout>> layouts;
    std::unique_ptr<std::uint8_t[]> norm_scratch;
    std::size_t norm_capacity = 0;
    XImage* shm_image = nullptr;
    Visual* shm_visual = nullptr;
    unsigned shm_depth = 0;
    unsigned shm_width = 0;
    unsigned shm_height = 0;

    void drop_shm_image() noexcept {
        if (shm_image) {
            shm_image->data = nullptr;
            XDestroyImage(shm_image);
            shm_image = nullptr;
            shm_visual = nullptr;
            shm_depth = shm_width = shm_height = 0;
        }
    }

    XImage* acquire_shm_image(Display* d, Visual* visual, unsigned depth, unsigned w, unsigned h) noexcept {
        if (shm_image && shm_visual == visual && shm_depth == depth &&
            shm_width == w && shm_height == h && shm_image->data == segment.shmaddr) {
            return shm_image;
        }
        drop_shm_image();
        shm_image = XShmCreateImage(d, visual, depth, ZPixmap, segment.shmaddr, &segment, w, h);
        if (shm_image) {
            shm_visual = visual;
            shm_depth = depth;
            shm_width = w;
            shm_height = h;
        }
        return shm_image;
    }

    bool ensure_norm_scratch(std::size_t needed, std::size_t cap_limit) noexcept {
        if (needed == 0 || needed > cap_limit) return false;
        if (norm_scratch && norm_capacity >= needed) return true;
        std::unique_ptr<std::uint8_t[]> next(new (std::nothrow) std::uint8_t[needed]);
        if (!next) return false;
        norm_scratch = std::move(next);
        norm_capacity = needed;
        return true;
    }

    explicit ShmCache(X11WindowObserver& display) : observer(display) { segment.shmid = -1; }
    ~ShmCache() {
        if (damage_region) {
            observer.checked_request(0, [&](Display* d) { XFixesDestroyRegion(d, damage_region); });
            damage_region = 0;
        }
        release();
    }

    void release() {
        drop_shm_image();
        if (attached) observer.checked_request(0, [&](Display* d) { XShmDetach(d, &segment); });
        attached = false;
        if (segment.shmaddr) ::shmdt(segment.shmaddr);
        segment.shmaddr = nullptr;
        if (segment.shmid >= 0 && !removed) ::shmctl(segment.shmid, IPC_RMID, nullptr);
        segment.shmid = -1;
        removed = false;
        capacity = 0;
    }

    bool ensure(std::size_t needed, std::size_t cap_limit) {
        if (needed == 0 || needed > cap_limit) return false;
        if (attached && capacity >= needed) return true;
        release();
        const std::size_t alloc_size = std::min(cap_limit, std::max<std::size_t>(needed, 65536));
        segment.shmid = ::shmget(IPC_PRIVATE, alloc_size, IPC_CREAT | 0600);
        if (segment.shmid < 0) return false;
        void* mapped = ::shmat(segment.shmid, nullptr, 0);
        if (mapped == reinterpret_cast<void*>(-1)) {
            ::shmctl(segment.shmid, IPC_RMID, nullptr);
            segment.shmid = -1;
            return false;
        }
        segment.shmaddr = static_cast<char*>(mapped);
        segment.readOnly = False;
        Bool ok = False;
        const auto result = observer.checked_request(0, [&](Display* d) { ok = XShmAttach(d, &segment); });
        attached = ok && result == X11Request::Complete;
        removed = ::shmctl(segment.shmid, IPC_RMID, nullptr) == 0;
        if (!attached || !removed) {
            release();
            return false;
        }
        capacity = alloc_size;
        return true;
    }
};

FullCapture::FullCapture(X11WindowObserver& observer, protocol::ReservationPool pool, CaptureLimits limits)
    : observer_(observer), pool_(std::move(pool)), limits_(limits),
      shm_cache_(std::make_unique<ShmCache>(observer)) {}

std::unique_ptr<FullCapture> FullCapture::open(X11WindowObserver& observer, protocol::ReservationPool pool,
                                               CaptureStatus& status, CaptureLimits limits) {
    auto owner = std::unique_ptr<FullCapture>(new FullCapture(observer, std::move(pool), limits));
    auto& caps = owner->capabilities_;
    bool required = false;
    const auto result = observer.checked_request(0, [&](Display* d) {
        int event = 0, error = 0;
        required = XCompositeQueryExtension(d, &event, &error) &&
            XCompositeQueryVersion(d, &caps.composite_major, &caps.composite_minor) &&
            (caps.composite_major > 0 || caps.composite_minor >= 2) &&
            XDamageQueryExtension(d, &owner->damage_event_, &error) &&
            XDamageQueryVersion(d, &caps.damage_major, &caps.damage_minor) && caps.damage_major >= 1 &&
            XFixesQueryExtension(d, &owner->fixes_event_, &error) &&
            XFixesQueryVersion(d, &caps.fixes_major, &caps.fixes_minor) && caps.fixes_major >= 2 &&
            XRenderQueryExtension(d, &event, &error);
        if (required) owner->shm_cache_->damage_region = XFixesCreateRegion(d, nullptr, 0);
        Bool pixmaps = False;
        caps.shared_memory = XShmQueryExtension(d) && XShmQueryVersion(d, &caps.shm_major, &caps.shm_minor, &pixmaps);
        int fmt_count = 0;
        auto fmts = std::unique_ptr<XPixmapFormatValues, decltype(&XFree)>(XListPixmapFormats(d, &fmt_count), XFree);
        if (fmts) {
            for (int i = 0; i < fmt_count; ++i) {
                const int bits = fmts.get()[i].bits_per_pixel;
                const int pad = fmts.get()[i].scanline_pad;
                if ((bits == 24 || bits == 32) && (pad == 8 || pad == 16 || pad == 32)) {
                    owner->shm_cache_->formats.push_back(
                        {fmts.get()[i].depth, static_cast<unsigned>(bits), static_cast<unsigned>(pad)});
                }
            }
        }
    });
    status = result != X11Request::Complete ? status_for(result)
        : required ? CaptureStatus::Captured : CaptureStatus::Unsupported;
    return status == CaptureStatus::Captured ? std::move(owner) : nullptr;
}

FullCapture::~FullCapture() {
    if (watching_damage_) observer_.on_extension_event({});
    shm_cache_.reset();
    while (!redirected_.empty()) forget(redirected_.begin()->first);
}

void FullCapture::drop_pixmap(Source& source) noexcept {
    if (!source.cached_pixmap.pixmap) return;
    const auto pixmap = static_cast<Pixmap>(source.cached_pixmap.pixmap);
    source.cached_pixmap = {};
    observer_.checked_request(pixmap, [&](Display* d) { XFreePixmap(d, pixmap); }, false);
}

void FullCapture::drop_shadow(Source& source) noexcept {
    if (source.shadow.bytes <= shadow_bytes_used_) shadow_bytes_used_ -= source.shadow.bytes;
    else shadow_bytes_used_ = 0;
    source.shadow = {};
}

std::uint8_t* FullCapture::prepare_shadow_buffer(Source& source, std::size_t needed) noexcept {
    constexpr std::size_t max_shadow_total = 64ULL * 1024 * 1024;
    if (needed == 0 || needed > max_shadow_total) {
        drop_shadow(source);
        return nullptr;
    }
    while (shadow_bytes_used_ - source.shadow.bytes + needed > max_shadow_total) {
        Source* victim = nullptr;
        for (auto& [_, candidate] : redirected_) {
            if (&candidate == &source || !candidate.shadow.bytes) continue;
            if (!victim || candidate.shadow.last_used < victim->shadow.last_used) victim = &candidate;
        }
        if (!victim) {
            drop_shadow(source);
            return nullptr;
        }
        drop_shadow(*victim);
    }
    if (source.shadow.bytes != needed || !source.shadow.pixels) {
        std::unique_ptr<std::uint8_t[]> next(new (std::nothrow) std::uint8_t[needed]);
        if (!next) {
            drop_shadow(source);
            return nullptr;
        }
        drop_shadow(source);
        source.shadow.pixels = std::move(next);
        source.shadow.bytes = needed;
        shadow_bytes_used_ += needed;
    }
    source.shadow.epoch = 0;
    return source.shadow.pixels.get();
}

void FullCapture::store_shadow(Source& source, std::uint64_t epoch, unsigned width, unsigned height,
                               PixelFormat format, bool raw_bgr32, std::span<const std::uint8_t> pixels) noexcept {
    auto* dst = prepare_shadow_buffer(source, pixels.size());
    if (!dst) return;
    std::memcpy(dst, pixels.data(), pixels.size());
    source.shadow.epoch = epoch;
    source.shadow.width = width;
    source.shadow.height = height;
    source.shadow.format = format;
    source.shadow.raw_bgr32 = raw_bgr32;
    source.shadow.last_used = ++shadow_tick_;
}

void FullCapture::forget(LifetimeId id) {
    const auto found = redirected_.find(id);
    if (found == redirected_.end()) return;
    drop_pixmap(found->second);
    drop_shadow(found->second);
    const auto xid = found->second.xid;
    const auto damage = found->second.damage;
    const int mode = found->second.redirect_mode ? found->second.redirect_mode : CompositeRedirectAutomatic;
    redirected_.erase(found);
    if (damage) observer_.checked_request(damage, [&](Display* d) { XDamageDestroy(d, damage); });
    const auto current = observer_.registry().find(xid);
    if (current && current->lifetime_id == id) {
        observer_.checked_request(xid, [&](Display* d) { XCompositeUnredirectWindow(d, xid, mode); });
    }
}

CaptureStatus FullCapture::current(LifetimeId id, std::uint64_t epoch, WindowRecord& record) {
    if (!observer_.poll()) return CaptureStatus::X11Failure;
    if (observer_.has_pending_updates()) return CaptureStatus::Busy;
    for (auto it = redirected_.begin(); it != redirected_.end();) {
        const auto current = observer_.registry().find(it->second.xid);
        const auto id_to_check = (it++)->first;
        if (!current || current->lifetime_id != id_to_check) forget(id_to_check);
    }
    const auto latest = observer_.registry().find_lifetime(id);
    if (!latest || latest->geometry_epoch != epoch) return CaptureStatus::Stale;
    if (!eligible(*latest)) return CaptureStatus::Unavailable;
    if (!fits(latest->observation.geometry, limits_)) {
        forget(id);
        return CaptureStatus::ResourceLimit;
    }
    record = *latest;
    return CaptureStatus::Captured;
}

CaptureStatus FullCapture::redirect(const WindowRecord& record) {
    const auto id = record.lifetime_id;
    if (redirected_.count(id)) return CaptureStatus::Captured;
    if (redirected_.size() >= limits_.sources) return CaptureStatus::ResourceLimit;
    const auto xid = record.observation.xid;
    Source fresh;
    fresh.xid = xid;
    auto tracked = redirected_.emplace(id, std::move(fresh));
    // Manual redirection skips Xvfb automatic root-screen blits we never read.
    int mode = CompositeRedirectManual;
    auto result = observer_.checked_request(xid, [&](Display* d) {
        XCompositeRedirectWindow(d, xid, CompositeRedirectManual);
    });
    if (result == X11Request::Failed) {
        mode = CompositeRedirectAutomatic;
        result = observer_.checked_request(xid, [&](Display* d) {
            XCompositeRedirectWindow(d, xid, CompositeRedirectAutomatic);
        });
    }
    if (result != X11Request::Complete) redirected_.erase(tracked.first);
    else tracked.first->second.redirect_mode = mode;
    return status_for(result);
}

CaptureStatus FullCapture::track(LifetimeId id, std::uint64_t epoch) {
    WindowRecord record;
    const auto state = current(id, epoch, record);
    return state == CaptureStatus::Captured ? redirect(record) : state;
}

CaptureStatus FullCapture::track_damage(LifetimeId id, std::uint64_t epoch) {
    const auto status = track(id, epoch);
    if (status != CaptureStatus::Captured) return status;
    auto& source = redirected_.at(id);
    if (source.damage) return CaptureStatus::Captured;
    // DeltaRectangles keeps exact disjoint regions in Xorg whereas NonEmpty collapses to one bounding box.
    const auto result = observer_.checked_request(source.xid, [&](Display* d) {
        source.damage = XDamageCreate(d, source.xid, XDamageReportDeltaRectangles);
    });
    if (result != X11Request::Complete) {
        source.damage = 0;
        return status_for(result);
    }
    if (watching_damage_) return CaptureStatus::Captured;
    observer_.on_extension_event([this](const XEvent& event) {
        if (event.type != damage_event_ + XDamageNotify) return;
        XDamageNotifyEvent notification{};
        static_assert(sizeof(notification) <= sizeof(event));
        std::memcpy(&notification, &event, sizeof(notification));
        for (auto& item : redirected_) {
            if (item.second.damage == notification.damage) item.second.changed = true;
        }
    });
    watching_damage_ = true;
    return CaptureStatus::Captured;
}

CaptureResult FullCapture::capture(LifetimeId id, std::uint64_t epoch, ReadPreference preference) {
    return read(id, epoch, preference, false, std::nullopt, CaptureHint::Exact);
}

CaptureResult FullCapture::capture_changes(LifetimeId id, std::uint64_t epoch, CaptureHint hint) {
    return read(id, epoch, ReadPreference::PreferSharedMemory, true, std::nullopt, hint);
}

CaptureResult FullCapture::capture_region(LifetimeId id, std::uint64_t epoch, Rect rect) {
    return read(id, epoch, ReadPreference::PreferSharedMemory, false, rect, CaptureHint::Exact);
}

CaptureResult FullCapture::read(LifetimeId id, std::uint64_t epoch, ReadPreference preference,
                                bool changed_only, std::optional<Rect> forced_region,
                                CaptureHint hint) try {
    WindowRecord record;
    auto state = current(id, epoch, record);
    if (state != CaptureStatus::Captured) return {state, {}};
    const auto tracked = redirected_.find(id);
    if (changed_only) {
        if (tracked == redirected_.end() || !tracked->second.damage) return {CaptureStatus::Unavailable, {}};
        if (!tracked->second.changed && tracked->second.deferred_rects.empty()) return {CaptureStatus::Unchanged, {}};
    }
    const auto xid = record.observation.xid;
    const auto& geometry = record.observation.geometry;
    XWindowAttributes attr{};
    Status got = 0;
    std::vector<Rect> raw_rects;
    const bool region_settle = forced_region.has_value();
    const bool clear_damage = tracked != redirected_.end() && tracked->second.damage && !region_settle;
    const bool have_cached_pixmap = (changed_only || region_settle) && tracked != redirected_.end() &&
        tracked->second.cached_pixmap.pixmap != 0 &&
        tracked->second.cached_pixmap.epoch == epoch &&
        tracked->second.cached_pixmap.width == geometry.width &&
        tracked->second.cached_pixmap.height == geometry.height;
    auto request = observer_.checked_request(xid, [&](Display* d) {
        if (clear_damage && !changed_only) {
            tracked->second.changed = false;
            tracked->second.deferred_rects.clear();
            XDamageSubtract(d, tracked->second.damage, 0, 0);
        }
        if (!have_cached_pixmap) {
            got = XGetWindowAttributes(d, xid, &attr);
            if (!changed_only || !got || attr.map_state != IsViewable || attr.c_class != InputOutput ||
                attr.width <= 0 || attr.height <= 0 || geometry.width != static_cast<unsigned>(attr.width) ||
                geometry.height != static_cast<unsigned>(attr.height) || attr.border_width < 0) return;
        }
        if (!changed_only) return;
        tracked->second.changed = false;
        const auto region = shm_cache_->damage_region;
        XDamageSubtract(d, tracked->second.damage, 0, region);
        int count = 0;
        auto rects = std::unique_ptr<XRectangle, decltype(&XFree)>(XFixesFetchRegion(d, region, &count), XFree);
        if (rects && count > 0) {
            raw_rects.reserve(static_cast<std::size_t>(count) + tracked->second.deferred_rects.size());
            for (int i = 0; i < count; ++i) {
                raw_rects.push_back({rects.get()[i].x, rects.get()[i].y,
                                     rects.get()[i].width, rects.get()[i].height});
            }
        }
    }, false);
    if (changed_only && tracked != redirected_.end() && !tracked->second.deferred_rects.empty()) {
        raw_rects.insert(raw_rects.end(), tracked->second.deferred_rects.begin(),
                         tracked->second.deferred_rects.end());
        tracked->second.deferred_rects.clear();
    }
    if (request != X11Request::Complete) return {status_for(request), {}};
    if (!have_cached_pixmap) {
        if (!got || attr.map_state != IsViewable || attr.c_class != InputOutput) return {CaptureStatus::Unavailable, {}};
        if (attr.width <= 0 || attr.height <= 0 || geometry.width != static_cast<unsigned>(attr.width) ||
            geometry.height != static_cast<unsigned>(attr.height) || attr.border_width < 0) return {CaptureStatus::Stale, {}};
        if (attr.border_width > 32767) return {CaptureStatus::ResourceLimit, {}};
    }

    std::vector<Rect> areas;
    if (region_settle) {
        const int x0 = std::max(0, forced_region->x);
        const int y0 = std::max(0, forced_region->y);
        const int x1 = std::min<int>(static_cast<int>(geometry.width), forced_region->x + static_cast<int>(forced_region->width));
        const int y1 = std::min<int>(static_cast<int>(geometry.height), forced_region->y + static_cast<int>(forced_region->height));
        if (x0 >= x1 || y0 >= y1) return {CaptureStatus::Unchanged, {}};
        areas.push_back({x0, y0, static_cast<unsigned>(x1 - x0), static_cast<unsigned>(y1 - y0)});
    } else if (changed_only) {
        DamageMergePolicy policy;
        if (hint == CaptureHint::VideoMotion) {
            policy.max_regions = std::min(limits_.max_regions, 12U);
            policy.free_merge_pixels = 4096;
            policy.max_waste_percent = 15;
            policy.full_coverage_percent = 80;
        } else {
            policy.max_regions = limits_.max_regions;
        }
        const auto plan = plan_damage(raw_rects, geometry.width, geometry.height, policy);
        if (plan.kind == DamagePlan::Kind::Empty) return {CaptureStatus::Unchanged, {}};
        areas = plan.rects;
    } else {
        areas.push_back({0, 0, geometry.width, geometry.height});
    }

    std::optional<Layout> layout;
    Visual* active_visual = have_cached_pixmap ? static_cast<Visual*>(tracked->second.cached_pixmap.visual) : attr.visual;
    unsigned active_depth = have_cached_pixmap ? tracked->second.cached_pixmap.depth : static_cast<unsigned>(attr.depth);
    unsigned inset = have_cached_pixmap ? tracked->second.cached_pixmap.inset : static_cast<unsigned>(attr.border_width);
    if (!active_visual) return {CaptureStatus::Unsupported, {}};
    const VisualID visual_id = have_cached_pixmap ? static_cast<VisualID>(tracked->second.cached_pixmap.visual_id)
                                                  : attr.visual->visualid;
    const Colormap active_cmap = have_cached_pixmap ? static_cast<Colormap>(tracked->second.cached_pixmap.colormap)
                                                    : attr.colormap;
    const auto key = std::make_tuple(visual_id, static_cast<int>(active_depth), active_cmap);
    if (const auto cached = shm_cache_->layouts.find(key); cached != shm_cache_->layouts.end()) {
        layout = cached->second;
    } else {
        if (have_cached_pixmap) return {CaptureStatus::Unsupported, {}};
        request = observer_.checked_request(xid, [&](Display* d) {
            layout = layout_for(d, attr, shm_cache_->formats);
        });
        if (request != X11Request::Complete) return {status_for(request), {}};
        if (shm_cache_->layouts.size() < 32) shm_cache_->layouts.emplace(key, layout);
    }

    // Fall back to server-side XRender conversion for exotic visuals (such as 16-bit or PseudoColor).
    bool xrender_convert = false;
    Visual* convert_visual = nullptr;
    unsigned convert_depth = 0;
    if (!layout) {
        XWindowAttributes root_attr{};
        request = observer_.checked_request(0, [&](Display* d) {
            if (XGetWindowAttributes(d, static_cast<Window>(observer_.root()), &root_attr)) {
                layout = layout_for(d, root_attr, shm_cache_->formats);
            }
        });
        if (request != X11Request::Complete) return {status_for(request), {}};
        if (!layout) return {CaptureStatus::Unsupported, {}};
        xrender_convert = true;
        convert_visual = root_attr.visual;
        convert_depth = static_cast<unsigned>(root_attr.depth);
    }

    const auto expected_format = layout->channels == 4 ? PixelFormat::PremultipliedRgba32 : PixelFormat::Rgb24;
    const bool fast_bgr32_layout = !layout->has_lut && ImageByteOrder(observer_.display()) == LSBFirst &&
        layout->bpp == 32 && layout->shifts[0] == 16 && layout->shifts[1] == 8 && layout->shifts[2] == 0 &&
        (layout->channels == 3 || layout->shifts[3] == 24) &&
        stride_for(*layout, geometry.width) == static_cast<std::size_t>(geometry.width) * 4U;

    std::uint64_t damaged_pixels = 0;
    for (const auto& area : areas) damaged_pixels += static_cast<std::uint64_t>(area.width) * area.height;
    // Skip shadow diff and RGB24 shuffle during steady video so JPEG reads BGRX32 directly.
    const bool motion_bypass_bgrx = changed_only && hint == CaptureHint::VideoMotion &&
        !xrender_convert && fast_bgr32_layout && layout->channels == 3 && damaged_pixels >= 153600ULL;

    const bool use_shadow_diff = changed_only && !motion_bypass_bgrx && tracked != redirected_.end() &&
        tracked->second.shadow.pixels &&
        tracked->second.shadow.epoch == epoch &&
        tracked->second.shadow.width == geometry.width &&
        tracked->second.shadow.height == geometry.height &&
        tracked->second.shadow.format == expected_format;
    const bool use_raw_shadow = use_shadow_diff && tracked->second.shadow.raw_bgr32 && fast_bgr32_layout;
    const bool single_raw_fast = use_raw_shadow && areas.size() == 1;

    std::uint64_t total_bytes = 0;
    std::uint64_t total_raw_bytes = 0;
    std::uint64_t max_scratch = 0;
    const unsigned output_bpp = motion_bypass_bgrx ? 4U : layout->channels;
    for (const auto& area : areas) {
        const auto area_bytes = static_cast<std::uint64_t>(area.width) * area.height * output_bpp;
        const auto rect_scratch = static_cast<std::uint64_t>(stride_for(*layout, area.width)) * area.height;
        total_bytes += area_bytes;
        total_raw_bytes += rect_scratch;
        max_scratch = std::max(max_scratch, rect_scratch);
    }
    if (total_bytes == 0 || total_bytes > limits_.image_bytes || max_scratch > limits_.image_bytes ||
        total_bytes > std::numeric_limits<std::size_t>::max() ||
        max_scratch > std::numeric_limits<std::size_t>::max() ||
        serial_ == std::numeric_limits<std::uint64_t>::max()) return {CaptureStatus::ResourceLimit, {}};

    protocol::Reservation output_charge;
    if (!use_shadow_diff) {
        output_charge = pool_.reserve(total_bytes);
        if (!output_charge) return {CaptureStatus::ResourceLimit, {}};
    }
    const auto scratch_charge = pool_.reserve(max_scratch);
    if (!scratch_charge) return {CaptureStatus::ResourceLimit, {}};
    if (use_shadow_diff && !single_raw_fast) {
        const std::uint64_t scratch_needed = use_raw_shadow ? total_raw_bytes : total_bytes;
        const std::size_t scratch_cap = std::max<std::size_t>(
            static_cast<std::size_t>(limits_.image_bytes), 32ULL * 1024 * 1024);
        if (scratch_needed > scratch_cap ||
            !shm_cache_->ensure_norm_scratch(static_cast<std::size_t>(scratch_needed), scratch_cap)) {
            return {CaptureStatus::ResourceLimit, {}};
        }
    }

    state = redirect(record);
    if (state != CaptureStatus::Captured) return {state, {}};
    Pixmap active_pixmap = 0;
    PixmapOwner transient_pixmap{observer_};
    if (have_cached_pixmap) {
        active_pixmap = static_cast<Pixmap>(tracked->second.cached_pixmap.pixmap);
    } else {
        Window root = 0;
        int x = 0, y = 0;
        unsigned pw = 0, ph = 0, border = 0, depth = 0;
        got = 0;
        request = observer_.checked_request(xid, [&](Display* d) {
            transient_pixmap.value = XCompositeNameWindowPixmap(d, xid);
            if (transient_pixmap.value) got = XGetGeometry(d, transient_pixmap.value, &root, &x, &y, &pw, &ph, &border, &depth);
        }, false);
        if (request != X11Request::Complete || !transient_pixmap.value) {
            if (request != X11Request::Complete) transient_pixmap.value = 0;
            return {request == X11Request::Complete ? CaptureStatus::Unavailable : status_for(request), {}};
        }
        if (!got || root != observer_.root() || depth != active_depth ||
            pw != geometry.width + 2 * inset || ph != geometry.height + 2 * inset) return {CaptureStatus::Stale, {}};
        active_pixmap = transient_pixmap.value;
        if (const auto live = redirected_.find(id); live != redirected_.end()) {
            drop_pixmap(live->second);
            live->second.cached_pixmap = {
                static_cast<unsigned long>(transient_pixmap.value), epoch,
                geometry.width, geometry.height, inset, active_depth,
                static_cast<unsigned long>(visual_id), static_cast<unsigned long>(active_cmap), active_visual,
            };
            transient_pixmap.value = 0;
        }
    }

    PixmapOwner converted_pixmap{observer_};
    if (xrender_convert) {
        bool converted = false;
        request = observer_.checked_request(active_pixmap, [&](Display* d) {
            const auto* src_fmt = XRenderFindVisualFormat(d, active_visual);
            const auto* dst_fmt = XRenderFindVisualFormat(d, convert_visual);
            if (!src_fmt || !dst_fmt) return;
            converted_pixmap.value = XCreatePixmap(d, static_cast<Window>(observer_.root()),
                                                   geometry.width, geometry.height, convert_depth);
            if (!converted_pixmap.value) return;
            const Picture src_pic = XRenderCreatePicture(d, active_pixmap, src_fmt, 0, nullptr);
            const Picture dst_pic = XRenderCreatePicture(d, converted_pixmap.value, dst_fmt, 0, nullptr);
            if (src_pic && dst_pic) {
                XRenderComposite(d, PictOpSrc, src_pic, None, dst_pic,
                                 static_cast<int>(inset), static_cast<int>(inset),
                                 0, 0, 0, 0, geometry.width, geometry.height);
                converted = true;
            }
            if (src_pic) XRenderFreePicture(d, src_pic);
            if (dst_pic) XRenderFreePicture(d, dst_pic);
        }, false);
        if (request != X11Request::Complete || !converted) {
            return {request == X11Request::Complete ? CaptureStatus::Unsupported : status_for(request), {}};
        }
        active_pixmap = converted_pixmap.value;
        active_visual = convert_visual;
        active_depth = convert_depth;
        inset = 0;
    }

    std::shared_ptr<FullImage> image;
    std::uint8_t* read_target = nullptr;
    if (use_shadow_diff) {
        read_target = single_raw_fast ? nullptr : shm_cache_->norm_scratch.get();
    } else {
        image = std::make_shared<FullImage>();
        image->reservation_ = std::move(output_charge);
        image->pixel_bytes_ = static_cast<std::size_t>(total_bytes);
        image->pixels_ = std::make_unique_for_overwrite<std::uint8_t[]>(image->pixel_bytes_);
        read_target = image->pixels_.get();
    }

    const bool prefer_shm = preference == ReadPreference::PreferSharedMemory;
    bool use_shm = prefer_shm && capabilities_.shared_memory &&
                   shm_cache_->ensure(static_cast<std::size_t>(max_scratch),
                                      static_cast<std::size_t>(limits_.image_bytes));
    std::vector<NormalizedPatch> patches;
    if (use_shadow_diff && !single_raw_fast) patches.reserve(areas.size());
    ImageOwner single_raw_owner;
    const std::uint8_t* single_raw_ptr = nullptr;
    std::size_t single_raw_stride = 0;
    std::size_t write_offset = 0;
    bool used_shm = false;
    bool fell_back = false;
    bool fused_shadow_filled = false;

    for (const auto& area : areas) {
        const auto raw_stride = stride_for(*layout, area.width);
        const auto offset_x = static_cast<int>(area.x + inset);
        const auto offset_y = static_cast<int>(area.y + inset);
        auto* dst = read_target ? read_target + write_offset : nullptr;
        bool copied = false;
        if (use_shm) {
            XImage* shm_img = shm_cache_->acquire_shm_image(
                observer_.display(), active_visual, active_depth, area.width, area.height);
            if (shm_img && shm_img->bytes_per_line == static_cast<int>(raw_stride)) {
                request = observer_.checked_request(active_pixmap, [&](Display* d) {
                    got = XShmGetImage(d, active_pixmap, shm_img, offset_x, offset_y, AllPlanes);
                }, false);
                if (request == X11Request::Complete && got) {
                    if (single_raw_fast) {
                        single_raw_ptr = reinterpret_cast<const std::uint8_t*>(shm_cache_->segment.shmaddr);
                        single_raw_stride = raw_stride;
                    } else if (use_raw_shadow || motion_bypass_bgrx) {
                        std::memcpy(dst, shm_cache_->segment.shmaddr, raw_stride * area.height);
                    } else {
                        std::uint8_t* shadow_dst = nullptr;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
                        static const bool has_avx2 = __builtin_cpu_supports("avx2");
                        if (has_avx2 && !changed_only && !region_settle && fast_bgr32_layout && layout->channels == 3 &&
                            areas.size() == 1) {
                            if (const auto live = redirected_.find(id); live != redirected_.end()) {
                                shadow_dst = prepare_shadow_buffer(live->second, raw_stride * area.height);
                            }
                        }
                        if (shadow_dst) {
                            // Fused 1-pass AVX2 streams raw shadow without polluting L3 cache.
                            bgrx32_to_rgb24_with_shadow_avx2(
                                reinterpret_cast<const std::uint8_t*>(shm_cache_->segment.shmaddr),
                                raw_stride, area.width, area.height, dst, shadow_dst);
                            fused_shadow_filled = true;
                        } else
#endif
                        if (!normalize_into(*shm_img, *layout, area.width, area.height, raw_stride, dst)) {
                            return {CaptureStatus::Unsupported, {}};
                        }
                    }
                    copied = true;
                    used_shm = true;
                } else if (request != X11Request::Complete && have_cached_pixmap) {
                    drop_pixmap(tracked->second);
                    return {status_for(request), {}};
                }
            }
            if (!copied) use_shm = false;
        }
        if (!copied) {
            ImageOwner raw;
            request = observer_.checked_request(active_pixmap, [&](Display* d) {
                raw.value = XGetImage(d, active_pixmap, offset_x, offset_y, area.width, area.height, AllPlanes, ZPixmap);
            }, false);
            if (request != X11Request::Complete) {
                if (have_cached_pixmap) drop_pixmap(tracked->second);
                return {status_for(request), {}};
            }
            if (!raw.value || !raw.value->data || raw.value->bytes_per_line != static_cast<int>(raw_stride)) {
                return {CaptureStatus::X11Failure, {}};
            }
            if (single_raw_fast) {
                single_raw_ptr = reinterpret_cast<const std::uint8_t*>(raw.value->data);
                single_raw_stride = raw_stride;
                single_raw_owner.value = raw.value;
                raw.value = nullptr;
            } else if (use_raw_shadow || motion_bypass_bgrx) {
                std::memcpy(dst, raw.value->data, raw_stride * area.height);
            } else if (!normalize_into(*raw.value, *layout, area.width, area.height, raw_stride, dst)) {
                return {CaptureStatus::Unsupported, {}};
            }
            if (prefer_shm) fell_back = true;
        }
        if (use_shadow_diff && !single_raw_fast) patches.push_back({area, write_offset});
        write_offset += (use_raw_shadow || motion_bypass_bgrx)
            ? raw_stride * area.height
            : static_cast<std::size_t>(area.width) * area.height * layout->channels;
    }

    auto defer_if_busy = [&] {
        if (!changed_only) return;
        const auto live = redirected_.find(id);
        if (live == redirected_.end()) return;
        if (live->second.deferred_rects.size() + areas.size() > 256) {
            live->second.deferred_rects = {{0, 0, geometry.width, geometry.height}};
        } else {
            live->second.deferred_rects.insert(live->second.deferred_rects.end(), areas.begin(), areas.end());
        }
        live->second.changed = true;
    };

    std::vector<Rect> final_areas;
    if (use_shadow_diff) {
        const auto& shadow = tracked->second.shadow;
        const std::span<const std::uint8_t> shadow_span(shadow.pixels.get(), shadow.bytes);
        std::vector<Rect> exact_rects;
        if (single_raw_fast) {
            const auto& area = areas.front();
            exact_rects = diff_bgrx32_exact(
                shadow_span,
                std::span<const std::uint8_t>(single_raw_ptr, single_raw_stride * area.height),
                single_raw_stride, geometry.width, geometry.height, area, layout->channels == 3);
        } else if (use_raw_shadow) {
            for (const auto& patch : patches) {
                const std::size_t pstride = static_cast<std::size_t>(patch.rect.width) * 4U;
                auto found = diff_bgrx32_exact(
                    shadow_span,
                    std::span<const std::uint8_t>(shm_cache_->norm_scratch.get() + patch.offset,
                                                  pstride * patch.rect.height),
                    pstride, geometry.width, geometry.height, patch.rect, layout->channels == 3);
                exact_rects.insert(exact_rects.end(), found.begin(), found.end());
            }
        } else {
            for (const auto& patch : patches) {
                const std::size_t patch_bytes =
                    static_cast<std::size_t>(patch.rect.width) * patch.rect.height * layout->channels;
                auto found = diff_pixels_exact(
                    shadow_span,
                    std::span<const std::uint8_t>(shm_cache_->norm_scratch.get() + patch.offset, patch_bytes),
                    geometry.width, geometry.height, layout->channels, patch.rect);
                exact_rects.insert(exact_rects.end(), found.begin(), found.end());
            }
        }
        if (exact_rects.empty()) {
            WindowRecord latest;
            state = current(id, epoch, latest);
            if (state == CaptureStatus::Busy) {
                defer_if_busy();
                return {CaptureStatus::Busy, {}};
            }
            if (state != CaptureStatus::Captured) return {state, {}};
            return {CaptureStatus::Unchanged, {}};
        }
        DamageMergePolicy merge_policy;
        if (exact_rects.size() > 16U) {
            // Coarse speed-first merging keeps 60 fps motion smooth with compact boxes.
            merge_policy.max_regions = std::min(limits_.max_regions, 12U);
            merge_policy.free_merge_pixels = 4096;
            merge_policy.max_waste_percent = 15;
            merge_policy.full_coverage_percent = 80;
        } else {
            merge_policy.max_regions = limits_.max_regions;
            merge_policy.free_merge_pixels = 0;
            merge_policy.max_waste_percent = 0;
            merge_policy.full_coverage_percent = 100;
        }
        const auto plan = plan_damage(exact_rects, geometry.width, geometry.height, merge_policy);
        if (plan.kind == DamagePlan::Kind::Empty) return {CaptureStatus::Unchanged, {}};
        final_areas = plan.rects;

        std::uint64_t final_bytes = 0;
        for (const auto& r : final_areas) {
            final_bytes += static_cast<std::uint64_t>(r.width) * r.height * layout->channels;
        }
        if (final_bytes == 0 || final_bytes > limits_.image_bytes ||
            final_bytes > std::numeric_limits<std::size_t>::max()) {
            return {CaptureStatus::ResourceLimit, {}};
        }
        output_charge = pool_.reserve(final_bytes);
        if (!output_charge) return {CaptureStatus::ResourceLimit, {}};
        image = std::make_shared<FullImage>();
        image->reservation_ = std::move(output_charge);
        image->pixel_bytes_ = static_cast<std::size_t>(final_bytes);
        image->pixels_ = std::make_unique_for_overwrite<std::uint8_t[]>(image->pixel_bytes_);
        std::size_t out_off = 0;
        for (const auto& r : final_areas) {
            if (single_raw_fast) {
                const auto& area = areas.front();
                const auto* src = single_raw_ptr +
                    static_cast<std::size_t>(r.y - area.y) * single_raw_stride +
                    static_cast<std::size_t>(r.x - area.x) * 4U;
                if (!normalize_bgr32_rect(src, single_raw_stride, r.width, r.height,
                                          layout->channels, image->pixels_.get() + out_off)) {
                    return {CaptureStatus::Unsupported, {}};
                }
            } else if (use_raw_shadow) {
                if (!pack_bgr32_rect_from_patches(r, image->pixels_.get() + out_off, shadow.pixels.get(),
                                                  geometry.width, layout->channels,
                                                  shm_cache_->norm_scratch.get(), patches)) {
                    return {CaptureStatus::Unsupported, {}};
                }
            } else {
                pack_rect_from_patches(r, image->pixels_.get() + out_off, shadow.pixels.get(),
                                       geometry.width, layout->channels, shm_cache_->norm_scratch.get(), patches);
            }
            out_off += static_cast<std::size_t>(r.width) * r.height * layout->channels;
        }
    } else {
        final_areas = std::move(areas);
    }

    WindowRecord latest;
    state = current(id, epoch, latest);
    if (state == CaptureStatus::Busy) {
        defer_if_busy();
        return {CaptureStatus::Busy, {}};
    }
    if (state != CaptureStatus::Captured) return {state, {}};
    if (latest.observation.xid != xid || latest.observation.geometry != geometry) return {CaptureStatus::Stale, {}};

    if (const auto live = redirected_.find(id); live != redirected_.end()) {
        if (motion_bypass_bgrx) {
            // Invalidate shadow epoch during video motion so the first post-motion frame re-syncs cleanly.
            live->second.shadow.epoch = 0;
        } else if (!changed_only && !region_settle) {
            if (fused_shadow_filled && live->second.shadow.pixels) {
                live->second.shadow.epoch = epoch;
                live->second.shadow.width = geometry.width;
                live->second.shadow.height = geometry.height;
                live->second.shadow.format = expected_format;
                live->second.shadow.raw_bgr32 = true;
                live->second.shadow.last_used = ++shadow_tick_;
            } else if (fast_bgr32_layout && used_shm && !fell_back) {
                const std::size_t raw_bytes = static_cast<std::size_t>(geometry.width) * geometry.height * 4U;
                store_shadow(live->second, epoch, geometry.width, geometry.height, expected_format, true,
                             {reinterpret_cast<const std::uint8_t*>(shm_cache_->segment.shmaddr), raw_bytes});
            } else {
                store_shadow(live->second, epoch, geometry.width, geometry.height, expected_format, false,
                             image->pixels());
            }
        } else if (region_settle && live->second.shadow.pixels &&
                   live->second.shadow.width == geometry.width && live->second.shadow.height == geometry.height &&
                   live->second.shadow.format == expected_format) {
            if (live->second.shadow.raw_bgr32 && fast_bgr32_layout && used_shm && !fell_back &&
                final_areas.size() == 1U) {
                const auto& r = final_areas.front();
                copy_bgr32_rect_to_shadow(
                    live->second.shadow.pixels.get(), geometry.width, r,
                    reinterpret_cast<const std::uint8_t*>(shm_cache_->segment.shmaddr),
                    stride_for(*layout, r.width), r.x, r.y);
                live->second.shadow.epoch = epoch;
            } else if (!live->second.shadow.raw_bgr32) {
                apply_packed_to_shadow(live->second.shadow.pixels.get(), geometry.width, layout->channels,
                                       final_areas, image->pixels());
                live->second.shadow.epoch = epoch;
            }
            live->second.shadow.last_used = ++shadow_tick_;
        } else if (use_shadow_diff && live->second.shadow.pixels) {
            if (single_raw_fast) {
                const auto& area = areas.front();
                for (const auto& r : final_areas) {
                    copy_bgr32_rect_to_shadow(live->second.shadow.pixels.get(), geometry.width, r,
                                              single_raw_ptr, single_raw_stride, area.x, area.y);
                }
            } else if (use_raw_shadow) {
                apply_bgr32_patches_to_shadow(live->second.shadow.pixels.get(), geometry.width,
                                              shm_cache_->norm_scratch.get(), patches);
            } else {
                apply_packed_to_shadow(live->second.shadow.pixels.get(), geometry.width, layout->channels,
                                       final_areas, image->pixels());
            }
            live->second.shadow.last_used = ++shadow_tick_;
        }
    }

    image->lifetime_ = id;
    image->epoch_ = epoch;
    image->serial_ = ++serial_;
    image->width_ = geometry.width;
    image->height_ = geometry.height;
    image->stride_ = final_areas.size() == 1 ? final_areas.front().width * layout->channels : 0;
    if (changed_only || region_settle) image->regions_ = std::move(final_areas);
    image->format_ = expected_format;
    image->method_ = used_shm && !fell_back ? ReadMethod::SharedMemory : ReadMethod::GetImage;
    image->fallback_ = fell_back;
    image->raw_bgrx32_ = motion_bypass_bgrx;
    return {CaptureStatus::Captured, std::move(image)};
} catch (const std::bad_alloc&) {
    return {CaptureStatus::ResourceLimit, {}};
}

}  // namespace xgshell::server
