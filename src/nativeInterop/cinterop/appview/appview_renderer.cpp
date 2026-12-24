#include "appview_internal.h"

namespace appview_internal {

static struct wl_buffer_interface g_dmaBufferImpl{};
static struct zwp_linux_dmabuf_v1_interface g_dmabufImpl{};
static struct zwp_linux_buffer_params_v1_interface g_dmaParamsImpl{};

static GLuint compileShader(GLenum type, const char* source, std::string* error) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint length = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
        std::string log(std::max(1, length), '\0');
        glGetShaderInfoLog(shader, length, nullptr, log.data());
        if (error) *error = log;
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool initializeRenderer(AppView* view) {
    if (view->renderer.initialized) return true;
    static constexpr const char* kVertex = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPosition;
layout(location = 1) in vec2 aTexCoord;
out vec2 vTexCoord;
void main() {
    gl_Position = vec4(aPosition, 0.0, 1.0);
    vTexCoord = aTexCoord;
}
)GLSL";
    static constexpr const char* kFragment = R"GLSL(
#version 330 core
in vec2 vTexCoord;
out vec4 outColor;
uniform sampler2D uTexture;
void main() {
    outColor = texture(uTexture, vTexCoord);
}
)GLSL";

    std::string error;
    GLuint vs = compileShader(GL_VERTEX_SHADER, kVertex, &error);
    if (!vs) {
        setError(view, "OpenGL vertex shader failed: " + error);
        return false;
    }
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragment, &error);
    if (!fs) {
        glDeleteShader(vs);
        setError(view, "OpenGL fragment shader failed: " + error);
        return false;
    }

    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint length = 0;
        glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
        std::string log(std::max(1, length), '\0');
        glGetProgramInfoLog(program, length, nullptr, log.data());
        glDeleteProgram(program);
        setError(view, "OpenGL program link failed: " + log);
        return false;
    }

    glGenVertexArrays(1, &view->renderer.vao);
    glGenBuffers(1, &view->renderer.vbo);
    glBindVertexArray(view->renderer.vao);
    glBindBuffer(GL_ARRAY_BUFFER, view->renderer.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(float) * 16, nullptr, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(float) * 4, nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(float) * 4,
                          reinterpret_cast<void*>(sizeof(float) * 2));
    glBindVertexArray(0);

    view->renderer.program = program;
    view->renderer.textureUniform = glGetUniformLocation(program, "uTexture");
    view->renderer.initialized = true;
    return true;
}

static void saveGlState(GlState* state) {
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &state->framebuffer);
    glGetIntegerv(GL_VIEWPORT, state->viewport);
    glGetIntegerv(GL_CURRENT_PROGRAM, &state->program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &state->vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &state->arrayBuffer);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &state->activeTexture);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &state->texture);
    state->blend = glIsEnabled(GL_BLEND);
    glGetIntegerv(GL_BLEND_SRC_RGB, &state->blendSrcRgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &state->blendDstRgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &state->blendSrcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &state->blendDstAlpha);
}

static void restoreGlState(const GlState& state) {
    if (state.blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glBlendFuncSeparate(state.blendSrcRgb, state.blendDstRgb,
                        state.blendSrcAlpha, state.blendDstAlpha);
    glUseProgram(state.program);
    glBindVertexArray(state.vao);
    glBindBuffer(GL_ARRAY_BUFFER, state.arrayBuffer);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, state.texture);
    glActiveTexture(state.activeTexture);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, state.framebuffer);
    glViewport(state.viewport[0], state.viewport[1], state.viewport[2], state.viewport[3]);
}

bool initializeEgl(AppView* view) {
    if (view->eglDisplay != EGL_NO_DISPLAY) return true;
    view->eglDisplay = eglGetCurrentDisplay();
    if (view->eglDisplay == EGL_NO_DISPLAY) {
        setError(view, "No current EGL display. Run the Compose Native host on Wayland/OpenGL.");
        return false;
    }
    view->eglCreateImageKHR = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    view->eglDestroyImageKHR = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    view->glEGLImageTargetTexture2DOES = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    view->eglQueryDmaBufFormatsEXT = reinterpret_cast<PFNEGLQUERYDMABUFFORMATSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufFormatsEXT"));
    view->eglQueryDmaBufModifiersEXT = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    if (!view->eglCreateImageKHR || !view->eglDestroyImageKHR ||
        !view->glEGLImageTargetTexture2DOES) {
        setError(view, "EGL DMA-BUF import extensions are unavailable on the current GL context.");
        return false;
    }

    if (view->eglQueryDmaBufFormatsEXT && view->eglQueryDmaBufModifiersEXT) {
        EGLint count = 0;
        if (view->eglQueryDmaBufFormatsEXT(view->eglDisplay, 0, nullptr, &count) && count > 0) {
            std::vector<EGLint> formats(static_cast<size_t>(count));
            if (view->eglQueryDmaBufFormatsEXT(view->eglDisplay, count, formats.data(), &count)) {
                for (int i = 0; i < count; ++i) {
                    EGLint modifierCount = 0;
                    if (!view->eglQueryDmaBufModifiersEXT(
                            view->eglDisplay, formats[i], 0, nullptr, nullptr, &modifierCount) ||
                        modifierCount <= 0) {
                        view->dmaFormats.emplace_back(static_cast<uint32_t>(formats[i]),
                                                      DRM_FORMAT_MOD_INVALID);
                        continue;
                    }
                    std::vector<EGLuint64KHR> modifiers(static_cast<size_t>(modifierCount));
                    std::vector<EGLBoolean> externalOnly(static_cast<size_t>(modifierCount));
                    if (view->eglQueryDmaBufModifiersEXT(
                            view->eglDisplay, formats[i], modifierCount, modifiers.data(),
                            externalOnly.data(), &modifierCount)) {
                        for (int j = 0; j < modifierCount; ++j) {
                            if (!externalOnly[j]) {
                                view->dmaFormats.emplace_back(
                                    static_cast<uint32_t>(formats[i]), modifiers[j]);
                            }
                        }
                    }
                }
            }
        }
    }

    if (view->dmaFormats.empty()) {
        for (uint32_t format : {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888,
                                DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888}) {
            view->dmaFormats.emplace_back(format, DRM_FORMAT_MOD_LINEAR);
            view->dmaFormats.emplace_back(format, DRM_FORMAT_MOD_INVALID);
        }
    }
    return initializeRenderer(view);
}

static bool importDmaTexture(AppView* view, DmaBuffer* dma, GLuint* texture, EGLImageKHR* image) {
    if (!view || !dma || !texture || !image) return false;
    std::vector<EGLint> attrs;
    attrs.reserve(48);
    attrs.push_back(EGL_WIDTH); attrs.push_back(dma->width);
    attrs.push_back(EGL_HEIGHT); attrs.push_back(dma->height);
    attrs.push_back(EGL_LINUX_DRM_FOURCC_EXT); attrs.push_back(static_cast<EGLint>(dma->format));

    static constexpr EGLint kFdAttr[4] = {
        EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT,
    };
    static constexpr EGLint kOffsetAttr[4] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT,
    };
    static constexpr EGLint kPitchAttr[4] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
    };
    static constexpr EGLint kModLoAttr[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
    };
    static constexpr EGLint kModHiAttr[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT,
    };

    for (size_t i = 0; i < dma->planes.size(); ++i) {
        const auto& plane = dma->planes[i];
        if (!plane.set) continue;
        attrs.push_back(kFdAttr[i]); attrs.push_back(plane.fd);
        attrs.push_back(kOffsetAttr[i]); attrs.push_back(static_cast<EGLint>(plane.offset));
        attrs.push_back(kPitchAttr[i]); attrs.push_back(static_cast<EGLint>(plane.stride));
        if (plane.modifier != DRM_FORMAT_MOD_INVALID) {
            attrs.push_back(kModLoAttr[i]);
            attrs.push_back(static_cast<EGLint>(plane.modifier & 0xffffffffu));
            attrs.push_back(kModHiAttr[i]);
            attrs.push_back(static_cast<EGLint>((plane.modifier >> 32) & 0xffffffffu));
        }
    }
    attrs.push_back(EGL_NONE);

    *image = view->eglCreateImageKHR(view->eglDisplay, EGL_NO_CONTEXT,
                                     EGL_LINUX_DMA_BUF_EXT, nullptr, attrs.data());
    if (*image == EGL_NO_IMAGE_KHR) {
        if (!view->loggedDmaImportFailure) {
            const EGLint error = eglGetError();
            std::fprintf(stderr,
                         "Wayland AppView: EGL DMA-BUF import failed error=0x%04x "
                         "size=%dx%d fourcc=0x%08x planes=%d modifier=0x%016llx\n",
                         error, dma->width, dma->height, dma->format,
                         static_cast<int>(std::count_if(
                             dma->planes.begin(), dma->planes.end(),
                             [](const DmaPlane& plane) { return plane.set; })),
                         static_cast<unsigned long long>(dma->planes[0].modifier));
            view->loggedDmaImportFailure = true;
        }
        return false;
    }
    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    view->glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, *image);
    return true;
}

static bool uploadShmTexture(wl_resource* resource, GLuint* texture, bool* yInverted) {
    auto* shm = wl_shm_buffer_get(resource);
    if (!shm) return false;
    const int width = wl_shm_buffer_get_width(shm);
    const int height = wl_shm_buffer_get_height(shm);
    const int stride = wl_shm_buffer_get_stride(shm);
    const uint32_t format = wl_shm_buffer_get_format(shm);
    if (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888 &&
        format != WL_SHM_FORMAT_ABGR8888 && format != WL_SHM_FORMAT_XBGR8888) {
        return false;
    }
    wl_shm_buffer_begin_access(shm);
    void* data = wl_shm_buffer_get_data(shm);
    if (*texture == 0) glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
    const GLenum pixelFormat =
        (format == WL_SHM_FORMAT_ABGR8888 || format == WL_SHM_FORMAT_XBGR8888)
            ? GL_RGBA
            : GL_BGRA;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
                 pixelFormat, GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    wl_shm_buffer_end_access(shm);
    *yInverted = false;
    return true;
}

static void drawTexture(AppView* view, GLuint texture, int x, int y, int width, int height,
                        bool yInverted, float u0, float v0, float u1, float v1) {
    const float left = -1.0f + 2.0f * static_cast<float>(x) / view->hostWidth;
    const float right = -1.0f + 2.0f * static_cast<float>(x + width) / view->hostWidth;
    const float top = 1.0f - 2.0f * static_cast<float>(y) / view->hostHeight;
    const float bottom = 1.0f - 2.0f * static_cast<float>(y + height) / view->hostHeight;
    const float topV = yInverted ? v1 : v0;
    const float bottomV = yInverted ? v0 : v1;
    const float vertices[] = {
        left,  top,    u0, topV,
        left,  bottom, u0, bottomV,
        right, top,    u1, topV,
        right, bottom, u1, bottomV,
    };
    glUseProgram(view->renderer.program);
    glUniform1i(view->renderer.textureUniform, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glBindVertexArray(view->renderer.vao);
    glBindBuffer(GL_ARRAY_BUFFER, view->renderer.vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static bool drawSurface(AppView* view, Surface* surface) {
    if (!surfaceVisible(surface)) return false;
    auto [bw, bh] = bufferSize(surface->currentBuffer);
    if ((bw <= 0 || bh <= 0) && surface->cachedShmTexture != 0) {
        bw = surface->cachedShmWidth;
        bh = surface->cachedShmHeight;
    }
    if (bw <= 0 || bh <= 0) return false;
    auto [sx, sy] = absolutePosition(surface);
    const auto [logicalWidth, logicalHeight] = surfaceLogicalSize(surface, bw, bh);
    const int x = static_cast<int>(std::lround(sx * view->density));
    const int y = static_cast<int>(std::lround(sy * view->density));
    const int width = std::max(1, static_cast<int>(std::lround(logicalWidth * view->density)));
    const int height = std::max(1, static_cast<int>(std::lround(logicalHeight * view->density)));

    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 1.0f;
    float v1 = 1.0f;
    if (surface->viewportState.sourceSet) {
        const double scale = std::max(1, surface->bufferScale);
        u0 = static_cast<float>((surface->viewportState.sourceX * scale) / bw);
        v0 = static_cast<float>((surface->viewportState.sourceY * scale) / bh);
        u1 = static_cast<float>(((surface->viewportState.sourceX + surface->viewportState.sourceWidth) * scale) / bw);
        v1 = static_cast<float>(((surface->viewportState.sourceY + surface->viewportState.sourceHeight) * scale) / bh);
    }

    GLuint texture = 0;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    bool yInverted = false;
    bool ok = false;
    if (auto* dma = dmaBufferFromResource(surface->currentBuffer)) {
        yInverted = (dma->flags & ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT) != 0;
        ok = importDmaTexture(view, dma, &texture, &image);
        if (ok && !view->loggedDmaImport) {
            const uint64_t modifier = dma->planes[0].modifier;
            std::fprintf(stderr,
                         "Wayland AppView: DMA-BUF imported %dx%d fourcc=0x%08x modifier=0x%016llx\n",
                         dma->width, dma->height, dma->format,
                         static_cast<unsigned long long>(modifier));
            view->loggedDmaImport = true;
        }
    } else if (bufferResourceAlive(surface->currentBuffer) && wl_shm_buffer_get(surface->currentBuffer)) {
        texture = surface->cachedShmTexture;
        ok = uploadShmTexture(surface->currentBuffer, &texture, &yInverted);
        if (ok) {
            surface->cachedShmTexture = texture;
            surface->cachedShmWidth = bw;
            surface->cachedShmHeight = bh;
            surface->releaseShmAfterFrame = true;
            if (!view->loggedShmUpload) {
                std::fprintf(stderr, "Wayland AppView: wl_shm fallback uploaded %dx%d\n", bw, bh);
                view->loggedShmUpload = true;
            }
        }
    } else if (surface->cachedShmTexture != 0) {
        texture = surface->cachedShmTexture;
        yInverted = false;
        ok = true;
    }
    if (!ok) return false;
    drawTexture(view, texture, x, y, width, height, yInverted, u0, v0, u1, v1);
    glBindTexture(GL_TEXTURE_2D, 0);
    if (texture && texture != surface->cachedShmTexture) glDeleteTextures(1, &texture);
    if (image != EGL_NO_IMAGE_KHR) view->eglDestroyImageKHR(view->eglDisplay, image);
    return true;
}

static void finishFrames(AppView* view) {
    const uint32_t time = nowMs();
    for (auto& surfacePtr : view->surfaces) {
        auto* surface = surfacePtr.get();
        for (wl_resource* callback : surface->frameCallbacks) {
            wl_callback_send_done(callback, time);
            wl_resource_destroy(callback);
        }
        surface->frameCallbacks.clear();
        for (wl_resource* buffer : surface->retiredBuffers) {
            releaseBufferResource(buffer);
        }
        surface->retiredBuffers.clear();
        if (surface->releaseShmAfterFrame && surface->currentBuffer) {
            releaseBufferResource(surface->currentBuffer);
            surface->currentBuffer = nullptr;
            surface->releaseShmAfterFrame = false;
        }
        surface->dirty = false;
    }
}

bool renderScene(AppView* view, int framebuffer) {
    GlState state;
    saveGlState(&state);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(framebuffer));
    glViewport(0, 0, view->hostWidth, view->hostHeight);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    bool drew = false;
    for (auto& surface : view->surfaces) drew = drawSurface(view, surface.get()) || drew;
    glFinish();
    finishFrames(view);
    // Frame callbacks and wl_buffer.release events are generated by finishFrames().
    // Flush them immediately so clients can submit their next frame before the next
    // compositor tick. Delaying this flush until the following appview_render()
    // adds a full frame of protocol latency and effectively halves client FPS.
    wl_display_flush_clients(view->display);
    view->sceneDirty = false;
    restoreGlState(state);
    // Compose Native's OpenGL interop layer clears its backing texture in
    // kgl_layer_prepare() before invoking us. Even when Wayland has no new
    // commit, we must repaint the last complete scene or Compose will sample
    // that freshly-cleared texture for this frame, which presents as flicker.
    // The clear above also modifies the target when there are no mapped
    // surfaces yet, so a completed render pass is always a successful render.
    return true;
}

// ---- linux-dmabuf ---------------------------------------------------------

static void dmaBufferResourceDestroyed(wl_resource* resource) {
    g_dmaBuffers.erase(resource);
    delete static_cast<DmaBuffer*>(wl_resource_get_user_data(resource));
}
static void dmaBufferDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

static bool validateParams(DmaParams* params, int width, int height) {
    return params && !params->used && width > 0 && height > 0 && params->planes[0].set;
}

static wl_resource* createDmaBufferResource(wl_client* client, uint32_t id, DmaParams* params,
                                            int width, int height, uint32_t format, uint32_t flags) {
    if (!validateParams(params, width, height)) return nullptr;
    auto* buffer = new DmaBuffer();
    buffer->width = width;
    buffer->height = height;
    buffer->format = format;
    buffer->flags = flags;
    for (size_t i = 0; i < params->planes.size(); ++i) {
        if (!params->planes[i].set) continue;
        buffer->planes[i] = params->planes[i];
        params->planes[i].fd = -1;
        params->planes[i].set = false;
    }
    buffer->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!buffer->resource) {
        delete buffer;
        return nullptr;
    }
    wl_resource_set_implementation(buffer->resource, &g_dmaBufferImpl, buffer, dmaBufferResourceDestroyed);
    g_dmaBuffers[buffer->resource] = buffer;
    params->used = true;
    return buffer->resource;
}

static void dmaParamsResourceDestroyed(wl_resource* resource) {
    delete static_cast<DmaParams*>(wl_resource_get_user_data(resource));
}
static void dmaParamsDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void dmaParamsAdd(wl_client*, wl_resource* resource, int32_t fd, uint32_t planeIndex,
                         uint32_t offset, uint32_t stride, uint32_t modifierHi, uint32_t modifierLo) {
    auto* params = static_cast<DmaParams*>(wl_resource_get_user_data(resource));
    if (!params || planeIndex >= params->planes.size() || params->planes[planeIndex].set) {
        if (fd >= 0) close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                               "invalid DMA-BUF plane index");
        return;
    }
    auto& plane = params->planes[planeIndex];
    plane.fd = fd;
    plane.offset = offset;
    plane.stride = stride;
    plane.modifier = (static_cast<uint64_t>(modifierHi) << 32) | modifierLo;
    plane.set = true;
}

static void dmaParamsCreate(wl_client* client, wl_resource* resource, int32_t width, int32_t height,
                            uint32_t format, uint32_t flags) {
    auto* params = static_cast<DmaParams*>(wl_resource_get_user_data(resource));
    wl_resource* buffer = createDmaBufferResource(client, 0, params, width, height, format, flags);
    if (!buffer) {
        zwp_linux_buffer_params_v1_send_failed(resource);
        return;
    }
    zwp_linux_buffer_params_v1_send_created(resource, buffer);
}

static void dmaParamsCreateImmediate(wl_client* client, wl_resource* resource, uint32_t id,
                                     int32_t width, int32_t height, uint32_t format, uint32_t flags) {
    auto* params = static_cast<DmaParams*>(wl_resource_get_user_data(resource));
    if (!createDmaBufferResource(client, id, params, width, height, format, flags)) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                               "failed to create DMA-BUF wl_buffer");
    }
}

static void dmabufDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void dmabufCreateParams(wl_client* client, wl_resource* resource, uint32_t id) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    auto* params = new DmaParams();
    params->view = view;
    params->resource = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
                                          wl_resource_get_version(resource), id);
    if (!params->resource) {
        delete params;
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(params->resource, &g_dmaParamsImpl, params, dmaParamsResourceDestroyed);
}
static void dmabufGetDefaultFeedback(wl_client*, wl_resource*, uint32_t) {}
static void dmabufGetSurfaceFeedback(wl_client*, wl_resource*, uint32_t, wl_resource*) {}

void bindDmabuf(wl_client* client, void* data, uint32_t version, uint32_t id) {
    auto* view = static_cast<AppView*>(data);
    const uint32_t v = std::min(version, 3u);
    wl_resource* resource = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, v, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_dmabufImpl, view, nullptr);
    for (const auto& [format, modifier] : view->dmaFormats) {
        if (v >= 3 && modifier != DRM_FORMAT_MOD_INVALID) {
            zwp_linux_dmabuf_v1_send_modifier(resource, format,
                                               static_cast<uint32_t>(modifier >> 32),
                                               static_cast<uint32_t>(modifier & 0xffffffffu));
        } else {
            zwp_linux_dmabuf_v1_send_format(resource, format);
        }
    }
}

void ensureDmabufGlobal(AppView* view) {
    if (view->dmabufGlobal) return;
    view->dmabufGlobal = wl_global_create(view->display, &zwp_linux_dmabuf_v1_interface, 3, view, bindDmabuf);
    if (!view->dmabufGlobal) setError(view, "failed to create linux-dmabuf global");
}

void initDmabufInterfaces() {
    g_dmaBufferImpl.destroy = dmaBufferDestroy;
    g_dmabufImpl.destroy = dmabufDestroy;
    g_dmabufImpl.create_params = dmabufCreateParams;
    g_dmabufImpl.get_default_feedback = dmabufGetDefaultFeedback;
    g_dmabufImpl.get_surface_feedback = dmabufGetSurfaceFeedback;
    g_dmaParamsImpl.destroy = dmaParamsDestroy;
    g_dmaParamsImpl.add = dmaParamsAdd;
    g_dmaParamsImpl.create = dmaParamsCreate;
    g_dmaParamsImpl.create_immed = dmaParamsCreateImmediate;
}

} // namespace appview_internal
