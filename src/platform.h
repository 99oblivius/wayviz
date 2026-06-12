/* wayviz — Wayland platform: window/surface, EGL context, keyboard input.
 *
 * Implementation requirements (platform_wayland.c):
 *  - wl_compositor + xdg-shell toplevel window (title set, app_id "wayviz"),
 *    min size hint 64x64, handles configure/close, fullscreen toggle.
 *  - Optional wlr-layer-shell background mode (cfg.background): a
 *    non-interactive surface on the BACKGROUND layer, anchored to all
 *    edges, exclusive_zone -1, sized to the output. If the compositor
 *    lacks zwlr_layer_shell_v1, fail with a clear *err message.
 *  - EGL: eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR), GLES 3 context
 *    (request 3.2, fall back 3.1/3.0), wl_egl_window, swap interval
 *    cfg.vsync ? 1 : 0.
 *  - Keyboard via wl_seat + xkbcommon (xkb_keymap from the compositor);
 *    presses (and repeats are NOT required) are queued as xkb keysyms.
 *  - Buffer-scale aware (wl_output/wl_surface scale or just buffer size
 *    from configure); report real pixel sizes.
 *
 * Generated protocol headers (built by the Makefile into build/protocols/):
 *   "xdg-shell-client-protocol.h"
 *   "wlr-layer-shell-unstable-v1-client-protocol.h"
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct WvzPlatform WvzPlatform;

typedef struct {
    const char *title;
    int width, height;      /* initial window size (pixels) */
    bool fullscreen;
    bool background;        /* layer-shell wallpaper mode */
    bool vsync;
    /* Place the surface on a specific monitor (NULL = compositor default).
     * Only affects fullscreen and background modes; plain windowed surfaces
     * are positioned by the compositor. Accepts a connector name (e.g.
     * "DP-1", matched case-insensitively, exact then substring, then against
     * the description/make-model) or a 0-based index / registry id. */
    const char *monitor;
} WvzPlatformConfig;

WvzPlatform *platform_create(const WvzPlatformConfig *cfg, char **err);
void platform_destroy(WvzPlatform *p);

/* Connect to Wayland, enumerate wl_output monitors, print an aligned table
 * to stdout (names usable with --monitor), then disconnect. Self-contained:
 * creates no surface/window/EGL. Returns 0 on success, non-zero on failure
 * (e.g. cannot connect to a Wayland display, with *err set via wvz_errf). */
int platform_list_outputs(char **err);

/* Dispatch pending Wayland events and make the EGL context current.
 * Writes the current drawable size in pixels. Returns false once the
 * surface was closed (xdg close, output gone, or fatal display error). */
bool platform_frame_begin(WvzPlatform *p, int *out_w, int *out_h);

/* eglSwapBuffers. */
void platform_frame_end(WvzPlatform *p);

/* Drain one queued key press; returns an xkbcommon keysym (XKB_KEY_*)
 * or 0 when the queue is empty. */
uint32_t platform_poll_key(WvzPlatform *p);

void platform_set_fullscreen(WvzPlatform *p, bool fs);
bool platform_get_fullscreen(const WvzPlatform *p);
