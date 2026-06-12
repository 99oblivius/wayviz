/* wayviz — entry point: CLI, main loop, hot reload. */
#include "wayviz.h"

#include <libgen.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <zlib.h>

#include "audio.h"
#include "dsp.h"
#include "gl_util.h"
#include "glslgen.h"
#include "lang.h"
#include "platform.h"
#include "render.h"
#include "sigrt.h"

static volatile sig_atomic_t g_interrupted = 0;

/* Transparent-background settings applied to every renderer built by
 * loaded_create (so hot reloads keep the setting). Left at the opaque
 * defaults for --check/--dump-glsl, which run before these are set. */
static bool  g_transparent = false;
static float g_opacity     = 1.0f;
static bool  g_premult     = true;   /* false = additive (non-premultiplied) glow */

static void on_sigint(int sig) {
    (void)sig;
    g_interrupted = 1;
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* Sleep until an absolute CLOCK_MONOTONIC instant (same clock as now_sec); a
 * no-op if the instant is already past. Used by the --max-fps frame limiter. */
static void sleep_until(double t) {
    struct timespec ts = { .tv_sec = (time_t)t,
                           .tv_nsec = (long)((t - (double)(time_t)t) * 1e9) };
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

static void usage(FILE *out) {
    fprintf(out,
        "wayviz %s — GPU audio visualizer for Wayland\n"
        "\n"
        "usage: wayviz [options] <preset.wvz>\n"
        "       wayviz list <audio|monitors>\n"
        "\n"
        "options:\n"
        "  --source ID|NAME  capture a specific audio node (default: the default sink's\n"
        "                    monitor; see: wayviz list audio). NAME is a substring of a\n"
        "                    node name/description; ID matches a node id/serial. wayviz\n"
        "                    follows it by name: binds ONLY that node (never the default\n"
        "                    mic), waits if it isn't playing yet, and re-binds when it\n"
        "                    restarts (e.g. a browser). Multiple instances run at once.\n"
        "  --monitor NAME    place fullscreen/background on a specific output\n"
        "                    (see: wayviz list monitors; e.g. --monitor DP-1)\n"
        "  --check         validate the preset (parse, codegen, GL compile) and exit\n"
        "  --dump-glsl     print all generated GLSL and exit\n"
        "  --background    render as wallpaper (wlr-layer-shell background layer)\n"
        "  --transparent   key the background to a transparent alpha so the\n"
        "                  compositor shows the desktop through dark areas\n"
        "                  (bright effects stay solid, premultiplied/clean). Works\n"
        "                  windowed or with --background; some compositors force\n"
        "                  fullscreen opaque.\n"
        "  --additive      like --transparent but non-premultiplied, so bright\n"
        "                  effects ADD/glow over the desktop (brighter, more neon)\n"
        "  --opacity F     global alpha 0..1 (default 1). Without --transparent/\n"
        "                  --additive this is a uniform translucency; with them it\n"
        "                  scales the key.\n"
        "  --fullscreen    start fullscreen\n"
        "  --width N       initial window width   (default 1280)\n"
        "  --height N      initial window height  (default 720)\n"
        "  --no-vsync      uncapped frame rate\n"
        "  --max-fps N     cap the frame rate to N fps (0 = uncapped; pairs well\n"
        "                  with --no-vsync to throttle GPU/power below refresh)\n"
        "  --fps           print frames-per-second to stdout once per second\n"
        "  --help          this text\n"
        "  --version       print version\n"
        "\n"
        "keys: q/Esc quit · f fullscreen · r reload · s screenshot · space pause · +/- gain\n"
        "Presets hot-reload on save; errors keep the previous preset running.\n",
        WVZ_VERSION);
}

/* ------------------------------------------------------------------ */
/* hot reload: inotify on the preset dir (editors save-by-rename) */

typedef struct {
    int fd, wd;
    char *watch_name;       /* basename of the preset file */
} Watcher;

static bool watcher_init(Watcher *w, const char *preset_path) {
    w->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (w->fd < 0) return false;
    char *dirc = xstrdup(preset_path);
    char *basec = xstrdup(preset_path);
    const char *dir = dirname(dirc);
    w->watch_name = xstrdup(basename(basec));
    w->wd = inotify_add_watch(w->fd, dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
    free(dirc);
    free(basec);
    if (w->wd < 0) { close(w->fd); w->fd = -1; return false; }
    return true;
}

static bool watcher_changed(Watcher *w) {
    if (w->fd < 0) return false;
    char buf[4096];
    bool hit = false;
    for (;;) {                  /* drain all pending events (coalesce rapid saves) */
        ssize_t n = read(w->fd, buf, sizeof buf);
        if (n <= 0) break;
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *ev = (struct inotify_event *)p;
            if (ev->len && strcmp(ev->name, w->watch_name) == 0) hit = true;
            p += sizeof(struct inotify_event) + ev->len;
        }
    }
    return hit;
}

static void watcher_close(Watcher *w) {
    if (w->fd >= 0) close(w->fd);
    free(w->watch_name);
}

/* ------------------------------------------------------------------ */

typedef struct {
    WvzPreset *preset;
    SigRt *sigrt;
    WvzRenderer *renderer;
} Loaded;

static void loaded_destroy(Loaded *l) {
    if (l->renderer) renderer_destroy(l->renderer);
    if (l->sigrt) sigrt_destroy(l->sigrt);
    if (l->preset) wvz_preset_free(l->preset);
    memset(l, 0, sizeof *l);
}

/* Parse + compile a preset into GPU state. Requires a current GL context
 * when with_renderer is set. Returns false with *err on any failure. */
static bool loaded_create(Loaded *out, const char *path, bool with_renderer, char **err) {
    Loaded l = {0};
    l.preset = wvz_parse_file(path, err);
    if (!l.preset) return false;
    l.sigrt = sigrt_create(l.preset, err);
    if (!l.sigrt) { loaded_destroy(&l); return false; }
    if (with_renderer) {
        l.renderer = renderer_create(l.preset, l.sigrt, err);
        if (!l.renderer) { loaded_destroy(&l); return false; }
        renderer_set_transparency(l.renderer, g_transparent, g_opacity, g_premult);
    }
    *out = l;
    return true;
}

/* Print a captured error to stderr, free it, and report failure (return 1).
 * Callers do any resource cleanup first, then `return load_fail(&err);`. */
static int load_fail(char **err) {
    fprintf(stderr, "%s\n", *err);
    free(*err);
    *err = NULL;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Screenshot: encode the framebuffer as a PNG (used by the 's' key). */

static void png_chunk(FILE *f, const char *type,
                      const unsigned char *data, size_t len) {
    unsigned char be[4] = { (unsigned char)(len >> 24), (unsigned char)(len >> 16),
                            (unsigned char)(len >> 8),  (unsigned char)len };
    fwrite(be, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (len) fwrite(data, 1, len, f);
    uLong crc = crc32(0, (const Bytef *)type, 4);
    if (len) crc = crc32(crc, data, len);   /* crc32(_, NULL, 0) resets to 0 */
    be[0] = (unsigned char)(crc >> 24); be[1] = (unsigned char)(crc >> 16);
    be[2] = (unsigned char)(crc >> 8);  be[3] = (unsigned char)crc;
    fwrite(be, 1, 4, f);
}

/* Max channel (byte) at/above which a screenshot pixel is fully opaque; below it
 * the coverage alpha ramps to 0 so only near-black fades out (a soft edge). */
#define WVZ_SHOT_COVER_KNEE 16

/* Encode RGBA8 as a zlib-compressed PNG (8-bit, color type 6). RGB always holds
 * the visual's TRUE colors: the --transparent buffer (premultiplied) is
 * un-premultiplied; --additive/opaque rgb is already straight. Alpha: when
 * `keyed` (a --transparent/--additive run) it is a COVERAGE mask so any real
 * colour stays fully opaque (true colour over any background) and only near-black
 * fades to transparent; otherwise opaque. GL rows are bottom-up, so flip. */
static bool write_png(const char *path, const unsigned char *rgba,
                      int w, int h, bool premult, bool keyed) {
    size_t stride = (size_t)w * 4;
    size_t raw_len = (stride + 1) * (size_t)h;          /* +1 filter byte/row */
    unsigned char *raw = xmalloc(raw_len);
    unsigned char *p = raw;
    for (int y = h - 1; y >= 0; y--) {
        *p++ = 0;                                        /* filter: none */
        const unsigned char *row = rgba + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            const unsigned char *px = row + (size_t)x * 4;
            unsigned a = px[3];
            unsigned maxc = 0;
            for (int c = 0; c < 3; c++) {                /* recover true colour */
                unsigned v = (premult && a) ? (unsigned)px[c] * 255u / a : px[c];
                if (v > 255u) v = 255u;
                p[c] = (unsigned char)v;
                if (v > maxc) maxc = v;
            }
            if (keyed) {
                unsigned cov = maxc * 255u / WVZ_SHOT_COVER_KNEE;
                p[3] = (unsigned char)(cov > 255u ? 255u : cov);
            } else {
                p[3] = 255;
            }
            p += 4;
        }
    }
    uLongf clen = compressBound(raw_len);
    unsigned char *comp = xmalloc(clen);
    int zr = compress2(comp, &clen, raw, raw_len, Z_BEST_SPEED);
    free(raw);
    if (zr != Z_OK) { free(comp); return false; }

    FILE *f = fopen(path, "wb");
    if (!f) { free(comp); return false; }
    static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    fwrite(sig, 1, 8, f);
    const unsigned char ihdr[13] = {
        (unsigned char)(w >> 24), (unsigned char)(w >> 16),
        (unsigned char)(w >> 8),  (unsigned char)w,
        (unsigned char)(h >> 24), (unsigned char)(h >> 16),
        (unsigned char)(h >> 8),  (unsigned char)h,
        8, 6, 0, 0, 0,                                   /* 8-bit, RGBA, deflate, no interlace */
    };
    png_chunk(f, "IHDR", ihdr, sizeof ihdr);
    png_chunk(f, "IDAT", comp, clen);
    png_chunk(f, "IEND", NULL, 0);
    free(comp);
    return fclose(f) == 0;
}

static int do_check(const char *path) {
    char *err = NULL;
    Loaded l = {0};
    bool gl = gl_headless_init(&err);
    if (!gl) {
        fprintf(stderr, "wayviz: warning: no headless GL (%s); checking parse/codegen only\n",
                err ? err : "unknown");
        free(err);
        err = NULL;
    }
    if (!loaded_create(&l, path, gl, &err)) {
        if (gl) gl_headless_destroy();
        return load_fail(&err);
    }
    if (!gl) {
        /* still exercise the code generator for every item */
        char *dump = glslgen_dump_all(l.preset, l.sigrt, &err);
        if (!dump) {
            loaded_destroy(&l);
            return load_fail(&err);
        }
        free(dump);
    }
    int n_pass = 0, n_part = 0;
    for (int i = 0; i < l.preset->n_items; i++)
        if (l.preset->items[i].kind == WVZ_ITEM_PASS) n_pass++; else n_part++;
    printf("OK: %s — %d signals, %d params, %d buffers, %d passes, %d particle systems%s\n",
           path, l.preset->n_signals, l.preset->n_params, l.preset->n_buffers,
           n_pass, n_part, gl ? "" : " (GLSL not GPU-verified)");
    loaded_destroy(&l);
    if (gl) gl_headless_destroy();
    return 0;
}

static int do_dump(const char *path) {
    char *err = NULL;
    Loaded l = {0};
    if (!loaded_create(&l, path, false, &err)) {
        return load_fail(&err);
    }
    char *dump = glslgen_dump_all(l.preset, l.sigrt, &err);
    if (!dump) {
        loaded_destroy(&l);
        return load_fail(&err);
    }
    fputs(dump, stdout);
    free(dump);
    loaded_destroy(&l);
    return 0;
}

int main(int argc, char **argv) {
    /* subcommand: wayviz list <audio|monitors> — enumerate and exit */
    if (argc >= 2 && !strcmp(argv[1], "list")) {
        const char *what = argc >= 3 ? argv[2] : NULL;
        char *lerr = NULL;
        int rc;
        if (what && !strcmp(what, "audio")) {
            rc = audio_list(&lerr);
        } else if (what && (!strcmp(what, "monitors") || !strcmp(what, "monitor")
                            || !strcmp(what, "outputs"))) {
            rc = platform_list_outputs(&lerr);
        } else {
            fprintf(stderr, "usage: wayviz list <audio|monitors>\n");
            return 2;
        }
        if (rc != 0 && lerr) {
            fprintf(stderr, "wayviz: %s\n", lerr);
            free(lerr);
        }
        return rc;
    }

    const char *path = NULL;
    bool opt_check = false, opt_dump = false, opt_bg = false, opt_fs = false;
    bool opt_vsync = true, opt_fps = false, opt_transparent = false, opt_additive = false;
    int opt_w = 1280, opt_h = 720, opt_max_fps = 0;   /* 0 = uncapped */
    float opt_opacity = 1.0f;
    const char *opt_source = NULL, *opt_monitor = NULL;

    /* Matches a value-taking flag and advances i to its value, or errors out
     * cleanly if the flag is the last argument (no value follows). */
    #define WANTVAL(flag) (!strcmp(a, flag) && (i + 1 < argc ? (++i, true) : \
        (fprintf(stderr, "wayviz: option '%s' requires a value\n\n", a), \
         usage(stderr), exit(2), false)))

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--check")) opt_check = true;
        else if (!strcmp(a, "--dump-glsl")) opt_dump = true;
        else if (!strcmp(a, "--background")) opt_bg = true;
        else if (!strcmp(a, "--fullscreen")) opt_fs = true;
        else if (!strcmp(a, "--no-vsync")) opt_vsync = false;
        else if (!strcmp(a, "--fps")) opt_fps = true;
        else if (WANTVAL("--max-fps")) opt_max_fps = atoi(argv[i]);
        else if (!strcmp(a, "--transparent")) opt_transparent = true;
        else if (!strcmp(a, "--additive")) opt_additive = true;
        else if (WANTVAL("--opacity")) opt_opacity = (float)atof(argv[i]);
        else if (WANTVAL("--width")) opt_w = atoi(argv[i]);
        else if (WANTVAL("--height")) opt_h = atoi(argv[i]);
        else if (WANTVAL("--source")) opt_source = argv[i];
        else if (WANTVAL("--monitor")) opt_monitor = argv[i];
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(stdout); return 0; }
        else if (!strcmp(a, "--version")) { printf("wayviz %s\n", WVZ_VERSION); return 0; }
        else if (a[0] == '-') {
            fprintf(stderr, "wayviz: unknown option '%s'\n\n", a);
            usage(stderr);
            return 2;
        } else if (!path) path = a;
        else {
            fprintf(stderr, "wayviz: more than one preset given\n");
            return 2;
        }
    }
    #undef WANTVAL
    if (!path) {
        usage(stderr);
        return 2;
    }
    if (opt_w < 64) opt_w = 64;
    if (opt_h < 64) opt_h = 64;
    if (opt_max_fps < 0) opt_max_fps = 0;

    if (opt_check) return do_check(path);
    if (opt_dump) return do_dump(path);

    /* Live render only: apply transparency to every renderer loaded_create
     * builds (the initial load and every hot reload). --additive is a
     * transparency mode (implies keying) that emits non-premultiplied rgb. */
    g_transparent = opt_transparent || opt_additive;
    g_premult = !opt_additive;
    g_opacity = wvz_saturate(opt_opacity);

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    char *err = NULL;

    WvzPlatformConfig cfg = {
        .title = "wayviz",
        .width = opt_w,
        .height = opt_h,
        .fullscreen = opt_fs,
        .background = opt_bg,
        .vsync = opt_vsync,
        .monitor = opt_monitor,
    };
    WvzPlatform *plat = platform_create(&cfg, &err);
    if (!plat) {
        fprintf(stderr, "wayviz: %s\n", err);
        free(err);
        return 1;
    }
    if (opt_fs) platform_set_fullscreen(plat, true);

    Loaded cur = {0};
    if (!loaded_create(&cur, path, true, &err)) {
        platform_destroy(plat);
        return load_fail(&err);
    }
    if (cur.preset->name)
        fprintf(stderr, "wayviz: loaded \"%s\"%s%s\n", cur.preset->name,
                cur.preset->author ? " by " : "",
                cur.preset->author ? cur.preset->author : "");

    WvzAudio *audio = audio_create(opt_source, &err);
    if (!audio) {
        fprintf(stderr, "wayviz: audio capture unavailable (%s); running silent\n", err);
        free(err);
        err = NULL;
    }
    /* Fallback when running silent: audio.h documents 48000 as the default rate
     * (dsp.c also clamps non-positive rates to this). */
    WvzDsp *dsp = dsp_create(audio ? audio_samplerate(audio) : 48000.0f);

    Watcher watch;
    bool watching = watcher_init(&watch, path);
    if (!watching)
        fprintf(stderr, "wayviz: hot reload unavailable (inotify failed)\n");

    /* +/- adjust gain by ~12% per press, clamped to [GAIN_MIN, GAIN_MAX]. */
    static const float GAIN_STEP = 1.12f, GAIN_MIN = 0.05f, GAIN_MAX = 8.0f;

    /* After this many consecutive frames with no captured audio (stream paused,
     * stopped, or the --source node gone), feed real-time silence so the DSP
     * window flushes and the visual decays to rest instead of freezing. */
    static const int SILENCE_GRACE_FRAMES = 3;

    float gain = 1.0f;
    bool paused = false;
    bool want_reload = false;
    bool want_shot = false;
    float vtime = 0.0f;
    int frame = 0;
    int silent_frames = 0;
    double last = now_sec();
    double fps_t0 = last;
    double next_frame_at = last;        /* --max-fps pacing target */
    int fps_n = 0;
    float scratch[16384];

    while (!g_interrupted) {
        int w, h;
        if (!platform_frame_begin(plat, &w, &h)) break;

        /* input */
        uint32_t key;
        while ((key = platform_poll_key(plat)) != 0) {
            switch (key) {
            case XKB_KEY_q:
            case XKB_KEY_Q:
            case XKB_KEY_Escape:
                g_interrupted = 1;
                break;
            case XKB_KEY_f:
            case XKB_KEY_F:
                platform_set_fullscreen(plat, !platform_get_fullscreen(plat));
                break;
            case XKB_KEY_r:
            case XKB_KEY_R:
                want_reload = true;
                break;
            case XKB_KEY_s:
            case XKB_KEY_S:
                want_shot = true;
                break;
            case XKB_KEY_space:
                paused = !paused;
                break;
            case XKB_KEY_plus:
            case XKB_KEY_equal:
            case XKB_KEY_KP_Add:
                gain = wvz_clampf(gain * GAIN_STEP, GAIN_MIN, GAIN_MAX);
                fprintf(stderr, "wayviz: gain %.2f\n", gain);
                break;
            case XKB_KEY_minus:
            case XKB_KEY_KP_Subtract:
                gain = wvz_clampf(gain / GAIN_STEP, GAIN_MIN, GAIN_MAX);
                fprintf(stderr, "wayviz: gain %.2f\n", gain);
                break;
            default:
                break;
            }
        }
        if (g_interrupted) break;

        /* hot reload (GL context is current here) */
        if (want_reload || (watching && watcher_changed(&watch))) {
            want_reload = false;
            Loaded next = {0};
            if (loaded_create(&next, path, true, &err)) {
                loaded_destroy(&cur);
                cur = next;
                vtime = 0.0f;
                frame = 0;
                fprintf(stderr, "wayviz: reloaded %s\n", path);
            } else {
                fprintf(stderr, "wayviz: reload failed, keeping previous preset:\n%s\n", err);
                free(err);
                err = NULL;
            }
        }

        /* timing */
        double now = now_sec();
        float dt = (float)(now - last);
        last = now;
        dt = wvz_clampf(dt, 0.0f, 0.1f);
        if (!paused) vtime += dt;

        /* audio -> features */
        if (audio) {
            const size_t cap = sizeof scratch / sizeof *scratch;
            size_t n, got = 0;
            while ((n = audio_read(audio, scratch, cap)) > 0) {
                dsp_feed(dsp, scratch, n);
                got += n;
            }
            if (got > 0) {
                silent_frames = 0;
            } else if (++silent_frames > SILENCE_GRACE_FRAMES) {
                /* No buffers arrived: feed a frame of silence so the spectrum,
                 * bands and levels decay to rest rather than holding the last. */
                size_t nz = (size_t)(dt * audio_samplerate(audio));
                if (nz > cap) nz = cap;
                if (nz > 0) {
                    memset(scratch, 0, nz * sizeof *scratch);
                    dsp_feed(dsp, scratch, nz);
                }
            }
        }
        dsp_update(dsp, dt);
        const WvzAudioFeatures *feat = dsp_features(dsp);

        sigrt_eval(cur.sigrt, feat, vtime, dt, frame, gain);
        renderer_draw(cur.renderer, cur.sigrt, feat, w, h, vtime, dt, frame, gain);

        /* Screenshot ('s'): read the freshly drawn back buffer (with its alpha)
         * before the swap and save a PNG to ~/Pictures. Run with
         * --transparent/--additive for a transparent background; else opaque. */
        if (want_shot && w > 0 && h > 0) {
            want_shot = false;
            unsigned char *px = xmalloc((size_t)w * h * 4);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
            const char *home = getenv("HOME");
            char dir[512], path[640], stamp[24];
            snprintf(dir, sizeof dir, "%s/Pictures", home && home[0] ? home : ".");
            mkdir(dir, 0755);                            /* best-effort */
            time_t t = time(NULL);
            struct tm tmv;
            strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime_r(&t, &tmv));
            snprintf(path, sizeof path, "%s/wayviz-%s.png", dir, stamp);
            if (write_png(path, px, w, h, g_premult, g_transparent))
                fprintf(stderr, "wayviz: screenshot saved to %s\n", path);
            else
                fprintf(stderr, "wayviz: screenshot failed (%s)\n", path);
            free(px);
        }

        platform_frame_end(plat);
        frame++;

        if (opt_fps) {
            fps_n++;
            if (now - fps_t0 >= 1.0) {
                printf("%.1f fps\n", fps_n / (now - fps_t0));
                fflush(stdout);
                fps_n = 0;
                fps_t0 = now;
            }
        }

        /* --max-fps: sleep out the rest of the frame budget. Absolute-time
         * pacing avoids drift; resync if a heavy frame overran (no catch-up
         * burst). Composes with vsync — whichever cap is lower wins. */
        if (opt_max_fps > 0) {
            next_frame_at += 1.0 / opt_max_fps;
            double t = now_sec();
            if (next_frame_at < t) next_frame_at = t;
            else sleep_until(next_frame_at);
        }
    }

    if (watching) watcher_close(&watch);
    loaded_destroy(&cur);
    dsp_destroy(dsp);
    if (audio) audio_destroy(audio);
    platform_destroy(plat);
    return 0;
}
