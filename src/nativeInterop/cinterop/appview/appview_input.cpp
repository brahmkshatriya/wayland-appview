#include "appview_internal.h"

namespace appview_internal {

static struct wl_seat_interface g_seatImpl{};
static struct wl_pointer_interface g_pointerImpl{};
static struct wl_keyboard_interface g_keyboardImpl{};
static struct wl_data_device_manager_interface g_dataDeviceManagerImpl{};
static struct wl_data_source_interface g_dataSourceImpl{};
static struct wl_data_device_interface g_dataDeviceImpl{};
static struct wl_data_offer_interface g_dataOfferImpl{};
static struct zwp_text_input_manager_v3_interface g_textInputManagerImpl{};
static struct zwp_text_input_v3_interface g_textInputImpl{};

void sendKeyboardModifiers(AppView* view, wl_resource* keyboard) {
    if (!view || !keyboard || !view->xkbState) return;
    const uint32_t depressed = xkb_state_serialize_mods(view->xkbState, XKB_STATE_MODS_DEPRESSED);
    const uint32_t latched = xkb_state_serialize_mods(view->xkbState, XKB_STATE_MODS_LATCHED);
    const uint32_t locked = xkb_state_serialize_mods(view->xkbState, XKB_STATE_MODS_LOCKED);
    const uint32_t group = xkb_state_serialize_layout(view->xkbState, XKB_STATE_LAYOUT_EFFECTIVE);
    wl_keyboard_send_modifiers(keyboard, nextSerial(view), depressed, latched, locked, group);
}

static int createKeymapFd(AppView* view, size_t* outSize) {
    if (!view->xkbKeymap) return -1;
    char* text = xkb_keymap_get_as_string(view->xkbKeymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!text) return -1;
    const size_t size = std::strlen(text) + 1;
    char path[] = "/tmp/wayland-appview-keymap-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        free(text);
        return -1;
    }
    unlink(path);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        free(text);
        return -1;
    }
    ssize_t written = pwrite(fd, text, size, 0);
    free(text);
    if (written != static_cast<ssize_t>(size)) {
        close(fd);
        return -1;
    }
    *outSize = size;
    return fd;
}


void updateKeyboardFocus(AppView* view, Surface* target) {
    if (view->keyboardFocus == target) return;
    Surface* old = view->keyboardFocus;
    view->keyboardFocus = target;
    updateTextInputFocus(view, old, target);
    if (old && old->resource) {
        wl_client* client = wl_resource_get_client(old->resource);
        for (auto& seat : view->seats) {
            if (seat.client == client && seat.keyboard) {
                wl_keyboard_send_leave(seat.keyboard, nextSerial(view), old->resource);
            }
        }
    }
    if (target && target->resource) {
        wl_client* client = wl_resource_get_client(target->resource);
        sendClipboardSelectionToClient(view, client);
        for (auto& seat : view->seats) {
            if (seat.client == client && seat.keyboard) {
            wl_array keys;
            wl_array_init(&keys);
                wl_keyboard_send_enter(seat.keyboard, nextSerial(view), target->resource, &keys);
            wl_array_release(&keys);
                sendKeyboardModifiers(view, seat.keyboard);
            }
        }
    }
}

void updatePointerFocus(AppView* view, Surface* target, uint32_t time) {
    if (view->pointerFocus == target) return;
    Surface* old = view->pointerFocus;
    view->pointerFocus = target;
    if (old && old->resource) {
        wl_client* client = wl_resource_get_client(old->resource);
        for (auto& seat : view->seats) {
            if (seat.client == client && seat.pointer) {
                wl_pointer_send_leave(seat.pointer, nextSerial(view), old->resource);
                if (wl_resource_get_version(seat.pointer) >= WL_POINTER_FRAME_SINCE_VERSION)
                    wl_pointer_send_frame(seat.pointer);
            }
        }
    }
    if (target && target->resource) {
        auto [x, y] = absolutePosition(target);
        wl_client* client = wl_resource_get_client(target->resource);
        for (auto& seat : view->seats) {
            if (seat.client == client && seat.pointer) {
                wl_pointer_send_enter(seat.pointer, nextSerial(view), target->resource,
                                  wl_fixed_from_double(view->pointerX - x),
                                  wl_fixed_from_double(view->pointerY - y));
                if (wl_resource_get_version(seat.pointer) >= WL_POINTER_FRAME_SINCE_VERSION)
                    wl_pointer_send_frame(seat.pointer);
            }
        }
    }
    (void)time;
}

bool hostPointerInsideAppView(AppView* view) {
    if (!view || !view->pointerWindowOriginKnown) return true;
    float mouseX = 0.0f;
    float mouseY = 0.0f;
    SDL_GetMouseState(&mouseX, &mouseY);
    const double x = static_cast<double>(mouseX) * view->density;
    const double y = static_cast<double>(mouseY) * view->density;
    return x >= view->pointerWindowOriginX &&
           y >= view->pointerWindowOriginY &&
           x < view->pointerWindowOriginX + view->hostWidth &&
           y < view->pointerWindowOriginY + view->hostHeight;
}

void leaveAppViewPointer(AppView* view) {
    if (!view) return;
    updatePointerFocus(view, nullptr, nowMs());
    resetHostCursor(view);
    if (view->display) wl_display_flush_clients(view->display);
}


// ---- wl_seat / input ------------------------------------------------------

static void pointerResourceDestroyed(wl_resource* resource) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    if (!view) return;
    for (auto& seat : view->seats) if (seat.pointer == resource) seat.pointer = nullptr;
}
static void keyboardResourceDestroyed(wl_resource* resource) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    if (!view) return;
    for (auto& seat : view->seats) if (seat.keyboard == resource) seat.keyboard = nullptr;
}
static void seatResourceDestroyed(wl_resource* resource) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    if (!view) return;
    view->seats.erase(std::remove_if(view->seats.begin(), view->seats.end(),
                                    [resource](const auto& item) { return item.seat == resource; }),
                      view->seats.end());
}

static void pointerSetCursor(wl_client*, wl_resource* resource, uint32_t,
                             wl_resource* surfaceResource, int32_t hotspotX, int32_t hotspotY) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    if (!view) return;
    if (!surfaceResource) {
        resetHostCursor(view);
        SDL_HideCursor();
        return;
    }

    auto* surface = surfaceFromResource(surfaceResource);
    if (!surface) return;
    surface->cursorRole = true;
    view->cursorSurface = surface;
    view->cursorHotspotX = hotspotX;
    view->cursorHotspotY = hotspotY;
    applyHostCursor(view);
}
static void pointerRelease(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void keyboardRelease(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

static void seatGetPointer(wl_client* client, wl_resource* resource, uint32_t id) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    auto* binding = seatBindingForSeatResource(view, resource);
    if (!binding) return;
    binding->pointer = wl_resource_create(client, &wl_pointer_interface,
                                          std::min(wl_resource_get_version(resource), 7), id);
    if (!binding->pointer) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(binding->pointer, &g_pointerImpl, view, pointerResourceDestroyed);
}

static void seatGetKeyboard(wl_client* client, wl_resource* resource, uint32_t id) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    auto* binding = seatBindingForSeatResource(view, resource);
    if (!binding) return;
    binding->keyboard = wl_resource_create(client, &wl_keyboard_interface,
                                           std::min(wl_resource_get_version(resource), 7), id);
    if (!binding->keyboard) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(binding->keyboard, &g_keyboardImpl, view, keyboardResourceDestroyed);
    size_t size = 0;
    int fd = createKeymapFd(view, &size);
    if (fd >= 0) {
        wl_keyboard_send_keymap(binding->keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
                                static_cast<uint32_t>(size));
        close(fd);
    }
    if (wl_resource_get_version(binding->keyboard) >= 4) wl_keyboard_send_repeat_info(binding->keyboard, 25, 600);
}

static void seatGetTouch(wl_client*, wl_resource*, uint32_t) {}
static void seatRelease(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

void bindSeat(wl_client* client, void* data, uint32_t version, uint32_t id) {
    auto* view = static_cast<AppView*>(data);
    const uint32_t v = std::min(version, 7u);
    wl_resource* resource = wl_resource_create(client, &wl_seat_interface, v, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    view->seats.push_back({client, resource, nullptr, nullptr, nullptr});
    wl_resource_set_implementation(resource, &g_seatImpl, view, seatResourceDestroyed);
    wl_seat_send_capabilities(resource, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (v >= 2) wl_seat_send_name(resource, "appview-seat");
}

// ---- wl_data_device_manager ----------------------------------------------

static bool isTextMime(const std::string& mime) {
    return mime == "text/plain;charset=utf-8" || mime == "text/plain" ||
           mime == "UTF8_STRING" || mime == "STRING";
}

static const char* preferredTextMime(const DataSource* source) {
    if (!source) return nullptr;
    static constexpr const char* preferred[] = {
        "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING",
    };
    for (const char* candidate : preferred) {
        if (std::find(source->mimeTypes.begin(), source->mimeTypes.end(), candidate) != source->mimeTypes.end()) {
            return candidate;
        }
    }
    return nullptr;
}

static std::string readDataSourceText(DataSource* source) {
    const char* mime = preferredTextMime(source);
    if (!source || !source->resource || !mime) return {};
    int fds[2] = {-1, -1};
    if (pipe(fds) != 0) return {};
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    wl_data_source_send_send(source->resource, mime, fds[1]);
    wl_display_flush_clients(source->view->display);
    close(fds[1]);
    fds[1] = -1;

    std::string result;
    char buffer[4096];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(750);
    while (std::chrono::steady_clock::now() < deadline && result.size() < 16 * 1024 * 1024) {
        pollfd descriptor{fds[0], POLLIN | POLLHUP, 0};
        const int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count());
        const int ready = poll(&descriptor, 1, std::max(1, remaining));
        if (ready <= 0) break;
        if (descriptor.revents & POLLIN) {
            const ssize_t count = read(fds[0], buffer, sizeof(buffer));
            if (count > 0) result.append(buffer, static_cast<size_t>(count));
            else break;
        }
        if (descriptor.revents & POLLHUP) {
            while (true) {
                const ssize_t count = read(fds[0], buffer, sizeof(buffer));
                if (count <= 0) break;
                result.append(buffer, static_cast<size_t>(count));
            }
            break;
        }
    }
    close(fds[0]);
    return result;
}

static void dataOfferAccept(wl_client*, wl_resource*, uint32_t, const char*) {}
static void dataOfferDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void dataOfferFinish(wl_client*, wl_resource*) {}
static void dataOfferSetActions(wl_client*, wl_resource*, uint32_t, uint32_t) {}

static void dataOfferReceive(wl_client*, wl_resource* resource, const char* mimeType, int32_t fd) {
    auto* offer = static_cast<DataOffer*>(wl_resource_get_user_data(resource));
    if (!offer || !offer->view || !mimeType || !isTextMime(mimeType)) {
        close(fd);
        return;
    }
    char* clipboard = SDL_GetClipboardText();
    const char* text = clipboard ? clipboard : "";
    size_t remaining = std::strlen(text);
    const char* cursor = text;
    while (remaining > 0) {
        const ssize_t written = write(fd, cursor, remaining);
        if (written <= 0) break;
        cursor += written;
        remaining -= static_cast<size_t>(written);
    }
    if (clipboard) SDL_free(clipboard);
    close(fd);
}

static void dataOfferResourceDestroyed(wl_resource* resource) {
    delete static_cast<DataOffer*>(wl_resource_get_user_data(resource));
}

static wl_resource* createClipboardOffer(AppView* view, wl_resource* device) {
    if (!view || !device) return nullptr;
    wl_client* client = wl_resource_get_client(device);
    auto* offer = new DataOffer{view, nullptr};
    offer->resource = wl_resource_create(client, &wl_data_offer_interface,
                                         std::min(wl_resource_get_version(device), 3), 0);
    if (!offer->resource) {
        delete offer;
        wl_client_post_no_memory(client);
        return nullptr;
    }
    wl_resource_set_implementation(offer->resource, &g_dataOfferImpl, offer, dataOfferResourceDestroyed);
    wl_data_device_send_data_offer(device, offer->resource);
    wl_data_offer_send_offer(offer->resource, "text/plain;charset=utf-8");
    wl_data_offer_send_offer(offer->resource, "text/plain");
    wl_data_offer_send_offer(offer->resource, "UTF8_STRING");
    return offer->resource;
}

void sendClipboardSelectionToClient(AppView* view, wl_client* client) {
    if (!view || !client) return;
    for (auto& seat : view->seats) {
        if (seat.client != client || !seat.dataDevice) continue;
        wl_resource* offer = createClipboardOffer(view, seat.dataDevice);
        wl_data_device_send_selection(seat.dataDevice, offer);
    }
}

static void broadcastClipboardSelection(AppView* view) {
    if (!view || !view->keyboardFocus || !view->keyboardFocus->resource) return;
    sendClipboardSelectionToClient(view, wl_resource_get_client(view->keyboardFocus->resource));
}

static void dataSourceResourceDestroyed(wl_resource* resource) {
    auto* source = static_cast<DataSource*>(wl_resource_get_user_data(resource));
    if (!source) return;
    if (source->view && source->view->selectionSource == resource) source->view->selectionSource = nullptr;
    delete source;
}

static void dataSourceOffer(wl_client*, wl_resource* resource, const char* mimeType) {
    auto* source = static_cast<DataSource*>(wl_resource_get_user_data(resource));
    if (!source || !mimeType) return;
    source->mimeTypes.emplace_back(mimeType);
}
static void dataSourceDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void dataSourceSetActions(wl_client*, wl_resource*, uint32_t) {}

static void dataDeviceStartDrag(wl_client*, wl_resource*, wl_resource*, wl_resource*,
                                wl_resource*, uint32_t) {}

static void dataDeviceSetSelection(wl_client*, wl_resource* device, wl_resource* sourceResource,
                                   uint32_t) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(device));
    if (!view) return;
    if (!sourceResource) {
        if (view->selectionSource) wl_data_source_send_cancelled(view->selectionSource);
        view->selectionSource = nullptr;
        view->clipboardText.clear();
        SDL_SetClipboardText("");
        broadcastClipboardSelection(view);
        return;
    }
    auto* source = static_cast<DataSource*>(wl_resource_get_user_data(sourceResource));
    if (!source) return;
    if (view->selectionSource && view->selectionSource != sourceResource) {
        wl_data_source_send_cancelled(view->selectionSource);
    }
    view->selectionSource = sourceResource;
    std::string text = readDataSourceText(source);
    view->clipboardText = text;
    SDL_SetClipboardText(text.c_str());
    broadcastClipboardSelection(view);
}

static void dataDeviceResourceDestroyed(wl_resource* resource) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    if (!view) return;
    for (auto& seat : view->seats) if (seat.dataDevice == resource) seat.dataDevice = nullptr;
}
static void dataDeviceRelease(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

static void dataDeviceManagerCreateSource(wl_client* client, wl_resource* resource, uint32_t id) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    auto* source = new DataSource{view, nullptr, {}};
    source->resource = wl_resource_create(
        client, &wl_data_source_interface, std::min(wl_resource_get_version(resource), 3), id);
    if (!source->resource) {
        delete source;
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(source->resource, &g_dataSourceImpl, source, dataSourceResourceDestroyed);
}

static void dataDeviceManagerGetDevice(wl_client* client, wl_resource* resource, uint32_t id,
                                       wl_resource* seatResource) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(resource));
    wl_resource* device = wl_resource_create(
        client, &wl_data_device_interface, std::min(wl_resource_get_version(resource), 3), id);
    if (!device) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(device, &g_dataDeviceImpl, view, dataDeviceResourceDestroyed);
    if (auto* seat = seatBindingForSeatResource(view, seatResource)) seat->dataDevice = device;
    if (view->keyboardFocus && view->keyboardFocus->resource &&
        wl_resource_get_client(view->keyboardFocus->resource) == client) {
        wl_resource* offer = createClipboardOffer(view, device);
        wl_data_device_send_selection(device, offer);
    }
}

static void dataDeviceManagerRelease(wl_client*, wl_resource* resource) {
    wl_resource_destroy(resource);
}

void bindDataDeviceManager(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* resource = wl_resource_create(
        client, &wl_data_device_manager_interface, std::min(version, 3u), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_dataDeviceManagerImpl, data, nullptr);
}

void pollHostClipboard(AppView* view) {
    if (!view) return;
    const uint32_t now = nowMs();
    if (now - view->lastClipboardPollMs < 500) return;
    view->lastClipboardPollMs = now;
    char* clipboard = SDL_GetClipboardText();
    std::string text = clipboard ? clipboard : "";
    if (clipboard) SDL_free(clipboard);
    if (text == view->clipboardText) return;
    if (view->selectionSource) {
        wl_data_source_send_cancelled(view->selectionSource);
        view->selectionSource = nullptr;
    }
    view->clipboardText = std::move(text);
    broadcastClipboardSelection(view);
}

// ---- zwp_text_input_v3 ----------------------------------------------------

bool textInputIsActive(const TextInput* input) {
    return input && input->enabled && input->focus && input->view &&
           input->view->keyboardFocus == input->focus;
}

void stopOwnedHostTextInput(AppView* view) {
    if (!view || view->startedHostTextInputWindowId == 0) return;
    SDL_Window* ownedWindow = SDL_GetWindowFromID(view->startedHostTextInputWindowId);
    view->startedHostTextInputWindowId = 0;
    if (ownedWindow && SDL_TextInputActive(ownedWindow)) {
        SDL_StopTextInput(ownedWindow);
    }
}

void updateHostTextInputState(AppView* view) {
    if (!view) return;
    TextInput* active = nullptr;
    for (auto* input : view->textInputs) {
        if (textInputIsActive(input)) {
            active = input;
            break;
        }
    }
    SDL_Window* window = SDL_GetKeyboardFocus();
    const SDL_WindowID windowId = window ? SDL_GetWindowID(window) : 0;
    view->textInputWindowId.store(windowId, std::memory_order_release);
    if (!window || !active) {
        view->textInputWatchActive.store(false, std::memory_order_release);
        // Only stop SDL text input if AppView enabled it itself; host frameworks
        // like Compose keep SDL text input active for the lifetime of the window.
        stopOwnedHostTextInput(view);
        return;
    }
    if (view->startedHostTextInputWindowId != 0 &&
        view->startedHostTextInputWindowId != windowId) {
        stopOwnedHostTextInput(view);
    }
    if (!SDL_TextInputActive(window)) {
        if (SDL_StartTextInput(window) && SDL_TextInputActive(window)) {
            view->startedHostTextInputWindowId = windowId;
        }
    }
    view->textInputWatchActive.store(SDL_TextInputActive(window), std::memory_order_release);
    if (active->cursorWidth > 0 || active->cursorHeight > 0) {
        auto [surfaceX, surfaceY] = absolutePosition(active->focus);
        SDL_Rect rect{
            static_cast<int>(std::lround((surfaceX + active->cursorX) * view->density)),
            static_cast<int>(std::lround((surfaceY + active->cursorY) * view->density)),
            std::max(1, static_cast<int>(std::lround(active->cursorWidth * view->density))),
            std::max(1, static_cast<int>(std::lround(active->cursorHeight * view->density))),
        };
        SDL_SetTextInputArea(window, &rect, 0);
    }
}

void updateTextInputFocus(AppView* view, Surface* oldSurface, Surface* newSurface) {
    if (!view) return;
    for (auto* input : view->textInputs) {
        if (!input || !input->resource) continue;
        wl_client* client = wl_resource_get_client(input->resource);
        if (input->focus && oldSurface == input->focus) {
            zwp_text_input_v3_send_leave(input->resource, input->focus->resource);
            input->focus = nullptr;
        }
        if (newSurface && newSurface->resource && wl_resource_get_client(newSurface->resource) == client) {
            input->focus = newSurface;
            zwp_text_input_v3_send_enter(input->resource, newSurface->resource);
        }
    }
    updateHostTextInputState(view);
}

static void textInputDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void textInputEnable(wl_client*, wl_resource* resource) {
    if (auto* input = static_cast<TextInput*>(wl_resource_get_user_data(resource))) {
        input->pendingEnabled = true;
    }
}
static void textInputDisable(wl_client*, wl_resource* resource) {
    if (auto* input = static_cast<TextInput*>(wl_resource_get_user_data(resource))) {
        input->pendingEnabled = false;
    }
}
static void textInputSetSurroundingText(wl_client*, wl_resource* resource, const char* text,
                                        int32_t cursor, int32_t anchor) {
    if (auto* input = static_cast<TextInput*>(wl_resource_get_user_data(resource))) {
        input->surroundingText = text ? text : "";
        input->cursor = cursor;
        input->anchor = anchor;
    }
}
static void textInputSetTextChangeCause(wl_client*, wl_resource*, uint32_t) {}
static void textInputSetContentType(wl_client*, wl_resource*, uint32_t, uint32_t) {}
static void textInputSetCursorRectangle(wl_client*, wl_resource* resource, int32_t x, int32_t y,
                                        int32_t width, int32_t height) {
    if (auto* input = static_cast<TextInput*>(wl_resource_get_user_data(resource))) {
        input->cursorX = x;
        input->cursorY = y;
        input->cursorWidth = width;
        input->cursorHeight = height;
    }
}
static void textInputCommit(wl_client*, wl_resource* resource) {
    auto* input = static_cast<TextInput*>(wl_resource_get_user_data(resource));
    if (!input) return;
    input->enabled = input->pendingEnabled;
    input->commitSerial++;
    updateHostTextInputState(input->view);
}
static void textInputResourceDestroyed(wl_resource* resource) {
    auto* input = static_cast<TextInput*>(wl_resource_get_user_data(resource));
    if (!input) return;
    AppView* view = input->view;
    if (view) {
        view->textInputs.erase(std::remove(view->textInputs.begin(), view->textInputs.end(), input),
                               view->textInputs.end());
    }
    delete input;
    updateHostTextInputState(view);
}

static void textInputManagerDestroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }
static void textInputManagerGetTextInput(wl_client* client, wl_resource* manager, uint32_t id,
                                         wl_resource* seatResource) {
    auto* view = static_cast<AppView*>(wl_resource_get_user_data(manager));
    auto* input = new TextInput();
    input->view = view;
    input->seat = seatResource;
    input->resource = wl_resource_create(client, &zwp_text_input_v3_interface,
                                         std::min(wl_resource_get_version(manager), 1), id);
    if (!input->resource) {
        delete input;
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(input->resource, &g_textInputImpl, input, textInputResourceDestroyed);
    view->textInputs.push_back(input);
    if (view->keyboardFocus && view->keyboardFocus->resource &&
        wl_resource_get_client(view->keyboardFocus->resource) == client) {
        input->focus = view->keyboardFocus;
        zwp_text_input_v3_send_enter(input->resource, input->focus->resource);
    }
}

void bindTextInputManager(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* resource = wl_resource_create(client, &zwp_text_input_manager_v3_interface,
                                               std::min(version, 1u), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &g_textInputManagerImpl, data, nullptr);
}

int utf8ByteOffsetForCharacters(const std::string& text, int characters) {
    if (characters < 0) return -1;
    size_t offset = 0;
    int consumed = 0;
    while (offset < text.size() && consumed < characters) {
        const unsigned char lead = static_cast<unsigned char>(text[offset]);
        size_t width = 1;
        if ((lead & 0xe0u) == 0xc0u) width = 2;
        else if ((lead & 0xf0u) == 0xe0u) width = 3;
        else if ((lead & 0xf8u) == 0xf0u) width = 4;
        offset = std::min(text.size(), offset + width);
        consumed++;
    }
    return static_cast<int>(offset);
}

bool SDLCALL appViewEventWatch(void* userdata, SDL_Event* event) {
    auto* view = static_cast<AppView*>(userdata);
    if (!view || !event || !view->textInputWatchActive.load(std::memory_order_acquire)) return true;
    const SDL_WindowID expectedWindow = view->textInputWindowId.load(std::memory_order_acquire);
    PendingTextEvent pending;
    if (event->type == SDL_EVENT_TEXT_EDITING) {
        if (expectedWindow && event->edit.windowID != expectedWindow) return true;
        pending.type = PendingTextEventType::Preedit;
        pending.text = event->edit.text ? event->edit.text : "";
        pending.cursorBeginCharacters = event->edit.start;
        pending.cursorEndCharacters = event->edit.start < 0 || event->edit.length < 0
            ? -1
            : event->edit.start + event->edit.length;
    } else if (event->type == SDL_EVENT_TEXT_INPUT) {
        if (expectedWindow && event->text.windowID != expectedWindow) return true;
        pending.type = PendingTextEventType::Commit;
        pending.text = event->text.text ? event->text.text : "";
    } else {
        return true;
    }
    std::lock_guard<std::mutex> lock(view->textEventMutex);
    view->pendingTextEvents.push_back(std::move(pending));
    return true;
}

void ensureAppViewEventWatch(AppView* view) {
    if (!view || view->eventWatchInstalled) return;
    if (SDL_AddEventWatch(appViewEventWatch, view)) view->eventWatchInstalled = true;
}

void processPendingTextEvents(AppView* view) {
    if (!view) return;
    std::vector<PendingTextEvent> pending;
    {
        std::lock_guard<std::mutex> lock(view->textEventMutex);
        pending.swap(view->pendingTextEvents);
    }
    for (const auto& event : pending) {
        for (auto* input : view->textInputs) {
            if (!textInputIsActive(input) || !input->resource) continue;
            if (event.type == PendingTextEventType::Preedit) {
                const int begin = utf8ByteOffsetForCharacters(event.text, event.cursorBeginCharacters);
                const int end = utf8ByteOffsetForCharacters(event.text, event.cursorEndCharacters);
                zwp_text_input_v3_send_preedit_string(input->resource, event.text.c_str(), begin, end);
            } else {
                zwp_text_input_v3_send_commit_string(input->resource, event.text.c_str());
                zwp_text_input_v3_send_preedit_string(input->resource, nullptr, 0, 0);
            }
            zwp_text_input_v3_send_done(input->resource, input->commitSerial);
        }
    }
}


void initInputInterfaces() {
    g_seatImpl.get_pointer = seatGetPointer;
    g_seatImpl.get_keyboard = seatGetKeyboard;
    g_seatImpl.get_touch = seatGetTouch;
    g_seatImpl.release = seatRelease;
    g_pointerImpl.set_cursor = pointerSetCursor;
    g_pointerImpl.release = pointerRelease;
    g_keyboardImpl.release = keyboardRelease;

    g_dataDeviceManagerImpl.create_data_source = dataDeviceManagerCreateSource;
    g_dataDeviceManagerImpl.get_data_device = dataDeviceManagerGetDevice;
    g_dataSourceImpl.offer = dataSourceOffer;
    g_dataSourceImpl.destroy = dataSourceDestroy;
    g_dataSourceImpl.set_actions = dataSourceSetActions;
    g_dataDeviceImpl.start_drag = dataDeviceStartDrag;
    g_dataDeviceImpl.set_selection = dataDeviceSetSelection;
    g_dataDeviceImpl.release = dataDeviceRelease;
    g_dataOfferImpl.accept = dataOfferAccept;
    g_dataOfferImpl.receive = dataOfferReceive;
    g_dataOfferImpl.destroy = dataOfferDestroy;
    g_dataOfferImpl.finish = dataOfferFinish;
    g_dataOfferImpl.set_actions = dataOfferSetActions;

    g_textInputManagerImpl.destroy = textInputManagerDestroy;
    g_textInputManagerImpl.get_text_input = textInputManagerGetTextInput;
    g_textInputImpl.destroy = textInputDestroy;
    g_textInputImpl.enable = textInputEnable;
    g_textInputImpl.disable = textInputDisable;
    g_textInputImpl.set_surrounding_text = textInputSetSurroundingText;
    g_textInputImpl.set_text_change_cause = textInputSetTextChangeCause;
    g_textInputImpl.set_content_type = textInputSetContentType;
    g_textInputImpl.set_cursor_rectangle = textInputSetCursorRectangle;
    g_textInputImpl.commit = textInputCommit;
}

} // namespace appview_internal
