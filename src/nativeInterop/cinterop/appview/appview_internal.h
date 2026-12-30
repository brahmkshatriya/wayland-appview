#include "appview.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <SDL3/SDL.h>
#include <libdrm/drm_fourcc.h>
#include <linux/input-event-codes.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include "linux-dmabuf-unstable-v1-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "fractional-scale-v1-server-protocol.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "text-input-unstable-v3-server-protocol.h"
#include "xdg-shell-server-protocol.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <unordered_map>
#include <vector>


namespace appview_internal {

struct AppView;
struct Surface;

struct DmaPlane {
    int fd = -1;
    uint32_t offset = 0;
    uint32_t stride = 0;
    uint64_t modifier = DRM_FORMAT_MOD_INVALID;
    bool set = false;
};

struct DmaBuffer {
    wl_resource* resource = nullptr;
    int width = 0;
    int height = 0;
    uint32_t format = 0;
    uint32_t flags = 0;
    std::array<DmaPlane, 4> planes{};

    ~DmaBuffer() {
        for (auto& plane : planes) {
            if (plane.fd >= 0) close(plane.fd);
            plane.fd = -1;
        }
    }
};

struct DmaParams {
    AppView* view = nullptr;
    wl_resource* resource = nullptr;
    std::array<DmaPlane, 4> planes{};
    bool used = false;

    ~DmaParams() {
        for (auto& plane : planes) {
            if (plane.fd >= 0) close(plane.fd);
            plane.fd = -1;
        }
    }
};

struct Positioner {
    int width = 320;
    int height = 240;
    int anchorX = 0;
    int anchorY = 0;
    int anchorWidth = 1;
    int anchorHeight = 1;
    int offsetX = 0;
    int offsetY = 0;
    uint32_t anchor = XDG_POSITIONER_ANCHOR_NONE;
    uint32_t gravity = XDG_POSITIONER_GRAVITY_NONE;
    uint32_t constraintAdjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_NONE;
};

struct RegionRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

struct RegionData {
    std::vector<RegionRect> rects;
};

struct InputRegionState {
    // null wl_region means the default infinite input region, clipped later to
    // the surface bounds. A non-default state with no rectangles is empty.
    bool defaultRegion = true;
    std::vector<RegionRect> rects;
};

struct ViewportState {
    bool sourceSet = false;
    double sourceX = 0.0;
    double sourceY = 0.0;
    double sourceWidth = 0.0;
    double sourceHeight = 0.0;
    bool destinationSet = false;
    int destinationWidth = -1;
    int destinationHeight = -1;
};

struct WindowGeometryState {
    bool set = false;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

struct Surface {
    AppView* view = nullptr;
    wl_resource* resource = nullptr;
    wl_resource* pendingBuffer = nullptr;
    wl_resource* currentBuffer = nullptr;
    bool hasPendingAttach = false;
    wl_resource* cachedBuffer = nullptr;
    bool hasCachedAttach = false;
    bool hasCachedCommit = false;
    std::vector<wl_resource*> retiredBuffers;
    std::vector<wl_resource*> pendingFrameCallbacks;
    std::vector<wl_resource*> cachedFrameCallbacks;
    std::vector<wl_resource*> frameCallbacks;

    GLuint cachedShmTexture = 0;
    int cachedShmWidth = 0;
    int cachedShmHeight = 0;
    bool releaseShmAfterFrame = false;

    wl_resource* xdgSurface = nullptr;
    wl_resource* xdgToplevel = nullptr;
    wl_resource* xdgPopup = nullptr;
    wl_resource* subsurface = nullptr;
    wl_resource* viewport = nullptr;
    wl_resource* fractionalScale = nullptr;
    wl_resource* xdgDecoration = nullptr;
    Surface* parent = nullptr;
    bool synchronized = true;

    int x = 0;
    int y = 0;
    int pendingX = 0;
    int pendingY = 0;
    bool hasPendingPosition = false;
    int bufferScale = 1;
    int pendingBufferScale = 1;
    int cachedBufferScale = 1;
    int transform = WL_OUTPUT_TRANSFORM_NORMAL;
    int pendingTransform = WL_OUTPUT_TRANSFORM_NORMAL;
    int cachedTransform = WL_OUTPUT_TRANSFORM_NORMAL;
    ViewportState viewportState;
    ViewportState pendingViewportState;
    ViewportState cachedViewportState;
    WindowGeometryState windowGeometry;
    WindowGeometryState pendingWindowGeometry;
    WindowGeometryState cachedWindowGeometry;
    InputRegionState inputRegion;
    InputRegionState pendingInputRegion;
    InputRegionState cachedInputRegion;
    bool mapped = false;
    bool dirty = true;
    bool enteredOutput = false;
    bool fullscreenRequested = false;
    bool cursorRole = false;
    std::vector<uint8_t> cursorPixels;
    int cursorPixelWidth = 0;
    int cursorPixelHeight = 0;
    int cursorPixelStride = 0;
    std::string title;
};



enum class PendingTextEventType { Preedit, Commit };

struct PendingTextEvent {
    PendingTextEventType type = PendingTextEventType::Commit;
    std::string text;
    int cursorBeginCharacters = 0;
    int cursorEndCharacters = 0;
};

struct DataSource {
    AppView* view = nullptr;
    wl_resource* resource = nullptr;
    std::vector<std::string> mimeTypes;
};

struct DataOffer {
    AppView* view = nullptr;
    wl_resource* resource = nullptr;
};

struct TextInput {
    AppView* view = nullptr;
    wl_resource* resource = nullptr;
    wl_resource* seat = nullptr;
    Surface* focus = nullptr;
    bool pendingEnabled = false;
    bool enabled = false;
    uint32_t commitSerial = 0;
    std::string surroundingText;
    int32_t cursor = 0;
    int32_t anchor = 0;
    int32_t cursorX = 0;
    int32_t cursorY = 0;
    int32_t cursorWidth = 0;
    int32_t cursorHeight = 0;
};

struct OutputBinding {
    wl_client* client = nullptr;
    wl_resource* resource = nullptr;
};

struct SeatBinding {
    wl_client* client = nullptr;
    wl_resource* seat = nullptr;
    wl_resource* pointer = nullptr;
    wl_resource* keyboard = nullptr;
    wl_resource* dataDevice = nullptr;
};

struct GlState {
    GLint framebuffer = 0;
    GLint viewport[4] = {};
    GLint program = 0;
    GLint vao = 0;
    GLint arrayBuffer = 0;
    GLint activeTexture = 0;
    GLint texture = 0;
    GLboolean blend = GL_FALSE;
    GLint blendSrcRgb = GL_ONE;
    GLint blendDstRgb = GL_ZERO;
    GLint blendSrcAlpha = GL_ONE;
    GLint blendDstAlpha = GL_ZERO;
};

struct Renderer {
    GLuint program = 0;
    GLuint vao = 0;
    GLuint vbo = 0;
    GLint textureUniform = -1;
    bool initialized = false;
};

struct AppView {
    wl_display* display = nullptr;
    wl_event_loop* loop = nullptr;
    std::string socketName;
    std::string error;
    std::string title = "Embedded application";
    std::string pendingCommand;
    pid_t childPid = -1;
    pid_t childPgid = -1;

    wl_global* compositorGlobal = nullptr;
    wl_global* subcompositorGlobal = nullptr;
    wl_global* xdgGlobal = nullptr;
    wl_global* outputGlobal = nullptr;
    wl_global* seatGlobal = nullptr;
    wl_global* dataDeviceGlobal = nullptr;
    wl_global* dmabufGlobal = nullptr;
    wl_global* viewporterGlobal = nullptr;
    wl_global* fractionalScaleGlobal = nullptr;
    wl_global* decorationGlobal = nullptr;
    wl_global* textInputGlobal = nullptr;

    std::vector<std::unique_ptr<Surface>> surfaces;
    std::vector<OutputBinding> outputs;
    std::vector<SeatBinding> seats;
    std::vector<TextInput*> textInputs;
    wl_resource* selectionSource = nullptr;
    std::string clipboardText;
    uint32_t lastClipboardPollMs = 0;
    std::atomic<bool> textInputWatchActive{false};
    std::atomic<SDL_WindowID> textInputWindowId{0};
    SDL_WindowID startedHostTextInputWindowId = 0;
    std::mutex textEventMutex;
    std::vector<PendingTextEvent> pendingTextEvents;
    std::vector<unsigned int> suppressedTextKeys;
    bool eventWatchInstalled = false;

    Surface* pointerFocus = nullptr;
    Surface* pointerImplicitGrab = nullptr;
    Surface* keyboardFocus = nullptr;
    Surface* cursorSurface = nullptr;
    Surface* popupGrab = nullptr;
    int cursorHotspotX = 0;
    int cursorHotspotY = 0;
    SDL_Cursor* customCursor = nullptr;
    std::vector<std::pair<SDL_Cursor*, uint64_t>> retiredCursors;
    uint64_t renderSequence = 0;
    bool hostFocused = false;
    double pointerX = 0.0;
    double pointerY = 0.0;
    bool pointerWindowOriginKnown = false;
    double pointerWindowOriginX = 0.0;
    double pointerWindowOriginY = 0.0;
    uint32_t serial = 1;
    uint32_t pressedPointerButtons = 0;

    int hostWidth = 1280;
    int hostHeight = 720;
    float density = 1.0f;
    bool sceneDirty = true;

    xkb_context* xkbContext = nullptr;
    xkb_keymap* xkbKeymap = nullptr;
    xkb_state* xkbState = nullptr;

    EGLDisplay eglDisplay = EGL_NO_DISPLAY;
    PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = nullptr;
    PFNEGLQUERYDMABUFFORMATSEXTPROC eglQueryDmaBufFormatsEXT = nullptr;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC eglQueryDmaBufModifiersEXT = nullptr;
    std::vector<std::pair<uint32_t, uint64_t>> dmaFormats;
    Renderer renderer;
    bool loggedDmaImport = false;
    bool loggedDmaImportFailure = false;
    bool loggedShmUpload = false;
};

struct BufferWatch {
    wl_listener destroyListener{};
    wl_resource* resource = nullptr;
};

extern std::unordered_map<wl_resource*, DmaBuffer*> g_dmaBuffers;
extern std::unordered_map<wl_resource*, BufferWatch*> g_bufferWatches;

// Core utilities, surface geometry & cursor cache (appview_cursor.cpp)
void watchBufferResource(wl_resource* resource);
bool bufferResourceAlive(wl_resource* resource);
void releaseBufferResource(wl_resource* resource);
uint32_t nowMs();
uint32_t nextSerial(AppView* view);
Surface* surfaceFromResource(wl_resource* resource);
DmaBuffer* dmaBufferFromResource(wl_resource* resource);
void setError(AppView* view, const std::string& message);
SeatBinding* seatBindingForSeatResource(AppView* view, wl_resource* seatResource);
OutputBinding* outputBindingForClient(AppView* view, wl_client* client);
std::pair<int, int> bufferSize(wl_resource* buffer);
std::pair<double, double> surfaceLogicalSize(const Surface* surface, int bw, int bh);
void collectRetiredHostCursors(AppView* view, bool force = false);
void resetHostCursor(AppView* view);
bool cacheCursorPixels(Surface* surface);
void applyHostCursor(AppView* view);
std::pair<int, int> absolutePosition(const Surface* surface);
bool surfaceVisible(const Surface* surface);
bool isDescendantOf(const Surface* surface, const Surface* ancestor);
void moveSurfaceRelative(Surface* surface, Surface* sibling, bool above);
void raiseSurface(Surface* surface);
Surface* rootSurface(AppView* view);
bool isInPopupTree(Surface* surface);
Surface* keyboardFocusTarget(Surface* surface);
Surface* hitTest(AppView* view, double x, double y);
void sendOutputEnter(Surface* surface);

// EGL/OpenGL renderer & linux-dmabuf (appview_renderer.cpp)
void initDmabufInterfaces();
bool initializeRenderer(AppView* view);
bool initializeEgl(AppView* view);
bool renderScene(AppView* view, int framebuffer);
void bindDmabuf(wl_client* client, void* data, uint32_t version, uint32_t id);
void ensureDmabufGlobal(AppView* view);

// wl_compositor, wl_surface, wl_subcompositor, viewporter, fractional scale, wl_output (appview_surfaces.cpp)
void initSurfaceInterfaces();
uint32_t preferredFractionalScale(const AppView* view);
void broadcastOutputState(AppView* view);
void bindCompositor(wl_client* client, void* data, uint32_t version, uint32_t id);
void bindSubcompositor(wl_client* client, void* data, uint32_t version, uint32_t id);
void bindViewporter(wl_client* client, void* data, uint32_t version, uint32_t id);
void bindFractionalScaleManager(wl_client* client, void* data, uint32_t version, uint32_t id);
void bindOutput(wl_client* client, void* data, uint32_t version, uint32_t id);

// xdg-shell & xdg-decoration (appview_xdg_shell.cpp)
void initXdgInterfaces();
void sendToplevelConfigure(Surface* surface);
void sendPopupConfigure(Surface* surface, Positioner* positioner);
void bindXdgWmBase(wl_client* client, void* data, uint32_t version, uint32_t id);
void bindDecorationManager(wl_client* client, void* data, uint32_t version, uint32_t id);

// wl_seat, keyboard/pointer focus, clipboard & text-input-v3 (appview_input.cpp)
void initInputInterfaces();
void sendKeyboardModifiers(AppView* view, wl_resource* keyboard);
void updateKeyboardFocus(AppView* view, Surface* target);
void updatePointerFocus(AppView* view, Surface* target, uint32_t time);
bool hostPointerInsideAppView(AppView* view);
void leaveAppViewPointer(AppView* view);
void bindSeat(wl_client* client, void* data, uint32_t version, uint32_t id);
void bindDataDeviceManager(wl_client* client, void* data, uint32_t version, uint32_t id);
void sendClipboardSelectionToClient(AppView* view, wl_client* client);
void pollHostClipboard(AppView* view);
bool textInputIsActive(const TextInput* input);
void stopOwnedHostTextInput(AppView* view);
void updateHostTextInputState(AppView* view);
void updateTextInputFocus(AppView* view, Surface* oldSurface, Surface* newSurface);
void bindTextInputManager(wl_client* client, void* data, uint32_t version, uint32_t id);
int utf8ByteOffsetForCharacters(const std::string& text, int characters);
bool SDLCALL appViewEventWatch(void* userdata, SDL_Event* event);
void ensureAppViewEventWatch(AppView* view);
void processPendingTextEvents(AppView* view);

} // namespace appview_internal
