#include "PRIVATE.H"

#include <GPU/GPURENDERER_BACKEND.H>
#include <PLATFORM/LETTERBOX.H>
#include <PLATFORM/STAGING_BUFFER.H>
#include <SYSTEM/ANDROID.H>

#include <assert.h>

namespace {
bool s_initialized = false;
const char *s_title = NULL;
SDL_Window *s_window = NULL;
SDL_Renderer *s_renderer = NULL;
SDL_Texture *s_texture = NULL;
uint32_t s_width = 0;
uint32_t s_height = 0;
bool s_fullscreen = false;
SDL_ScaleMode s_scaleMode = SDL_SCALEMODE_NEAREST;
PlatformSurfaceKind s_surface = PLATFORM_SURFACE_SOFTWARE;
SDL_GLContext s_glContext = NULL;
/* Kept for a renderer made later, by a surface change back to software. */
bool s_vsync = true;
#ifdef LBA2_SDL3_TESTS
void (*s_presentationProbe)(SDL_Renderer *) = NULL;
bool (*s_fullscreenProbe)(SDL_Window *, bool) = NULL;
#endif
#if defined(__ANDROID__) || defined(LBA2_SDL3_TEST_STAGING)
StagingBuffer s_staging = {NULL, 0, 0};
#endif

void HideGameCursor(void) {
    SDL_HideCursor();
    /* Some WMs show the default arrow until the cursor is cleared. */
    SDL_SetCursor(NULL);
}

/* Scale filter applied when the framebuffer is stretched to the window.

   NEAREST stays the default: it is the historical output exactly. It is also
   uneven at a non-integer window scale -- 1728x1080 shown on 3840x2400 is 20/9,
   so a source pixel becomes two output pixels here and three there, and that
   irregularity is what reads as chunkiness. LINEAR removes it by softening the
   fixed-pixel 2D layer along with everything else. PIXELART keeps texel
   interiors crisp and interpolates only across the texel seam.

   PIXELART needs SDL 3.4 at both compile and run time, which is why the two
   guards differ: the compile one keeps older SDL building, the runtime one
   catches headers and runtime disagreeing -- SDL_SetTextureScaleMode simply
   returns false there and would otherwise leave the texture on a mode nobody
   chose. */
bool ResolveScaleMode(PlatformPresentFilter mode, SDL_ScaleMode *out) {
    switch (mode) {
    case PLATFORM_FILTER_NEAREST:
        *out = SDL_SCALEMODE_NEAREST;
        return true;
    case PLATFORM_FILTER_LINEAR:
        *out = SDL_SCALEMODE_LINEAR;
        return true;
    case PLATFORM_FILTER_PIXELART:
#if SDL_VERSION_ATLEAST(3, 4, 0)
        if (SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 0)) {
            *out = SDL_SCALEMODE_PIXELART;
            return true;
        }
#endif
        return SDL_SetError("The pixelart filter needs SDL 3.4 or newer");
    }
    return SDL_SetError("Unknown present filter %d", (int)mode);
}

/* Apply the chosen filter and say so if the runtime refused it, rather than
   leaving the texture on a mode nobody asked for. */
void ApplyScaleMode(SDL_Texture *texture) {
    if (!SDL_SetTextureScaleMode(texture, s_scaleMode)) {
        Platform_Log(PLATFORM_LOG_WARN, "Unable to set texture scale mode.\n"
                                        "\tSDL message: %s",
                     SDL_GetError());
    }
}

void SetLogicalPresentation(uint32_t width, uint32_t height) {
    if (!SDL_SetRenderLogicalPresentation(s_renderer, (int)width, (int)height,
                                          SDL_LOGICAL_PRESENTATION_LETTERBOX)) {
        Platform_Log(PLATFORM_LOG_WARN, "Unable to set SDL logical presentation to %ux%u.\n"
                                        "\tSDL message: %s",
                     width, height, SDL_GetError());
    }
}

bool PresentTexture(void) {
    if (!SDL_SetRenderDrawColor(s_renderer, 0, 0, 0, 255) ||
        !SDL_RenderClear(s_renderer) ||
        !SDL_RenderTexture(s_renderer, s_texture, NULL, NULL)) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to present SDL frame: %s", SDL_GetError());
        return false;
    }
#ifdef LBA2_SDL3_TESTS
    if (s_presentationProbe)
        s_presentationProbe(s_renderer);
#endif
    if (!SDL_RenderPresent(s_renderer)) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to present SDL frame: %s", SDL_GetError());
        return false;
    }
    return true;
}

bool CoerceFullscreen(bool fullscreen) {
    return g_platform.capabilities.windowed ? fullscreen : true;
}

/* SDL reads these when a window flagged OpenGL is created, so they are set
   before it. The dialect is the GL renderer's build decision. */
void SetGLAttributes(void) {
    SDL_GL_ResetAttributes();
#ifdef USE_GLES2
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 16);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
}

/* The native window alone, at its size in points, fullscreen as asked. */
SDL_Window *CreateNativeWindow(int width, int height, bool fullscreen, bool opengl) {
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, s_title);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height);
    if (opengl)
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, true);
#ifdef __ANDROID__
    /* Resizable permits portrait rotation, which can race surface teardown.
       A TV needs fullscreen at creation to avoid a later EGL surface transition;
       on phones the same property can race the native window's mutex. */
    if (IsAndroidTVDevice())
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
#else
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, fullscreen);
    /* Without this a scaled display (macOS Retina, a Wayland output with a
       scale factor) hands the renderer a drawable in points and the system
       resamples the result up to the panel, on top of the present filter.
       Window sizes and mouse coordinates stay in points either way. */
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
#endif
    SDL_Window *window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    if (window == NULL) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to create SDL window.\n"
                                         "\tSize: %dx%d.\n\tSDL message: %s",
                     width, height, SDL_GetError());
        return NULL;
    }
    if (s_fullscreen && !SDL_SetWindowFullscreen(window, true)) {
        Platform_Log(PLATFORM_LOG_WARN, "Unable to switch SDL window to fullscreen.\n"
                                        "\tSDL message: %s",
                     SDL_GetError());
        s_fullscreen = false;
    }
    return window;
}

/* The software surface's renderer and streaming texture on the window. */
bool AttachSoftwarePresent(uint32_t width, uint32_t height) {
    s_renderer = SDL_CreateRenderer(s_window, NULL);
    if (s_renderer == NULL) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to create SDL renderer.\n"
                                         "\tSDL message: %s",
                     SDL_GetError());
        return false;
    }
    SDL_SetRenderVSync(s_renderer, s_vsync ? 1 : 0);
    s_texture = SDL_CreateTexture(s_renderer, SDL_PIXELFORMAT_ARGB8888,
                                  SDL_TEXTUREACCESS_STREAMING, width, height);
    if (s_texture == NULL) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to create SDL streaming texture.\n"
                                         "\tSize: %ux%u.\n\tSDL message: %s",
                     width, height, SDL_GetError());
        SDL_DestroyRenderer(s_renderer);
        s_renderer = NULL;
        return false;
    }
    ApplyScaleMode(s_texture);
    SetLogicalPresentation(width, height);
    return true;
}

void DetachSoftwarePresent(void) {
#if defined(__ANDROID__) || defined(LBA2_SDL3_TEST_STAGING)
    StagingBufferFree(&s_staging);
#endif
    if (s_texture) {
        SDL_DestroyTexture(s_texture);
        s_texture = NULL;
    }
    if (s_renderer) {
        SDL_DestroyRenderer(s_renderer);
        s_renderer = NULL;
    }
}

void DestroyGLContext(void) {
    if (s_glContext == NULL)
        return;
    if (s_window)
        SDL_GL_MakeCurrent(s_window, NULL);
    SDL_GL_DestroyContext(s_glContext);
    s_glContext = NULL;
}

/* A fullscreen window on macOS lives in its own Space, entered through an
   animation: destroyed mid-transition, it leaves that Space behind (an empty
   gray screen) and the next window comes up on the desktop. Any transition is
   finished and fullscreen left first. */
void DestroyNativeWindow(void) {
    if (s_window == NULL)
        return;
    SDL_SyncWindow(s_window);
    if ((SDL_GetWindowFlags(s_window) & SDL_WINDOW_FULLSCREEN) != 0) {
        SDL_SetWindowFullscreen(s_window, false);
        SDL_SyncWindow(s_window);
    }
    SDL_DestroyWindow(s_window);
    s_window = NULL;
}
} // namespace

extern "C" {

#ifdef LBA2_SDL3_TESTS
void SDL3_SetPresentationProbe(void (*probe)(SDL_Renderer *)) {
    s_presentationProbe = probe;
}
void SDL3_SetFullscreenProbe(bool (*probe)(SDL_Window *, bool)) {
    s_fullscreenProbe = probe;
}
#endif

bool SDL3_InitWindow(const char *title) {
    assert(title != NULL);
    if (!SDL3_InitVideo()) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to initialize SDL Window/Video subsystem.\n"
                                         "\tSDL Message: %s",
                     SDL_GetError());
        return false;
    }
    s_title = title;
    s_surface = PLATFORM_SURFACE_SOFTWARE;
    s_initialized = true;
    return true;
}

void SDL3_EndWindow(void) {
    if (s_initialized) {
        SDL3_DestroyWindow();
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        s_initialized = false;
    }
}

bool SDL3_IsWindowInitialized(void) { return s_initialized; }

bool SDL3_CreateWindow(uint32_t width, uint32_t height, bool fullscreen) {
    assert(s_initialized);
    assert(s_window == NULL);
    s_fullscreen = CoerceFullscreen(fullscreen);
    /* The surface set_surface chose before the window existed, software if none. */
    if (s_surface == PLATFORM_SURFACE_OPENGL)
        SetGLAttributes();
    s_window = CreateNativeWindow((int)width, (int)height, s_fullscreen, s_surface == PLATFORM_SURFACE_OPENGL);
    if (s_window == NULL)
        return false;
    if (s_surface == PLATFORM_SURFACE_SOFTWARE && !AttachSoftwarePresent(width, height)) {
        SDL_DestroyWindow(s_window);
        s_window = NULL;
        return false;
    }
    s_width = width;
    s_height = height;
    HideGameCursor();
    return true;
}

bool SDL3_DisplaySize(uint32_t *outW, uint32_t *outH) {
    if (outW == NULL || outH == NULL || s_window == NULL)
        return false;
    SDL_DisplayID display = SDL_GetDisplayForWindow(s_window);
    if (display == 0)
        return false;
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(display);
    if (mode == NULL || mode->w <= 0 || mode->h <= 0)
        return false;
    *outW = (uint32_t)mode->w;
    *outH = (uint32_t)mode->h;
    return true;
}

bool SDL3_PrimaryDisplaySize(uint32_t *outW, uint32_t *outH) {
    if (outW == NULL || outH == NULL || !SDL_WasInit(SDL_INIT_VIDEO))
        return false;
    const char *driver = SDL_GetCurrentVideoDriver();
    if (driver == NULL || SDL_strcmp(driver, "dummy") == 0 || SDL_strcmp(driver, "offscreen") == 0)
        return false;
    SDL_DisplayID display = SDL_GetPrimaryDisplay();
    if (display == 0)
        return false;
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(display);
    if (mode == NULL || mode->w <= 0 || mode->h <= 0)
        return false;
    *outW = (uint32_t)mode->w;
    *outH = (uint32_t)mode->h;
    return true;
}

bool SDL3_WindowSize(int32_t *width, int32_t *height) {
    if (s_window == NULL || width == NULL || height == NULL)
        return false;
    return SDL_GetWindowSize(s_window, width, height);
}

bool SDL3_ResizeWindow(uint32_t width, uint32_t height, bool keepWindowSize) {
    if (s_window == NULL)
        return false;
    /* Window size and framebuffer size are independent. Automatic per-scene
       downshifts leave the player's window alone; their explicit choice moves it. */
    if (!keepWindowSize)
        SDL_SetWindowSize(s_window, (int)width, (int)height);
    if (s_surface != PLATFORM_SURFACE_SOFTWARE) {
        /* A GPU renderer sizes its own target from the frame it is handed. */
        s_width = width;
        s_height = height;
        return true;
    }
    if (s_renderer == NULL)
        return false;
    if (s_texture) {
        SDL_DestroyTexture(s_texture);
        s_texture = NULL;
    }
    s_texture = SDL_CreateTexture(s_renderer, SDL_PIXELFORMAT_ARGB8888,
                                  SDL_TEXTUREACCESS_STREAMING, (int)width, (int)height);
    if (s_texture == NULL) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to recreate SDL streaming texture at %ux%u.\n"
                                         "\tSDL message: %s",
                     width, height, SDL_GetError());
        return false;
    }
    ApplyScaleMode(s_texture);
    s_width = width;
    s_height = height;
    SetLogicalPresentation(width, height);
    return true;
}

void SDL3_DestroyWindow(void) {
    DestroyGLContext();
    DetachSoftwarePresent();
    if (s_window) {
        SDL_DestroyWindow(s_window);
        s_window = NULL;
    }
    s_width = 0;
    s_height = 0;
}

void SDL3_SurfaceCoords(int32_t x, int32_t y, int32_t *sx, int32_t *sy) {
    assert(sx != NULL && sy != NULL);
    int windowW = 0;
    int windowH = 0;
    const bool gpuSurface = s_surface != PLATFORM_SURFACE_SOFTWARE && s_window != NULL &&
                            SDL_GetWindowSize(s_window, &windowW, &windowH) && windowW > 0 && windowH > 0;
    if ((s_renderer == NULL && !gpuSurface) || s_width == 0 || s_height == 0) {
        *sx = x;
        *sy = y;
        return;
    }
    int32_t mappedX;
    int32_t mappedY;
    if (gpuSurface) {
        /* The GPU renderers draw the frame into Platform_Letterbox's rectangle
           of the drawable; the same rectangle in points maps the pointer back. */
        const PlatformRect box = Platform_Letterbox((uint32_t)windowW, (uint32_t)windowH, s_width, s_height);
        mappedX = (int32_t)((double)(x - box.x) * (double)s_width / (double)box.w);
        mappedY = (int32_t)((double)(y - box.y) * (double)s_height / (double)box.h);
    } else {
        float logicalX = 0.0f;
        float logicalY = 0.0f;
        SDL_RenderCoordinatesFromWindow(s_renderer, (float)x, (float)y, &logicalX, &logicalY);
        mappedX = (int32_t)logicalX;
        mappedY = (int32_t)logicalY;
    }
    if (mappedX < 0)
        mappedX = 0;
    else if (mappedX >= (int32_t)s_width)
        mappedX = (int32_t)s_width - 1;
    if (mappedY < 0)
        mappedY = 0;
    else if (mappedY >= (int32_t)s_height)
        mappedY = (int32_t)s_height - 1;
    *sx = mappedX;
    *sy = mappedY;
}

void SDL3_SetRelativeMouse(bool enabled) {
    if (s_window)
        SDL_SetWindowRelativeMouseMode(s_window, enabled);
}

void SDL3_SetMouseGrab(bool enabled) {
    if (s_window && !SDL_SetWindowMouseGrab(s_window, enabled))
        Platform_Log(PLATFORM_LOG_WARN, "Unable to change SDL3 mouse grab: %s", SDL_GetError());
}

void SDL3_SetFullscreen(bool fullscreen) {
    fullscreen = CoerceFullscreen(fullscreen);
    const bool previous = s_fullscreen;
    s_fullscreen = fullscreen;
    if (s_window == NULL)
        return;
    bool changed;
#ifdef LBA2_SDL3_TESTS
    if (s_fullscreenProbe)
        changed = s_fullscreenProbe(s_window, fullscreen);
    else
#endif
        changed = SDL_SetWindowFullscreen(s_window, fullscreen);
    if (!changed) {
        Platform_Log(PLATFORM_LOG_WARN, "Unable to change SDL fullscreen state to %d.\n"
                                        "\tSDL message: %s",
                     fullscreen ? 1 : 0, SDL_GetError());
        s_fullscreen = previous;
        return;
    }
    if (s_renderer && s_texture)
        PresentTexture();
}

bool SDL3_GetFullscreen(void) { return s_fullscreen; }
bool SDL3_IsFullscreen(void) {
    return s_window && ((SDL_GetWindowFlags(s_window) & SDL_WINDOW_FULLSCREEN) != 0);
}

void SDL3_SetVSync(bool enabled) {
    s_vsync = enabled;
    if (s_renderer)
        SDL_SetRenderVSync(s_renderer, enabled ? 1 : 0);
}

bool SDL3_SetPresentFilter(PlatformPresentFilter mode) {
    SDL_ScaleMode resolved = SDL_SCALEMODE_NEAREST;
    if (!ResolveScaleMode(mode, &resolved))
        return false;
    if (s_texture && !SDL_SetTextureScaleMode(s_texture, resolved))
        return false;
    const bool changed = (resolved != s_scaleMode);
    s_scaleMode = resolved;
    /* A paused or menu screen does not present again until something moves. */
    if (changed && s_renderer && s_texture)
        PresentTexture();
    return true;
}

void SDL3_HandleWindowEvent(const SDL_Event *event) {
    if (!s_initialized)
        return;
    switch (event->type) {
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_MOUSE_ENTER:
        if (s_window)
            HideGameCursor();
        break;
    case SDL_EVENT_WINDOW_RESIZED:
        if (s_renderer && s_texture)
            PresentTexture();
        break;
    default:
        break;
    }
}

bool SDL3_Present(const PlatformFrame *frame) {
    if (frame == NULL || frame->width != s_width || frame->height != s_height ||
        s_renderer == NULL || s_texture == NULL) {
        SDL_SetError("Indexed frame does not match the presentation surface");
        Platform_Log(PLATFORM_LOG_ERROR, "%s", SDL_GetError());
        return false;
    }
    void *pixels = NULL;
    uint32_t pitch = 0;
#if defined(__ANDROID__) || defined(LBA2_SDL3_TEST_STAGING)
    /* MTE can invalidate SDL_LockTexture's storage between frames. Persistent
       owned memory plus an upload keeps the write pointer's tag stable. */
    pixels = StagingBufferEnsure(&s_staging, frame->width, frame->height);
    if (pixels == NULL) {
        SDL_SetError("Unable to allocate presentation staging buffer");
        Platform_Log(PLATFORM_LOG_ERROR, "%s", SDL_GetError());
        return false;
    }
    pitch = frame->width * sizeof(uint32_t);
#else
    int texturePitch = 0;
    if (!SDL_LockTexture(s_texture, NULL, &pixels, &texturePitch)) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to lock presentation texture: %s", SDL_GetError());
        return false;
    }
    pitch = (uint32_t)texturePitch;
#endif
    bool converted = Platform_ConvertIndexedFrame(frame, (uint32_t *)pixels, pitch);
    if (converted && frame->overlay)
        frame->overlay((uint32_t *)pixels, pitch, frame->width, frame->height, frame->palette_rgb);
#if defined(__ANDROID__) || defined(LBA2_SDL3_TEST_STAGING)
    if (converted && !SDL_UpdateTexture(s_texture, NULL, pixels, (int)pitch)) {
        Platform_Log(PLATFORM_LOG_ERROR, "Unable to upload presentation texture: %s", SDL_GetError());
        return false;
    }
#else
    SDL_UnlockTexture(s_texture);
#endif
    return converted && PresentTexture();
}

bool SDL3_SetSurface(PlatformSurfaceKind kind) {
    if (kind != PLATFORM_SURFACE_SOFTWARE && kind != PLATFORM_SURFACE_OPENGL &&
        kind != PLATFORM_SURFACE_GPU_DEVICE)
        return SDL_SetError("Unknown surface kind %d", (int)kind);
    if (s_window == NULL) {
        /* Before create: the window is made with this surface. */
        s_surface = kind;
        return true;
    }
    if (kind == s_surface)
        return true;
    /* The three cannot share a window: the software present needs an SDL
       renderer, a GL context needs a window made for OpenGL, and a GPU device
       refuses a window that has either. The player's window size is kept. */
    int windowW = (int)s_width;
    int windowH = (int)s_height;
    SDL_GetWindowSize(s_window, &windowW, &windowH);
    DestroyGLContext();
    DetachSoftwarePresent();
    DestroyNativeWindow();
    if (kind == PLATFORM_SURFACE_OPENGL)
        SetGLAttributes();
    s_window = CreateNativeWindow(windowW, windowH, s_fullscreen, kind == PLATFORM_SURFACE_OPENGL);
    if (s_window != NULL && kind != PLATFORM_SURFACE_SOFTWARE) {
        s_surface = kind;
        HideGameCursor();
        return true;
    }
    /* Software asked for, or the other kind failed: a software window again. */
    const bool asked = s_window != NULL;
    if (s_window == NULL)
        s_window = CreateNativeWindow(windowW, windowH, s_fullscreen, false);
    s_surface = PLATFORM_SURFACE_SOFTWARE;
    if (s_window == NULL || !AttachSoftwarePresent(s_width, s_height))
        return false;
    HideGameCursor();
    return asked || SDL_SetError("Unable to make a window for surface kind %d", (int)kind);
}

PlatformSurfaceKind SDL3_Surface(void) { return s_surface; }

bool SDL3_DrawableSize(uint32_t *width, uint32_t *height) {
    int w = 0;
    int h = 0;
    if (width == NULL || height == NULL || s_window == NULL || !SDL_GetWindowSizeInPixels(s_window, &w, &h) ||
        w <= 0 || h <= 0)
        return false;
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    return true;
}

SDL_Window *SDL3_NativeWindow(void) { return s_window; }

const struct GpuRendererBackend *SDL3_GpuRenderer(void) {
#ifdef LBA2_SDL3_GPU_RENDERER
    return &GpuRendererBackendSDL3GPU;
#else
    return NULL;
#endif
}

bool SDL3_GLCreateContext(void) {
    if (s_glContext != NULL)
        return true;
    if (s_window == NULL || s_surface != PLATFORM_SURFACE_OPENGL)
        return SDL_SetError("An OpenGL context needs an OpenGL surface");
    s_glContext = SDL_GL_CreateContext(s_window);
    if (s_glContext == NULL) {
        Platform_Log(PLATFORM_LOG_WARN, "Unable to create an OpenGL context: %s", SDL_GetError());
        return false;
    }
    return true;
}

void SDL3_GLDestroyContext(void) { DestroyGLContext(); }

bool SDL3_GLMakeCurrent(void) {
    if (s_glContext == NULL || s_window == NULL)
        return SDL_SetError("No OpenGL context");
    if (SDL_GL_GetCurrentContext() == s_glContext)
        return true;
    return SDL_GL_MakeCurrent(s_window, s_glContext);
}

void *SDL3_GLProcAddress(const char *name) {
    if (name == NULL || s_glContext == NULL) {
        SDL_SetError("No OpenGL context");
        return NULL;
    }
    return (void *)SDL_GL_GetProcAddress(name);
}

void SDL3_GLSwap(void) {
    if (s_glContext != NULL && s_window != NULL)
        SDL_GL_SwapWindow(s_window);
}

bool SDL3_GLSetSwapInterval(int32_t interval) {
    if (s_glContext == NULL)
        return SDL_SetError("No OpenGL context");
    return SDL_GL_SetSwapInterval((int)interval);
}
}
