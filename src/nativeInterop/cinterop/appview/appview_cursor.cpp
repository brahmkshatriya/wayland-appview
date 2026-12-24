#include "appview_internal.h"

namespace appview_internal {

std::unordered_map<wl_resource*, DmaBuffer*> g_dmaBuffers;
std::unordered_map<wl_resource*, BufferWatch*> g_bufferWatches;

static void bufferWatchDestroyed(wl_listener* listener, void*) {
    auto* watch = reinterpret_cast<BufferWatch*>(listener);
    if (!watch) return;
    g_bufferWatches.erase(watch->resource);
    delete watch;
}

void watchBufferResource(wl_resource* resource) {
    if (!resource || g_bufferWatches.find(resource) != g_bufferWatches.end()) return;
    auto* watch = new BufferWatch();
    watch->resource = resource;
    watch->destroyListener.notify = bufferWatchDestroyed;
    wl_resource_add_destroy_listener(resource, &watch->destroyListener);
    g_bufferWatches[resource] = watch;
}

bool bufferResourceAlive(wl_resource* resource) {
    return resource && g_bufferWatches.find(resource) != g_bufferWatches.end();
}

void releaseBufferResource(wl_resource* resource) {
    if (bufferResourceAlive(resource)) wl_buffer_send_release(resource);
}

uint32_t nowMs() {
    using namespace std::chrono;
    return static_cast<uint32_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

uint32_t nextSerial(AppView* view) {
    return wl_display_next_serial(view->display);
}

Surface* surfaceFromResource(wl_resource* resource) {
    return resource ? static_cast<Surface*>(wl_resource_get_user_data(resource)) : nullptr;
}

DmaBuffer* dmaBufferFromResource(wl_resource* resource) {
    if (!resource) return nullptr;
    auto it = g_dmaBuffers.find(resource);
    return it == g_dmaBuffers.end() ? nullptr : it->second;
}

void setError(AppView* view, const std::string& message) {
    if (view) view->error = message;
}

SeatBinding* seatBindingForSeatResource(AppView* view, wl_resource* seatResource) {
    for (auto& binding : view->seats) {
        if (binding.seat == seatResource) return &binding;
    }
    return nullptr;
}

OutputBinding* outputBindingForClient(AppView* view, wl_client* client) {
    for (auto& binding : view->outputs) {
        if (binding.client == client) return &binding;
    }
    return nullptr;
}

std::pair<int, int> bufferSize(wl_resource* buffer) {
    if (!bufferResourceAlive(buffer)) return {0, 0};
    if (auto* dma = dmaBufferFromResource(buffer)) return {dma->width, dma->height};
    if (auto* shm = wl_shm_buffer_get(buffer)) {
        return {wl_shm_buffer_get_width(shm), wl_shm_buffer_get_height(shm)};
    }
    return {0, 0};
}

std::pair<double, double> surfaceLogicalSize(const Surface* surface, int bw, int bh) {
    if (!surface || bw <= 0 || bh <= 0) return {0.0, 0.0};
    const auto& viewport = surface->viewportState;
    if (viewport.destinationSet) {
        return {static_cast<double>(viewport.destinationWidth),
                static_cast<double>(viewport.destinationHeight)};
    }
    if (viewport.sourceSet) {
        return {viewport.sourceWidth, viewport.sourceHeight};
    }
    const int scale = std::max(1, surface->bufferScale);
    return {static_cast<double>(bw) / scale, static_cast<double>(bh) / scale};
}

static void retireHostCursor(AppView* view, SDL_Cursor* cursor) {
    if (!view || !cursor) return;
    view->retiredCursors.emplace_back(cursor, view->renderSequence);
}

void collectRetiredHostCursors(AppView* view, bool force) {
    if (!view || view->retiredCursors.empty()) return;
    SDL_Cursor* active = SDL_GetCursor();
    view->retiredCursors.erase(
        std::remove_if(
            view->retiredCursors.begin(), view->retiredCursors.end(),
            [&](const auto& retired) {
                SDL_Cursor* cursor = retired.first;
                const uint64_t retiredAt = retired.second;
                if (!cursor || cursor == active) return false;
                // SDL's Wayland backend may still have protocol work queued for
                // the cursor surface immediately after SDL_SetCursor(). Keep old
                // cursors alive for a while before releasing their wl_* proxies.
                if (!force && view->renderSequence - retiredAt < 120) return false;
                SDL_DestroyCursor(cursor);
                return true;
            }),
        view->retiredCursors.end());
}

void resetHostCursor(AppView* view) {
    if (!view) return;
    if (view->customCursor) {
        SDL_Cursor* oldCursor = view->customCursor;
        SDL_Cursor* defaultCursor = SDL_GetDefaultCursor();
        if (defaultCursor && SDL_SetCursor(defaultCursor)) {
            view->customCursor = nullptr;
            retireHostCursor(view, oldCursor);
        }
    }
    view->cursorSurface = nullptr;
    SDL_ShowCursor();
}

bool cacheCursorPixels(Surface* surface) {
    if (!surface) return false;
    if (!bufferResourceAlive(surface->currentBuffer)) return !surface->cursorPixels.empty();
    wl_shm_buffer* shm = wl_shm_buffer_get(surface->currentBuffer);
    if (!shm) return !surface->cursorPixels.empty();

    const int width = wl_shm_buffer_get_width(shm);
    const int height = wl_shm_buffer_get_height(shm);
    const int stride = wl_shm_buffer_get_stride(shm);
    const uint32_t format = wl_shm_buffer_get_format(shm);
    if (width <= 0 || height <= 0 || stride < width * 4 ||
        (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888)) {
        return !surface->cursorPixels.empty();
    }

    const int packedStride = width * 4;
    surface->cursorPixels.resize(static_cast<size_t>(packedStride) * height);
    wl_shm_buffer_begin_access(shm);
    const auto* source = static_cast<const uint8_t*>(wl_shm_buffer_get_data(shm));
    if (!source) {
        wl_shm_buffer_end_access(shm);
        surface->cursorPixels.clear();
        return false;
    }
    for (int row = 0; row < height; ++row) {
        std::memcpy(surface->cursorPixels.data() + static_cast<size_t>(row) * packedStride,
                    source + static_cast<size_t>(row) * stride,
                    static_cast<size_t>(packedStride));
    }
    wl_shm_buffer_end_access(shm);

    auto* pixels = reinterpret_cast<uint32_t*>(surface->cursorPixels.data());
    const size_t count = static_cast<size_t>(width) * height;
    if (format == WL_SHM_FORMAT_XRGB8888) {
        for (size_t i = 0; i < count; ++i) pixels[i] |= 0xff000000u;
    } else {
        // Wayland ARGB8888 is premultiplied-alpha, while SDL color cursor
        // surfaces use straight alpha and premultiply again for Wayland.
        // Convert back to straight alpha here to avoid dark/soft AA edges.
        for (size_t i = 0; i < count; ++i) {
            const uint32_t p = pixels[i];
            const uint32_t a = (p >> 24) & 0xffu;
            if (a == 0u) {
                pixels[i] = 0u;
                continue;
            }
            if (a == 0xffu) continue;
            const auto unpremul = [a](uint32_t c) {
                return std::min(255u, (c * 255u + a / 2u) / a);
            };
            const uint32_t r = unpremul((p >> 16) & 0xffu);
            const uint32_t g = unpremul((p >> 8) & 0xffu);
            const uint32_t b = unpremul(p & 0xffu);
            pixels[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }

    surface->cursorPixelWidth = width;
    surface->cursorPixelHeight = height;
    surface->cursorPixelStride = packedStride;

    // SDL_CreateColorCursor copies the bitmap, so the Wayland client can immediately reuse
    // its wl_shm buffer after we have cached the pixels.
    releaseBufferResource(surface->currentBuffer);
    surface->currentBuffer = nullptr;
    surface->mapped = true;
    return true;
}

void applyHostCursor(AppView* view) {
    if (!view) return;
    Surface* surface = view->cursorSurface;
    if (!surface) {
        resetHostCursor(view);
        SDL_HideCursor();
        return;
    }

    cacheCursorPixels(surface);
    if (surface->cursorPixels.empty() || surface->cursorPixelWidth <= 0 ||
        surface->cursorPixelHeight <= 0 || surface->cursorPixelStride <= 0) {
        return;
    }

    const auto [logicalWidth, logicalHeight] =
        surfaceLogicalSize(surface, surface->cursorPixelWidth, surface->cursorPixelHeight);
    const int targetWidth = std::max(1, static_cast<int>(std::lround(logicalWidth)));
    const int targetHeight = std::max(1, static_cast<int>(std::lround(logicalHeight)));
    const int hotspotX = std::clamp(
        view->cursorHotspotX, 0,
        std::max(0, targetWidth - 1));
    const int hotspotY = std::clamp(
        view->cursorHotspotY, 0,
        std::max(0, targetHeight - 1));

    SDL_Surface* sourceBitmap = SDL_CreateSurfaceFrom(
        surface->cursorPixelWidth,
        surface->cursorPixelHeight,
        SDL_PIXELFORMAT_ARGB8888,
        surface->cursorPixels.data(),
        surface->cursorPixelStride);
    if (!sourceBitmap) return;
    SDL_Surface* bitmap = sourceBitmap;
    if (targetWidth != surface->cursorPixelWidth || targetHeight != surface->cursorPixelHeight) {
        bitmap = SDL_ScaleSurface(sourceBitmap, targetWidth, targetHeight, SDL_SCALEMODE_LINEAR);
        if (!bitmap) {
            SDL_DestroySurface(sourceBitmap);
            return;
        }
        // Keep the client's original high-resolution cursor as an alternate
        // image. SDL's Wayland backend will use it as the backing buffer and
        // set a viewport destination of targetWidth/targetHeight logical px,
        // which preserves sharpness on fractional-scale outputs.
        SDL_AddSurfaceAlternateImage(bitmap, sourceBitmap);
    }
    SDL_Cursor* cursor = SDL_CreateColorCursor(bitmap, hotspotX, hotspotY);
    if (bitmap != sourceBitmap) SDL_DestroySurface(bitmap);
    SDL_DestroySurface(sourceBitmap);
    if (!cursor) return;

    SDL_ShowCursor();
    if (SDL_SetCursor(cursor)) {
        SDL_Cursor* oldCursor = view->customCursor;
        view->customCursor = cursor;
        if (oldCursor) retireHostCursor(view, oldCursor);
    } else {
        SDL_DestroyCursor(cursor);
    }
}

std::pair<int, int> absolutePosition(const Surface* surface) {
    if (!surface) return {0, 0};

    int x = surface->x;
    int y = surface->y;
    if (surface->parent) {
        auto [parentX, parentY] = absolutePosition(surface->parent);
        if (surface->xdgPopup && surface->parent->windowGeometry.set) {
            parentX += surface->parent->windowGeometry.x;
            parentY += surface->parent->windowGeometry.y;
        }
        x += parentX;
        y += parentY;
    }

    if ((surface->xdgToplevel || surface->xdgPopup) && surface->windowGeometry.set) {
        x -= surface->windowGeometry.x;
        y -= surface->windowGeometry.y;
    }
    return {x, y};
}

bool surfaceVisible(const Surface* surface) {
    if (!surface || !surface->mapped || surface->cursorRole) return false;
    for (const Surface* parent = surface->parent; parent; parent = parent->parent) {
        if (!parent->mapped) return false;
    }
    return true;
}

bool isDescendantOf(const Surface* surface, const Surface* ancestor) {
    for (auto* current = surface; current; current = current->parent) {
        if (current == ancestor) return true;
    }
    return false;
}

void moveSurfaceRelative(Surface* surface, Surface* sibling, bool above) {
    if (!surface || !sibling || surface == sibling || surface->view != sibling->view) return;
    auto& surfaces = surface->view->surfaces;
    auto surfaceIt = std::find_if(
        surfaces.begin(), surfaces.end(), [surface](const auto& item) { return item.get() == surface; });
    if (surfaceIt == surfaces.end()) return;
    std::unique_ptr<Surface> owned = std::move(*surfaceIt);
    surfaces.erase(surfaceIt);
    auto siblingIt = std::find_if(
        surfaces.begin(), surfaces.end(), [sibling](const auto& item) { return item.get() == sibling; });
    if (siblingIt == surfaces.end()) {
        surfaces.push_back(std::move(owned));
        return;
    }
    if (above) ++siblingIt;
    surfaces.insert(siblingIt, std::move(owned));
    surface->view->sceneDirty = true;
}

void raiseSurface(Surface* surface) {
    if (!surface || !surface->view) return;
    auto& surfaces = surface->view->surfaces;
    auto it = std::find_if(
        surfaces.begin(), surfaces.end(), [surface](const auto& item) { return item.get() == surface; });
    if (it == surfaces.end() || std::next(it) == surfaces.end()) return;
    std::unique_ptr<Surface> owned = std::move(*it);
    surfaces.erase(it);
    surfaces.push_back(std::move(owned));
    surface->view->sceneDirty = true;
}

Surface* rootSurface(AppView* view) {
    for (auto& candidate : view->surfaces) {
        if (!candidate->cursorRole && candidate->mapped && candidate->xdgToplevel && candidate->parent == nullptr) {
            return candidate.get();
        }
    }
    for (auto& candidate : view->surfaces) {
        if (!candidate->cursorRole && candidate->mapped && candidate->parent == nullptr) return candidate.get();
    }
    return nullptr;
}

bool isInPopupTree(Surface* surface) {
    for (auto* current = surface; current; current = current->parent) {
        if (current->xdgPopup) return true;
    }
    return false;
}

Surface* keyboardFocusTarget(Surface* surface) {
    for (auto* current = surface; current; current = current->parent) {
        if (current->xdgToplevel) return current;
    }
    return surface;
}

static bool pointInInputRegion(const Surface* surface, double x, double y) {
    if (!surface) return false;
    const auto& region = surface->inputRegion;
    if (region.defaultRegion) return true;
    for (const auto& rect : region.rects) {
        if (x >= rect.x && y >= rect.y &&
            x < rect.x + rect.width && y < rect.y + rect.height) {
            return true;
        }
    }
    return false;
}

Surface* hitTest(AppView* view, double x, double y) {
    for (auto it = view->surfaces.rbegin(); it != view->surfaces.rend(); ++it) {
        Surface* surface = it->get();
        if (!surfaceVisible(surface)) continue;
        auto [bw, bh] = bufferSize(surface->currentBuffer);
        if ((bw <= 0 || bh <= 0) && surface->cachedShmTexture != 0) {
            bw = surface->cachedShmWidth;
            bh = surface->cachedShmHeight;
        }
        if (bw <= 0 || bh <= 0) continue;
        const auto [width, height] = surfaceLogicalSize(surface, bw, bh);
        auto [sx, sy] = absolutePosition(surface);
        if (x >= sx && y >= sy && x < sx + width && y < sy + height &&
            pointInInputRegion(surface, x - sx, y - sy)) {
            return surface;
        }
    }
    return rootSurface(view);
}

void sendOutputEnter(Surface* surface) {
    if (!surface || surface->enteredOutput || !surface->resource) return;
    auto* view = surface->view;
    auto* output = outputBindingForClient(view, wl_resource_get_client(surface->resource));
    if (!output || !output->resource) return;
    wl_surface_send_enter(surface->resource, output->resource);
    surface->enteredOutput = true;
}


} // namespace appview_internal
