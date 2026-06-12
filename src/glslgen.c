/* wayviz — GLSL code generation for passes and particle systems.
 * See glslgen.h for the exact layout contract of every generated source.
 */
#include "wayviz.h"

#include "glslgen.h"
#include "stdlib_glsl.h"

/* Fullscreen triangle via gl_VertexID: ids 0,1,2 -> (-1,-1) (3,-1) (-1,3),
 * one oversized triangle covering the whole screen (drawn with
 * glDrawArrays(GL_TRIANGLES, 0, 3)). */
const char WVZ_PASS_VS[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    float x = float((gl_VertexID & 1) << 2) - 1.0;\n"
    "    float y = float((gl_VertexID & 2) << 1) - 1.0;\n"
    "    vec2 pos = vec2(x, y);\n"
    "    v_uv = pos * 0.5 + 0.5;\n"
    "    gl_Position = vec4(pos, 0.0, 1.0);\n"
    "}\n";

static const char BUILTIN_UNIFORMS[] =
    "uniform float iTime;\n"
    "uniform float iDt;\n"
    "uniform int iFrame;\n"
    "uniform vec2 iRes;\n"
    "uniform float iAspect;\n"
    /* scalar audio features — generated from dsp.h's canonical table */
#define X(field, uni) "uniform float " #uni ";\n"
    WVZ_AUDIO_FEATURES(X)
#undef X
    "uniform float iGain;\n"
    "uniform sampler2D iSpectrum;\n"
    "uniform sampler2D iSpectrumRaw;\n"
    "uniform sampler2D iWave;\n"
    "uniform sampler2D iSpectrogram;\n"
    "uniform int iSgramRow;\n";

/* Shared prelude (see glslgen.h for the layout). rt may be NULL — the
 * particle draw fragment shader has no sigrt access. */
static void gen_prelude(StrBuf *sb, const SigRt *rt) {
    sb_append(sb,
              "#version 300 es\n"
              "precision highp float;\n"
              "precision highp int;\n"
              "precision highp sampler2D;\n");
    sb_append(sb, BUILTIN_UNIFORMS);
    if (rt) {
        int n = sigrt_uniform_count(rt);
        for (int i = 0; i < n; i++)
            sb_appendf(sb, "uniform float %s;\n", sigrt_uniform_name(rt, i));
    }
}

/* Local hash helpers for particle randomness; deliberately independent of
 * the stdlib names so particle shaders never depend on stdlib internals.
 * Integer bit-mixing (not fract(sin(x))): magnitude-independent, so the
 * per-particle seed keeps full entropy however large the spawn serial grows.
 * GLSL ES 3.0 highp uint is exactly 32-bit, so the wraparound mix is
 * well-defined. */
static const char PART_HASH[] =
    "uint wvz_uhash(uint x) {\n"
    "    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15;\n"
    "    x *= 0x846ca68bU; x ^= x >> 16; return x;\n"
    "}\n"
    "float wvz_hash(float x) {\n"
    "    return float(wvz_uhash(floatBitsToUint(x) ^ 0x9e3779b9U))\n"
    "         * (1.0 / 4294967296.0);\n"
    "}\n"
    "float wvz_seed(int a, int b) {\n"
    "    uint h = wvz_uhash(uint(a) * 0x9e3779b1U + wvz_uhash(uint(b) + 0x9e3779b9U));\n"
    "    return float(h) * (1.0 / 4294967296.0);\n"
    "}\n";

/* rnd..rnd4: successive hashes of the particle's stored seed. The exact
 * same derivation is emitted in every context so the values are stable
 * across spawn/update/draw for a given seed. */
static void gen_rnds(StrBuf *sb, const char *ind) {
    static const char *const names[] = { "rnd  = wvz_hash(seed)",
                                         "rnd2 = wvz_hash(rnd)",
                                         "rnd3 = wvz_hash(rnd2)",
                                         "rnd4 = wvz_hash(rnd3)" };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        sb_appendf(sb, "%sfloat %s;\n", ind, names[i]);
}

/* The state interface shared by the update and draw particle shaders. The
 * update shader appends the three uSpawn* uniforms after this block. */
static const char PART_STATE_UNIFORMS[] =
    "uniform sampler2D uState0;\n"
    "uniform sampler2D uState1;\n"
    "uniform int uCount;\n"
    "uniform int uTexW;\n";

/* Emit the GLSL that fetches and unpacks one particle's state given an
 * already-computed `int index`. Defines tc/st0/st1 and the unpacked
 * pos/vel/age/life/seed — the single source of truth for the state layout,
 * which must match s0=(pos,vel) s1=(age,life,seed,0) on the write side. */
static void gen_state_unpack(StrBuf *sb, const char *ind) {
    sb_appendf(sb,
               "%sivec2 tc = ivec2(index %% uTexW, index / uTexW);\n"
               "%svec4 st0 = texelFetch(uState0, tc, 0);\n"
               "%svec4 st1 = texelFetch(uState1, tc, 0);\n"
               "%svec2 pos = st0.xy;\n"
               "%svec2 vel = st0.zw;\n"
               "%sfloat age = st1.x;\n"
               "%sfloat life = st1.y;\n"
               "%sfloat seed = st1.z;\n",
               ind, ind, ind, ind, ind, ind, ind, ind);
}

/* ---------------- pass fragment shader ---------------- */

char *glslgen_pass_fs(const WvzPreset *p, const WvzPass *pass,
                      const SigRt *rt, char **err) {
    const char *path = p->src_path ? p->src_path : "<preset>";
    if (!pass->code || !strstr(pass->code, "vec4") ||
        !strstr(pass->code, "render(")) {
        wvz_errf(err, "%s:%d: pass '%s': shader must define "
                      "`vec4 render(vec2 uv)`",
                 path, pass->code_line, pass->name);
        return NULL;
    }
    StrBuf sb;
    sb_init(&sb);
    gen_prelude(&sb, rt);
    for (int i = 0; i < pass->n_inputs; i++) {
        const char *nm = !strcmp(pass->inputs[i], "self") ? "self_tex"
                                                          : pass->inputs[i];
        sb_appendf(&sb, "uniform sampler2D %s;\n", nm);
    }
    sb_append(&sb, WVZ_GLSL_STDLIB);
    sb_appendf(&sb, "#line %d 0\n", pass->code_line);
    sb_append(&sb, pass->code);
    if (pass->target == NULL) {
        /* Image pass → the screen. Optional transparent-background keying so
         * the compositor shows the desktop through the dark areas:
         *   uTransparent = 1 keys straight alpha to luminance (black → fully
         *     see-through, bright effects → solid); uTransparent = 0 stays opaque.
         *   uPremult = 1 emits PREMULTIPLIED rgb (rgb*a, clean `over` compositing
         *     as Wayland nominally expects). uPremult = 0 leaves rgb straight —
         *     the compositor still treats the buffer as premultiplied, so bright
         *     effects ADD over the desktop (the brighter "glow" look).
         *   uOpacity (0..1) scales BOTH the straight alpha and, in additive mode,
         *     the emitted rgb — so it dims the glow rather than only bleeding more
         *     desktop through.
         * All three are uploaded every frame (defaults 0/1/1 → opaque, so the
         * un-keyed path is byte-identical to `vec4(render(uv).rgb, 1.0)`). */
        sb_append(&sb,
              "\n"
              "in vec2 v_uv;\n"
              "out vec4 wvz_FragColor;\n"
              "uniform float uTransparent;\n"
              "uniform float uOpacity;\n"
              "uniform float uPremult;\n"
              "void main() {\n"
              "    vec4 c = render(v_uv);\n"
              "    float lum = clamp(dot(c.rgb, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);\n"
              "    float a = mix(c.a, lum, uTransparent) * uOpacity;\n"
              "    vec3 rgb = c.rgb * mix(uOpacity, a, uPremult);\n"
              "    wvz_FragColor = vec4(rgb, a);\n"
              "}\n");
    } else {
        sb_append(&sb,
              "\n"
              "in vec2 v_uv;\n"
              "out vec4 wvz_FragColor;\n"
              "void main() { wvz_FragColor = render(v_uv); }\n");
    }
    return sb_finish(&sb);
}

/* ---------------- particle update fragment shader (MRT) ---------------- */

char *glslgen_particle_update_fs(const WvzParticles *ps, const SigRt *rt) {
    StrBuf sb;
    sb_init(&sb);
    gen_prelude(&sb, rt);
    sb_append(&sb, PART_STATE_UNIFORMS);
    sb_append(&sb,
              "uniform int uSpawnStart;\n"
              "uniform int uSpawnCount;\n"
              "uniform int uSpawnSerial;\n");
    sb_append(&sb, WVZ_GLSL_STDLIB);
    sb_append(&sb, PART_HASH);
    sb_append(&sb,
              "layout(location = 0) out vec4 s0;\n"
              "layout(location = 1) out vec4 s1;\n"
              "void main() {\n"
              "    int index = int(gl_FragCoord.y) * uTexW + "
                                                  "int(gl_FragCoord.x);\n"
              "    if (index >= uCount) { s0 = vec4(0.0); s1 = vec4(0.0); "
                                         "return; }\n");
    gen_state_unpack(&sb, "    ");
    sb_append(&sb,
              "    bool dead = (life <= 0.0 || age >= life);\n"
              "    int rel = (index - uSpawnStart + uCount) % uCount;\n"
              "    bool spawning = rel < uSpawnCount;\n"
              "    float id = float(index) / float(uCount);\n"
              "    if (spawning) {\n"
              "        seed = wvz_seed(index, uSpawnSerial);\n");
    gen_rnds(&sb, "        ");
    sb_append(&sb, "        age = 0.0;\n");
    sb_appendf(&sb, "        life = (%s);\n", ps->life ? ps->life : "1.0");
    sb_appendf(&sb, "        pos = (%s);\n", ps->pos ? ps->pos : "vec2(0.0)");
    sb_appendf(&sb, "        vel = (%s);\n", ps->vel ? ps->vel : "vec2(0.0)");
    sb_append(&sb,
              "    } else if (!dead) {\n"
              "        float t01 = clamp(age / max(life, 1e-5), 0.0, 1.0);\n");
    gen_rnds(&sb, "        ");
    sb_appendf(&sb, "        vel += (%s) * iDt;\n",
               ps->acc ? ps->acc : "vec2(0.0)");
    sb_appendf(&sb, "        vel *= exp(-(%s) * iDt);\n",
               ps->drag ? ps->drag : "0.0");
    sb_append(&sb,
              "        pos += vel * iDt;\n"
              "        age += iDt;\n"
              "    }\n"
              "    s0 = vec4(pos, vel);\n"
              "    s1 = vec4(age, life, seed, 0.0);\n"
              "}\n");
    return sb_finish(&sb);
}

/* ---------------- particle draw vertex shader ---------------- */

char *glslgen_particle_draw_vs(const WvzParticles *ps, const SigRt *rt) {
    StrBuf sb;
    sb_init(&sb);
    gen_prelude(&sb, rt);
    sb_append(&sb, PART_STATE_UNIFORMS);
    sb_append(&sb, WVZ_GLSL_STDLIB);
    sb_append(&sb, PART_HASH);
    sb_append(&sb,
              "out vec2 v_corner;\n"
              "out vec4 v_color;\n"
              "void main() {\n"
              "    int index = gl_InstanceID;\n"
              /* triangle strip: (-1,-1) (1,-1) (-1,1) (1,1) */
              "    vec2 corner = vec2(float(gl_VertexID & 1), "
                                     "float((gl_VertexID >> 1) & 1)) "
                                "* 2.0 - 1.0;\n");
    gen_state_unpack(&sb, "    ");
    sb_append(&sb,
              "    if (life <= 0.0 || age >= life) {\n"
              "        v_corner = corner;\n"
              "        v_color = vec4(0.0);\n"
              /* 2e3 in clip space => far outside NDC [-1,1] => culled */
              "        gl_Position = vec4(2e3, 2e3, 0.0, 1.0);\n"
              "        return;\n"
              "    }\n"
              "    float t01 = clamp(age / max(life, 1e-5), 0.0, 1.0);\n"
              "    float id = float(index) / float(uCount);\n");
    gen_rnds(&sb, "    ");
    sb_appendf(&sb, "    float size = (%s);\n", ps->size ? ps->size : "0.01");
    sb_appendf(&sb, "    vec4 color = (%s);\n",
               ps->color ? ps->color : "vec4(1.0)");
    if (ps->shape == WVZ_SHAPE_STREAK || ps->shape == WVZ_SHAPE_RECT) {
        sb_append(&sb,
                  "    float spd = length(vel);\n"
                  "    vec2 bx = spd < 1e-5 ? vec2(1.0, 0.0) : vel / spd;\n"
                  "    vec2 by = vec2(-bx.y, bx.x);\n");
        if (ps->shape == WVZ_SHAPE_STREAK)
            sb_append(&sb,
                      "    vec2 ext = vec2(size * (1.0 + spd * 2.0), "
                                          "size * 0.25);\n");
        else
            sb_append(&sb, "    vec2 ext = vec2(size, size * 0.5);\n");
    } else {
        sb_append(&sb,
                  "    vec2 bx = vec2(1.0, 0.0);\n"
                  "    vec2 by = vec2(0.0, 1.0);\n"
                  "    vec2 ext = vec2(size);\n");
    }
    sb_append(&sb,
              "    vec2 world = pos + bx * (corner.x * ext.x) "
                                  "+ by * (corner.y * ext.y);\n"
              "    gl_Position = vec4(world.x / iAspect, world.y, 0.0, 1.0);\n"
              "    v_corner = corner;\n"
              "    v_color = color;\n"
              "}\n");
    return sb_finish(&sb);
}

/* ---------------- particle draw fragment shader ---------------- */

char *glslgen_particle_draw_fs(const WvzParticles *ps) {
    StrBuf sb;
    sb_init(&sb);
    gen_prelude(&sb, NULL);
    sb_append(&sb, WVZ_GLSL_STDLIB);
    sb_append(&sb,
              "in vec2 v_corner;\n"
              "in vec4 v_color;\n"
              "out vec4 fragColor;\n"
              "void main() {\n"
              "    float r = length(v_corner);\n");
    switch (ps->shape) {
    case WVZ_SHAPE_GLOW:
        sb_append(&sb, "    float w = pow(max(1.0 - r, 0.0), 3.0);\n");
        break;
    case WVZ_SHAPE_SPARK:
        sb_append(&sb,
                  "    float w = pow(max(1.0 - r, 0.0), 3.0) "
                              "+ 2.5 * pow(max(1.0 - r, 0.0), 12.0);\n");
        break;
    case WVZ_SHAPE_CIRCLE:
        sb_append(&sb, "    float w = 1.0 - smoothstep(0.8, 1.0, r);\n");
        break;
    case WVZ_SHAPE_STREAK:
        sb_append(&sb,
                  "    float w = pow(max(1.0 - abs(v_corner.y), 0.0), 2.0) "
                              "* pow(max(1.0 - abs(v_corner.x), 0.0), 1.5);\n");
        break;
    case WVZ_SHAPE_RECT:
        sb_append(&sb, "    float w = 1.0;\n");
        break;
    }
    sb_append(&sb,
              "    fragColor = vec4(v_color.rgb * w, v_color.a * w);\n"
              "}\n");
    return sb_finish(&sb);
}

/* ---------------- dump ---------------- */

char *glslgen_dump_all(const WvzPreset *p, const SigRt *rt, char **err) {
    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, "// ===== WVZ_PASS_VS (vertex) =====\n");
    sb_append(&sb, WVZ_PASS_VS);
    for (int i = 0; i < p->n_items; i++) {
        const WvzItem *it = &p->items[i];
        if (it->kind == WVZ_ITEM_PASS) {
            char *fs = glslgen_pass_fs(p, &it->pass, rt, err);
            if (!fs) { sb_free(&sb); return NULL; }
            sb_appendf(&sb, "\n// ===== %s (pass fragment) =====\n",
                       it->pass.name);
            sb_append(&sb, fs);
            free(fs);
        } else {
            const WvzParticles *ps = &it->particles;
            char *upd = glslgen_particle_update_fs(ps, rt);
            sb_appendf(&sb, "\n// ===== %s (particle update fragment) =====\n",
                       ps->name);
            sb_append(&sb, upd);
            free(upd);
            char *vs = glslgen_particle_draw_vs(ps, rt);
            sb_appendf(&sb, "\n// ===== %s (particle draw vertex) =====\n",
                       ps->name);
            sb_append(&sb, vs);
            free(vs);
            char *fs = glslgen_particle_draw_fs(ps);
            sb_appendf(&sb, "\n// ===== %s (particle draw fragment) =====\n",
                       ps->name);
            sb_append(&sb, fs);
            free(fs);
        }
    }
    return sb_finish(&sb);
}
