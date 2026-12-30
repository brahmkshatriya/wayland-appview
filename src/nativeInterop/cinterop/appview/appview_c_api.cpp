#include "appview_internal.h"

namespace appview_internal {

static bool g_interfacesInitialized = false;

static void initializeInterfaces() {
    if (g_interfacesInitialized) return;
    g_interfacesInitialized = true;
    initSurfaceInterfaces();
    initXdgInterfaces();
    initInputInterfaces();
    initDmabufInterfaces();
}

static bool spawnPendingChild(AppView* view) {
    if (!view || view->pendingCommand.empty() || view->childPid > 0) return true;
    const std::string command = std::exchange(view->pendingCommand, {});
    pid_t pid = fork();
    if (pid < 0) {
        setError(view, std::string("fork failed: ") + std::strerror(errno));
        return false;
    }
    if (pid == 0) {
        setpgid(0, 0);
        setenv("WAYLAND_DISPLAY", view->socketName.c_str(), 1);
        setenv("GDK_BACKEND", "wayland", 1);
        setenv("QT_QPA_PLATFORM", "wayland", 1);
        setenv("SDL_VIDEODRIVER", "wayland", 1);
        setenv("MOZ_ENABLE_WAYLAND", "1", 1);
        execl("/bin/sh", "sh", "-lc", command.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    setpgid(pid, pid);
    view->childPid = pid;
    view->childPgid = pid;
    return true;
}


static bool initializeXkb(AppView* view) {
    view->xkbContext = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!view->xkbContext) return false;
    view->xkbKeymap = xkb_keymap_new_from_names(view->xkbContext, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!view->xkbKeymap) return false;
    view->xkbState = xkb_state_new(view->xkbKeymap);
    return view->xkbState != nullptr;
}

static bool initializeWayland(AppView* view) {
    initializeInterfaces();
    view->display = wl_display_create();
    if (!view->display) {
        setError(view, "wl_display_create failed");
        return false;
    }
    view->loop = wl_display_get_event_loop(view->display);
    const char* socket = wl_display_add_socket_auto(view->display);
    if (!socket) {
        setError(view, std::string("wl_display_add_socket_auto failed: ") + std::strerror(errno));
        return false;
    }
    view->socketName = socket;
    if (wl_display_init_shm(view->display) != 0) {
        setError(view, "wl_display_init_shm failed");
        return false;
    }
    view->compositorGlobal = wl_global_create(view->display, &wl_compositor_interface, 5, view, bindCompositor);
    view->subcompositorGlobal = wl_global_create(view->display, &wl_subcompositor_interface, 1, view, bindSubcompositor);
    view->xdgGlobal = wl_global_create(view->display, &xdg_wm_base_interface, 3, view, bindXdgWmBase);
    view->outputGlobal = wl_global_create(view->display, &wl_output_interface, 4, view, bindOutput);
    view->seatGlobal = wl_global_create(view->display, &wl_seat_interface, 7, view, bindSeat);
    view->dataDeviceGlobal = wl_global_create(
        view->display, &wl_data_device_manager_interface, 3, view, bindDataDeviceManager);
    view->viewporterGlobal = wl_global_create(view->display, &wp_viewporter_interface, 1, view, bindViewporter);
    view->fractionalScaleGlobal = wl_global_create(
        view->display, &wp_fractional_scale_manager_v1_interface, 1, view, bindFractionalScaleManager);
    view->decorationGlobal = wl_global_create(
        view->display, &zxdg_decoration_manager_v1_interface, 1, view, bindDecorationManager);
    view->textInputGlobal = wl_global_create(
        view->display, &zwp_text_input_manager_v3_interface, 1, view, bindTextInputManager);
    if (!view->compositorGlobal || !view->subcompositorGlobal || !view->xdgGlobal ||
        !view->outputGlobal || !view->seatGlobal || !view->dataDeviceGlobal ||
        !view->viewporterGlobal || !view->fractionalScaleGlobal || !view->decorationGlobal ||
        !view->textInputGlobal) {
        setError(view, "failed to create one or more Wayland globals");
        return false;
    }
    if (!initializeXkb(view)) {
        setError(view, "failed to initialize xkbcommon keymap");
        return false;
    }
    return true;
}


static void reapChild(AppView* view) {
    if (!view || view->childPid <= 0) return;
    int status = 0;
    pid_t result = waitpid(view->childPid, &status, WNOHANG);
    if (result == view->childPid) {
        view->childPid = -1;
        if (view->childPgid > 0) {
            kill(-view->childPgid, SIGTERM);
            view->childPgid = -1;
        }
    }
}


} // namespace appview_internal

using namespace appview_internal;

struct appview : AppView {};

extern "C" appview_t* appview_create(void) {
    auto* view = new appview();
    if (!initializeWayland(view)) {
        // Keep the object alive so Kotlin can surface appview_error().
    }
    return view;
}

extern "C" void appview_destroy(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;
    view->textInputWatchActive.store(false, std::memory_order_release);
    if (view->eventWatchInstalled) {
        SDL_RemoveEventWatch(appViewEventWatch, view);
        view->eventWatchInstalled = false;
    }
    appview_terminate(view);
    if (view->cursorSurface || view->customCursor) resetHostCursor(view);
    collectRetiredHostCursors(view, true);
    if (view->renderer.initialized) {
        glDeleteBuffers(1, &view->renderer.vbo);
        glDeleteVertexArrays(1, &view->renderer.vao);
        glDeleteProgram(view->renderer.program);
    }
    if (view->xkbState) xkb_state_unref(view->xkbState);
    if (view->xkbKeymap) xkb_keymap_unref(view->xkbKeymap);
    if (view->xkbContext) xkb_context_unref(view->xkbContext);
    if (view->display) wl_display_destroy(view->display);
    delete view;
}

extern "C" const char* appview_socket_name(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    return view ? view->socketName.c_str() : "";
}

extern "C" const char* appview_error(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    return view ? view->error.c_str() : "invalid appview";
}

extern "C" const char* appview_title(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    return view ? view->title.c_str() : "";
}

extern "C" int appview_child_pid(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return -1;
    reapChild(view);
    if (view->childPid > 0) return static_cast<int>(view->childPid);
    return view->pendingCommand.empty() ? -1 : 0;
}

extern "C" int appview_is_mapped(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return 0;
    return rootSurface(view) ? 1 : 0;
}

extern "C" int appview_fullscreen_requested(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return 0;
    for (auto& surface : view->surfaces) {
        if (surface->xdgToplevel && surface->fullscreenRequested) return 1;
    }
    return 0;
}

extern "C" int appview_launch(appview_t* opaque, const char* command) {
    auto* view = static_cast<appview*>(opaque);
    if (!view || !view->display || !command || !*command) return 0;
    appview_terminate(view);
    view->pendingCommand = command;
    view->error.clear();
    view->sceneDirty = true;
    return 1;
}

extern "C" void appview_terminate(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;
    view->pendingCommand.clear();
    for (auto& surface : view->surfaces) surface->fullscreenRequested = false;
    if (view->cursorSurface || view->customCursor) resetHostCursor(view);
    if (view->childPid > 0 || view->childPgid > 0) {
        const pid_t pgid = view->childPgid > 0 ? view->childPgid : view->childPid;
        if (pgid > 0) kill(-pgid, SIGTERM);
        if (view->childPid > 0) {
            for (int i = 0; i < 30; ++i) {
                int status = 0;
                pid_t result = waitpid(view->childPid, &status, WNOHANG);
                if (result == view->childPid) {
                    view->childPid = -1;
                    break;
                }
                usleep(10000);
            }
        }
        if (view->childPid > 0) {
            if (pgid > 0) kill(-pgid, SIGKILL);
            waitpid(view->childPid, nullptr, 0);
            view->childPid = -1;
        }
        view->childPgid = -1;
    }
    view->pointerFocus = nullptr;
    view->pointerImplicitGrab = nullptr;
    view->pressedPointerButtons = 0;
    view->keyboardFocus = nullptr;
    view->popupGrab = nullptr;
    if (view->display) {
        wl_display_destroy_clients(view->display);
        wl_event_loop_dispatch(view->loop, 0);
    }
    view->textInputWatchActive.store(false, std::memory_order_release);
    stopOwnedHostTextInput(view);
    view->surfaces.erase(
        std::remove_if(view->surfaces.begin(), view->surfaces.end(),
                       [](const auto& surface) { return !surface->resource; }),
        view->surfaces.end());
    view->title = "Embedded application";
    view->sceneDirty = true;
}

extern "C" int appview_render(appview_t* opaque, int framebuffer, int width, int height, float density) {
    auto* view = static_cast<appview*>(opaque);
    if (!view || !view->display) return 0;
    ++view->renderSequence;
    collectRetiredHostCursors(view);
    ensureAppViewEventWatch(view);
    const float newDensity = std::max(0.1f, density);
    const bool densityChanged = std::fabs(view->density - newDensity) > 0.001f;
    const bool sizeChanged = view->hostWidth != width || view->hostHeight != height || densityChanged;
    view->hostWidth = std::max(1, width);
    view->hostHeight = std::max(1, height);
    view->density = newDensity;
    if (!hostPointerInsideAppView(view) &&
        (view->pointerFocus || view->cursorSurface || view->customCursor)) {
        leaveAppViewPointer(view);
    }
    if (!initializeEgl(view)) return 0;
    ensureDmabufGlobal(view);
    if (!view->dmabufGlobal) return 0;
    if (!spawnPendingChild(view)) return 0;
    wl_event_loop_dispatch(view->loop, 0);
    processPendingTextEvents(view);
    pollHostClipboard(view);
    wl_display_flush_clients(view->display);
    reapChild(view);
    if (sizeChanged) {
        view->sceneDirty = true;
        broadcastOutputState(view);
        for (auto& surface : view->surfaces) {
            if (surface->xdgToplevel) sendToplevelConfigure(surface.get());
            if (densityChanged && surface->fractionalScale) {
                wp_fractional_scale_v1_send_preferred_scale(
                    surface->fractionalScale, preferredFractionalScale(view));
            }
        }
    }
    return renderScene(view, framebuffer) ? 1 : 0;
}

extern "C" void appview_pointer_motion(appview_t* opaque, int x, int y, unsigned int timeMs) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;

    float mouseX = 0.0f;
    float mouseY = 0.0f;
    SDL_GetMouseState(&mouseX, &mouseY);
    const double mousePixelX = static_cast<double>(mouseX) * view->density;
    const double mousePixelY = static_cast<double>(mouseY) * view->density;

    // NativeView currently folds Compose Enter/Exit events into an ordinary
    // InteropPointerEventType.Move. Establish the view's window-space origin
    // while the host pointer is known to be inside, then use SDL's current
    // pointer position to detect a real exit even if Compose reports the last
    // in-bounds local position for its Exit event.
    if (!view->pointerWindowOriginKnown) {
        view->pointerWindowOriginX = mousePixelX - x;
        view->pointerWindowOriginY = mousePixelY - y;
        view->pointerWindowOriginKnown = true;
    } else if (hostPointerInsideAppView(view)) {
        view->pointerWindowOriginX = mousePixelX - x;
        view->pointerWindowOriginY = mousePixelY - y;
    } else {
        leaveAppViewPointer(view);
        return;
    }

    view->pointerX = x / view->density;
    view->pointerY = y / view->density;
    Surface* target =
        view->pointerImplicitGrab && view->pointerImplicitGrab->resource
            ? view->pointerImplicitGrab
            : hitTest(view, view->pointerX, view->pointerY);
    if (!view->pointerImplicitGrab) updatePointerFocus(view, target, timeMs);
    if (!target || !target->resource) return;
    wl_client* client = wl_resource_get_client(target->resource);
    auto [sx, sy] = absolutePosition(target);
    for (auto& seat : view->seats) {
        if (seat.client != client || !seat.pointer) continue;
        wl_pointer_send_motion(seat.pointer, timeMs ? timeMs : nowMs(),
                               wl_fixed_from_double(view->pointerX - sx),
                               wl_fixed_from_double(view->pointerY - sy));
        if (wl_resource_get_version(seat.pointer) >= WL_POINTER_FRAME_SINCE_VERSION)
            wl_pointer_send_frame(seat.pointer);
    }
    wl_display_flush_clients(view->display);
}

extern "C" void appview_pointer_leave(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;
    leaveAppViewPointer(view);
}

extern "C" void appview_pointer_button(appview_t* opaque, int button, int pressed,
                                        unsigned int timeMs) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;
    const uint32_t eventTime = timeMs ? timeMs : nowMs();
    const uint32_t buttonBit =
        button == 2 ? (1u << 1) : button == 3 ? (1u << 2) : (1u << 0);
    Surface* hit = hitTest(view, view->pointerX, view->pointerY);
    Surface* target =
        view->pointerImplicitGrab && view->pointerImplicitGrab->resource
            ? view->pointerImplicitGrab
            : hit;
    if (pressed && view->popupGrab && (!target || !isDescendantOf(target, view->popupGrab))) {
        Surface* popup = view->popupGrab;
        view->popupGrab = nullptr;
        if (popup->xdgPopup) xdg_popup_send_popup_done(popup->xdgPopup);
        updatePointerFocus(view, target, eventTime);
        wl_display_flush_clients(view->display);
        return;
    }
    if (!view->pointerImplicitGrab && target != view->pointerFocus) {
        updatePointerFocus(view, target, eventTime);
    }
    if (!view->pointerFocus || !view->pointerFocus->resource) return;
    if (pressed && view->pressedPointerButtons == 0) {
        view->pointerImplicitGrab = view->pointerFocus;
    }
    wl_client* client = wl_resource_get_client(view->pointerFocus->resource);
    uint32_t linuxButton = BTN_LEFT;
    if (button == 2) linuxButton = BTN_MIDDLE;
    else if (button == 3) linuxButton = BTN_RIGHT;
    for (auto& seat : view->seats) {
        if (seat.client != client || !seat.pointer) continue;
        wl_pointer_send_button(seat.pointer, nextSerial(view), eventTime, linuxButton,
                               pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        if (wl_resource_get_version(seat.pointer) >= WL_POINTER_FRAME_SINCE_VERSION)
            wl_pointer_send_frame(seat.pointer);
    }
    if (pressed) {
        view->pressedPointerButtons |= buttonBit;
        // Pointer interaction inside an xdg_popup must not steal keyboard/IME
        // focus from the owning toplevel. Firefox destroys its context menu
        // immediately if the compositor enters keyboard focus on the popup.
        if (!isInPopupTree(view->pointerFocus)) {
            updateKeyboardFocus(view, keyboardFocusTarget(view->pointerFocus));
        }
    } else {
        view->pressedPointerButtons &= ~buttonBit;
        if (view->pressedPointerButtons == 0) {
            view->pointerImplicitGrab = nullptr;
            Surface* next = hitTest(view, view->pointerX, view->pointerY);
            if (next != view->pointerFocus) updatePointerFocus(view, next, eventTime);
        }
    }
    wl_display_flush_clients(view->display);
}

extern "C" void appview_scroll(appview_t* opaque, double dx, double dy, unsigned int timeMs) {
    auto* view = static_cast<appview*>(opaque);
    if (!view || !view->pointerFocus || !view->pointerFocus->resource) return;
    wl_client* client = wl_resource_get_client(view->pointerFocus->resource);
    const uint32_t time = timeMs ? timeMs : nowMs();
    for (auto& seat : view->seats) {
        if (seat.client != client || !seat.pointer) continue;
        const uint32_t version = wl_resource_get_version(seat.pointer);
        if (version >= 5) wl_pointer_send_axis_source(seat.pointer, WL_POINTER_AXIS_SOURCE_WHEEL);
        if (std::fabs(dx) > 0.001) wl_pointer_send_axis(seat.pointer, time,
                                                       WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                                       wl_fixed_from_double(dx * 12.0));
        if (std::fabs(dy) > 0.001) wl_pointer_send_axis(seat.pointer, time,
                                                       WL_POINTER_AXIS_VERTICAL_SCROLL,
                                                       wl_fixed_from_double(dy * 12.0));
        if (version >= 5) wl_pointer_send_frame(seat.pointer);
    }
    wl_display_flush_clients(view->display);
}

static bool hostTextInputDelivering(AppView* view) {
    if (!view || !view->eventWatchInstalled) return false;
    if (!view->textInputWatchActive.load(std::memory_order_acquire)) return false;
    SDL_Window* window = SDL_GetKeyboardFocus();
    if (!window || !SDL_TextInputActive(window)) return false;
    const SDL_WindowID expected = view->textInputWindowId.load(std::memory_order_acquire);
    return !expected || SDL_GetWindowID(window) == expected;
}

static bool isTextInputHandledKey(AppView* view, unsigned int evdevKey) {
    if (!view || !view->xkbState) return false;
    const bool ctrl = xkb_state_mod_name_is_active(
        view->xkbState, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    const bool alt = xkb_state_mod_name_is_active(
        view->xkbState, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
    const bool logo = xkb_state_mod_name_is_active(
        view->xkbState, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0;
    if (ctrl || alt || logo) return false;
    const xkb_keysym_t sym = xkb_state_key_get_one_sym(view->xkbState, evdevKey + 8);
    if (sym >= XKB_KEY_dead_grave && sym <= XKB_KEY_dead_greek) return true;
    const uint32_t utf32 = xkb_state_key_get_utf32(view->xkbState, evdevKey + 8);
    return utf32 >= 0x20u && utf32 != 0x7fu;
}

extern "C" void appview_key(appview_t* opaque, unsigned int evdevKey, int pressed,
                             unsigned int timeMs) {
    auto* view = static_cast<appview*>(opaque);
    if (!view || !view->hostFocused) return;
    Surface* target = view->keyboardFocus ? view->keyboardFocus : rootSurface(view);
    if (!target || !target->resource) return;
    wl_client* client = wl_resource_get_client(target->resource);
    if (view->keyboardFocus != target) updateKeyboardFocus(view, target);

    if (!pressed) {
        auto it = std::find(view->suppressedTextKeys.begin(), view->suppressedTextKeys.end(), evdevKey);
        if (it != view->suppressedTextKeys.end()) {
            view->suppressedTextKeys.erase(it);
            if (view->xkbState) xkb_state_update_key(view->xkbState, evdevKey + 8, XKB_KEY_UP);
            return;
        }
    } else if (hostTextInputDelivering(view) && isTextInputHandledKey(view, evdevKey)) {
        if (std::find(view->suppressedTextKeys.begin(), view->suppressedTextKeys.end(), evdevKey) ==
            view->suppressedTextKeys.end()) {
            view->suppressedTextKeys.push_back(evdevKey);
        }
        if (view->xkbState) xkb_state_update_key(view->xkbState, evdevKey + 8, XKB_KEY_DOWN);
        return;
    }

    // Flush any queued SDL text-input commits before delivering non-text keys
    // (e.g. Enter/Backspace) so typed characters always arrive in order.
    processPendingTextEvents(view);

    if (view->xkbState) {
        xkb_state_update_key(view->xkbState, evdevKey + 8,
                             pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    }
    for (auto& seat : view->seats) {
        if (seat.client != client || !seat.keyboard) continue;
        wl_keyboard_send_key(seat.keyboard, nextSerial(view), timeMs ? timeMs : nowMs(), evdevKey,
                             pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
        sendKeyboardModifiers(view, seat.keyboard);
    }
    wl_display_flush_clients(view->display);
}

extern "C" void appview_set_focused(appview_t* opaque, int focused) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;
    const bool nextFocused = focused != 0;
    const bool changed = view->hostFocused != nextFocused;
    view->hostFocused = nextFocused;
    if (!nextFocused) view->suppressedTextKeys.clear();
    updateKeyboardFocus(view, view->hostFocused ? rootSurface(view) : nullptr);
    if (changed) {
        for (auto& surface : view->surfaces) {
            if (surface->xdgToplevel) sendToplevelConfigure(surface.get());
        }
    }
    wl_display_flush_clients(view->display);
}

extern "C" int appview_text_input_active(appview_t* opaque) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return 0;
    for (auto* input : view->textInputs) {
        if (textInputIsActive(input)) return 1;
    }
    return 0;
}

extern "C" void appview_text_input_preedit(appview_t* opaque, const char* text,
                                            int cursorBegin, int cursorEnd) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;
    for (auto* input : view->textInputs) {
        if (!textInputIsActive(input) || !input->resource) continue;
        zwp_text_input_v3_send_preedit_string(
            input->resource, text ? text : "", cursorBegin, cursorEnd);
        zwp_text_input_v3_send_done(input->resource, input->commitSerial);
    }
    if (view->display) wl_display_flush_clients(view->display);
}

extern "C" void appview_text_input_commit(appview_t* opaque, const char* text) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;
    for (auto* input : view->textInputs) {
        if (!textInputIsActive(input) || !input->resource) continue;
        zwp_text_input_v3_send_commit_string(input->resource, text ? text : "");
        zwp_text_input_v3_send_preedit_string(input->resource, nullptr, 0, 0);
        zwp_text_input_v3_send_done(input->resource, input->commitSerial);
    }
    if (view->display) wl_display_flush_clients(view->display);
}

extern "C" void appview_text_input_delete_surrounding(appview_t* opaque,
                                                        unsigned int beforeLength,
                                                        unsigned int afterLength) {
    auto* view = static_cast<appview*>(opaque);
    if (!view) return;
    for (auto* input : view->textInputs) {
        if (!textInputIsActive(input) || !input->resource) continue;
        zwp_text_input_v3_send_delete_surrounding_text(input->resource, beforeLength, afterLength);
        zwp_text_input_v3_send_done(input->resource, input->commitSerial);
    }
    if (view->display) wl_display_flush_clients(view->display);
}
