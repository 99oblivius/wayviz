/* wayviz — unit tests for the WVZ parser and signal runtime (no GL/Wayland). */
#include "wayviz.h"

#include <math.h>

#include "dsp.h"
#include "lang.h"
#include "sigrt.h"

static int g_pass = 0, g_fail = 0;

/* The engine's default capture rate (main.c, audio_pipewire.c). */
static const float TEST_SR = 48000.0f;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (cond) { g_pass++; }                                              \
        else {                                                               \
            g_fail++;                                                        \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);             \
            fprintf(stderr, __VA_ARGS__);                                    \
            fprintf(stderr, "\n");                                           \
        }                                                                    \
    } while (0)

#define CHECK_NEAR(a, b, eps, what)                                          \
    CHECK(fabsf((a) - (b)) <= (eps), "%s: got %g, want %g", what, (double)(a), (double)(b))

static const char *OK_PRESET =
    "# full-featured preset\n"
    "meta {\n"
    "  name: \"Test\"\n"
    "  author: \"suite\"\n"
    "}\n"
    "param speed = 1.5 min 0 max 4\n"
    "param bias = -0.25\n"
    "signal punch = env(trigger(bassflux, 1.3, 0.1), 0.3)\n"
    "signal wtime = accum(speed + punch * 2)\n"
    "signal hue   = latch(beat, rand())\n"
    "buffer scene {\n"
    "  scale: 0.5\n"
    "  format: rgba16f\n"
    "}\n"
    "buffer trail {\n"
    "  persistent: true\n"
    "  filter: nearest\n"
    "  wrap: repeat\n"
    "}\n"
    "buffer fixed {\n"
    "  width: 256\n"
    "  height: 128\n"
    "  format: rgba8\n"
    "}\n"
    "pass feedback {\n"
    "  target: trail\n"
    "  inputs: self, scene\n"
    "  blend: none\n"
    "  shader: \"\"\"\n"
    "    vec4 render(vec2 uv) { return texture(self_tex, uv) * 0.95; }\n"
    "  \"\"\"\n"
    "}\n"
    "particles sparks {\n"
    "  count: 1024\n"
    "  target: scene\n"
    "  shape: spark\n"
    "  blend: add\n"
    "  spawn: 10 + punch * 500\n"
    "  life: 0.5 + rnd\n"
    "  pos: dir(rnd2 * 6.2831) * 0.1\n"
    "  vel: dir(rnd2 * 6.2831) * (0.5 + iBass)\n"
    "  drag: 2.0\n"
    "  size: 0.01 * (1.0 - t01)\n"
    "  color: vec4(palette_fire(rnd3), 1.0 - t01)\n"
    "}\n"
    "pass draw {\n"
    "  target: scene\n"
    "  blend: add\n"
    "  shader: \"\"\"\n"
    "    vec4 render(vec2 uv) { return vec4(spectrum(uv.x)); }\n"
    "  \"\"\"\n"
    "}\n"
    "image {\n"
    "  inputs: scene, trail\n"
    "  shader: \"\"\"\n"
    "    vec4 render(vec2 uv) {\n"
    "      return vec4(aces(texture(scene, uv).rgb + texture(trail, uv).rgb), 1.0);\n"
    "    }\n"
    "  \"\"\"\n"
    "}\n";

static void test_parse_ok(void) {
    char *err = NULL;
    WvzPreset *p = wvz_parse_string(OK_PRESET, "ok.wvz", &err);
    CHECK(p != NULL, "valid preset rejected: %s", err ? err : "(no message)");
    if (!p) { free(err); return; }

    CHECK(p->name && !strcmp(p->name, "Test"), "meta name");
    CHECK(p->n_params == 2, "n_params: got %d", p->n_params);
    if (p->n_params == 2) {
        CHECK(!strcmp(p->params[0].name, "speed"), "param 0 name");
        CHECK_NEAR(p->params[0].value, 1.5f, 1e-6f, "param speed value");
        CHECK(p->params[0].has_min && p->params[0].has_max, "speed min/max parsed");
        CHECK_NEAR(p->params[1].value, -0.25f, 1e-6f, "negative param value");
    }
    CHECK(p->n_signals == 3, "n_signals: got %d", p->n_signals);
    CHECK(p->n_buffers == 3, "n_buffers: got %d", p->n_buffers);

    WvzBuffer *scene = wvz_find_buffer(p, "scene");
    WvzBuffer *trail = wvz_find_buffer(p, "trail");
    WvzBuffer *fixed = wvz_find_buffer(p, "fixed");
    CHECK(scene && trail && fixed, "buffers findable");
    if (scene) CHECK_NEAR(scene->scale, 0.5f, 1e-6f, "scene scale");
    if (trail) {
        CHECK(trail->persistent, "trail persistent");
        CHECK(trail->filter == WVZ_FILTER_NEAREST, "trail filter");
        CHECK(trail->wrap == WVZ_WRAP_REPEAT, "trail wrap");
    }
    if (fixed) {
        CHECK(fixed->width == 256 && fixed->height == 128, "fixed size");
        CHECK(fixed->format == WVZ_FMT_RGBA8, "fixed format");
    }

    CHECK(p->n_items == 4, "n_items: got %d", p->n_items);
    if (p->n_items == 4) {
        CHECK(p->items[0].kind == WVZ_ITEM_PASS, "item 0 pass");
        CHECK(p->items[1].kind == WVZ_ITEM_PARTICLES, "item 1 particles");
        CHECK(p->items[2].kind == WVZ_ITEM_PASS, "item 2 pass");
        /* image must be last regardless of declaration position */
        CHECK(p->items[3].kind == WVZ_ITEM_PASS && p->items[3].pass.target == NULL,
              "image last with NULL target");
        WvzPass *fb = &p->items[0].pass;
        CHECK(fb->n_inputs == 2 && !strcmp(fb->inputs[0], "self"), "feedback inputs");
        CHECK(strstr(fb->code, "self_tex") != NULL, "shader code captured");
        WvzParticles *ps = &p->items[1].particles;
        CHECK(ps->count == 1024, "particle count");
        CHECK(ps->shape == WVZ_SHAPE_SPARK, "particle shape");
        CHECK(ps->spawn != NULL, "spawn expr");
        CHECK(ps->acc == NULL, "unset GLSL field stays NULL");
        CHECK(ps->drag && strstr(ps->drag, "2.0"), "drag raw capture");
        CHECK(ps->color && strstr(ps->color, "palette_fire"), "color raw capture");
    }
    wvz_preset_free(p);
    free(err);
}

static void expect_parse_error(const char *src, const char *what) {
    char *err = NULL;
    WvzPreset *p = wvz_parse_string(src, "bad.wvz", &err);
    CHECK(p == NULL && err != NULL, "expected parse error: %s", what);
    if (p) wvz_preset_free(p);
    free(err);
}

#define MINI_IMAGE \
    "image {\n  shader: \"\"\"\nvec4 render(vec2 uv){return vec4(0);}\n\"\"\"\n}\n"

static void test_parse_errors(void) {
    expect_parse_error("signal a = 1\n", "missing image block");
    expect_parse_error("signal bass = 1\n" MINI_IMAGE, "reserved name");
    expect_parse_error("signal a = 1\nsignal a = 2\n" MINI_IMAGE, "duplicate signal");
    expect_parse_error("param a = 1\nbuffer a {\n}\n" MINI_IMAGE, "param/buffer collision");
    expect_parse_error(
        "buffer b {\n}\npass p {\n  target: nosuch\n  shader: \"\"\"x\"\"\"\n}\n" MINI_IMAGE,
        "unknown target");
    expect_parse_error(
        "buffer b {\n}\npass p {\n  target: b\n  inputs: self\n  shader: \"\"\"x\"\"\"\n}\n"
        MINI_IMAGE,
        "self on non-persistent buffer");
    expect_parse_error(
        "buffer b {\n}\npass p {\n  target: b\n  inputs: b\n  shader: \"\"\"x\"\"\"\n}\n"
        MINI_IMAGE,
        "input == own target");
    expect_parse_error(
        "buffer b {\n  format: rgbax\n}\n" MINI_IMAGE, "bad enum value");
    expect_parse_error(
        "buffer b {\n}\nparticles q {\n  target: b\n  spawn: 1\n}\n" MINI_IMAGE,
        "particles missing count");
    expect_parse_error(MINI_IMAGE MINI_IMAGE, "two image blocks");
    expect_parse_error("signal a = (1 + \n" MINI_IMAGE, "unbalanced expression");
}

/* ---------------- signal runtime ---------------- */

/* Append the minimal image block to `body` and parse it into a preset. */
static WvzPreset *parse_rt_preset(const char *body) {
    char *src = wvz_asprintf("%s%s", body, MINI_IMAGE);
    char *err = NULL;
    WvzPreset *p = wvz_parse_string(src, "rt.wvz", &err);
    if (!p) {
        fprintf(stderr, "internal: rt preset rejected: %s\n", err ? err : "?");
        g_fail++;
    }
    free(src);
    free(err);
    return p;
}

/* Create the signal runtime for `p` and null-check it; NULL frees nothing the
 * caller still owns (`p`), so the caller frees `p` regardless. */
static SigRt *mk_rt(WvzPreset *p) {
    char *err = NULL;
    SigRt *rt = sigrt_create(p, &err);
    CHECK(rt != NULL, "sigrt_create failed: %s", err ? err : "?");
    free(err);
    return rt;
}

static void zero_features(WvzAudioFeatures *f) { memset(f, 0, sizeof *f); }

static void expect_sigrt_error(const char *body, const char *what) {
    WvzPreset *p = parse_rt_preset(body);
    if (!p) return;
    char *err = NULL;
    SigRt *rt = sigrt_create(p, &err);
    CHECK(rt == NULL && err != NULL, "expected sigrt error: %s", what);
    if (rt) sigrt_destroy(rt);
    free(err);
    wvz_preset_free(p);
}

static void test_sigrt_errors(void) {
    expect_sigrt_error("signal a = b\nsignal b = 1\n", "forward reference");
    expect_sigrt_error("signal a = nosuchthing\n", "unknown identifier");
    expect_sigrt_error("signal a = nosuchfn(1)\n", "unknown function");
    expect_sigrt_error("signal a = smooth(1)\n", "bad arity");
    expect_sigrt_error("signal a = rand(1)\n", "rand takes no args");
}

static void test_sigrt_eval(void) {
    WvzPreset *p = parse_rt_preset(
        "param k = 2.5\n"
        "signal arith  = 2 + 3 * 4 - k\n"          /* 11.5 */
        "signal logic  = (1 < 2) && !(3 == 4)\n"   /* 1 */
        "signal pick   = 0 ? 5 : 7\n"              /* 7 */
        "signal usek   = k * 2\n"                  /* 5 */
        "signal trig   = trigger(flux, 1.0)\n"
        "signal e      = env(beat, 0.5)\n"
        "signal acc    = accum(2)\n"
        "signal cnt    = counter(beat)\n"
        "signal held   = latch(beat, rand())\n"
        "signal bnd    = band(100, 200)\n"
        "signal dropf  = drop * 2\n"
        "signal rawf   = rawrms * 0.5\n"
        "signal wrapped= accumw(1, 0.25)\n");
    if (!p) return;
    SigRt *rt = mk_rt(p);
    if (!rt) { wvz_preset_free(p); return; }

    WvzAudioFeatures f;
    zero_features(&f);
    f.bin_hz = TEST_SR / WVZ_FFT_SIZE;      /* ~23.4 Hz */
    for (int i = 0; i < WVZ_FFT_SIZE / 2 + 1; i++) f.linear[i] = 0.5f;
    f.drop = 0.7f;
    f.rawrms = 0.6f;

    const float dt = 1.0f / 60.0f;
    sigrt_eval(rt, &f, 0.0f, dt, 0, 1.0f);

    CHECK_NEAR(sigrt_get(rt, "arith"), 11.5f, 1e-5f, "arithmetic + param");
    CHECK_NEAR(sigrt_get(rt, "logic"), 1.0f, 1e-6f, "logic ops");
    CHECK_NEAR(sigrt_get(rt, "pick"), 7.0f, 1e-6f, "ternary");
    CHECK_NEAR(sigrt_get(rt, "usek"), 5.0f, 1e-6f, "param in expr");
    CHECK_NEAR(sigrt_get(rt, "trig"), 0.0f, 1e-6f, "trigger quiescent");
    CHECK_NEAR(sigrt_get(rt, "bnd"), 0.5f, 1e-3f, "band() over flat spectrum");
    CHECK_NEAR(sigrt_get(rt, "dropf"), 1.4f, 1e-5f, "drop feature resolves");
    CHECK_NEAR(sigrt_get(rt, "rawf"), 0.3f, 1e-5f, "rawrms feature resolves");
    CHECK(sigrt_has(rt, "k") && !sigrt_has(rt, "nope"), "sigrt_has");

    /* uniform list = params then signals: 1 param (k) + 13 signals above */
    CHECK(sigrt_uniform_count(rt) == 14, "uniform count: got %d", sigrt_uniform_count(rt));
    CHECK(!strcmp(sigrt_uniform_name(rt, 0), "k"), "uniform 0 is param");

    /* trigger fires exactly once on a rising edge */
    f.flux = 2.0f;
    sigrt_eval(rt, &f, dt, dt, 1, 1.0f);
    CHECK_NEAR(sigrt_get(rt, "trig"), 1.0f, 1e-6f, "trigger fires");
    sigrt_eval(rt, &f, 2 * dt, dt, 2, 1.0f);
    CHECK_NEAR(sigrt_get(rt, "trig"), 0.0f, 1e-6f, "trigger one-shot");
    f.flux = 0.0f;

    /* env: jump on gate, exponential decay after */
    f.beat = 1.0f;
    sigrt_eval(rt, &f, 3 * dt, dt, 3, 1.0f);
    CHECK_NEAR(sigrt_get(rt, "e"), 1.0f, 1e-4f, "env jumps to gate");
    float c1 = sigrt_get(rt, "cnt");
    float held1 = sigrt_get(rt, "held");
    CHECK_NEAR(c1, 1.0f, 1e-6f, "counter rising edge");
    CHECK(held1 >= 0.0f && held1 < 1.0f, "latch sampled rand in [0,1): %g", (double)held1);

    f.beat = 0.0f;
    sigrt_eval(rt, &f, 4 * dt, dt, 4, 1.0f);
    CHECK_NEAR(sigrt_get(rt, "e"), expf(-dt / 0.5f), 2e-3f, "env decay rate");
    CHECK_NEAR(sigrt_get(rt, "cnt"), 1.0f, 1e-6f, "counter holds");
    CHECK_NEAR(sigrt_get(rt, "held"), held1, 1e-6f, "latch holds");

    /* accum integrates rate*dt; by frame N it saw N evals */
    float acc = sigrt_get(rt, "acc");
    CHECK_NEAR(acc, 2.0f * dt * 5.0f, 1e-3f, "accum after 5 frames");
    float w = sigrt_get(rt, "wrapped");
    CHECK(w >= 0.0f && w < 0.25f, "accumw wraps into [0,p): %g", (double)w);

    sigrt_destroy(rt);
    wvz_preset_free(p);
}

static void test_spawn_rate(void) {
    WvzPreset *p = parse_rt_preset(
        "signal s = 2\n"
        "buffer b {\n}\n"
        "particles q {\n  count: 16\n  target: b\n  spawn: 100 + s * 10\n}\n");
    if (!p) return;
    SigRt *rt = mk_rt(p);
    if (!rt) { wvz_preset_free(p); return; }
    WvzAudioFeatures f;
    zero_features(&f);
    sigrt_eval(rt, &f, 0, 1.0f / 60.0f, 0, 1.0f);
    CHECK_NEAR(sigrt_spawn_rate(rt, 0), 120.0f, 1e-4f, "spawn rate");
    sigrt_destroy(rt);
    wvz_preset_free(p);
}

static void test_div_zero(void) {
    WvzPreset *p = parse_rt_preset("signal d = 1 / 0\nsignal m = 5 % 0\n");
    if (!p) return;
    SigRt *rt = mk_rt(p);
    if (!rt) { wvz_preset_free(p); return; }
    WvzAudioFeatures f;
    zero_features(&f);
    sigrt_eval(rt, &f, 0, 1.0f / 60.0f, 0, 1.0f);
    CHECK_NEAR(sigrt_get(rt, "d"), 0.0f, 1e-6f, "div by zero -> 0");
    CHECK_NEAR(sigrt_get(rt, "m"), 0.0f, 1e-6f, "mod by zero -> 0");
    sigrt_destroy(rt);
    wvz_preset_free(p);
}

int main(void) {
    test_parse_ok();
    test_parse_errors();
    test_sigrt_errors();
    test_sigrt_eval();
    test_spawn_rate();
    test_div_zero();
    fprintf(stderr, "%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
