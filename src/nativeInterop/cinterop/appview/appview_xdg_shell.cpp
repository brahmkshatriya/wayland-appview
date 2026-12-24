#include "appview_internal.h"

namespace appview_internal {

static struct xdg_wm_base_interface g_xdgWmBaseImpl{};
static struct xdg_positioner_interface g_positionerImpl{};
static struct xdg_surface_interface g_xdgSurfaceImpl{};
static struct xdg_toplevel_interface g_toplevelImpl{};
static struct xdg_popup_interface g_popupImpl{};
static struct zxdg_decoration_manager_v1_interface g_decorationManagerImpl{};
static struct zxdg_toplevel_decoration_v1_interface g_toplevelDecorationImpl{};

void sendToplevelConfigure(Surface* surface) {
    if (!surface || !surface->xdgSurface || !surface->xdgToplevel) return;
    auto* view = surface->view;
    const int width = std::max(1, static_cast<int>(std::lround(view->hostWidth / view->density)));
    const int height = std::max(1, static_cast<int>(std::lround(view->hostHeight / view->density)));
    wl_array states;
    wl_array_init(&states);
    if (view->hostFocused) {
        auto* state = static_cast<uint32_t*>(wl_array_add(&states, sizeof(uint32_t)));
        if (state) *state = XDG_TOPLEVEL_STATE_ACTIVATED;
    }
    if (surface->fullscreenRequested) {
        auto* state = static_cast<uint32_t*>(wl_array_add(&states, sizeof(uint32_t)));
        if (state) *state = XDG_TOPLEVEL_STATE_FULLSCREEN;
    }
    xdg_toplevel_send_configure(surface->xdgToplevel, width, height, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(surface->xdgSurface, nextSerial(view));
}

static int anchorXEdge(uint32_t anchor) {
    switch (anchor) {
        case XDG_POSITIONER_ANCHOR_LEFT:
        case XDG_POSITIONER_ANCHOR_TOP_LEFT:
        case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
            return -1;
        case XDG_POSITIONER_ANCHOR_RIGHT:
        case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
        case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
            return 1;
        default:
            return 0;
    }
}

static int anchorYEdge(uint32_t anchor) {
    switch (anchor) {
        case XDG_POSITIONER_ANCHOR_TOP:
        case XDG_POSITIONER_ANCHOR_TOP_LEFT:
        case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
            return -1;
        case XDG_POSITIONER_ANCHOR_BOTTOM:
        case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
        case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
            return 1;
        default:
            return 0;
    }
}

static int gravityXEdge(uint32_t gravity) {
    switch (gravity) {
        case XDG_POSITIONER_GRAVITY_LEFT:
        case XDG_POSITIONER_GRAVITY_TOP_LEFT:
        case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
            return -1;
        case XDG_POSITIONER_GRAVITY_RIGHT:
        case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
        case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
            return 1;
        default:
            return 0;
    }
}

static int gravityYEdge(uint32_t gravity) {
    switch (gravity) {
        case XDG_POSITIONER_GRAVITY_TOP:
        case XDG_POSITIONER_GRAVITY_TOP_LEFT:
        case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
            return -1;
        case XDG_POSITIONER_GRAVITY_BOTTOM:
        case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
        case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
            return 1;
        default:
            return 0;
    }
}

static int popupAxisPosition(int anchorStart, int anchorSpan, int offset, int size,
                             int anchorEdge, int gravityEdge) {
    int pos = anchorStart;
    if (anchorEdge == 0) pos += anchorSpan / 2;
    else if (anchorEdge > 0) pos += anchorSpan;
    pos += offset;
    if (gravityEdge < 0) pos -= size;
    else if (gravityEdge == 0) pos -= size / 2;
    return pos;
}

static int axisOverflow(int pos, int size, int minBound, int maxBound) {
    const int under = std::max(0, minBound - pos);
    const int over = std::max(0, (pos + size) - maxBound);
    return under + over;
}

static void constrainPopupAxis(int anchorStart, int anchorSpan, int offset,
                               int anchorEdge, int gravityEdge,
                               int minBound, int maxBound,
                               bool allowFlip, bool allowSlide, bool allowResize,
                               int* outPos, int* outSize) {
    int size = std::max(1, *outSize);
    const int available = std::max(1, maxBound - minBound);
    int pos = popupAxisPosition(anchorStart, anchorSpan, offset, size, anchorEdge, gravityEdge);
    int overflow = axisOverflow(pos, size, minBound, maxBound);
    if (overflow > 0 && allowFlip) {
        const int flipped = popupAxisPosition(
            anchorStart, anchorSpan, -offset, size, -anchorEdge, -gravityEdge);
        const int flippedOverflow = axisOverflow(flipped, size, minBound, maxBound);
        if (flippedOverflow == 0 || (!allowSlide && flippedOverflow < overflow)) {
            pos = flipped;
            overflow = flippedOverflow;
        }
    }
    // Embedded popups cannot extend past the WaylandAppView viewport; always keep
    // them inside [minBound, maxBound] if unconstrained placement overflows.
    if (overflow > 0 && (allowSlide || !allowResize || size <= available)) {
        if (size <= available) {
            pos = std::clamp(pos, minBound, maxBound - size);
        } else {
            pos = minBound;
        }
        overflow = axisOverflow(pos, size, minBound, maxBound);
    }
    if (overflow > 0 && (allowResize || size > available)) {
        const int clippedStart = std::max(pos, minBound);
        const int clippedEnd = std::min(pos + size, maxBound);
        if (clippedEnd > clippedStart) {
            pos = clippedStart;
            size = clippedEnd - clippedStart;
        } else {
            pos = minBound;
            size = available;
        }
    }
    *outPos = pos;
    *outSize = size;
}

void sendPopupConfigure(Surface* surface, Positioner* positioner) {
    if (!surface || !surface->xdgSurface || !surface->xdgPopup) return;
    auto* view = surface->view;
    const Positioner fallback{};
    const Positioner* p = positioner ? positioner : &fallback;
    int width = std::max(1, p->width);
    int height = std::max(1, p->height);

    const int viewWidth = std::max(1, static_cast<int>(std::lround(view->hostWidth / view->density)));
    const int viewHeight = std::max(1, static_cast<int>(std::lround(view->hostHeight / view->density)));
    int parentOriginX = 0;
    int parentOriginY = 0;
    if (surface->parent) {
        auto [px, py] = absolutePosition(surface->parent);
        if (surface->parent->windowGeometry.set) {
            px += surface->parent->windowGeometry.x;
            py += surface->parent->windowGeometry.y;
        }
        parentOriginX = px;
        parentOriginY = py;
    }
    const int minX = -parentOriginX;
    const int maxX = viewWidth - parentOriginX;
    const int minY = -parentOriginY;
    const int maxY = viewHeight - parentOriginY;

    const uint32_t adj = p->constraintAdjustment;
    const bool noExplicitConstraints = adj == XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_NONE;
    int x = 0;
    int y = 0;
    constrainPopupAxis(
        p->anchorX, p->anchorWidth, p->offsetX,
        anchorXEdge(p->anchor), gravityXEdge(p->gravity),
        minX, maxX,
        noExplicitConstraints || (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X) != 0,
        noExplicitConstraints || (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X) != 0,
        (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X) != 0,
        &x, &width);
    constrainPopupAxis(
        p->anchorY, p->anchorHeight, p->offsetY,
        anchorYEdge(p->anchor), gravityYEdge(p->gravity),
        minY, maxY,
        noExplicitConstraints || (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y) != 0,
        noExplicitConstraints || (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y) != 0,
        (adj & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y) != 0,
        &y, &height);

    surface->x = x;
    surface->y = y;
    raiseSurface(surface);
    xdg_popup_send_configure(surface->xdgPopup, x, y, width, height);
    xdg_surface_send_configure(surface->xdgSurface, nextSerial(view));
}


// ---- xdg-shell ------------------------------------------------------------

static void positionerDestroyed(wl_resource* resource) {
    delete static_cast<Positioner*>(wl_resource_get_user_data(resource));
}
static void positionerDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void positionerSetSize(wl_client*, wl_resource* resource, int32_t width, int32_t height) {
    if (auto* p = static_cast<Positioner*>(wl_resource_get_user_data(resource))) {
        p->width = width; p->height = height;
    }
}
static void positionerSetAnchorRect(wl_client*, wl_resource* resource, int32_t x, int32_t y,
                                    int32_t width, int32_t height) {
    if (auto* p = static_cast<Positioner*>(wl_resource_get_user_data(resource))) {
        p->anchorX = x; p->anchorY = y; p->anchorWidth = width; p->anchorHeight = height;
    }
}
static void positionerSetAnchor(wl_client*, wl_resource* resource, uint32_t anchor) {
    if (auto* p = static_cast<Positioner*>(wl_resource_get_user_data(resource))) p->anchor = anchor;
}
static void positionerSetGravity(wl_client*, wl_resource* resource, uint32_t gravity) {
    if (auto* p = static_cast<Positioner*>(wl_resource_get_user_data(resource))) p->gravity = gravity;
}
static void positionerSetConstraint(wl_client*, wl_resource* resource, uint32_t adjustment) {
    if (auto* p = static_cast<Positioner*>(wl_resource_get_user_data(resource))) {
        p->constraintAdjustment = adjustment;
    }
}
static void positionerSetOffset(wl_client*, wl_resource* resource, int32_t x, int32_t y) {
    if (auto* p = static_cast<Positioner*>(wl_resource_get_user_data(resource))) {
        p->offsetX = x; p->offsetY = y;
    }
}
static void positionerSetReactive(wl_client*, wl_resource*) {}
static void positionerSetParentSize(wl_client*, wl_resource*, int32_t, int32_t) {}
static void positionerSetParentConfigure(wl_client*, wl_resource*, uint32_t) {}

static void xdgSurfaceResourceDestroyed(wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) surface->xdgSurface = nullptr;
}
static void xdgSurfaceDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

static void toplevelResourceDestroyed(wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) surface->xdgToplevel = nullptr;
}
static void toplevelDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void toplevelSetParent(wl_client*, wl_resource*, wl_resource*) {}
static void toplevelSetTitle(wl_client*, wl_resource* resource, const char* title) {
    if (auto* surface = surfaceFromResource(resource)) {
        surface->title = title ? title : "";
        if (!surface->title.empty()) surface->view->title = surface->title;
    }
}
static void toplevelSetAppId(wl_client*, wl_resource*, const char*) {}
static void toplevelShowWindowMenu(wl_client*, wl_resource*, wl_resource*, uint32_t, int32_t, int32_t) {}
static void toplevelMove(wl_client*, wl_resource*, wl_resource*, uint32_t) {}
static void toplevelResize(wl_client*, wl_resource*, wl_resource*, uint32_t, uint32_t) {}
static void toplevelSetMaxSize(wl_client*, wl_resource*, int32_t, int32_t) {}
static void toplevelSetMinSize(wl_client*, wl_resource*, int32_t, int32_t) {}
static void toplevelSetMaximized(wl_client*, wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) sendToplevelConfigure(surface);
}
static void toplevelUnsetMaximized(wl_client*, wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) sendToplevelConfigure(surface);
}
static void toplevelSetFullscreen(wl_client*, wl_resource* resource, wl_resource*) {
    if (auto* surface = surfaceFromResource(resource)) {
        surface->fullscreenRequested = true;
        sendToplevelConfigure(surface);
    }
}
static void toplevelUnsetFullscreen(wl_client*, wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) {
        surface->fullscreenRequested = false;
        sendToplevelConfigure(surface);
    }
}
static void toplevelSetMinimized(wl_client*, wl_resource*) {}

static void xdgSurfaceGetToplevel(wl_client* client, wl_resource* resource, uint32_t id) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    surface->xdgToplevel = wl_resource_create(client, &xdg_toplevel_interface,
                                              wl_resource_get_version(resource), id);
    if (!surface->xdgToplevel) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surface->xdgToplevel, &g_toplevelImpl, surface,
                                   toplevelResourceDestroyed);
    sendToplevelConfigure(surface);
}

static void popupResourceDestroyed(wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) {
        if (surface->view->popupGrab && isDescendantOf(surface->view->popupGrab, surface)) {
            surface->view->popupGrab = nullptr;
        }
        surface->xdgPopup = nullptr;
    }
}
static void popupDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void popupGrab(wl_client*, wl_resource* resource, wl_resource*, uint32_t) {
    auto* surface = surfaceFromResource(resource);
    if (!surface || !surface->view) return;
    surface->view->popupGrab = surface;
    raiseSurface(surface);
}
static void popupReposition(wl_client*, wl_resource* resource, wl_resource* positionerResource,
                            uint32_t token) {
    auto* surface = surfaceFromResource(resource);
    auto* positioner = static_cast<Positioner*>(wl_resource_get_user_data(positionerResource));
    if (!surface) return;
    xdg_popup_send_repositioned(resource, token);
    sendPopupConfigure(surface, positioner);
}

static void xdgSurfaceGetPopup(wl_client* client, wl_resource* resource, uint32_t id,
                               wl_resource* parentResource, wl_resource* positionerResource) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    surface->parent = parentResource ? surfaceFromResource(parentResource) : rootSurface(surface->view);
    surface->xdgPopup = wl_resource_create(client, &xdg_popup_interface,
                                           wl_resource_get_version(resource), id);
    if (!surface->xdgPopup) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surface->xdgPopup, &g_popupImpl, surface, popupResourceDestroyed);
    auto* positioner = static_cast<Positioner*>(wl_resource_get_user_data(positionerResource));
    sendPopupConfigure(surface, positioner);
}

static void xdgSurfaceSetWindowGeometry(wl_client*, wl_resource* resource,
                                        int32_t x, int32_t y, int32_t width, int32_t height) {
    auto* surface = surfaceFromResource(resource);
    if (!surface) return;
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_INVALID_SIZE,
                               "window geometry must have positive width and height");
        return;
    }
    surface->pendingWindowGeometry = {
        .set = true,
        .x = x,
        .y = y,
        .width = width,
        .height = height,
    };
}
static void xdgSurfaceAckConfigure(wl_client*, wl_resource*, uint32_t) {}

static void xdgWmBaseDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void xdgWmBaseCreatePositioner(wl_client* client, wl_resource* resource, uint32_t id) {
    auto* positioner = new Positioner();
    wl_resource* result = wl_resource_create(client, &xdg_positioner_interface,
                                             wl_resource_get_version(resource), id);
    if (!result) {
        delete positioner;
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(result, &g_positionerImpl, positioner, positionerDestroyed);
}

static void xdgWmBaseGetSurface(wl_client* client, wl_resource* resource, uint32_t id,
                                wl_resource* surfaceResource) {
    auto* surface = surfaceFromResource(surfaceResource);
    if (!surface) return;
    surface->xdgSurface = wl_resource_create(client, &xdg_surface_interface,
                                             wl_resource_get_version(resource), id);
    if (!surface->xdgSurface) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surface->xdgSurface, &g_xdgSurfaceImpl, surface,
                                   xdgSurfaceResourceDestroyed);
}

static void xdgWmBasePong(wl_client*, wl_resource*, uint32_t) {}

void bindXdgWmBase(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* resource = wl_resource_create(client, &xdg_wm_base_interface, std::min(version, 3u), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_xdgWmBaseImpl, data, nullptr);
}

// ---- xdg-decoration --------------------------------------------------------

static void decorationResourceDestroyed(wl_resource* resource) {
    if (auto* surface = surfaceFromResource(resource)) surface->xdgDecoration = nullptr;
}

static void decorationManagerDestroy(wl_client*, wl_resource* resource) {
    wl_resource_destroy(resource);
}

static void toplevelDecorationDestroy(wl_client*, wl_resource* resource) {
    wl_resource_destroy(resource);
}

static void configureServerSideDecoration(Surface* surface) {
    if (!surface || !surface->xdgDecoration) return;
    zxdg_toplevel_decoration_v1_send_configure(
        surface->xdgDecoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    if (surface->xdgToplevel) sendToplevelConfigure(surface);
}

static void toplevelDecorationSetMode(wl_client*, wl_resource* resource, uint32_t) {
    configureServerSideDecoration(surfaceFromResource(resource));
}

static void toplevelDecorationUnsetMode(wl_client*, wl_resource* resource) {
    configureServerSideDecoration(surfaceFromResource(resource));
}

static void decorationManagerGetToplevelDecoration(wl_client* client, wl_resource* resource,
                                                    uint32_t id, wl_resource* toplevelResource) {
    auto* surface = surfaceFromResource(toplevelResource);
    if (!surface || !surface->xdgToplevel) return;
    if (surface->xdgDecoration) {
        wl_resource_post_error(resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                               "xdg_toplevel already has a decoration object");
        return;
    }
    surface->xdgDecoration = wl_resource_create(
        client, &zxdg_toplevel_decoration_v1_interface, std::min(wl_resource_get_version(resource), 1), id);
    if (!surface->xdgDecoration) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surface->xdgDecoration, &g_toplevelDecorationImpl, surface,
                                   decorationResourceDestroyed);
    configureServerSideDecoration(surface);
}

void bindDecorationManager(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* resource = wl_resource_create(
        client, &zxdg_decoration_manager_v1_interface, std::min(version, 1u), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_decorationManagerImpl, data, nullptr);
}


void initXdgInterfaces() {
    g_decorationManagerImpl.destroy = decorationManagerDestroy;
    g_decorationManagerImpl.get_toplevel_decoration = decorationManagerGetToplevelDecoration;
    g_toplevelDecorationImpl.destroy = toplevelDecorationDestroy;
    g_toplevelDecorationImpl.set_mode = toplevelDecorationSetMode;
    g_toplevelDecorationImpl.unset_mode = toplevelDecorationUnsetMode;

    g_xdgWmBaseImpl.destroy = xdgWmBaseDestroy;
    g_xdgWmBaseImpl.create_positioner = xdgWmBaseCreatePositioner;
    g_xdgWmBaseImpl.get_xdg_surface = xdgWmBaseGetSurface;
    g_xdgWmBaseImpl.pong = xdgWmBasePong;

    g_positionerImpl.destroy = positionerDestroy;
    g_positionerImpl.set_size = positionerSetSize;
    g_positionerImpl.set_anchor_rect = positionerSetAnchorRect;
    g_positionerImpl.set_anchor = positionerSetAnchor;
    g_positionerImpl.set_gravity = positionerSetGravity;
    g_positionerImpl.set_constraint_adjustment = positionerSetConstraint;
    g_positionerImpl.set_offset = positionerSetOffset;
    g_positionerImpl.set_reactive = positionerSetReactive;
    g_positionerImpl.set_parent_size = positionerSetParentSize;
    g_positionerImpl.set_parent_configure = positionerSetParentConfigure;

    g_xdgSurfaceImpl.destroy = xdgSurfaceDestroy;
    g_xdgSurfaceImpl.get_toplevel = xdgSurfaceGetToplevel;
    g_xdgSurfaceImpl.get_popup = xdgSurfaceGetPopup;
    g_xdgSurfaceImpl.set_window_geometry = xdgSurfaceSetWindowGeometry;
    g_xdgSurfaceImpl.ack_configure = xdgSurfaceAckConfigure;

    g_toplevelImpl.destroy = toplevelDestroy;
    g_toplevelImpl.set_parent = toplevelSetParent;
    g_toplevelImpl.set_title = toplevelSetTitle;
    g_toplevelImpl.set_app_id = toplevelSetAppId;
    g_toplevelImpl.show_window_menu = toplevelShowWindowMenu;
    g_toplevelImpl.move = toplevelMove;
    g_toplevelImpl.resize = toplevelResize;
    g_toplevelImpl.set_max_size = toplevelSetMaxSize;
    g_toplevelImpl.set_min_size = toplevelSetMinSize;
    g_toplevelImpl.set_maximized = toplevelSetMaximized;
    g_toplevelImpl.unset_maximized = toplevelUnsetMaximized;
    g_toplevelImpl.set_fullscreen = toplevelSetFullscreen;
    g_toplevelImpl.unset_fullscreen = toplevelUnsetFullscreen;
    g_toplevelImpl.set_minimized = toplevelSetMinimized;

    g_popupImpl.destroy = popupDestroy;
    g_popupImpl.grab = popupGrab;
    g_popupImpl.reposition = popupReposition;
}

} // namespace appview_internal
