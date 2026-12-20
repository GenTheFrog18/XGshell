#include "s04/gpu_canvas.hpp"

#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QPainter>
#include <QSurfaceFormat>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <utility>

namespace xgshell::s04 {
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

void GpuCanvas::set_overlay_painter(std::function<void(QPainter&)> overlay) {
    overlay_ = std::move(overlay);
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

void GpuCanvas::release_gl() {
    if (!gl_ready_) return;
    if (texture_) {
        glDeleteTextures(1, &texture_);
        texture_ = 0;
    }
    if (vbo_) {
        glDeleteBuffers(1, &vbo_);
        vbo_ = 0;
    }
    if (pbos_[0] || pbos_[1]) {
        glDeleteBuffers(2, pbos_.data());
        pbos_ = {0, 0};
        pbo_caps_ = {0, 0};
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
    const bool gles = ctx->isOpenGLES();
    core_profile_ = !gles && ctx->format().profile() == QSurfaceFormat::CoreProfile;
    pbo_supported_ = !gles || ctx->format().majorVersion() >= 3;

    program_ = std::make_unique<QOpenGLShaderProgram>();
    if (!program_->addShaderFromSourceCode(QOpenGLShader::Vertex, vertex_shader_source(core_profile_, gles)) ||
        !program_->addShaderFromSourceCode(QOpenGLShader::Fragment, fragment_shader_source(core_profile_, gles))) {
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
        glGenBuffers(2, pbos_.data());
        const auto raw_map = ctx->getProcAddress("glMapBufferRange");
        const auto raw_unmap = ctx->getProcAddress("glUnmapBuffer");
        if (raw_map && raw_unmap) {
            std::memcpy(&map_buffer_range_, &raw_map, sizeof(map_buffer_range_));
            std::memcpy(&unmap_buffer_, &raw_unmap, sizeof(unmap_buffer_));
        }
    }
    gl_ready_ = true;
    full_upload_ = image_ && !image_->isNull();
}

void GpuCanvas::upload_rect(const QImage& img, unsigned x, unsigned y, unsigned w, unsigned h, bool full) {
    const std::size_t row_bytes = static_cast<std::size_t>(w) * 4U;
    const std::size_t total = row_bytes * h;
    const bool packed_source = (x == 0 && static_cast<int>(w) == img.width() &&
                                img.bytesPerLine() == static_cast<qsizetype>(row_bytes));

    const unsigned char* upload_ptr = img.constBits();
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (!QOpenGLContext::currentContext()->isOpenGLES()) {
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
        if (!packed_source && map_buffer_range_ && unmap_buffer_) {
            if (auto* dma = static_cast<unsigned char*>(
                    map_buffer_range_(gl_pixel_unpack_buffer, 0, static_cast<GLsizeiptr>(total),
                                      gl_map_write_bit | gl_map_invalidate_buffer_bit))) {
                for (unsigned row = 0; row < h; ++row) {
                    const auto* src = img.constScanLine(static_cast<int>(y + row)) +
                                      static_cast<std::size_t>(x) * 4U;
                    std::memcpy(dma + static_cast<std::size_t>(row) * row_bytes, src, row_bytes);
                }
                mapped_ok = unmap_buffer_(gl_pixel_unpack_buffer) != GL_FALSE;
            }
        }
        if (!mapped_ok) {
            if (!packed_source) {
                pack_buf_.resize(total);
                for (unsigned row = 0; row < h; ++row) {
                    const auto* src = img.constScanLine(static_cast<int>(y + row)) +
                                      static_cast<std::size_t>(x) * 4U;
                    std::memcpy(pack_buf_.data() + static_cast<std::size_t>(row) * row_bytes, src, row_bytes);
                }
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
        pbo_index_ = (pbo_index_ + 1U) & 1U;
        return;
    }

    if (!packed_source) {
        pack_buf_.resize(total);
        for (unsigned row = 0; row < h; ++row) {
            const auto* src = img.constScanLine(static_cast<int>(y + row)) + static_cast<std::size_t>(x) * 4U;
            std::memcpy(pack_buf_.data() + static_cast<std::size_t>(row) * row_bytes, src, row_bytes);
        }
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
}

void GpuCanvas::upload_texture() {
    if (!image_ || image_->isNull()) return;
    glBindTexture(GL_TEXTURE_2D, texture_);
    if (full_upload_ || image_->size() != tex_size_) {
        upload_rect(*image_, 0, 0, static_cast<unsigned>(image_->width()),
                    static_cast<unsigned>(image_->height()), true);
        full_upload_ = false;
        pending_rects_.clear();
    } else if (!pending_rects_.empty()) {
        for (const auto& r : pending_rects_) {
            upload_rect(*image_, r.x, r.y, r.width, r.height, false);
        }
        pending_rects_.clear();
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

void GpuCanvas::paintGL() {
    if (!gl_ready_ || failed_) return;
    const qreal dpr = devicePixelRatioF();
    const int fb_w = std::max(1, static_cast<int>(width() * dpr));
    const int fb_h = std::max(1, static_cast<int>(height() * dpr));
    glViewport(0, 0, fb_w, fb_h);
    glClearColor(0.0f, 0.0f, 0.0f, translucent_ ? 0.0f : 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!image_ || image_->isNull()) return;

    upload_texture();

    const QSize src = image_->size();
    const QSize fitted = src.scaled(size(), Qt::KeepAspectRatio);
    const int vx = static_cast<int>(((width() - fitted.width()) / 2) * dpr);
    const int vw = std::max(1, static_cast<int>(fitted.width() * dpr));
    const int vh = std::max(1, static_cast<int>(fitted.height() * dpr));
    const int vy = fb_h - static_cast<int>(((height() - fitted.height()) / 2) * dpr) - vh;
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

    if (overlay_) {
        QPainter painter(this);
        overlay_(painter);
    }
}

}  // namespace xgshell::s04
