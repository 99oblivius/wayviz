/* wayviz — Wayland platform: window/surface, EGL context, keyboard input.
 * Implements src/platform.h. */
#include "wayviz.h"
#include "platform.h"

#include <errno.h>
#include <poll.h>
#include <strings.h>     /* strcasecmp, strncasecmp */
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-egl.h>
#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <xkbcommon/xkbcommon.h>

#define WVZ_KEY_RING 64

/* Highest protocol versions we know how to drive; each global is bound at
 * umin(MAX, advertised). wl_compositor also needs >= 4 for set_buffer_scale. */
#define WVZ_COMPOSITOR_VERSION_MAX  6
#define WVZ_COMPOSITOR_VERSION_MIN  4
#define WVZ_XDG_WM_BASE_VERSION_MAX 5
#define WVZ_SEAT_VERSION_MAX        5
#define WVZ_LAYER_SHELL_VERSION_MAX 4
#define WVZ_OUTPUT_VERSION_MAX      4   /* v4 gives `name`/`description` */

/* ------------------------------------------------------------------ */
/* output enumeration                                                 */
/* ------------------------------------------------------------------ */

/* One monitor advertised by the compositor. Strings are owned (xstrdup'd)
 * and may be NULL until the corresponding event arrives. */
typedef struct {
    struct wl_output *output;
    uint32_t reg_name;          /* registry global id (for global_remove) */
    uint32_t version;           /* version the wl_output was bound at */
    char *name;                 /* connector name, e.g. "DP-1" (v4 `name`) */
    char *description;          /* human-readable description (v4) */
    char *make;                 /* geometry: manufacturer */
    char *model;                /* geometry: model */
    int32_t x, y;               /* geometry: position in compositor space */
    int32_t width, height;      /* current mode size (hardware units) */
    int32_t refresh;            /* current mode refresh (mHz) */
    bool done;                  /* a `done` event has been received */
} WvzOutput;

/* Growable list of bound outputs in binding order; used as the wl_output
 * listener's `data` so it works without a WvzPlatform (see
 * platform_list_outputs). */
typedef struct {
    WvzOutput *items;
    size_t count, cap;
} WvzOutputList;

struct WvzPlatform {
    /* wayland core */
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct xdg_wm_base *wm_base;
    struct wl_seat *seat;
    struct zwlr_layer_shell_v1 *layer_shell;
    uint32_t compositor_adv_version;    /* version advertised by the registry */
    uint32_t seat_name;                 /* registry name of the bound seat */

    /* outputs */
    WvzOutputList outputs;              /* all bound wl_output monitors */
    struct wl_output *target_output;    /* resolved cfg->monitor, or NULL */

    /* surfaces */
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct zwlr_layer_surface_v1 *layer_surface;

    /* keyboard */
    struct wl_keyboard *keyboard;
    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    uint32_t key_ring[WVZ_KEY_RING];
    int key_head, key_tail, key_count;

    /* EGL */
    EGLDisplay egl_display;
    EGLConfig egl_config;
    EGLContext egl_context;
    EGLSurface egl_surface;
    struct wl_egl_window *egl_window;

    /* state */
    bool background;
    bool configured;        /* first (xdg|layer) configure received + acked */
    bool closed;
    bool fullscreen;
    int width, height;      /* current logical (surface-local) size */
    int pending_w, pending_h;
    int scale, pending_scale;   /* integer buffer scale (wl_surface v6) */
};

static inline uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }

/* Release a wl_keyboard via the version-appropriate request. */
static void keyboard_dispose(struct wl_keyboard *kb) {
    if (wl_keyboard_get_version(kb) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release(kb);
    else
        wl_keyboard_destroy(kb);
}

/* ------------------------------------------------------------------ */
/* output list + wl_output listener                                   */
/* ------------------------------------------------------------------ */

/* Append a freshly bound output to the list and return it. The data fields
 * are filled in later as geometry/mode/name/description events arrive. */
static WvzOutput *output_list_add(WvzOutputList *l, struct wl_output *o,
                                  uint32_t reg_name, uint32_t version) {
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 4;
        l->items = xrealloc(l->items, l->cap * sizeof(*l->items));
    }
    WvzOutput *e = &l->items[l->count++];
    memset(e, 0, sizeof(*e));
    e->output = o;
    e->reg_name = reg_name;
    e->version = version;
    return e;
}

/* Destroy the wl_output proxy and free owned strings for one entry. */
static void output_clear(WvzOutput *e) {
    if (e->output) {
        if (e->version >= WL_OUTPUT_RELEASE_SINCE_VERSION)
            wl_output_release(e->output);
        else
            wl_output_destroy(e->output);
        e->output = NULL;
    }
    free(e->name);
    free(e->description);
    free(e->make);
    free(e->model);
    e->name = e->description = e->make = e->model = NULL;
}

/* Tear down every output proxy and free the backing array. */
static void output_list_free(WvzOutputList *l) {
    for (size_t i = 0; i < l->count; i++)
        output_clear(&l->items[i]);
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

/* Find the list entry owning a given wl_output proxy. */
static WvzOutput *output_find(WvzOutputList *l, struct wl_output *o) {
    for (size_t i = 0; i < l->count; i++)
        if (l->items[i].output == o)
            return &l->items[i];
    return NULL;
}

static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                         int32_t pw, int32_t ph, int32_t subpixel,
                         const char *make, const char *model, int32_t transform) {
    WvzOutput *e = output_find(data, o);
    if (!e) return;
    e->x = x;
    e->y = y;
    if (make && *make)  { free(e->make);  e->make  = xstrdup(make); }
    if (model && *model){ free(e->model); e->model = xstrdup(model); }
    (void)pw; (void)ph; (void)subpixel; (void)transform;
}

static void out_mode(void *data, struct wl_output *o, uint32_t flags,
                     int32_t width, int32_t height, int32_t refresh) {
    WvzOutput *e = output_find(data, o);
    if (!e) return;
    /* Record only the current mode. */
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        e->width = width;
        e->height = height;
        e->refresh = refresh;
    }
}

static void out_done(void *data, struct wl_output *o) {
    WvzOutput *e = output_find(data, o);
    if (e) e->done = true;
}

static void out_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)data; (void)o; (void)factor;
}

static void out_name(void *data, struct wl_output *o, const char *name) {
    WvzOutput *e = output_find(data, o);
    if (!e) return;
    if (name && *name) { free(e->name); e->name = xstrdup(name); }
}

static void out_description(void *data, struct wl_output *o, const char *desc) {
    WvzOutput *e = output_find(data, o);
    if (!e) return;
    if (desc && *desc) { free(e->description); e->description = xstrdup(desc); }
}

static const struct wl_output_listener output_listener = {
    .geometry = out_geometry,
    .mode = out_mode,
    .done = out_done,
    .scale = out_scale,
    .name = out_name,
    .description = out_description,
};

/* Bind a wl_output global, add it to the list, and start listening. */
static void output_bind(WvzOutputList *l, struct wl_registry *reg,
                        uint32_t name, uint32_t version) {
    uint32_t v = umin(WVZ_OUTPUT_VERSION_MAX, version);
    struct wl_output *o = wl_registry_bind(reg, name, &wl_output_interface, v);
    WvzOutput *e = output_list_add(l, o, name, v);
    wl_output_add_listener(e->output, &output_listener, l);
}

/* ------------------------------------------------------------------ */
/* keyboard                                                           */
/* ------------------------------------------------------------------ */

static void key_ring_push(WvzPlatform *p, uint32_t sym) {
    if (sym == XKB_KEY_NoSymbol || p->key_count >= WVZ_KEY_RING)
        return;
    p->key_ring[p->key_head] = sym;
    p->key_head = (p->key_head + 1) % WVZ_KEY_RING;
    p->key_count++;
}

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                      int32_t fd, uint32_t size) {
    WvzPlatform *p = data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return;
    struct xkb_keymap *km = xkb_keymap_new_from_string(
        p->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km)
        return;
    struct xkb_state *st = xkb_state_new(km);
    if (!st) {
        xkb_keymap_unref(km);
        return;
    }
    if (p->xkb_state) xkb_state_unref(p->xkb_state);
    if (p->xkb_keymap) xkb_keymap_unref(p->xkb_keymap);
    p->xkb_keymap = km;
    p->xkb_state = st;
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface, struct wl_array *keys) {
    /* Keys held on focus entry are not replayed as presses. */
}

static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface) {
}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                   uint32_t time, uint32_t key, uint32_t state) {
    WvzPlatform *p = data;
    /* Queue presses only; no key repeat or release handling. */
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !p->xkb_state)
        return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(p->xkb_state, key + 8);
    key_ring_push(p, (uint32_t)sym);
}

static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t depressed, uint32_t latched, uint32_t locked,
                         uint32_t group) {
    WvzPlatform *p = data;
    if (p->xkb_state)
        xkb_state_update_mask(p->xkb_state, depressed, latched, locked,
                              0, 0, group);
}

static void kb_repeat_info(void *data, struct wl_keyboard *kb,
                           int32_t rate, int32_t delay) {
    /* Client-side key repeat is not implemented. */
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_modifiers,
    .repeat_info = kb_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    WvzPlatform *p = data;
    bool has_kb = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    if (has_kb && !p->keyboard) {
        p->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(p->keyboard, &keyboard_listener, p);
    } else if (!has_kb && p->keyboard) {
        keyboard_dispose(p->keyboard);
        p->keyboard = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

/* ------------------------------------------------------------------ */
/* wl_surface (buffer scale)                                          */
/* ------------------------------------------------------------------ */

static void surf_enter(void *data, struct wl_surface *s, struct wl_output *o) {}
static void surf_leave(void *data, struct wl_surface *s, struct wl_output *o) {}

static void surf_preferred_buffer_scale(void *data, struct wl_surface *s,
                                        int32_t factor) {
    WvzPlatform *p = data;
    if (factor >= 1)
        p->pending_scale = factor;
}

static void surf_preferred_buffer_transform(void *data, struct wl_surface *s,
                                            uint32_t transform) {
}

static const struct wl_surface_listener surface_listener = {
    .enter = surf_enter,
    .leave = surf_leave,
    .preferred_buffer_scale = surf_preferred_buffer_scale,
    .preferred_buffer_transform = surf_preferred_buffer_transform,
};

/* ------------------------------------------------------------------ */
/* xdg-shell                                                          */
/* ------------------------------------------------------------------ */

static void wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void xdg_surf_configure(void *data, struct xdg_surface *s, uint32_t serial) {
    WvzPlatform *p = data;
    xdg_surface_ack_configure(s, serial);
    p->configured = true;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surf_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t,
                               int32_t w, int32_t h, struct wl_array *states) {
    WvzPlatform *p = data;
    if (w > 0) p->pending_w = w;
    if (h > 0) p->pending_h = h;
    bool fs = false;
    uint32_t *st;
    wl_array_for_each(st, states) {
        if (*st == XDG_TOPLEVEL_STATE_FULLSCREEN)
            fs = true;
    }
    p->fullscreen = fs;
}

static void toplevel_close(void *data, struct xdg_toplevel *t) {
    WvzPlatform *p = data;
    p->closed = true;
}

static void toplevel_configure_bounds(void *data, struct xdg_toplevel *t,
                                      int32_t w, int32_t h) {
}

static void toplevel_wm_capabilities(void *data, struct xdg_toplevel *t,
                                     struct wl_array *caps) {
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

/* ------------------------------------------------------------------ */
/* wlr-layer-shell                                                    */
/* ------------------------------------------------------------------ */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t w, uint32_t h) {
    WvzPlatform *p = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    /* layer-shell sizes are uint32; the surface tracks them as int. */
    if (w > 0) p->pending_w = (int)w;
    if (h > 0) p->pending_h = (int)h;
    p->configured = true;
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    WvzPlatform *p = data;
    p->closed = true;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

/* ------------------------------------------------------------------ */
/* registry                                                           */
/* ------------------------------------------------------------------ */

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *interface, uint32_t version) {
    WvzPlatform *p = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        p->compositor_adv_version = version;
        if (version >= WVZ_COMPOSITOR_VERSION_MIN)
            p->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                             umin(WVZ_COMPOSITOR_VERSION_MAX,
                                                  version));
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        p->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                      umin(WVZ_XDG_WM_BASE_VERSION_MAX, version));
        xdg_wm_base_add_listener(p->wm_base, &wm_base_listener, p);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        if (!p->seat) {
            p->seat_name = name;
            p->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                       umin(WVZ_SEAT_VERSION_MAX, version));
            wl_seat_add_listener(p->seat, &seat_listener, p);
        }
    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        p->layer_shell = wl_registry_bind(reg, name,
                                          &zwlr_layer_shell_v1_interface,
                                          umin(WVZ_LAYER_SHELL_VERSION_MAX,
                                               version));
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        output_bind(&p->outputs, reg, name, version);
    }
}

static void registry_global_remove(void *data, struct wl_registry *reg,
                                   uint32_t name) {
    WvzPlatform *p = data;
    /* Drop a removed output, preserving the order of the rest. */
    for (size_t i = 0; i < p->outputs.count; i++) {
        if (p->outputs.items[i].reg_name == name) {
            if (p->target_output == p->outputs.items[i].output)
                p->target_output = NULL;
            output_clear(&p->outputs.items[i]);
            size_t rest = p->outputs.count - i - 1;
            if (rest)
                memmove(&p->outputs.items[i], &p->outputs.items[i + 1],
                        rest * sizeof(p->outputs.items[0]));
            p->outputs.count--;
            break;
        }
    }
    if (p->seat && name == p->seat_name) {
        if (p->keyboard) {
            keyboard_dispose(p->keyboard);
            p->keyboard = NULL;
        }
        wl_seat_destroy(p->seat);
        p->seat = NULL;
        p->seat_name = 0;
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* ------------------------------------------------------------------ */
/* EGL                                                                */
/* ------------------------------------------------------------------ */

static bool egl_pick_config(EGLDisplay dpy, EGLConfig *out, char **err) {
    static const EGLint attribs[] = {
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLint n = 0;
    if (!eglChooseConfig(dpy, attribs, NULL, 0, &n) || n <= 0) {
        wvz_errf(err, "EGL: no RGBA8 GLES3-capable config available");
        return false;
    }
    EGLConfig *configs = xmalloc((size_t)n * sizeof(EGLConfig));
    if (!eglChooseConfig(dpy, attribs, configs, n, &n) || n <= 0) {
        free(configs);
        wvz_errf(err, "EGL: eglChooseConfig failed (0x%04x)", eglGetError());
        return false;
    }
    EGLConfig best = configs[0];
    for (EGLint i = 0; i < n; i++) {
        EGLint r = 0, g = 0, b = 0, a = 0;
        eglGetConfigAttrib(dpy, configs[i], EGL_RED_SIZE, &r);
        eglGetConfigAttrib(dpy, configs[i], EGL_GREEN_SIZE, &g);
        eglGetConfigAttrib(dpy, configs[i], EGL_BLUE_SIZE, &b);
        eglGetConfigAttrib(dpy, configs[i], EGL_ALPHA_SIZE, &a);
        if (r == 8 && g == 8 && b == 8 && a == 8) {
            best = configs[i];
            break;
        }
    }
    free(configs);
    *out = best;
    return true;
}

static bool egl_setup(WvzPlatform *p, const WvzPlatformConfig *cfg, char **err) {
    p->egl_display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR,
                                           p->display, NULL);
    if (p->egl_display == EGL_NO_DISPLAY)
        p->egl_display = eglGetDisplay((EGLNativeDisplayType)p->display);
    if (p->egl_display == EGL_NO_DISPLAY) {
        wvz_errf(err, "EGL: cannot get display for Wayland connection");
        return false;
    }
    EGLint major = 0, minor = 0;
    if (!eglInitialize(p->egl_display, &major, &minor)) {
        wvz_errf(err, "EGL: eglInitialize failed (0x%04x)", eglGetError());
        p->egl_display = EGL_NO_DISPLAY;
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        wvz_errf(err, "EGL: cannot bind OpenGL ES API");
        return false;
    }
    if (!egl_pick_config(p->egl_display, &p->egl_config, err))
        return false;

    /* Prefer the highest GLES 3.x the driver gives us. */
    static const EGLint versions[][2] = { { 3, 2 }, { 3, 1 }, { 3, 0 } };
    for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
        const EGLint ctx_attribs[] = {
            EGL_CONTEXT_MAJOR_VERSION, versions[i][0],
            EGL_CONTEXT_MINOR_VERSION, versions[i][1],
            EGL_NONE,
        };
        p->egl_context = eglCreateContext(p->egl_display, p->egl_config,
                                          EGL_NO_CONTEXT, ctx_attribs);
        if (p->egl_context != EGL_NO_CONTEXT)
            break;
    }
    if (p->egl_context == EGL_NO_CONTEXT) {
        /* Last resort for EGL 1.4 without KHR_create_context. */
        const EGLint ctx_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
        p->egl_context = eglCreateContext(p->egl_display, p->egl_config,
                                          EGL_NO_CONTEXT, ctx_attribs);
    }
    if (p->egl_context == EGL_NO_CONTEXT) {
        wvz_errf(err, "EGL: cannot create a GLES 3.x context (0x%04x)",
                 eglGetError());
        return false;
    }

    p->egl_window = wl_egl_window_create(p->surface,
                                         p->width * p->scale,
                                         p->height * p->scale);
    if (!p->egl_window) {
        wvz_errf(err, "EGL: wl_egl_window_create failed");
        return false;
    }
    p->egl_surface = eglCreateWindowSurface(p->egl_display, p->egl_config,
                                            (EGLNativeWindowType)p->egl_window,
                                            NULL);
    if (p->egl_surface == EGL_NO_SURFACE) {
        wvz_errf(err, "EGL: eglCreateWindowSurface failed (0x%04x)",
                 eglGetError());
        return false;
    }
    if (!eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                        p->egl_context)) {
        wvz_errf(err, "EGL: eglMakeCurrent failed (0x%04x)", eglGetError());
        return false;
    }
    eglSwapInterval(p->egl_display, cfg->vsync ? 1 : 0);
    return true;
}

/* ------------------------------------------------------------------ */
/* geometry                                                           */
/* ------------------------------------------------------------------ */

/* Push pending configure size / buffer scale to the surface and EGL window. */
static void apply_geometry(WvzPlatform *p) {
    bool changed = false;
    if (p->pending_scale != p->scale) {
        p->scale = p->pending_scale;
        wl_surface_set_buffer_scale(p->surface, p->scale);
        changed = true;
    }
    if (p->pending_w != p->width || p->pending_h != p->height) {
        p->width = p->pending_w;
        p->height = p->pending_h;
        changed = true;
    }
    if (changed && p->egl_window)
        wl_egl_window_resize(p->egl_window,
                             p->width * p->scale, p->height * p->scale, 0, 0);
}

/* ------------------------------------------------------------------ */
/* output selection / listing helpers                                 */
/* ------------------------------------------------------------------ */

/* A make+model display string for outputs lacking a v4 `name` event.
 * Returns a heap string the caller must free, or NULL if nothing is known. */
static char *output_makemodel(const WvzOutput *e) {
    if (e->make && e->model) return wvz_asprintf("%s %s", e->make, e->model);
    if (e->make)  return xstrdup(e->make);
    if (e->model) return xstrdup(e->model);
    return NULL;
}

/* Comparator for a --monitor selector against an output field. */
typedef bool (*StrMatch)(const char *field, const char *sel);

/* One matching pass over the list with comparator `m`: scan every entry's
 * connector name first, then every entry's description / make-model. Returns
 * the matching wl_output*, or NULL. Keeping name field-major preserves the
 * documented order (connector name takes precedence over description). */
static struct wl_output *resolve_scan(WvzOutputList *l, const char *sel,
                                      StrMatch m) {
    for (size_t i = 0; i < l->count; i++)
        if (m(l->items[i].name, sel))
            return l->items[i].output;
    for (size_t i = 0; i < l->count; i++) {
        if (m(l->items[i].description, sel))
            return l->items[i].output;
        char *mm = output_makemodel(&l->items[i]);
        bool hit = m(mm, sel);
        free(mm);
        if (hit) return l->items[i].output;
    }
    return NULL;
}

/* Resolve a --monitor selector against a populated output list.
 * `sel` must be non-NULL. Returns the matching wl_output*, or NULL if none.
 * Matching order:
 *   1. numeric: 0-based binding index, then registry id;
 *   2. case-insensitive exact connector name;
 *   3. case-insensitive exact description / make-model;
 *   4. case-insensitive substring of connector name;
 *   5. case-insensitive substring of description / make-model. */
static struct wl_output *resolve_monitor(WvzOutputList *l, const char *sel) {
    /* numeric: index then registry id */
    if (*sel) {
        char *end = NULL;
        long n = strtol(sel, &end, 10);
        if (end && *end == '\0' && n >= 0) {
            if ((size_t)n < l->count)
                return l->items[n].output;
            for (size_t i = 0; i < l->count; i++)
                if (l->items[i].reg_name == (uint32_t)n)
                    return l->items[i].output;
        }
    }
    struct wl_output *o = resolve_scan(l, sel, wvz_iequals);   /* exact */
    if (!o) o = resolve_scan(l, sel, wvz_icontains);           /* then substring */
    return o;
}

/* A minimal registry handler used only by platform_list_outputs(): its
 * `data` is the output list, and it binds nothing but wl_output globals. */
static void list_registry_global(void *data, struct wl_registry *reg,
                                 uint32_t name, const char *interface,
                                 uint32_t version) {
    WvzOutputList *l = data;
    if (strcmp(interface, wl_output_interface.name) == 0)
        output_bind(l, reg, name, version);
}

static void list_registry_global_remove(void *data, struct wl_registry *reg,
                                        uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener list_registry_listener = {
    .global = list_registry_global,
    .global_remove = list_registry_global_remove,
};

/* ------------------------------------------------------------------ */
/* public API                                                         */
/* ------------------------------------------------------------------ */

int platform_list_outputs(char **err) {
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) {
        wvz_errf(err, "cannot connect to Wayland display "
                      "(is WAYLAND_DISPLAY set?)");
        return 1;
    }

    /* Collect wl_output globals only. */
    WvzOutputList outs = {0};
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &list_registry_listener, &outs);

    wl_display_roundtrip(display);  /* receive globals -> bind outputs */
    wl_display_roundtrip(display);  /* receive geometry/mode/name/done */

    printf("MONITORS — use with: wayviz --monitor <name>   "
           "(applies to --fullscreen and --background)\n");
    if (outs.count == 0) {
        printf("    (no outputs reported by the compositor)\n");
    } else {
        printf("    %-9s %-12s %-10s %s\n",
               "name", "resolution", "position", "description");
        for (size_t i = 0; i < outs.count; i++) {
            WvzOutput *e = &outs.items[i];
            char res[32], pos[32], idxbuf[24];
            snprintf(res, sizeof res, "%dx%d", e->width, e->height);
            snprintf(pos, sizeof pos, "%d,%d", e->x, e->y);

            /* Name column: prefer the v4 connector name; otherwise fall
             * back to the numeric binding index (usable with --monitor). */
            const char *name = e->name;
            if (!name) {
                snprintf(idxbuf, sizeof idxbuf, "%zu", i);
                name = idxbuf;
            }

            /* Description column: v4 description, else make/model. When the
             * connector name was unavailable, flag the index fallback. */
            char *mm = output_makemodel(e);
            const char *desc = e->description ? e->description
                                              : (mm ? mm : "");
            if (e->name)
                printf("    %-9s %-12s %-10s %s\n", name, res, pos, desc);
            else
                printf("    %-9s %-12s %-10s %s  (no name; use index %zu)\n",
                       name, res, pos, desc, i);
            free(mm);
        }
    }
    fflush(stdout);

    output_list_free(&outs);
    wl_registry_destroy(registry);
    wl_display_flush(display);
    wl_display_disconnect(display);
    return 0;
}

WvzPlatform *platform_create(const WvzPlatformConfig *cfg, char **err) {
    WvzPlatform *p = xmalloc(sizeof(*p));
    p->egl_display = EGL_NO_DISPLAY;
    p->egl_context = EGL_NO_CONTEXT;
    p->egl_surface = EGL_NO_SURFACE;
    p->background = cfg->background;
    p->width = cfg->width > 0 ? cfg->width : 1280;
    p->height = cfg->height > 0 ? cfg->height : 720;
    p->pending_w = p->width;
    p->pending_h = p->height;
    p->scale = 1;
    p->pending_scale = 1;

    p->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!p->xkb_ctx) {
        wvz_errf(err, "xkbcommon: cannot create context");
        platform_destroy(p);
        return NULL;
    }

    p->display = wl_display_connect(NULL);
    if (!p->display) {
        wvz_errf(err, "cannot connect to Wayland display "
                      "(is WAYLAND_DISPLAY set?)");
        platform_destroy(p);
        return NULL;
    }
    p->registry = wl_display_get_registry(p->display);
    wl_registry_add_listener(p->registry, &registry_listener, p);
    wl_display_roundtrip(p->display);   /* globals */
    wl_display_roundtrip(p->display);   /* seat capabilities, keymap */

    if (!p->compositor) {
        if (p->compositor_adv_version > 0)
            wvz_errf(err, "compositor exposes wl_compositor v%u, need >= 4",
                     p->compositor_adv_version);
        else
            wvz_errf(err, "compositor lacks wl_compositor");
        platform_destroy(p);
        return NULL;
    }

    /* Extra roundtrip: output geometry/name events follow the bind, needed
     * before resolving cfg->monitor. */
    if (cfg->monitor) {
        wl_display_roundtrip(p->display);
        p->target_output = resolve_monitor(&p->outputs, cfg->monitor);
        if (!p->target_output) {
            wvz_errf(err, "no monitor matches \"%s\"; run: wayviz list monitors",
                     cfg->monitor);
            platform_destroy(p);
            return NULL;
        }
        /* --monitor only steers fullscreen/background; the compositor places
         * ordinary windows itself. Warn but proceed for plain windowed mode. */
        if (!cfg->background && !cfg->fullscreen)
            fprintf(stderr, "wayviz: --monitor only affects --fullscreen and "
                            "--background; ignoring for this windowed surface\n");
    }

    p->surface = wl_compositor_create_surface(p->compositor);
    wl_surface_add_listener(p->surface, &surface_listener, p);

    if (cfg->background) {
        if (!p->layer_shell) {
            wvz_errf(err, "background mode needs zwlr_layer_shell_v1, "
                          "which this compositor does not advertise");
            platform_destroy(p);
            return NULL;
        }
        p->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
            p->layer_shell, p->surface, p->target_output,
            ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "wayviz");
        zwlr_layer_surface_v1_add_listener(p->layer_surface,
                                           &layer_surface_listener, p);
        zwlr_layer_surface_v1_set_anchor(p->layer_surface,
            ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(p->layer_surface, -1);
        zwlr_layer_surface_v1_set_keyboard_interactivity(p->layer_surface,
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        zwlr_layer_surface_v1_set_size(p->layer_surface, 0, 0);
    } else {
        if (!p->wm_base) {
            wvz_errf(err, "compositor lacks xdg_wm_base");
            platform_destroy(p);
            return NULL;
        }
        p->xdg_surface = xdg_wm_base_get_xdg_surface(p->wm_base, p->surface);
        xdg_surface_add_listener(p->xdg_surface, &xdg_surface_listener, p);
        p->toplevel = xdg_surface_get_toplevel(p->xdg_surface);
        xdg_toplevel_add_listener(p->toplevel, &toplevel_listener, p);
        xdg_toplevel_set_title(p->toplevel, cfg->title ? cfg->title : "wayviz");
        xdg_toplevel_set_app_id(p->toplevel, "wayviz");
        xdg_toplevel_set_min_size(p->toplevel, 64, 64);
        if (cfg->fullscreen) {
            xdg_toplevel_set_fullscreen(p->toplevel, p->target_output);
            p->fullscreen = true;
        }
    }

    wl_surface_commit(p->surface);
    while (!p->configured && !p->closed) {
        if (wl_display_roundtrip(p->display) < 0) {
            wvz_errf(err, "Wayland display error while waiting for configure "
                          "(%s)", strerror(wl_display_get_error(p->display)));
            platform_destroy(p);
            return NULL;
        }
    }
    if (p->closed) {
        wvz_errf(err, "surface was closed before it could be mapped");
        platform_destroy(p);
        return NULL;
    }
    apply_geometry(p);

    if (!egl_setup(p, cfg, err)) {
        platform_destroy(p);
        return NULL;
    }
    wl_display_flush(p->display);
    return p;
}

void platform_destroy(WvzPlatform *p) {
    if (!p)
        return;
    if (p->egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(p->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        if (p->egl_surface != EGL_NO_SURFACE)
            eglDestroySurface(p->egl_display, p->egl_surface);
        if (p->egl_context != EGL_NO_CONTEXT)
            eglDestroyContext(p->egl_display, p->egl_context);
    }
    if (p->egl_window)
        wl_egl_window_destroy(p->egl_window);
    if (p->egl_display != EGL_NO_DISPLAY)
        eglTerminate(p->egl_display);

    if (p->layer_surface)
        zwlr_layer_surface_v1_destroy(p->layer_surface);
    if (p->toplevel)
        xdg_toplevel_destroy(p->toplevel);
    if (p->xdg_surface)
        xdg_surface_destroy(p->xdg_surface);
    if (p->surface)
        wl_surface_destroy(p->surface);

    if (p->keyboard) {
        if (wl_keyboard_get_version(p->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
            wl_keyboard_release(p->keyboard);
        else
            wl_keyboard_destroy(p->keyboard);
    }
    if (p->seat)
        wl_seat_destroy(p->seat);
    if (p->xkb_state)
        xkb_state_unref(p->xkb_state);
    if (p->xkb_keymap)
        xkb_keymap_unref(p->xkb_keymap);
    if (p->xkb_ctx)
        xkb_context_unref(p->xkb_ctx);

    /* Borrowed pointer into the output list; freed with the list below. */
    p->target_output = NULL;
    output_list_free(&p->outputs);

    if (p->layer_shell)
        zwlr_layer_shell_v1_destroy(p->layer_shell);
    if (p->wm_base)
        xdg_wm_base_destroy(p->wm_base);
    if (p->compositor)
        wl_compositor_destroy(p->compositor);
    if (p->registry)
        wl_registry_destroy(p->registry);
    if (p->display) {
        wl_display_flush(p->display);
        wl_display_disconnect(p->display);
    }
    free(p);
}

bool platform_frame_begin(WvzPlatform *p, int *out_w, int *out_h) {
    /* Pump events non-blocking; vsync throttling lives in eglSwapBuffers. */
    if (wl_display_prepare_read(p->display) == 0) {
        struct pollfd pfd = {
            .fd = wl_display_get_fd(p->display),
            .events = POLLIN,
        };
        int r;
        do {
            r = poll(&pfd, 1, 0);
        } while (r < 0 && errno == EINTR);
        if (r > 0 && (pfd.revents & POLLIN))
            wl_display_read_events(p->display);
        else
            wl_display_cancel_read(p->display);
    }
    wl_display_dispatch_pending(p->display);
    wl_display_flush(p->display);

    if (p->closed || wl_display_get_error(p->display) != 0)
        return false;

    apply_geometry(p);
    eglMakeCurrent(p->egl_display, p->egl_surface, p->egl_surface,
                   p->egl_context);
    if (out_w) *out_w = p->width * p->scale;
    if (out_h) *out_h = p->height * p->scale;
    return true;
}

void platform_frame_end(WvzPlatform *p) {
    eglSwapBuffers(p->egl_display, p->egl_surface);
}

uint32_t platform_poll_key(WvzPlatform *p) {
    if (p->key_count == 0)
        return 0;
    uint32_t sym = p->key_ring[p->key_tail];
    p->key_tail = (p->key_tail + 1) % WVZ_KEY_RING;
    p->key_count--;
    return sym;
}

void platform_set_fullscreen(WvzPlatform *p, bool fs) {
    if (p->background || !p->toplevel)
        return;
    if (fs)
        xdg_toplevel_set_fullscreen(p->toplevel, p->target_output);
    else
        xdg_toplevel_unset_fullscreen(p->toplevel);
    p->fullscreen = fs;    /* optimistic; corrected by the next configure */
    wl_display_flush(p->display);
}

bool platform_get_fullscreen(const WvzPlatform *p) {
    return p->fullscreen;
}
