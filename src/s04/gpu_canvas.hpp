#pragma once

#include "xgshell/s04/presentation.hpp"

#include <QImage>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>

#include <array>
#include <functional>
#include <string>
#include <vector>

namespace xgshell::s04 {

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
    void set_overlay_painter(std::function<void(QPainter&)> overlay);
    void set_fallback_handler(std::function<void()> on_fallback);
    [[nodiscard]] bool failed() const noexcept { return failed_; }

protected:
    void initializeGL() override;
    void paintGL() override;

private:
    void upload_texture();
    void upload_rect(const QImage& img, unsigned x, unsigned y, unsigned w, unsigned h, bool full);
    void trigger_fallback();
    void release_gl();

    bool translucent_ = false;
    bool gl_ready_ = false;
    bool failed_ = false;
    bool core_profile_ = false;
    bool pbo_supported_ = false;
    bool full_upload_ = false;
    const QImage* image_ = nullptr;
    QSize tex_size_;
    std::vector<RegionRect> pending_rects_;
    std::function<void(QPainter&)> overlay_;
    std::function<void()> on_fallback_;

    GLuint texture_ = 0;
    GLuint vbo_ = 0;
    std::array<GLuint, 2> pbos_{0, 0};
    std::array<std::size_t, 2> pbo_caps_{0, 0};
    unsigned pbo_index_ = 0;
    void* (*map_buffer_range_)(GLenum, GLintptr, GLsizeiptr, GLbitfield) = nullptr;
    GLboolean (*unmap_buffer_)(GLenum) = nullptr;
    std::vector<unsigned char> pack_buf_;
    QOpenGLVertexArrayObject vao_;
    std::unique_ptr<QOpenGLShaderProgram> program_;
};

}  // namespace xgshell::s04
