#include "appview_internal.h"

namespace appview_internal {

static struct wl_compositor_interface g_compositorImpl{};
static struct wl_surface_interface g_surfaceImpl{};
static struct wl_region_interface g_regionImpl{};
static struct wl_subcompositor_interface g_subcompositorImpl{};
static struct wl_subsurface_interface g_subsurfaceImpl{};
static struct wp_viewporter_interface g_viewporterImpl{};
static struct wp_viewport_interface g_viewportImpl{};
static struct wp_fractional_scale_manager_v1_interface g_fractionalScaleManagerImpl{};
static struct wp_fractional_scale_v1_interface g_fractionalScaleImpl{};
static struct wl_output_interface g_outputImpl{};

// ---- wl_region ------------------------------------------------------------

static void regionResourceDestroyed(wl_resource* resource) {
    delete static_cast<RegionData*>(wl_resource_get_user_data(resource));
}
static void regionDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void regionAdd(wl_client*, wl_resource* resource, int32_t x, int32_t y,
                      int32_t width, int32_t height) {
    if (width <= 0 || height <= 0) return;
    auto* region = static_cast<RegionData*>(wl_resource_get_user_data(resource));
    if (!region) return;
    region->rects.push_back({x, y, width, height});
}
static void regionSubtract(wl_client*, wl_resource* resource, int32_t x, int32_t y,
                           int32_t width, int32_t height) {
    if (width <= 0 || height <= 0) return;
    auto* region = static_cast<RegionData*>(wl_resource_get_user_data(resource));
    if (!region) return;
    std::vector<RegionRect> next;
    const int sx0 = x, sy0 = y, sx1 = x + width, sy1 = y + height;
    for (const auto& r : region->rects) {
        const int rx0 = r.x, ry0 = r.y, rx1 = r.x + r.width, ry1 = r.y + r.height;
        const int ix0 = std::max(rx0, sx0), iy0 = std::max(ry0, sy0);
        const int ix1 = std::min(rx1, sx1), iy1 = std::min(ry1, sy1);
        if (ix0 >= ix1 || iy0 >= iy1) {
            next.push_back(r);
            continue;
        }
        if (ry0 < iy0) next.push_back({rx0, ry0, r.width, iy0 - ry0});
        if (iy1 < ry1) next.push_back({rx0, iy1, r.width, ry1 - iy1});
        if (rx0 < ix0) next.push_back({rx0, iy0, ix0 - rx0, iy1 - iy0});
        if (ix1 < rx1) next.push_back({ix1, iy0, rx1 - ix1, iy1 - iy0});
    }
    region->rects = std::move(next);
}

// ---- wl_surface -----------------------------------------------------------

static void destroySurfaceResource(wl_resource* resource) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    auto* view = surface->view;
    if (view->pointerFocus == surface) view->pointerFocus = nullptr;
    if (view->pointerImplicitGrab == surface) {
        view->pointerImplicitGrab = nullptr;
        view->pressedPointerButtons = 0;
    }
    if (view->keyboardFocus == surface) {
        for (auto* input : view->textInputs) {
            if (input && input->focus == surface) input->focus = nullptr;
        }
        view->keyboardFocus = nullptr;
        updateHostTextInputState(view);
    }
    if (view->popupGrab && isDescendantOf(view->popupGrab, surface)) view->popupGrab = nullptr;
    if (view->cursorSurface == surface) resetHostCursor(view);
    if (surface->viewport) {
        wl_resource_set_user_data(surface->viewport, nullptr);
        surface->viewport = nullptr;
    }
    if (surface->fractionalScale) {
        wl_resource_set_user_data(surface->fractionalScale, nullptr);
        surface->fractionalScale = nullptr;
    }
    surface->resource = nullptr;
    surface->currentBuffer = nullptr;
    surface->pendingBuffer = nullptr;
    surface->hasPendingAttach = false;
    surface->mapped = false;
    if (surface->cachedShmTexture) {
        glDeleteTextures(1, &surface->cachedShmTexture);
        surface->cachedShmTexture = 0;
    }
    view->sceneDirty = true;
}

static void surfaceDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

static void surfaceAttach(wl_client*, wl_resource* resource, wl_resource* buffer, int32_t, int32_t) {
    if (auto* surface = surfaceFromResource(resource)) {
        watchBufferResource(buffer);
        surface->pendingBuffer = buffer;
        surface->hasPendingAttach = true;
    }
}

static void surfaceDamage(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}

static void surfaceFrame(wl_client* client, wl_resource* resource, uint32_t id) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    wl_resource* callback = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (callback) surface->pendingFrameCallbacks.push_back(callback);
}

static void surfaceSetOpaque(wl_client*, wl_resource*, wl_resource*) {}
static void surfaceSetInput(wl_client*, wl_resource* resource, wl_resource* regionResource) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    if (!regionResource) {
        surface->pendingInputRegion = InputRegionState{};
        return;
    }
    auto* region = static_cast<RegionData*>(wl_resource_get_user_data(regionResource));
    surface->pendingInputRegion.defaultRegion = false;
    surface->pendingInputRegion.rects = region ? region->rects : std::vector<RegionRect>{};
}

static bool isEffectivelySynchronized(const Surface* surface) {
    if (!surface || !surface->subsurface || !surface->parent) return false;
    if (surface->synchronized) return true;
    return isEffectivelySynchronized(surface->parent);
}

static void moveCallbacks(std::vector<wl_resource*>& from, std::vector<wl_resource*>& to) {
    if (from.empty()) return;
    to.insert(to.end(), from.begin(), from.end());
    from.clear();
}

static void applyAttachedBuffer(Surface* surface, wl_resource* buffer, bool hasAttach) {
    if (!surface || !hasAttach) return;
    if (buffer != surface->currentBuffer && surface->currentBuffer) {
        surface->retiredBuffers.push_back(surface->currentBuffer);
    }
    surface->currentBuffer = buffer;
    surface->mapped = surface->currentBuffer != nullptr || surface->cachedShmTexture != 0;
    if (!buffer) {
        surface->mapped = false;
        if (surface->cachedShmTexture) {
            glDeleteTextures(1, &surface->cachedShmTexture);
            surface->cachedShmTexture = 0;
            surface->cachedShmWidth = 0;
            surface->cachedShmHeight = 0;
        }
    }
}

static void applyPendingSurfaceState(Surface* surface) {
    if (!surface) return;
    applyAttachedBuffer(surface, surface->pendingBuffer, surface->hasPendingAttach);
    surface->pendingBuffer = nullptr;
    surface->hasPendingAttach = false;
    surface->bufferScale = std::max(1, surface->pendingBufferScale);
    surface->transform = surface->pendingTransform;
    surface->viewportState = surface->pendingViewportState;
    surface->windowGeometry = surface->pendingWindowGeometry;
    surface->inputRegion = surface->pendingInputRegion;
    moveCallbacks(surface->pendingFrameCallbacks, surface->frameCallbacks);
    surface->dirty = true;
    if (surface->mapped) sendOutputEnter(surface);
}

static void cachePendingSurfaceState(Surface* surface) {
    if (!surface) return;
    if (surface->hasPendingAttach) {
        if (surface->hasCachedAttach && surface->cachedBuffer &&
            surface->cachedBuffer != surface->pendingBuffer) {
            // A newer synchronized content update superseded a buffer which never became visible.
            releaseBufferResource(surface->cachedBuffer);
        }
        surface->cachedBuffer = surface->pendingBuffer;
        surface->hasCachedAttach = true;
        surface->pendingBuffer = nullptr;
        surface->hasPendingAttach = false;
    }
    surface->cachedBufferScale = std::max(1, surface->pendingBufferScale);
    surface->cachedTransform = surface->pendingTransform;
    surface->cachedViewportState = surface->pendingViewportState;
    surface->cachedWindowGeometry = surface->pendingWindowGeometry;
    surface->cachedInputRegion = surface->pendingInputRegion;
    moveCallbacks(surface->pendingFrameCallbacks, surface->cachedFrameCallbacks);
    surface->hasCachedCommit = true;
}

static void applyCachedSurfaceState(Surface* surface) {
    if (!surface || !surface->hasCachedCommit) return;
    applyAttachedBuffer(surface, surface->cachedBuffer, surface->hasCachedAttach);
    surface->cachedBuffer = nullptr;
    surface->hasCachedAttach = false;
    surface->bufferScale = std::max(1, surface->cachedBufferScale);
    surface->transform = surface->cachedTransform;
    surface->viewportState = surface->cachedViewportState;
    surface->windowGeometry = surface->cachedWindowGeometry;
    surface->inputRegion = surface->cachedInputRegion;
    moveCallbacks(surface->cachedFrameCallbacks, surface->frameCallbacks);
    surface->hasCachedCommit = false;
    surface->dirty = true;
    if (surface->mapped) sendOutputEnter(surface);
}

static bool applySynchronizedChildren(Surface* parent) {
    if (!parent || !parent->view) return false;
    bool changed = false;
    for (auto& childPtr : parent->view->surfaces) {
        Surface* child = childPtr.get();
        if (!child || child->parent != parent || !child->subsurface) continue;

        // wl_subsurface.set_position is double-buffered state on the parent surface.
        if (child->hasPendingPosition) {
            child->x = child->pendingX;
            child->y = child->pendingY;
            child->hasPendingPosition = false;
            changed = true;
        }

        if (!child->hasCachedCommit) continue;
        applyCachedSurfaceState(child);
        changed = true;
        // A synchronized child's content update carries dependencies on its synchronized children.
        changed = applySynchronizedChildren(child) || changed;
    }
    return changed;
}

static void surfaceCommit(wl_client*, wl_resource* resource) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    if (isEffectivelySynchronized(surface)) {
        cachePendingSurfaceState(surface);
        return;
    }

    applyPendingSurfaceState(surface);
    applySynchronizedChildren(surface);
    if (surface->cursorRole && surface->view->cursorSurface == surface) {
        applyHostCursor(surface->view);
    }
    surface->view->sceneDirty = true;
}

static void surfaceSetBufferTransform(wl_client*, wl_resource* resource, int32_t transform) {
    if (auto* surface = surfaceFromResource(resource)) surface->pendingTransform = transform;
}

static void surfaceSetBufferScale(wl_client*, wl_resource* resource, int32_t scale) {
    if (auto* surface = surfaceFromResource(resource)) surface->pendingBufferScale = std::max(1, scale);
}

static void surfaceDamageBuffer(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
static void surfaceOffset(wl_client*, wl_resource*, int32_t, int32_t) {}

// ---- wl_compositor --------------------------------------------------------

static void compositorCreateSurface(wl_client* client, wl_resource* resource, uint32_t id) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    auto surface = std::make_unique<Surface>();
    surface->view = view;
    surface->resource = wl_resource_create(client, &wl_surface_interface, 5, id);
    if (!surface->resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surface->resource, &g_surfaceImpl, surface.get(), destroySurfaceResource);
    view->surfaces.push_back(std::move(surface));
}

static void compositorCreateRegion(wl_client* client, wl_resource*, uint32_t id) {
    wl_resource* region = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!region) {
        wl_client_post_no_memory(client);
        return;
    }
    auto* data = new RegionData();
    wl_resource_set_implementation(region, &g_regionImpl, data, regionResourceDestroyed);
}

static void compositorRelease(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

void bindCompositor(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* resource = wl_resource_create(client, &wl_compositor_interface, std::min(version, 5u), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_compositorImpl, data, nullptr);
}

// ---- wl_subcompositor -----------------------------------------------------

static void subsurfaceResourceDestroyed(wl_resource* resource) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    surface->subsurface = nullptr;
    surface->parent = nullptr;
    surface->mapped = false;
    surface->view->sceneDirty = true;
}

static void subsurfaceDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void subsurfaceSetPosition(wl_client*, wl_resource* resource, int32_t x, int32_t y) {
    if (auto* surface = surfaceFromResource(resource)) {
        surface->pendingX = x;
        surface->pendingY = y;
        surface->hasPendingPosition = true;
    }
}
static void subsurfacePlaceAbove(wl_client*, wl_resource* resource, wl_resource* siblingResource) {
    auto* surface = surfaceFromResource(resource);
    auto* sibling = surfaceFromResource(siblingResource);
    if (!surface || !sibling) return;
    if (sibling != surface->parent && sibling->parent != surface->parent) return;
    moveSurfaceRelative(surface, sibling, true);
}
static void subsurfacePlaceBelow(wl_client*, wl_resource* resource, wl_resource* siblingResource) {
    auto* surface = surfaceFromResource(resource);
    auto* sibling = surfaceFromResource(siblingResource);
    if (!surface || !sibling) return;
    if (sibling != surface->parent && sibling->parent != surface->parent) return;
    moveSurfaceRelative(surface, sibling, false);
}
static void subsurfaceSetSync(wl_client*, wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) surface->synchronized = true;
}
static void subsurfaceSetDesync(wl_client*, wl_resource* resource) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    const bool wasEffectivelySynchronized = isEffectivelySynchronized(surface);
    surface->synchronized = false;
    const bool isNowEffectivelySynchronized = isEffectivelySynchronized(surface);
    if (wasEffectivelySynchronized && !isNowEffectivelySynchronized && surface->hasCachedCommit) {
        applyCachedSurfaceState(surface);
        applySynchronizedChildren(surface);
        surface->view->sceneDirty = true;
    }
}

static void subcompositorDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void subcompositorGetSubsurface(wl_client* client, wl_resource*, uint32_t id,
                                       wl_resource* surfaceResource, wl_resource* parentResource) {
    auto* surface = surfaceFromResource(surfaceResource);
    auto* parent = surfaceFromResource(parentResource);
    if (!surface || !parent) return;
    surface->parent = parent;
    surface->subsurface = wl_resource_create(client, &wl_subsurface_interface, 1, id);
    if (!surface->subsurface) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surface->subsurface, &g_subsurfaceImpl, surface, subsurfaceResourceDestroyed);
    // A newly created wl_subsurface is stacked immediately above its parent.
    // Clients such as Firefox may create the child wl_surface before they create
    // the popup parent, so creation order alone cannot represent this rule.
    moveSurfaceRelative(surface, parent, true);
}

void bindSubcompositor(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* resource = wl_resource_create(client, &wl_subcompositor_interface, std::min(version, 1u), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_subcompositorImpl, data, nullptr);
}

// ---- viewporter / fractional scale --------------------------------------

static void viewportResourceDestroyed(wl_resource* resource) {
    auto* surface = surfaceFromResource(resource);
    if (surface && surface->viewport == resource) surface->viewport = nullptr;
}

static void viewportDestroy(wl_client*, wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) {
        surface->pendingViewportState = ViewportState{};
    }
    wl_resource_destroy(resource);
}

static void viewportSetSource(wl_client*, wl_resource* resource, wl_fixed_t x, wl_fixed_t y,
                              wl_fixed_t width, wl_fixed_t height) {
    auto* surface = surfaceFromResource(resource);
    if (!surface || !surface->resource) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE, "wl_surface was destroyed");
        return;
    }
    const double dx = wl_fixed_to_double(x);
    const double dy = wl_fixed_to_double(y);
    const double dw = wl_fixed_to_double(width);
    const double dh = wl_fixed_to_double(height);
    if (dx == -1.0 && dy == -1.0 && dw == -1.0 && dh == -1.0) {
        surface->pendingViewportState.sourceSet = false;
        return;
    }
    if (dx < 0.0 || dy < 0.0 || dw <= 0.0 || dh <= 0.0) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid viewport source rectangle");
        return;
    }
    auto& state = surface->pendingViewportState;
    state.sourceSet = true;
    state.sourceX = dx;
    state.sourceY = dy;
    state.sourceWidth = dw;
    state.sourceHeight = dh;
}

static void viewportSetDestination(wl_client*, wl_resource* resource, int32_t width, int32_t height) {
    auto* surface = surfaceFromResource(resource);
    if (!surface || !surface->resource) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE, "wl_surface was destroyed");
        return;
    }
    if (width == -1 && height == -1) {
        surface->pendingViewportState.destinationSet = false;
        surface->pendingViewportState.destinationWidth = -1;
        surface->pendingViewportState.destinationHeight = -1;
        return;
    }
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid viewport destination size");
        return;
    }
    auto& state = surface->pendingViewportState;
    state.destinationSet = true;
    state.destinationWidth = width;
    state.destinationHeight = height;
}

static void viewporterDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

static void viewporterGetViewport(wl_client* client, wl_resource* manager, uint32_t id,
                                  wl_resource* surfaceResource) {
    auto* surface = surfaceFromResource(surfaceResource);
    if (!surface) return;
    if (surface->viewport) {
        wl_resource_post_error(manager, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                               "wl_surface already has a viewport");
        return;
    }
    wl_resource* resource = wl_resource_create(client, &wp_viewport_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    surface->viewport = resource;
    wl_resource_set_implementation(resource, &g_viewportImpl, surface, viewportResourceDestroyed);
}

void bindViewporter(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* resource = wl_resource_create(client, &wp_viewporter_interface, std::min(version, 1u), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_viewporterImpl, data, nullptr);
}

uint32_t preferredFractionalScale(const AppView* view) {
    return std::max(1u, static_cast<uint32_t>(std::lround(std::max(0.1f, view->density) * 120.0f)));
}

static void fractionalScaleResourceDestroyed(wl_resource* resource) {
    auto* surface = surfaceFromResource(resource);
    if (surface && surface->fractionalScale == resource) surface->fractionalScale = nullptr;
}

static void fractionalScaleDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void fractionalScaleManagerDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

static void fractionalScaleManagerGet(wl_client* client, wl_resource* manager, uint32_t id,
                                      wl_resource* surfaceResource) {
    auto* surface = surfaceFromResource(surfaceResource);
    if (!surface) return;
    if (surface->fractionalScale) {
        wl_resource_post_error(manager, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
                               "wl_surface already has fractional scale state");
        return;
    }
    wl_resource* resource = wl_resource_create(client, &wp_fractional_scale_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    surface->fractionalScale = resource;
    wl_resource_set_implementation(resource, &g_fractionalScaleImpl, surface,
                                   fractionalScaleResourceDestroyed);
    wp_fractional_scale_v1_send_preferred_scale(resource, preferredFractionalScale(surface->view));
}

void bindFractionalScaleManager(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* resource = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface,
                                               std::min(version, 1u), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_fractionalScaleManagerImpl, data, nullptr);
}


// ---- wl_output ------------------------------------------------------------

static void outputResourceDestroyed(wl_resource* resource) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    if (!view) return;
    view->outputs.erase(std::remove_if(view->outputs.begin(), view->outputs.end(),
                                      [resource](const auto& item) { return item.resource == resource; }),
                        view->outputs.end());
}
static void outputRelease(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

static void sendOutputState(AppView* view, wl_resource* resource) {
    if (!view || !resource) return;
    const uint32_t version = wl_resource_get_version(resource);
    wl_output_send_geometry(resource, 0, 0, 340, 190, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "wayland-appview", "embedded-output", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        view->hostWidth, view->hostHeight, 240000);
    if (version >= 2) {
        wl_output_send_scale(resource, std::max(1, static_cast<int>(std::lround(view->density))));
    }
    if (version >= 4) {
        wl_output_send_name(resource, "APPVIEW-1");
        wl_output_send_description(resource, "Wayland AppView embedded output");
    }
    if (version >= 2) wl_output_send_done(resource);
}

void broadcastOutputState(AppView* view) {
    if (!view) return;
    for (auto& output : view->outputs) sendOutputState(view, output.resource);
}

void bindOutput(wl_client* client, void* data, uint32_t version, uint32_t id) {
    auto* view = static_cast<AppView*>(data);
    const uint32_t v = std::min(version, 4u);
    wl_resource* resource = wl_resource_create(client, &wl_output_interface, v, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_outputImpl, view, outputResourceDestroyed);
    view->outputs.push_back({client, resource});
    sendOutputState(view, resource);
}


void initSurfaceInterfaces() {
    g_compositorImpl.create_surface = compositorCreateSurface;
    g_compositorImpl.create_region = compositorCreateRegion;

    g_regionImpl.destroy = regionDestroy;
    g_regionImpl.add = regionAdd;
    g_regionImpl.subtract = regionSubtract;

    g_surfaceImpl.destroy = surfaceDestroy;
    g_surfaceImpl.attach = surfaceAttach;
    g_surfaceImpl.damage = surfaceDamage;
    g_surfaceImpl.frame = surfaceFrame;
    g_surfaceImpl.set_opaque_region = surfaceSetOpaque;
    g_surfaceImpl.set_input_region = surfaceSetInput;
    g_surfaceImpl.commit = surfaceCommit;
    g_surfaceImpl.set_buffer_transform = surfaceSetBufferTransform;
    g_surfaceImpl.set_buffer_scale = surfaceSetBufferScale;
    g_surfaceImpl.damage_buffer = surfaceDamageBuffer;
    g_surfaceImpl.offset = surfaceOffset;

    g_subcompositorImpl.destroy = subcompositorDestroy;
    g_subcompositorImpl.get_subsurface = subcompositorGetSubsurface;
    g_subsurfaceImpl.destroy = subsurfaceDestroy;
    g_subsurfaceImpl.set_position = subsurfaceSetPosition;
    g_subsurfaceImpl.place_above = subsurfacePlaceAbove;
    g_subsurfaceImpl.place_below = subsurfacePlaceBelow;
    g_subsurfaceImpl.set_sync = subsurfaceSetSync;
    g_subsurfaceImpl.set_desync = subsurfaceSetDesync;

    g_viewporterImpl.destroy = viewporterDestroy;
    g_viewporterImpl.get_viewport = viewporterGetViewport;
    g_viewportImpl.destroy = viewportDestroy;
    g_viewportImpl.set_source = viewportSetSource;
    g_viewportImpl.set_destination = viewportSetDestination;

    g_fractionalScaleManagerImpl.destroy = fractionalScaleManagerDestroy;
    g_fractionalScaleManagerImpl.get_fractional_scale = fractionalScaleManagerGet;
    g_fractionalScaleImpl.destroy = fractionalScaleDestroy;

    g_outputImpl.release = outputRelease;
}

} // namespace appview_internal
