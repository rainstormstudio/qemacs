/*
 * LD_PRELOAD helper for tests/sdl-events.sh
 *
 * Injects synthetic SDL3 events into a QEmacs process running with
 * SDL_VIDEO_DRIVER=dummy, and records a few renderer operations.  This
 * keeps the regression test focused on the SDL backend event handling
 * without needing a real display or a modified QEmacs build.
 *
 * The scenario is selected with SDL_EVENTS_SCENARIO.  Marker and summary
 * lines are written to stderr prefixed with "sdl-events:".
 */
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG(...) fprintf(stderr, "sdl-events: " __VA_ARGS__)

static bool (*real_PollEvent)(SDL_Event *event);
static bool (*real_PushEvent)(SDL_Event *event);
static SDL_Window *(*real_CreateWindow)(const char *title, int w, int h,
                                        SDL_WindowFlags flags);
static SDL_WindowID (*real_GetWindowID)(SDL_Window *window);
static bool (*real_GetWindowSize)(SDL_Window *window, int *w, int *h);
static bool (*real_GetWindowSizeInPixels)(SDL_Window *window, int *w, int *h);
static SDL_Surface *(*real_CreateSurface)(int w, int h, SDL_PixelFormat fmt);
static SDL_Texture *(*real_CreateTexture)(SDL_Renderer *renderer,
                                          SDL_PixelFormat fmt,
                                          SDL_TextureAccess access,
                                          int w, int h);
static void (*real_DestroyTexture)(SDL_Texture *texture);
static bool (*real_RenderPresent)(SDL_Renderer *renderer);
static bool (*real_RenderTexture)(SDL_Renderer *renderer, SDL_Texture *texture,
                                  const SDL_FRect *srcrect,
                                  const SDL_FRect *dstrect);

static void init_syms(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    real_PollEvent = dlsym(RTLD_NEXT, "SDL_PollEvent");
    real_PushEvent = dlsym(RTLD_NEXT, "SDL_PushEvent");
    real_CreateWindow = dlsym(RTLD_NEXT, "SDL_CreateWindow");
    real_GetWindowID = dlsym(RTLD_NEXT, "SDL_GetWindowID");
    real_GetWindowSize = dlsym(RTLD_NEXT, "SDL_GetWindowSize");
    real_GetWindowSizeInPixels = dlsym(RTLD_NEXT, "SDL_GetWindowSizeInPixels");
    real_CreateSurface = dlsym(RTLD_NEXT, "SDL_CreateSurface");
    real_CreateTexture = dlsym(RTLD_NEXT, "SDL_CreateTexture");
    real_DestroyTexture = dlsym(RTLD_NEXT, "SDL_DestroyTexture");
    real_RenderPresent = dlsym(RTLD_NEXT, "SDL_RenderPresent");
    real_RenderTexture = dlsym(RTLD_NEXT, "SDL_RenderTexture");
}

static SDL_Window *window;
static SDL_WindowID window_id;
static const char *scenario = "basic";
static int started;
static int ready;
static int idle_ticks;
static int block_inject;
static int step;
static int present_count;
static int texture_create_count;
static int texture_destroy_count;
static int surface_create_count;
static int fail_texture_budget;
static int fake_size_active;
static int fake_w, fake_h;

static void log_marker(const char *name)
{
    LOG("marker %s presents=%d textures=%d destroys=%d surfaces=%d\n",
        name, present_count, texture_create_count,
        texture_destroy_count, surface_create_count);
}

SDL_Window *SDL_CreateWindow(const char *title, int w, int h,
                             SDL_WindowFlags flags)
{
    init_syms();
    window = real_CreateWindow(title, w, h, flags);
    if (window)
        window_id = real_GetWindowID(window);
    return window;
}

bool SDL_GetWindowSize(SDL_Window *w, int *pw, int *ph)
{
    init_syms();
    if (fake_size_active && w == window) {
        if (pw)
            *pw = fake_w;
        if (ph)
            *ph = fake_h;
        return true;
    }
    return real_GetWindowSize(w, pw, ph);
}

bool SDL_GetWindowSizeInPixels(SDL_Window *w, int *pw, int *ph)
{
    init_syms();
    if (fake_size_active && w == window) {
        if (pw)
            *pw = fake_w;
        if (ph)
            *ph = fake_h;
        return true;
    }
    return real_GetWindowSizeInPixels(w, pw, ph);
}

SDL_Surface *SDL_CreateSurface(int w, int h, SDL_PixelFormat fmt)
{
    init_syms();
    surface_create_count++;
    return real_CreateSurface(w, h, fmt);
}

SDL_Texture *SDL_CreateTexture(SDL_Renderer *renderer, SDL_PixelFormat fmt,
                               SDL_TextureAccess access, int w, int h)
{
    init_syms();
    if (fail_texture_budget > 0) {
        fail_texture_budget--;
        LOG("failing texture %dx%d\n", w, h);
        return NULL;
    }
    texture_create_count++;
    return real_CreateTexture(renderer, fmt, access, w, h);
}

void SDL_DestroyTexture(SDL_Texture *texture)
{
    init_syms();
    texture_destroy_count++;
    real_DestroyTexture(texture);
}

bool SDL_RenderPresent(SDL_Renderer *renderer)
{
    init_syms();
    present_count++;
    if (!started) {
        started = 1;
        LOG("started presents=%d\n", present_count);
    }
    return real_RenderPresent(renderer);
}

bool SDL_RenderTexture(SDL_Renderer *renderer, SDL_Texture *texture,
                       const SDL_FRect *srcrect, const SDL_FRect *dstrect)
{
    init_syms();
    if (!texture)
        LOG("render-texture NULL\n");
    return real_RenderTexture(renderer, texture, srcrect, dstrect);
}

static void queue_key(SDL_Scancode scancode, SDL_Keymod mod)
{
    SDL_Event ev;

    SDL_zero(ev);
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.windowID = window_id;
    ev.key.scancode = scancode;
    /* SDL3 key events carry the base keycode; modifiers are in mod. */
    ev.key.key = SDL_GetKeyFromScancode(scancode, mod, true);
    ev.key.mod = mod;
    ev.key.down = true;
    real_PushEvent(&ev);
}

static void queue_text(const char *text)
{
    SDL_Event ev;

    SDL_zero(ev);
    ev.type = SDL_EVENT_TEXT_INPUT;
    ev.text.windowID = window_id;
    ev.text.text = text;
    real_PushEvent(&ev);
}

static void queue_printable(const char *text)
{
    static char one[64][2];
    static int index;

    for (; *text; text++) {
        char *buf = one[index++ % 64];
        buf[0] = *text;
        buf[1] = '\0';
        queue_key(SDL_GetScancodeFromKey((SDL_Keycode)(unsigned char)*text, NULL), 0);
        queue_text(buf);
    }
}

static void queue_wheel(float y)
{
    SDL_Event ev;

    SDL_zero(ev);
    ev.type = SDL_EVENT_MOUSE_WHEEL;
    ev.wheel.windowID = window_id;
    ev.wheel.y = y;
    /* The operating system has already applied the scrolling preference. */
    if (!strcmp(scenario, "wheel-natural"))
        ev.wheel.direction = SDL_MOUSEWHEEL_FLIPPED;
    ev.wheel.mouse_x = 200.0f;
    ev.wheel.mouse_y = 150.0f;
    real_PushEvent(&ev);
}

static void queue_quit(void)
{
    SDL_Event ev;

    SDL_zero(ev);
    ev.type = SDL_EVENT_QUIT;
    real_PushEvent(&ev);
}

static void queue_save_keys(void)
{
    queue_key(SDL_SCANCODE_X, SDL_KMOD_LCTRL);
    queue_key(SDL_SCANCODE_S, SDL_KMOD_LCTRL);
}

/* Return true if this step queued events that should be delivered. */
static int inject_step(void)
{
    SDL_Event ev;

    if (!window)
        return 0;

    if (!strcmp(scenario, "basic")) {
        switch (step++) {
        case 0: queue_printable("x"); return 1;
        case 1: queue_save_keys(); return 1;
        case 2: queue_quit(); return 1;
        }
        return 0;
    }
    if (!strcmp(scenario, "home")) {
        switch (step++) {
        case 0:
            queue_key(SDL_SCANCODE_COMMA,
                      SDL_KMOD_LALT | SDL_KMOD_LSHIFT);
            return 1;
        case 1: queue_printable("x"); return 1;
        case 2: queue_save_keys(); return 1;
        case 3: queue_quit(); return 1;
        }
        return 0;
    }
    if (!strcmp(scenario, "end")) {
        switch (step++) {
        case 0:
            queue_key(SDL_SCANCODE_PERIOD,
                      SDL_KMOD_LALT | SDL_KMOD_LSHIFT);
            return 1;
        case 1: queue_printable("x"); return 1;
        case 2: queue_save_keys(); return 1;
        case 3: queue_quit(); return 1;
        }
        return 0;
    }
    if (!strcmp(scenario, "query")) {
        switch (step++) {
        case 0:
            queue_key(SDL_SCANCODE_5, SDL_KMOD_LALT | SDL_KMOD_LSHIFT);
            return 1;
        case 1: queue_printable("foo"); return 1;
        case 2: queue_key(SDL_SCANCODE_RETURN, 0); return 1;
        case 3: queue_printable("bar"); return 1;
        case 4: queue_key(SDL_SCANCODE_RETURN, 0); return 1;
        case 5: queue_text("!"); return 1;
        case 6: queue_save_keys(); return 1;
        case 7: queue_quit(); return 1;
        }
        return 0;
    }
    if (!strcmp(scenario, "undo")) {
        switch (step++) {
        case 0: queue_printable("x"); return 1;
        case 1:
            queue_key(SDL_SCANCODE_MINUS,
                      SDL_KMOD_LCTRL | SDL_KMOD_LSHIFT);
            return 1;
        case 2: queue_save_keys(); return 1;
        case 3: queue_quit(); return 1;
        }
        return 0;
    }
    if (!strcmp(scenario, "wheel") || !strcmp(scenario, "wheel-natural")) {
        switch (step++) {
        case 0: queue_wheel(-0.5f); return 1;
        case 1: queue_wheel(-0.5f); return 1;
        case 2: queue_wheel(-3.0f); return 1;
        case 3: queue_printable("x"); return 1;
        case 4: queue_save_keys(); return 1;
        case 5: queue_quit(); return 1;
        }
        return 0;
    }
    if (!strcmp(scenario, "pending")) {
        switch (step++) {
        case 0:
            queue_key(SDL_SCANCODE_S, SDL_KMOD_LCTRL);
            return 1;
        case 1: {
            /* Start the search on this text event while a non-actionable
             * event is still queued behind it. */
            SDL_Event extra;

            queue_printable("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaz");
            SDL_zero(extra);
            extra.type = SDL_EVENT_KEY_UP;
            extra.key.windowID = window_id;
            extra.key.scancode = SDL_SCANCODE_Z;
            extra.key.key = SDLK_Z;
            extra.key.down = false;
            real_PushEvent(&extra);
            SDL_zero(extra);
            extra.type = SDL_EVENT_MOUSE_MOTION;
            extra.motion.windowID = window_id;
            extra.motion.x = 10.0f;
            extra.motion.y = 10.0f;
            real_PushEvent(&extra);
            return 1;
        }
        case 2: queue_key(SDL_SCANCODE_RETURN, 0); return 1;
        case 3: queue_printable("x"); return 1;
        case 4: queue_save_keys(); return 1;
        case 5: queue_quit(); return 1;
        }
        return 0;
    }
    if (!strcmp(scenario, "reset-target") ||
        !strcmp(scenario, "reset-device") || !strcmp(scenario, "lost-device")) {
        switch (step++) {
        case 0:
            log_marker("before-reset");
            SDL_zero(ev);
            if (!strcmp(scenario, "reset-target"))
                ev.type = SDL_EVENT_RENDER_TARGETS_RESET;
            else if (!strcmp(scenario, "reset-device"))
                ev.type = SDL_EVENT_RENDER_DEVICE_RESET;
            else
                ev.type = SDL_EVENT_RENDER_DEVICE_LOST;
            ev.render.windowID = window_id;
            real_PushEvent(&ev);
            return 1;
        case 1:
            log_marker("after-reset");
            queue_quit();
            return 1;
        }
        return 0;
    }
    if (!strcmp(scenario, "fail-resize")) {
        switch (step++) {
        case 0:
            log_marker("before-resize");
            fake_size_active = 1;
            fake_w = 320;
            fake_h = 200;
            fail_texture_budget = 1;
            SDL_zero(ev);
            ev.type = SDL_EVENT_WINDOW_RESIZED;
            ev.window.windowID = window_id;
            ev.window.data1 = 320;
            ev.window.data2 = 200;
            real_PushEvent(&ev);
            return 1;
        case 1:
            log_marker("after-resize");
            /* Force a normal redisplay; it should still render the old
             * surface if the failed resize was handled safely. */
            queue_key(SDL_SCANCODE_L, SDL_KMOD_LCTRL);
            return 1;
        case 2:
            log_marker("after-refresh");
            queue_quit();
            return 1;
        }
        return 0;
    }
    return 0;
}

bool SDL_PollEvent(SDL_Event *event)
{
    init_syms();
    if (!started)
        return real_PollEvent(event);

    if (!ready) {
        if (real_PollEvent(event))
            return true;
        if (++idle_ticks >= 3)
            ready = 1;
        return false;
    }

    if (block_inject) {
        if (real_PollEvent(event))
            return true;
        block_inject = 0;
        return false;
    }

    if (real_PollEvent(event))
        return true;
    if (inject_step()) {
        block_inject = 1;
        return real_PollEvent(event);
    }
    return false;
}

__attribute__((constructor)) static void sdl_events_init(void)
{
    init_syms();
    if (getenv("SDL_EVENTS_SCENARIO"))
        scenario = getenv("SDL_EVENTS_SCENARIO");
}

__attribute__((destructor)) static void sdl_events_fini(void)
{
    LOG("summary scenario=%s presents=%d textures=%d destroys=%d surfaces=%d\n",
        scenario, present_count, texture_create_count,
        texture_destroy_count, surface_create_count);
}
