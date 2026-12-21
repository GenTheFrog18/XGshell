#include "client/gpu_canvas.hpp"

#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QPainter>
#include <QSurfaceFormat>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <unistd.h>
#include <utility>

namespace xgshell::client {
namespace {

constexpr GLenum gl_bgra = 0x80E1;
constexpr GLenum gl_pixel_unpack_buffer = 0x88EC;
constexpr GLenum gl_stream_draw = 0x88E0;
constexpr GLenum gl_unpack_row_length = 0x0CF2;
constexpr GLenum gl_unpack_skip_rows = 0x0CF3;
constexpr GLenum gl_unpack_skip_pixels = 0x0CF4;
constexpr GLenum gl_rgba8 = 0x8058;
constexpr GLbitfield gl_map_write_bit = 0x0002;
constexpr GLbitfield gl_map_invalidate_buffer_bit = 0x0008;
constexpr GLbitfield gl_map_unsynchronized_bit = 0x0020;
constexpr GLbitfield gl_map_persistent_bit = 0x0040;
constexpr GLbitfield gl_map_coherent_bit = 0x0080;
constexpr GLenum gl_sync_gpu_commands_complete = 0x9117;
constexpr GLbitfield gl_sync_flush_commands_bit = 0x0001;
constexpr std::uint64_t sync_timeout_ns = 1000000000ULL;

bool is_software_renderer(std::string_view name) {
    if (name.empty()) return true;
    std::string lower(name.size(), '\0');
    std::transform(name.begin(), name.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* tag : {"llvmpipe", "softpipe", "swrast", "lavapipe", "swr", "basic render"}) {
        if (lower.find(tag) != std::string::npos) return true;
    }
    return false;
}

bool supports_bgra(QOpenGLContext* ctx) {
    if (!ctx) return false;
    if (!ctx->isOpenGLES()) return true;
    return ctx->hasExtension(QByteArrayLiteral("GL_EXT_texture_format_BGRA8888")) ||
           ctx->hasExtension(QByteArrayLiteral("GL_APPLE_texture_format_BGRA8888"));
}

const char* vertex_shader_source(bool core, bool gles) {
    if (core) {
        return "#version 330 core\n"
               "layout(location = 0) in vec2 pos;\n"
               "layout(location = 1) in vec2 uv;\n"
               "out vec2 v_uv;\n"
               "void main() { v_uv = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";
    }
    if (gles) {
        return "attribute vec2 pos;\n"
               "attribute vec2 uv;\n"
               "varying vec2 v_uv;\n"
               "void main() { v_uv = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";
    }
    return "#version 110\n"
           "attribute vec2 pos;\n"
           "attribute vec2 uv;\n"
           "varying vec2 v_uv;\n"
           "void main() { v_uv = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";
}

const char* fragment_shader_source(bool core, bool gles) {
    if (core) {
        return "#version 330 core\n"
               "uniform sampler2D tex;\n"
               "in vec2 v_uv;\n"
               "out vec4 frag_color;\n"
               "void main() { frag_color = texture(tex, v_uv); }\n";
    }
    if (gles) {
        return "precision mediump float;\n"
               "uniform sampler2D tex;\n"
               "varying vec2 v_uv;\n"
               "void main() { gl_FragColor = texture2D(tex, v_uv); }\n";
    }
    return "#version 110\n"
           "uniform sampler2D tex;\n"
           "varying vec2 v_uv;\n"
           "void main() { gl_FragColor = texture2D(tex, v_uv); }\n";
}

bool has_hardware_render_node() noexcept {
    // Check /dev/dri/renderD* before loading Mesa so VMs avoid ~37 MiB LLVM RSS.
    for (int idx = 128; idx < 136; ++idx) {
        const std::string dev = "/dev/dri/renderD" + std::to_string(idx);
        if (::access(dev.c_str(), R_OK | W_OK) != 0) continue;
        const std::string uevent = "/sys/class/drm/renderD" + std::to_string(idx) + "/device/uevent";
        std::ifstream in(uevent);
        if (!in) continue;
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("DRIVER=", 0) == 0) {
                const std::string_view drv(line.data() + 7, line.size() - 7);
                if (!drv.empty() && drv != "vgem" && drv != "bochs" && drv != "cirrus" &&
                    drv != "qxl" && drv != "simpledrm" && drv != "vkms") {
                    return true;
                }
            }
        }
    }
    return false;
}

void copy_rect_packed(const QImage& img, unsigned x, unsigned y, unsigned w, unsigned h,
                      unsigned char* dst) noexcept {
    const std::size_t row_bytes = static_cast<std::size_t>(w) * 4U;
    if (x == 0 && static_cast<int>(w) == img.width() &&
        img.bytesPerLine() == static_cast<qsizetype>(row_bytes)) {
        std::memcpy(dst, img.constScanLine(static_cast<int>(y)), row_bytes * h);
        return;
    }
    for (unsigned row = 0; row < h; ++row) {
        const auto* src = img.constScanLine(static_cast<int>(y + row)) + static_cast<std::size_t>(x) * 4U;
        std::memcpy(dst + static_cast<std::size_t>(row) * row_bytes, src, row_bytes);
    }
}

}  // namespace

GpuProbe probe_opengl_renderer(bool require_hardware_node) {
    if (require_hardware_node && !has_hardware_render_node()) {
        return {false, false, "cpu"};
    }
    static bool probed = false;
    static GpuProbe cached;
    if (probed) return cached;
    probed = true;

    QOffscreenSurface surface;
    surface.setFormat(QSurfaceFormat::defaultFormat());
    surface.create();
    if (!surface.isValid()) return cached;

    QOpenGLContext ctx;
    if (!ctx.create() || !ctx.makeCurrent(&surface)) return cached;
    if (!supports_bgra(&ctx)) {
        ctx.doneCurrent();
        return cached;
    }

    auto* funcs = ctx.functions();
    const auto* raw = funcs ? funcs->glGetString(GL_RENDERER) : nullptr;
    if (raw) cached.renderer = reinterpret_cast<const char*>(raw);
    cached.available = true;
    cached.hardware = !is_software_renderer(cached.renderer);
    ctx.doneCurrent();
    return cached;
}

GpuCanvas::GpuCanvas(QWidget* parent, bool translucent)
    : QOpenGLWidget(parent), translucent_(translucent) {
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setFocusPolicy(Qt::NoFocus);
    setUpdateBehavior(QOpenGLWidget::NoPartialUpdate);
}

GpuCanvas::~GpuCanvas() {
    if (!gl_ready_) return;
    makeCurrent();
    release_gl();
    doneCurrent();
}

void GpuCanvas::set_frame(const QImage* image, bool full_upload, const std::vector<RegionRect>& regions) {
    image_ = image;
    if (!image_ || image_->isNull()) {
        full_upload_ = false;
        pending_rects_.clear();
    } else if (full_upload || image_->size() != tex_size_) {
        full_upload_ = true;
        pending_rects_.clear();
    } else if (!full_upload_) {
        pending_rects_.insert(pending_rects_.end(), regions.begin(), regions.end());
        if (pending_rects_.size() > 128) {
            full_upload_ = true;
            pending_rects_.clear();
        }
    }
    update();
}

void GpuCanvas::clear_frame() {
    image_ = nullptr;
    full_upload_ = false;
    pending_rects_.clear();
    update();
}

void GpuCanvas::set_overlay_painter(std::function<void(QPainter&)> overlay,
                                    std::function<bool()> is_active) {
    overlay_ = std::move(overlay);
    overlay_active_ = std::move(is_active);
}

void GpuCanvas::set_fallback_handler(std::function<void()> on_fallback) {
    on_fallback_ = std::move(on_fallback);
}

void GpuCanvas::trigger_fallback() {
    if (failed_) return;
    failed_ = true;
    release_gl();
    if (on_fallback_) on_fallback_();
}

void GpuCanvas::wait_slot_fence(unsigned slot) {
    if (!pbo_fences_[slot] || !client_wait_sync_ || !delete_sync_) return;
    (void)client_wait_sync_(pbo_fences_[slot], gl_sync_flush_commands_bit, sync_timeout_ns);
    delete_sync_(pbo_fences_[slot]);
    pbo_fences_[slot] = nullptr;
}

void GpuCanvas::release_gl() {
    if (!gl_ready_) return;
    for (unsigned i = 0; i < pbo_slots; ++i) {
        if (pbo_fences_[i] && delete_sync_) {
            delete_sync_(pbo_fences_[i]);
            pbo_fences_[i] = nullptr;
        }
        if (pbos_[i]) {
            if (pbo_mapped_[i] && unmap_buffer_) {
                glBindBuffer(gl_pixel_unpack_buffer, pbos_[i]);
                (void)unmap_buffer_(gl_pixel_unpack_buffer);
                glBindBuffer(gl_pixel_unpack_buffer, 0);
            }
            glDeleteBuffers(1, &pbos_[i]);
            pbos_[i] = 0;
        }
        pbo_caps_[i] = 0;
        pbo_mapped_[i] = nullptr;
    }
    if (texture_) {
        glDeleteTextures(1, &texture_);
        texture_ = 0;
    }
    if (vbo_) {
        glDeleteBuffers(1, &vbo_);
        vbo_ = 0;
    }
    if (vao_.isCreated()) vao_.destroy();
    program_.reset();
    tex_size_ = {};
    gl_ready_ = false;
}

void GpuCanvas::initializeGL() {
    auto* ctx = QOpenGLContext::currentContext();
    if (!ctx || !supports_bgra(ctx)) {
        trigger_fallback();
        return;
    }
    initializeOpenGLFunctions();
    gles_ = ctx->isOpenGLES();
    core_profile_ = !gles_ && ctx->format().profile() == QSurfaceFormat::CoreProfile;
    pbo_supported_ = !gles_ || ctx->format().majorVersion() >= 3;

    program_ = std::make_unique<QOpenGLShaderProgram>();
    if (!program_->addShaderFromSourceCode(QOpenGLShader::Vertex, vertex_shader_source(core_profile_, gles_)) ||
        !program_->addShaderFromSourceCode(QOpenGLShader::Fragment, fragment_shader_source(core_profile_, gles_))) {
        trigger_fallback();
        return;
    }
    if (!core_profile_) {
        program_->bindAttributeLocation("pos", 0);
        program_->bindAttributeLocation("uv", 1);
    }
    if (!program_->link()) {
        trigger_fallback();
        return;
    }

    static constexpr GLfloat quad[16] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };
    if (core_profile_) {
        vao_.create();
        vao_.bind();
    }
    glGenBuffers(1, &vbo_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    if (core_profile_) {
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                              reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
        vao_.release();
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    glGenTextures(1, &texture_);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);

    if (pbo_supported_) {
        glGenBuffers(static_cast<GLsizei>(pbo_slots), pbos_.data());
        const auto raw_map = ctx->getProcAddress("glMapBufferRange");
        const auto raw_unmap = ctx->getProcAddress("glUnmapBuffer");
        if (raw_map && raw_unmap) {
            std::memcpy(&map_buffer_range_, &raw_map, sizeof(map_buffer_range_));
            std::memcpy(&unmap_buffer_, &raw_unmap, sizeof(unmap_buffer_));
        }
        const auto fmt = ctx->format();
        const bool has_storage_ext = (!gles_ && ((fmt.majorVersion() > 4) ||
            (fmt.majorVersion() == 4 && fmt.minorVersion() >= 4) ||
            ctx->hasExtension(QByteArrayLiteral("GL_ARB_buffer_storage")))) ||
            (gles_ && ctx->hasExtension(QByteArrayLiteral("GL_EXT_buffer_storage")));
        const auto raw_storage = has_storage_ext
            ? ctx->getProcAddress(gles_ ? "glBufferStorageEXT" : "glBufferStorage") : nullptr;
        const auto raw_fence = ctx->getProcAddress("glFenceSync");
        const auto raw_wait = ctx->getProcAddress("glClientWaitSync");
        const auto raw_del = ctx->getProcAddress("glDeleteSync");
        if (raw_storage && raw_fence && raw_wait && raw_del && map_buffer_range_ && unmap_buffer_) {
            std::memcpy(&buffer_storage_, &raw_storage, sizeof(buffer_storage_));
            std::memcpy(&fence_sync_, &raw_fence, sizeof(fence_sync_));
            std::memcpy(&client_wait_sync_, &raw_wait, sizeof(client_wait_sync_));
            std::memcpy(&delete_sync_, &raw_del, sizeof(delete_sync_));
            persistent_pbo_ = true;
        }
    }
    gl_ready_ = true;
    full_upload_ = image_ && !image_->isNull();
}

bool GpuCanvas::ensure_persistent_slot(unsigned slot, std::size_t needed) {
    if (!persistent_pbo_ || needed == 0) return false;
    wait_slot_fence(slot);
    if (pbo_mapped_[slot] && pbo_caps_[slot] >= needed) return true;
    if (pbos_[slot]) {
        if (pbo_mapped_[slot]) {
            glBindBuffer(gl_pixel_unpack_buffer, pbos_[slot]);
            (void)unmap_buffer_(gl_pixel_unpack_buffer);
            glBindBuffer(gl_pixel_unpack_buffer, 0);
            pbo_mapped_[slot] = nullptr;
        }
        glDeleteBuffers(1, &pbos_[slot]);
        pbos_[slot] = 0;
        pbo_caps_[slot] = 0;
    }
    const std::size_t alloc_bytes = std::max<std::size_t>(needed, 262144U);
    glGenBuffers(1, &pbos_[slot]);
    if (!pbos_[slot]) return false;
    glBindBuffer(gl_pixel_unpack_buffer, pbos_[slot]);
    const GLbitfield flags = gl_map_write_bit | gl_map_persistent_bit | gl_map_coherent_bit;
    buffer_storage_(gl_pixel_unpack_buffer, static_cast<GLsizeiptr>(alloc_bytes), nullptr, flags);
    auto* ptr = static_cast<unsigned char*>(
        map_buffer_range_(gl_pixel_unpack_buffer, 0, static_cast<GLsizeiptr>(alloc_bytes), flags));
    glBindBuffer(gl_pixel_unpack_buffer, 0);
    if (!ptr) {
        glDeleteBuffers(1, &pbos_[slot]);
        pbos_[slot] = 0;
        for (unsigned i = 0; i < pbo_slots; ++i) {
            if (pbo_fences_[i] && delete_sync_) {
                delete_sync_(pbo_fences_[i]);
                pbo_fences_[i] = nullptr;
            }
            if (pbo_mapped_[i] && pbos_[i]) {
                glBindBuffer(gl_pixel_unpack_buffer, pbos_[i]);
                (void)unmap_buffer_(gl_pixel_unpack_buffer);
                glBindBuffer(gl_pixel_unpack_buffer, 0);
                pbo_mapped_[i] = nullptr;
            }
            if (pbos_[i]) {
                glDeleteBuffers(1, &pbos_[i]);
                pbos_[i] = 0;
            }
            pbo_caps_[i] = 0;
        }
        persistent_pbo_ = false;
        glGenBuffers(static_cast<GLsizei>(pbo_slots), pbos_.data());
        return false;
    }
    pbo_mapped_[slot] = ptr;
    pbo_caps_[slot] = alloc_bytes;
    return true;
}

bool GpuCanvas::upload_persistent_batch(const QImage& img, const std::vector<RegionRect>& rects, bool full) {
    const unsigned img_w = static_cast<unsigned>(std::max(0, img.width()));
    const unsigned img_h = static_cast<unsigned>(std::max(0, img.height()));
    std::size_t total = 0;
    for (const auto& r : rects) {
        if (!r.width || !r.height || r.x >= img_w || r.y >= img_h ||
            r.width > img_w - r.x || r.height > img_h - r.y) return false;
        total += static_cast<std::size_t>(r.width) * 4U * r.height;
    }
    if (total == 0) return true;
    if (total > 32U * 1024U * 1024U) return false;
    const unsigned slot = pbo_index_;
    if (!ensure_persistent_slot(slot, total)) return false;

    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (!gles_) {
        glPixelStorei(gl_unpack_row_length, 0);
        glPixelStorei(gl_unpack_skip_pixels, 0);
        glPixelStorei(gl_unpack_skip_rows, 0);
    }
    glBindBuffer(gl_pixel_unpack_buffer, pbos_[slot]);
    std::size_t offset = 0;
    for (const auto& r : rects) {
        const std::size_t bytes = static_cast<std::size_t>(r.width) * 4U * r.height;
        copy_rect_packed(img, r.x, r.y, r.width, r.height, pbo_mapped_[slot] + offset);
        const void* pbo_ptr = reinterpret_cast<const void*>(offset);
        if (full && img.size() != tex_size_) {
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(gl_rgba8), static_cast<GLsizei>(r.width),
                         static_cast<GLsizei>(r.height), 0, gl_bgra, GL_UNSIGNED_BYTE, pbo_ptr);
            tex_size_ = img.size();
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(r.x), static_cast<GLint>(r.y),
                            static_cast<GLsizei>(r.width), static_cast<GLsizei>(r.height),
                            gl_bgra, GL_UNSIGNED_BYTE, pbo_ptr);
        }
        offset += bytes;
    }
    glBindBuffer(gl_pixel_unpack_buffer, 0);
    pbo_fences_[slot] = fence_sync_(gl_sync_gpu_commands_complete, 0);
    pbo_index_ = (pbo_index_ + 1U) % pbo_slots;
    return true;
}

void GpuCanvas::upload_rect_fallback(const QImage& img, unsigned x, unsigned y,
                                     unsigned w, unsigned h, bool full) {
    const std::size_t row_bytes = static_cast<std::size_t>(w) * 4U;
    const std::size_t total = row_bytes * h;
    const bool packed_source = (x == 0 && static_cast<int>(w) == img.width() &&
                                img.bytesPerLine() == static_cast<qsizetype>(row_bytes));

    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (!gles_) {
        glPixelStorei(gl_unpack_row_length, 0);
        glPixelStorei(gl_unpack_skip_pixels, 0);
        glPixelStorei(gl_unpack_skip_rows, 0);
    }

    if (pbo_supported_ && pbos_[pbo_index_]) {
        const GLuint pbo = pbos_[pbo_index_];
        glBindBuffer(gl_pixel_unpack_buffer, pbo);
        // Orphan PBO to avoid CPU stalls on in-flight GPU DMA.
        glBufferData(gl_pixel_unpack_buffer, static_cast<GLsizeiptr>(total), nullptr, gl_stream_draw);
        bool mapped_ok = false;
        if (map_buffer_range_ && unmap_buffer_) {
            if (auto* dma = static_cast<unsigned char*>(
                    map_buffer_range_(gl_pixel_unpack_buffer, 0, static_cast<GLsizeiptr>(total),
                                      gl_map_write_bit | gl_map_invalidate_buffer_bit | gl_map_unsynchronized_bit))) {
                copy_rect_packed(img, x, y, w, h, dma);
                mapped_ok = unmap_buffer_(gl_pixel_unpack_buffer) != GL_FALSE;
            }
        }
        if (!mapped_ok) {
            const unsigned char* upload_ptr = img.constBits();
            if (!packed_source) {
                pack_buf_.resize(total);
                copy_rect_packed(img, x, y, w, h, pack_buf_.data());
                upload_ptr = pack_buf_.data();
            }
            glBufferSubData(gl_pixel_unpack_buffer, 0, static_cast<GLsizeiptr>(total), upload_ptr);
        }
        pbo_caps_[pbo_index_] = total;
        if (full && img.size() != tex_size_) {
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(gl_rgba8), static_cast<GLsizei>(w),
                         static_cast<GLsizei>(h), 0, gl_bgra, GL_UNSIGNED_BYTE, nullptr);
            tex_size_ = img.size();
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x), static_cast<GLint>(y),
                            static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                            gl_bgra, GL_UNSIGNED_BYTE, nullptr);
        }
        glBindBuffer(gl_pixel_unpack_buffer, 0);
        pbo_index_ = (pbo_index_ + 1U) % pbo_slots;
        return;
    }

    const unsigned char* upload_ptr = img.constBits();
    if (!packed_source && !gles_ && (img.bytesPerLine() % 4) == 0) {
        glPixelStorei(gl_unpack_row_length, static_cast<GLint>(img.bytesPerLine() / 4));
        upload_ptr = img.constScanLine(static_cast<int>(y)) + static_cast<std::size_t>(x) * 4U;
    } else if (!packed_source) {
        pack_buf_.resize(total);
        copy_rect_packed(img, x, y, w, h, pack_buf_.data());
        upload_ptr = pack_buf_.data();
    }

    if (full && img.size() != tex_size_) {
        glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(gl_rgba8), static_cast<GLsizei>(w),
                     static_cast<GLsizei>(h), 0, gl_bgra, GL_UNSIGNED_BYTE, upload_ptr);
        tex_size_ = img.size();
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x), static_cast<GLint>(y),
                        static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                        gl_bgra, GL_UNSIGNED_BYTE, upload_ptr);
    }
    if (!gles_) glPixelStorei(gl_unpack_row_length, 0);
}

void GpuCanvas::upload_texture() {
    if (!image_ || image_->isNull()) return;
    glBindTexture(GL_TEXTURE_2D, texture_);
    if (full_upload_ || image_->size() != tex_size_) {
        const RegionRect full_rect{0, 0, static_cast<unsigned>(image_->width()),
                                   static_cast<unsigned>(image_->height()), 0};
        if (!persistent_pbo_ || !upload_persistent_batch(*image_, {full_rect}, true)) {
            upload_rect_fallback(*image_, full_rect.x, full_rect.y, full_rect.width, full_rect.height, true);
        }
        full_upload_ = false;
        pending_rects_.clear();
    } else if (!pending_rects_.empty()) {
        if (!persistent_pbo_ || !upload_persistent_batch(*image_, pending_rects_, false)) {
            for (const auto& r : pending_rects_) {
                upload_rect_fallback(*image_, r.x, r.y, r.width, r.height, false);
            }
        }
        pending_rects_.clear();
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

void GpuCanvas::paintGL() {
    if (!gl_ready_ || failed_) return;
    const qreal dpr = std::max<qreal>(1.0, devicePixelRatioF());
    const int fb_w = std::max(1, static_cast<int>(std::lround(width() * dpr)));
    const int fb_h = std::max(1, static_cast<int>(std::lround(height() * dpr)));
    glViewport(0, 0, fb_w, fb_h);
    glClearColor(0.0f, 0.0f, 0.0f, translucent_ ? 0.0f : 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!image_ || image_->isNull()) return;

    upload_texture();

    const QSize src = image_->size();
    const QSize fitted = src.scaled(QSize(fb_w, fb_h), Qt::KeepAspectRatio);
    const int vw = std::max(1, fitted.width());
    const int vh = std::max(1, fitted.height());
    const int vx = (fb_w - vw) / 2;
    const int vy = (fb_h - vh) / 2;
    glViewport(vx, vy, vw, vh);

    const bool integer_scale = src.width() > 0 && src.height() > 0 &&
        vw >= src.width() && vh >= src.height() &&
        (vw % src.width()) == 0 && (vh % src.height()) == 0;
    const GLint filter = (vw == src.width() && vh == src.height()) || integer_scale
        ? GL_NEAREST : GL_LINEAR;

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);

    if (translucent_) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        glDisable(GL_BLEND);
    }

    program_->bind();
    program_->setUniformValue("tex", 0);
    if (core_profile_) {
        vao_.bind();
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        vao_.release();
    } else {
        glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                              reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }
    program_->release();
    glBindTexture(GL_TEXTURE_2D, 0);

    if (overlay_ && (!overlay_active_ || overlay_active_())) {
        QPainter painter(this);
        overlay_(painter);
    }
}

}  // namespace xgshell::client
