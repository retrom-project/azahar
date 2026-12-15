// Copyright 2023 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "common/math_util.h"
#if defined(__EMSCRIPTEN__)
#include <span>
#include <vector>
#endif
#include "video_core/rasterizer_cache/utils.h"
#include "video_core/renderer_opengl/gl_resource_manager.h"
#include "video_core/renderer_opengl/gl_state.h"

namespace VideoCore {
struct BufferTextureCopy;
struct Extent;
struct TextureBlit;
struct TextureCopy;
} // namespace VideoCore

namespace OpenGL {

class Driver;
class Surface;

class BlitHelper {
public:
    explicit BlitHelper(const Driver& driver);
    ~BlitHelper();

    bool Filter(Surface& surface, const VideoCore::TextureBlit& blit);

    bool ConvertDS24S8ToRGBA8(Surface& source, Surface& dest, const VideoCore::TextureCopy& copy);

    bool ConvertRGBA4ToRGB5A1(Surface& source, Surface& dest, const VideoCore::TextureCopy& copy);

#if defined(__EMSCRIPTEN__)
    /// Reads a depth/depth-stencil surface into staging using a WebGL2 RGBA8 shader pass,
    /// avoiding glReadPixels(GL_DEPTH_STENCIL / GL_DEPTH_COMPONENT) which WebGL2 forbids.
    bool DownloadDepthToStaging(Surface& source, const VideoCore::BufferTextureCopy& download,
                                std::span<u8> staging);
#endif

private:
    void FilterAnime4K(Surface& surface, const VideoCore::TextureBlit& blit);
    void FilterBicubic(Surface& surface, const VideoCore::TextureBlit& blit);
    void FilterScaleForce(Surface& surface, const VideoCore::TextureBlit& blit);
    void FilterXbrz(Surface& surface, const VideoCore::TextureBlit& blit);
    void FilterMMPX(Surface& surface, const VideoCore::TextureBlit& blit);

    void SetParams(OGLProgram& program, const VideoCore::Extent& src_extent,
                   Common::Rectangle<u32> src_rect);
    void Draw(OGLProgram& program, GLuint dst_tex, GLuint dst_fbo, u32 dst_level,
              Common::Rectangle<u32> dst_rect);

private:
    const Driver& driver;
    OGLVertexArray vao;
    OpenGLState state;
    OGLFramebuffer draw_fbo;
    OGLSampler linear_sampler;
    OGLSampler nearest_sampler;

    OGLProgram bicubic_program;
    OGLProgram scale_force_program;
    OGLProgram xbrz_program;
    OGLProgram mmpx_program;
    OGLProgram gradient_x_program;
    OGLProgram gradient_y_program;
    OGLProgram refine_program;
    OGLProgram d24s8_to_rgba8;
    OGLProgram rgba4_to_rgb5a1;

#if defined(__EMSCRIPTEN__)
    GLint d24s8_tex_scale_loc{-1};
    GLint d24s8_tex_offset_loc{-1};
    GLint rgba4_tex_scale_loc{-1};
    GLint rgba4_tex_offset_loc{-1};
    OGLTexture download_rgba_tex;
    VideoCore::Extent download_rgba_extent{};
    std::vector<u8> download_rgba_buffer;
#endif

    OGLTexture temp_tex;
    VideoCore::Extent temp_extent{};
    bool use_texture_view{true};
};

} // namespace OpenGL
