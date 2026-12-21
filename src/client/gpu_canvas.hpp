#pragma once

#include "xgshell/client/presentation.hpp"

#include <QImage>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace xgshell::client {

struct GpuProbe {
    bool available = false;
    bool hardware = false;
    std::string renderer;
};

[[nodiscard]] GpuProbe probe_opengl_renderer(bool require_hardware_node = true);

class GpuCanvas final : public QOpenGLWidget, protected QOpenGLFunctions {
public:
    explicit GpuCanvas(QWidget* parent, bool translucent);
    ~GpuCanvas() override;

    void set_frame(const QImage* image, bool full_upload, const std::vector<RegionRect>& regions);
    void clear_frame();
    void set_overlay_painter(std::function<void(QPainter&)> overlay,
                             std::function<bool()> is_active = {});
    void set_fallback_handler(std::function<void()> on_fallback);
    [[nodiscard]] bool failed() const noexcept { return failed_; }

protected:
    void initializeGL() override;
    void paintGL() override;

private:
    static constexpr unsigned pbo_slots = 3;

    void upload_texture();
    bool upload_persistent_batch(const QImage& img, const std::vector<RegionRect>& rects, bool full);
    bool ensure_persistent_slot(unsigned slot, std::size_t needed);
    void wait_slot_fence(unsigned slot);
    void upload_rect_fallback(const QImage& img, unsigned x, unsigned y, unsigned w, unsigned h, bool full);
    void trigger_fallback();
    void release_gl();

    bool translucent_ = false;
    bool gl_ready_ = false;
    bool failed_ = false;
    bool core_profile_ = false;
    bool gles_ = false;
    bool pbo_supported_ = false;
    bool persistent_pbo_ = false;
    bool full_upload_ = false;
    const QImage* image_ = nullptr;
    QSize tex_size_;
    std::vector<RegionRect> pending_rects_;
    std::function<void(QPainter&)> overlay_;
    std::function<bool()> overlay_active_;
    std::function<void()> on_fallback_;

    GLuint texture_ = 0;
    GLuint vbo_ = 0;
    std::array<GLuint, pbo_slots> pbos_{0, 0, 0};
    std::array<std::size_t, pbo_slots> pbo_caps_{0, 0, 0};
    std::array<unsigned char*, pbo_slots> pbo_mapped_{nullptr, nullptr, nullptr};
    std::array<void*, pbo_slots> pbo_fences_{nullptr, nullptr, nullptr};
    unsigned pbo_index_ = 0;
    void* (*map_buffer_range_)(GLenum, GLintptr, GLsizeiptr, GLbitfield) = nullptr;
    GLboolean (*unmap_buffer_)(GLenum) = nullptr;
    void (*buffer_storage_)(GLenum, GLsizeiptr, const void*, GLbitfield) = nullptr;
    void* (*fence_sync_)(GLenum, GLbitfield) = nullptr;
    GLenum (*client_wait_sync_)(void*, GLbitfield, std::uint64_t) = nullptr;
    void (*delete_sync_)(void*) = nullptr;
    std::vector<unsigned char> pack_buf_;
    QOpenGLVertexArrayObject vao_;
    std::unique_ptr<QOpenGLShaderProgram> program_;
};

}  // namespace xgshell::client
