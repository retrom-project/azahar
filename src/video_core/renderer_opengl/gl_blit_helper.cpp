// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstring>
#include "common/scope_exit.h"
#include "common/settings.h"
#include "video_core/rasterizer_cache/pixel_format.h"
#include "video_core/renderer_opengl/gl_blit_helper.h"
#include "video_core/renderer_opengl/gl_driver.h"
#include "video_core/renderer_opengl/gl_state.h"
#include "video_core/renderer_opengl/gl_texture_runtime.h"

#include "video_core/host_shaders/format_reinterpreter/d24s8_to_rgba8_frag.h"
#include "video_core/host_shaders/format_reinterpreter/rgba4_to_rgb5a1_frag.h"
#include "video_core/host_shaders/full_screen_triangle_vert.h"
#include "video_core/host_shaders/texture_filtering/bicubic_frag.h"
#include "video_core/host_shaders/texture_filtering/mmpx_frag.h"
#include "video_core/host_shaders/texture_filtering/refine_frag.h"
#include "video_core/host_shaders/texture_filtering/scale_force_frag.h"
#include "video_core/host_shaders/texture_filtering/x_gradient_frag.h"
#include "video_core/host_shaders/texture_filtering/xbrz_freescale_frag.h"
#include "video_core/host_shaders/texture_filtering/y_gradient_frag.h"

namespace OpenGL {

using Settings::TextureFilter;
using VideoCore::SurfaceType;

namespace {

struct TempTexture {
    OGLTexture tex;
    OGLFramebuffer fbo;
};

OGLSampler CreateSampler(GLenum filter) {
    OGLSampler sampler;
    sampler.Create();
    glSamplerParameteri(sampler.handle, GL_TEXTURE_MIN_FILTER, filter);
    glSamplerParameteri(sampler.handle, GL_TEXTURE_MAG_FILTER, filter);
    glSamplerParameteri(sampler.handle, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(sampler.handle, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return sampler;
}

#if defined(__EMSCRIPTEN__)
constexpr std::string_view WEBGL2_FULLSCREEN_TRIANGLE_VERT = R"(
uniform vec2 tex_scale;
uniform vec2 tex_offset;
out vec2 tex_coord;

void main() {
    float x = float((gl_VertexID & 1) << 2);
    float y = float((gl_VertexID & 2) << 1);
    gl_Position = vec4(x - 1.0, y - 1.0, 0.0, 1.0);
    tex_coord = (vec2(x, y) * 0.5) * tex_scale + tex_offset;
}
)";

constexpr std::string_view WEBGL2_D24S8_TO_RGBA8_FRAG = R"(
in vec2 tex_coord;
layout(location = 0) out vec4 frag_color;

uniform highp sampler2D depth;

void main() {
    ivec2 tex_size = textureSize(depth, 0);
    ivec2 tex_icoord = clamp(ivec2(tex_coord * vec2(tex_size)), ivec2(0), tex_size - ivec2(1));
    highp uint depth24 =
        uint(clamp(texelFetch(depth, tex_icoord, 0).x, 0.0, 1.0) * 16777215.0 + 0.5);
    highp uvec4 components =
        uvec4(0u, (depth24 >> 16u) & 0xFFu, (depth24 >> 8u) & 0xFFu, depth24 & 0xFFu);
    frag_color = vec4(components) / 255.0;
}
)";

constexpr std::string_view WEBGL2_RGBA4_TO_RGB5A1_FRAG = R"(
in vec2 tex_coord;
layout(location = 0) out vec4 frag_color;

uniform lowp sampler2D source;

void main() {
    ivec2 tex_size = textureSize(source, 0);
    ivec2 tex_icoord = clamp(ivec2(tex_coord * vec2(tex_size)), ivec2(0), tex_size - ivec2(1));
    lowp ivec4 rgba4 = ivec4(texelFetch(source, tex_icoord, 0) * 15.0 + 0.5);
    lowp ivec3 rgb5 = ((rgba4.rgb << ivec3(1, 2, 3)) | (rgba4.gba >> ivec3(3, 2, 1))) & 0x1F;
    frag_color = vec4(vec3(rgb5) / 31.0, float(rgba4.a & 1));
}
)";

OGLProgram CreateWebGL2ReinterpretProgram(std::string_view frag, std::string_view debug_name,
                                          const char* sampler_name, GLint& tex_scale_loc,
                                          GLint& tex_offset_loc) {
    OGLProgram program;
    program.SetDebugName(debug_name);
    program.Create(WEBGL2_FULLSCREEN_TRIANGLE_VERT, frag);
    if (program.handle != 0) {
        const GLuint prev_program = OpenGLState::GetCurState().draw.shader_program;
        glUseProgram(program.handle);
        tex_scale_loc = glGetUniformLocation(program.handle, "tex_scale");
        tex_offset_loc = glGetUniformLocation(program.handle, "tex_offset");
        const GLint sampler_loc = glGetUniformLocation(program.handle, sampler_name);
        if (sampler_loc >= 0) {
            glUniform1i(sampler_loc, 0);
        }
        if (tex_scale_loc >= 0) {
            glUniform2f(tex_scale_loc, 1.f, 1.f);
        }
        if (tex_offset_loc >= 0) {
            glUniform2f(tex_offset_loc, 0.f, 0.f);
        }
        glUseProgram(prev_program);
    }
    return program;
}
#endif

OGLProgram CreateProgram(std::string_view frag, std::string_view debug_name) {
#if defined(__EMSCRIPTEN__)
    (void)frag;
    (void)debug_name;
    return OGLProgram{};
#else
    OGLProgram program;
    program.SetDebugName(debug_name);
    program.Create(HostShaders::FULL_SCREEN_TRIANGLE_VERT, frag);
    glProgramUniform2f(program.handle, 0, 1.f, 1.f);
    glProgramUniform2f(program.handle, 1, 0.f, 0.f);
    return program;
#endif
}

} // Anonymous namespace

BlitHelper::BlitHelper(const Driver& driver_)
    : driver{driver_}, linear_sampler{CreateSampler(GL_LINEAR)},
      nearest_sampler{CreateSampler(GL_NEAREST)},
      bicubic_program{CreateProgram(HostShaders::BICUBIC_FRAG, "BICUBIC_FRAG")},
      scale_force_program{CreateProgram(HostShaders::SCALE_FORCE_FRAG, "SCALE_FORCE_FRAG")},
      xbrz_program{CreateProgram(HostShaders::XBRZ_FREESCALE_FRAG, "XBRZ_FREESCALE_FRAG")},
      mmpx_program{CreateProgram(HostShaders::MMPX_FRAG, "MMPX_FRAG")},
      gradient_x_program{CreateProgram(HostShaders::X_GRADIENT_FRAG, "X_GRADIENT_FRAG")},
      gradient_y_program{CreateProgram(HostShaders::Y_GRADIENT_FRAG, "Y_GRADIENT_FRAG")},
      refine_program{CreateProgram(HostShaders::REFINE_FRAG, "REFINE_FRAG")},
#if defined(__EMSCRIPTEN__)
      d24s8_to_rgba8{CreateWebGL2ReinterpretProgram(WEBGL2_D24S8_TO_RGBA8_FRAG,
                                                    "WEBGL2_D24S8_TO_RGBA8_FRAG", "depth",
                                                    d24s8_tex_scale_loc, d24s8_tex_offset_loc)},
      rgba4_to_rgb5a1{CreateWebGL2ReinterpretProgram(WEBGL2_RGBA4_TO_RGB5A1_FRAG,
                                                     "WEBGL2_RGBA4_TO_RGB5A1_FRAG", "source",
                                                     rgba4_tex_scale_loc, rgba4_tex_offset_loc)} {
#else
      d24s8_to_rgba8{CreateProgram(HostShaders::D24S8_TO_RGBA8_FRAG, "D24S8_TO_RGBA8_FRAG")},
      rgba4_to_rgb5a1{CreateProgram(HostShaders::RGBA4_TO_RGB5A1_FRAG, "RGBA4_TO_RGB5A1_FRAG")} {
#endif
    vao.Create();
    draw_fbo.Create();
    state.draw.vertex_array = vao.handle;
    state.blend.enabled = false;
    for (u32 i = 0; i < 3; i++) {
        state.texture_units[i].sampler = i == 2 ? nearest_sampler.handle : linear_sampler.handle;
    }
#if !defined(__EMSCRIPTEN__)
    if (driver.IsOpenGLES()) {
        LOG_INFO(Render_OpenGL,
                 "Texture views are unsupported, reinterpretation will do intermediate copy");
        temp_tex.Create();
        use_texture_view = false;
    }
#else
    use_texture_view = false;
#endif
}

BlitHelper::~BlitHelper() = default;

bool BlitHelper::ConvertDS24S8ToRGBA8(Surface& source, Surface& dest,
                                      const VideoCore::TextureCopy& copy) {
#if defined(__EMSCRIPTEN__)
    if (d24s8_to_rgba8.handle == 0) {
        return false;
    }
    OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    // WebGL2 does not support glCopyImageSubData or GL_DEPTH_STENCIL_TEXTURE_MODE, so sample
    // the 24-bit depth channel directly with nearest filtering and pack GBA (stencil = 0).
    state.texture_units[0].texture_2d = source.Handle();
    state.texture_units[0].sampler = nearest_sampler.handle;

    const Common::Rectangle src_rect{copy.src_offset.x, copy.src_offset.y + copy.extent.height,
                                     copy.src_offset.x + copy.extent.width, copy.src_offset.y};
    const Common::Rectangle dst_rect{copy.dst_offset.x, copy.dst_offset.y + copy.extent.height,
                                     copy.dst_offset.x + copy.extent.width, copy.dst_offset.y};
    const auto src_extent = source.RealExtent();

    state.draw.draw_framebuffer = draw_fbo.handle;
    state.draw.shader_program = d24s8_to_rgba8.handle;
    state.viewport.x = dst_rect.left;
    state.viewport.y = dst_rect.bottom;
    state.viewport.width = dst_rect.GetWidth();
    state.viewport.height = dst_rect.GetHeight();
    state.Apply();

    if (d24s8_tex_scale_loc >= 0) {
        glUniform2f(d24s8_tex_scale_loc,
                    static_cast<float>(src_rect.right - src_rect.left) /
                        static_cast<float>(src_extent.width),
                    static_cast<float>(src_rect.top - src_rect.bottom) /
                        static_cast<float>(src_extent.height));
    }
    if (d24s8_tex_offset_loc >= 0) {
        glUniform2f(d24s8_tex_offset_loc,
                    static_cast<float>(src_rect.left) / static_cast<float>(src_extent.width),
                    static_cast<float>(src_rect.bottom) / static_cast<float>(src_extent.height));
    }

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dest.Handle(),
                           copy.dst_level);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);

    state.texture_units[0].texture_2d = 0;
    state.texture_units[0].sampler = linear_sampler.handle;
    return true;
#else
    OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    state.texture_units[0].texture_2d = source.Handle();
    state.texture_units[0].sampler = 0;
    state.texture_units[1].sampler = 0;

    if (use_texture_view) {
        temp_tex.Create();
        glActiveTexture(GL_TEXTURE1);
        glTextureView(temp_tex.handle, GL_TEXTURE_2D, source.Handle(), GL_DEPTH24_STENCIL8, 0, 1, 0,
                      1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    } else if (copy.extent.width > temp_extent.width || copy.extent.height > temp_extent.height) {
        temp_extent = copy.extent;
        temp_tex.Release();
        temp_tex.Create();
        state.texture_units[1].texture_2d = temp_tex.handle;
        state.Apply();
        glActiveTexture(GL_TEXTURE1);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, temp_extent.width,
                       temp_extent.height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    }
    state.texture_units[1].texture_2d = temp_tex.handle;
    state.Apply();

    glActiveTexture(GL_TEXTURE1);
    if (!use_texture_view) {
        glCopyImageSubData(source.Handle(), GL_TEXTURE_2D, 0, copy.src_offset.x, copy.src_offset.y,
                           0, temp_tex.handle, GL_TEXTURE_2D, 0, copy.src_offset.x,
                           copy.src_offset.y, 0, copy.extent.width, copy.extent.height, 1);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);

    const Common::Rectangle src_rect{copy.src_offset.x, copy.src_offset.y + copy.extent.height,
                                     copy.src_offset.x + copy.extent.width, copy.src_offset.x};
    const Common::Rectangle dst_rect{copy.dst_offset.x, copy.dst_offset.y + copy.extent.height,
                                     copy.dst_offset.x + copy.extent.width, copy.dst_offset.x};
    SetParams(d24s8_to_rgba8, source.RealExtent(), src_rect);
    Draw(d24s8_to_rgba8, dest.Handle(), draw_fbo.handle, 0, dst_rect);

    if (use_texture_view) {
        temp_tex.Release();
    }

    // Restore the sampler handles
    state.texture_units[0].sampler = linear_sampler.handle;
    state.texture_units[1].sampler = linear_sampler.handle;

    return true;
#endif
}

bool BlitHelper::ConvertRGBA4ToRGB5A1(Surface& source, Surface& dest,
                                      const VideoCore::TextureCopy& copy) {
#if defined(__EMSCRIPTEN__)
    if (rgba4_to_rgb5a1.handle == 0) {
        return false;
    }
    OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    state.texture_units[0].texture_2d = source.Handle();
    state.texture_units[0].sampler = nearest_sampler.handle;

    const Common::Rectangle src_rect{copy.src_offset.x, copy.src_offset.y + copy.extent.height,
                                     copy.src_offset.x + copy.extent.width, copy.src_offset.y};
    const Common::Rectangle dst_rect{copy.dst_offset.x, copy.dst_offset.y + copy.extent.height,
                                     copy.dst_offset.x + copy.extent.width, copy.dst_offset.y};
    const auto src_extent = source.RealExtent();

    state.draw.draw_framebuffer = draw_fbo.handle;
    state.draw.shader_program = rgba4_to_rgb5a1.handle;
    state.viewport.x = dst_rect.left;
    state.viewport.y = dst_rect.bottom;
    state.viewport.width = dst_rect.GetWidth();
    state.viewport.height = dst_rect.GetHeight();
    state.Apply();

    if (rgba4_tex_scale_loc >= 0) {
        glUniform2f(rgba4_tex_scale_loc,
                    static_cast<float>(src_rect.right - src_rect.left) /
                        static_cast<float>(src_extent.width),
                    static_cast<float>(src_rect.top - src_rect.bottom) /
                        static_cast<float>(src_extent.height));
    }
    if (rgba4_tex_offset_loc >= 0) {
        glUniform2f(rgba4_tex_offset_loc,
                    static_cast<float>(src_rect.left) / static_cast<float>(src_extent.width),
                    static_cast<float>(src_rect.bottom) / static_cast<float>(src_extent.height));
    }

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dest.Handle(),
                           copy.dst_level);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);

    state.texture_units[0].texture_2d = 0;
    state.texture_units[0].sampler = linear_sampler.handle;
    return true;
#else
    OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    state.texture_units[0].texture_2d = source.Handle();

    const Common::Rectangle src_rect{copy.src_offset.x, copy.src_offset.y + copy.extent.height,
                                     copy.src_offset.x + copy.extent.width, copy.src_offset.x};
    const Common::Rectangle dst_rect{copy.dst_offset.x, copy.dst_offset.y + copy.extent.height,
                                     copy.dst_offset.x + copy.extent.width, copy.dst_offset.x};
    SetParams(rgba4_to_rgb5a1, source.RealExtent(), src_rect);
    Draw(rgba4_to_rgb5a1, dest.Handle(), draw_fbo.handle, 0, dst_rect);

    return true;
#endif
}

#if defined(__EMSCRIPTEN__)
bool BlitHelper::DownloadDepthToStaging(Surface& source,
                                        const VideoCore::BufferTextureCopy& download,
                                        std::span<u8> staging) {
    if (d24s8_to_rgba8.handle == 0) {
        return false;
    }

    const u32 width = download.texture_rect.GetWidth();
    const u32 height = download.texture_rect.GetHeight();
    if (width == 0 || height == 0) {
        return true;
    }

    const std::size_t pixel_count =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    const std::size_t dst_bpp = source.pixel_format == VideoCore::PixelFormat::D16 ? 2 : 4;
    if (staging.size() < pixel_count * dst_bpp) {
        return false;
    }

    OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    if (!download_rgba_tex.handle || width > download_rgba_extent.width ||
        height > download_rgba_extent.height) {
        download_rgba_extent.width = std::max(download_rgba_extent.width, width);
        download_rgba_extent.height = std::max(download_rgba_extent.height, height);
        download_rgba_tex.Release();
        download_rgba_tex.Create();
        glActiveTexture(GL_TEXTURE15);
        glBindTexture(GL_TEXTURE_2D, download_rgba_tex.handle);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, download_rgba_extent.width,
                       download_rgba_extent.height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
    }

    // Surface::Download already downscaled res_scale != 1 surfaces into Handle(0).
    state.texture_units[0].texture_2d = source.Handle(0);
    state.texture_units[0].sampler = nearest_sampler.handle;

    const auto src_extent = source.RealExtent(false);
    const auto& src_rect = download.texture_rect;

    state.scissor.enabled = false;
    state.draw.draw_framebuffer = draw_fbo.handle;
    state.draw.read_framebuffer = draw_fbo.handle;
    state.draw.shader_program = d24s8_to_rgba8.handle;
    state.viewport.x = 0;
    state.viewport.y = 0;
    state.viewport.width = width;
    state.viewport.height = height;
    state.Apply();

    if (d24s8_tex_scale_loc >= 0) {
        glUniform2f(d24s8_tex_scale_loc,
                    static_cast<float>(src_rect.right - src_rect.left) /
                        static_cast<float>(src_extent.width),
                    static_cast<float>(src_rect.top - src_rect.bottom) /
                        static_cast<float>(src_extent.height));
    }
    if (d24s8_tex_offset_loc >= 0) {
        glUniform2f(d24s8_tex_offset_loc,
                    static_cast<float>(src_rect.left) / static_cast<float>(src_extent.width),
                    static_cast<float>(src_rect.bottom) / static_cast<float>(src_extent.height));
    }

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           download_rgba_tex.handle, 0);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    download_rgba_buffer.resize(pixel_count * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, download_rgba_buffer.data());

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);

    state.draw.read_framebuffer = 0;
    state.texture_units[0].texture_2d = 0;
    state.texture_units[0].sampler = linear_sampler.handle;

    const u8* rgba = download_rgba_buffer.data();
    switch (source.pixel_format) {
    case VideoCore::PixelFormat::D24S8:
        for (std::size_t i = 0; i < pixel_count; ++i) {
            const u32 depth24 = (static_cast<u32>(rgba[i * 4 + 1]) << 16) |
                                (static_cast<u32>(rgba[i * 4 + 2]) << 8) |
                                static_cast<u32>(rgba[i * 4 + 3]);
            const u32 packed = (depth24 << 8) | static_cast<u32>(rgba[i * 4 + 0]);
            std::memcpy(staging.data() + i * 4, &packed, sizeof(packed));
        }
        return true;
    case VideoCore::PixelFormat::D24:
        for (std::size_t i = 0; i < pixel_count; ++i) {
            const u32 depth24 = (static_cast<u32>(rgba[i * 4 + 1]) << 16) |
                                (static_cast<u32>(rgba[i * 4 + 2]) << 8) |
                                static_cast<u32>(rgba[i * 4 + 3]);
            std::memcpy(staging.data() + i * 4, &depth24, sizeof(depth24));
        }
        return true;
    case VideoCore::PixelFormat::D16:
        for (std::size_t i = 0; i < pixel_count; ++i) {
            const u32 depth24 = (static_cast<u32>(rgba[i * 4 + 1]) << 16) |
                                (static_cast<u32>(rgba[i * 4 + 2]) << 8) |
                                static_cast<u32>(rgba[i * 4 + 3]);
            const u16 depth16 =
                static_cast<u16>((static_cast<u64>(depth24) * 65535u + 8388607u) / 16777215u);
            std::memcpy(staging.data() + i * 2, &depth16, sizeof(depth16));
        }
        return true;
    default:
        return false;
    }
}
#endif

bool BlitHelper::Filter(Surface& surface, const VideoCore::TextureBlit& blit) {
#if defined(__EMSCRIPTEN__)
    (void)surface;
    (void)blit;
    return false;
#else
    const auto filter = Settings::values.texture_filter.GetValue();
    const bool is_depth =
        surface.type == SurfaceType::Depth || surface.type == SurfaceType::DepthStencil;
    if (filter == Settings::TextureFilter::NoFilter || is_depth) {
        return false;
    }
    if (blit.src_level != 0) {
        return true;
    }

    switch (filter) {
    case TextureFilter::Anime4K:
        FilterAnime4K(surface, blit);
        break;
    case TextureFilter::Bicubic:
        FilterBicubic(surface, blit);
        break;
    case TextureFilter::ScaleForce:
        FilterScaleForce(surface, blit);
        break;
    case TextureFilter::xBRZ:
        FilterXbrz(surface, blit);
        break;
    case TextureFilter::MMPX:
        FilterMMPX(surface, blit);
        break;
    default:
        LOG_ERROR(Render_OpenGL, "Unknown texture filter {}", filter);
    }

    return true;
#endif
}

void BlitHelper::FilterAnime4K(Surface& surface, const VideoCore::TextureBlit& blit) {
    static constexpr u8 internal_scale_factor = 2;

    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    const auto& tuple = surface.Tuple();
    const u32 src_width = blit.src_rect.GetWidth();
    const u32 src_height = blit.src_rect.GetHeight();
    const auto temp_rect{blit.src_rect * internal_scale_factor};

    const auto setup_temp_tex = [&](GLint internal_format, GLint format, u32 width, u32 height) {
        TempTexture texture;
        texture.fbo.Create();
        texture.tex.Create();
        state.texture_units[1].texture_2d = texture.tex.handle;
        state.draw.draw_framebuffer = texture.fbo.handle;
        state.Apply();
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, texture.tex.handle);
        glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, width, height);
        return texture;
    };

    // Create intermediate textures
    auto SRC = setup_temp_tex(tuple.internal_format, tuple.format, src_width, src_height);
    auto XY = setup_temp_tex(GL_RG16F, GL_RG, temp_rect.GetWidth(), temp_rect.GetHeight());
    auto LUMAD = setup_temp_tex(GL_R16F, GL_RED, temp_rect.GetWidth(), temp_rect.GetHeight());

    // Copy to SRC
    glCopyImageSubData(surface.Handle(0), GL_TEXTURE_2D, 0, blit.src_rect.left,
                       blit.src_rect.bottom, 0, SRC.tex.handle, GL_TEXTURE_2D, 0, 0, 0, 0,
                       src_width, src_height, 1);

    state.texture_units[0].texture_2d = SRC.tex.handle;
    state.texture_units[1].texture_2d = LUMAD.tex.handle;
    state.texture_units[2].texture_2d = XY.tex.handle;

    // gradient x pass
    Draw(gradient_x_program, XY.tex.handle, XY.fbo.handle, 0, temp_rect);

    // gradient y pass
    Draw(gradient_y_program, LUMAD.tex.handle, LUMAD.fbo.handle, 0, temp_rect);

    // refine pass
    Draw(refine_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);

    // These will have handles from the previous texture that was filtered, reset them to avoid
    // binding invalid textures.
    state.texture_units[0].texture_2d = 0;
    state.texture_units[1].texture_2d = 0;
    state.texture_units[2].texture_2d = 0;
    state.Apply();
}

void BlitHelper::FilterBicubic(Surface& surface, const VideoCore::TextureBlit& blit) {
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });
    state.texture_units[0].texture_2d = surface.Handle(0);
    SetParams(bicubic_program, surface.RealExtent(false), blit.src_rect);
    Draw(bicubic_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);
}

void BlitHelper::FilterScaleForce(Surface& surface, const VideoCore::TextureBlit& blit) {
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });
    state.texture_units[0].texture_2d = surface.Handle(0);
    SetParams(scale_force_program, surface.RealExtent(false), blit.src_rect);
    Draw(scale_force_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);
}

void BlitHelper::FilterXbrz(Surface& surface, const VideoCore::TextureBlit& blit) {
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });
    state.texture_units[0].texture_2d = surface.Handle(0);
    glProgramUniform1f(xbrz_program.handle, 2, static_cast<GLfloat>(surface.res_scale));
    SetParams(xbrz_program, surface.RealExtent(false), blit.src_rect);
    Draw(xbrz_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);
}

void BlitHelper::FilterMMPX(Surface& surface, const VideoCore::TextureBlit& blit) {
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });
    state.texture_units[0].texture_2d = surface.Handle(0);
    SetParams(mmpx_program, surface.RealExtent(false), blit.src_rect);
    Draw(mmpx_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);
}

void BlitHelper::SetParams(OGLProgram& program, const VideoCore::Extent& src_extent,
                           Common::Rectangle<u32> src_rect) {
    glProgramUniform2f(
        program.handle, 0,
        static_cast<float>(src_rect.right - src_rect.left) / static_cast<float>(src_extent.width),
        static_cast<float>(src_rect.top - src_rect.bottom) / static_cast<float>(src_extent.height));
    glProgramUniform2f(program.handle, 1,
                       static_cast<float>(src_rect.left) / static_cast<float>(src_extent.width),
                       static_cast<float>(src_rect.bottom) / static_cast<float>(src_extent.height));
}

void BlitHelper::Draw(OGLProgram& program, GLuint dst_tex, GLuint dst_fbo, u32 dst_level,
                      Common::Rectangle<u32> dst_rect) {
    state.draw.draw_framebuffer = dst_fbo;
    state.draw.shader_program = program.handle;
    state.viewport.x = dst_rect.left;
    state.viewport.y = dst_rect.bottom;
    state.viewport.width = dst_rect.GetWidth();
    state.viewport.height = dst_rect.GetHeight();
    state.Apply();

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex,
                           dst_level);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);

    glDrawArrays(GL_TRIANGLES, 0, 3);
}

} // namespace OpenGL
