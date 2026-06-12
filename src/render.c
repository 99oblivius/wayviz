/* wayviz — renderer. Implements render.h; see that header and
 * docs/LANGUAGE.md §5/§6/§10 for the pass/buffer/particle model. */
#include "wayviz.h"
#include "render.h"
#include "glslgen.h"
#include "gl_util.h"

#include <math.h>

/* Texture-unit convention shared by every program: units 0..3 hold the four
 * audio textures (bound by bind_audio_textures, sampled as iSpectrum/
 * iSpectrumRaw/iWave/iSpectrogram); pass inputs and particle state textures
 * start at unit 4. So input k lives at WVZ_TU_INPUT0 + k, and the particle
 * state pair occupies WVZ_TU_STATE0 / WVZ_TU_STATE1. */
#define WVZ_TU_INPUT0 4
#define WVZ_TU_STATE0 4
#define WVZ_TU_STATE1 5

/* Allocate n elements of type T. xmalloc maps n==0 to a 1-byte block, so no
 * per-call `n > 0 ? n : 1` guard is needed. */
#define XMALLOC_N(T, n) ((T *)xmalloc(sizeof(T) * (size_t)(n)))

/* Upper clamp for the particle spawn accumulator: keeps (int)acc well within
 * INT_MAX when spawn_rate*dt is pathological (avoids signed-overflow UB). */
#define WVZ_SPAWN_ACC_MAX 1e9f

/* ---------------- builtin uniform location cache ---------------- */

/* Render-state and texture uniforms are listed here; the scalar audio-feature
 * uniforms come from dsp.h's canonical table, so this cache, glslgen.c's
 * declarations and sigrt.c's feature lookup all stay in lockstep. */
typedef struct {
    GLint iTime, iDt, iFrame, iRes, iAspect, iGain;
    GLint iSpectrum, iSpectrumRaw, iWave, iSpectrogram, iSgramRow;
#define X(field, uni) GLint uni;
    WVZ_AUDIO_FEATURES(X)
#undef X
} BuiltinLocs;

static void cache_builtins(GLuint prog, BuiltinLocs *b) {
#define LOC(n) b->n = glGetUniformLocation(prog, #n)
    LOC(iTime); LOC(iDt); LOC(iFrame); LOC(iRes); LOC(iAspect); LOC(iGain);
    LOC(iSpectrum); LOC(iSpectrumRaw); LOC(iWave); LOC(iSpectrogram); LOC(iSgramRow);
#define X(field, uni) LOC(uni);
    WVZ_AUDIO_FEATURES(X)
#undef X
#undef LOC
}

/* ---------------- per-object state ---------------- */

typedef struct {
    const WvzBuffer *decl;
    GLuint tex[2], fbo[2];
    int cur;                    /* write side (double-buffered only) */
    int w, h;                   /* 0,0 until allocated */
    bool double_buffered;       /* == decl->persistent */
} RBuf;

typedef struct {
    const WvzPass *decl;
    GLuint prog;
    BuiltinLocs bl;
    GLint *sig_locs;            /* n_sig entries */
    GLint *in_locs;             /* n_inputs sampler locations */
    int *in_buf;                /* buffer index per input; -1 == `self` */
    int target;                 /* buffer index; -1 == screen (image) */
    GLint u_transparent;        /* image pass only; -1 elsewhere */
    GLint u_opacity;            /* image pass only; -1 elsewhere */
    GLint u_premult;            /* image pass only; -1 elsewhere */
} RPass;

/* The state-texture uniforms (uState0/uState1/uCount/uTexW) exist on both the
 * update and draw programs, so each program caches its own copy of these. */
typedef struct {
    GLint state0, state1, count, texw;
} PartStateLocs;

typedef struct {
    const WvzParticles *decl;
    GLuint upd_prog, draw_prog;
    GLuint state_tex[2][2];     /* [ping-pong side][state0/state1], RGBA32F;
                                   layout (pos.xy,vel.xy)/(age,life,seed,0) per
                                   glslgen.h */
    GLuint fbo[2];              /* per side, MRT COLOR0+COLOR1 */
    int read;                   /* current read side (write = 1 - read);
                                   cf. RBuf.cur, which names the write side */
    int count, tex_w, tex_h;
    int target;                 /* buffer index */
    float acc;                  /* spawn accumulator */
    int cursor;                 /* respawn ring cursor */
    int serial;                 /* spawn serial */
    BuiltinLocs upd_bl, draw_bl;
    GLint *upd_sig_locs, *draw_sig_locs;
    PartStateLocs upd_loc, draw_loc;
    GLint u_spawn_start, u_spawn_count, u_spawn_serial;
} RPart;

typedef struct {
    WvzItemKind kind;
    int idx;                    /* into passes[] or parts[] */
} RItem;

struct WvzRenderer {
    int n_sig;

    GLuint vao;

    RBuf *bufs;   int n_bufs;
    RItem *items; int n_items;
    RPass *passes; int n_passes;
    RPart *parts;  int n_parts;

    GLuint tex_spectrum, tex_spectrum_raw, tex_wave, tex_spectrogram;
    int sgram_row;              /* last written spectrogram row */

    /* Image-pass compositing uniforms; see render.h. Defaults 0/1/1 = opaque
     * (--check/--dump-glsl and unset windows stay byte-identical). */
    float transparent;
    float opacity;
    float premult;
};

/* ---------------- small helpers ---------------- */

static GLenum fmt_gl(WvzFormat f) {
    switch (f) {
    case WVZ_FMT_RGBA8:   return GL_RGBA8;
    case WVZ_FMT_RGBA32F: return GL_RGBA32F;
    case WVZ_FMT_RGBA16F: default: return GL_RGBA16F;
    }
}

static GLenum filter_gl(WvzFilter f) {
    return f == WVZ_FILTER_NEAREST ? GL_NEAREST : GL_LINEAR;
}

static GLenum wrap_gl(WvzWrap w) {
    switch (w) {
    case WVZ_WRAP_REPEAT: return GL_REPEAT;
    case WVZ_WRAP_MIRROR: return GL_MIRRORED_REPEAT;
    case WVZ_WRAP_CLAMP:  default: return GL_CLAMP_TO_EDGE;
    }
}

static int buf_index(const WvzPreset *p, const char *name) {
    if (!name) return -1;
    const WvzBuffer *b = wvz_find_buffer(p, name);
    return b ? (int)(b - p->buffers) : -1;
}

static GLint *cache_sig_locs(GLuint prog, const SigRt *rt, int n) {
    GLint *locs = XMALLOC_N(GLint, n);
    for (int i = 0; i < n; i++)
        locs[i] = glGetUniformLocation(prog, sigrt_uniform_name(rt, i));
    return locs;
}

/* Clear the bound framebuffer to premultiplied-zero (transparent black). */
static void clear_transparent(void) {
    glClearColor(0.f, 0.f, 0.f, 0.f);
    glClear(GL_COLOR_BUFFER_BIT);
}

static void rbuf_release(RBuf *rb) {
    for (int s = 0; s < 2; s++) {
        if (rb->tex[s]) { glDeleteTextures(1, &rb->tex[s]); rb->tex[s] = 0; }
        if (rb->fbo[s]) { glDeleteFramebuffers(1, &rb->fbo[s]); rb->fbo[s] = 0; }
    }
    rb->w = rb->h = 0;
    rb->cur = 0;
}

/* (Re)allocate a buffer's texture/FBO pair(s); clears all sides. */
static void rbuf_alloc(RBuf *rb, int w, int h) {
    rbuf_release(rb);
    int sides = rb->double_buffered ? 2 : 1;
    for (int s = 0; s < sides; s++) {
        rb->tex[s] = gl_make_texture(fmt_gl(rb->decl->format), w, h,
                                     filter_gl(rb->decl->filter),
                                     wrap_gl(rb->decl->wrap));
        glGenFramebuffers(1, &rb->fbo[s]);
        glBindFramebuffer(GL_FRAMEBUFFER, rb->fbo[s]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, rb->tex[s], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            fprintf(stderr, "wayviz: buffer '%s': framebuffer incomplete\n",
                    rb->decl->name);
        clear_transparent();
    }
    rb->w = w;
    rb->h = h;
    rb->cur = 0;
}

static void set_blend(WvzBlend b) {
    switch (b) {
    case WVZ_BLEND_NONE:
        glDisable(GL_BLEND);
        return;
    case WVZ_BLEND_ALPHA:    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); break;
    case WVZ_BLEND_ADD:      glBlendFunc(GL_ONE, GL_ONE); break;
    case WVZ_BLEND_MULTIPLY: glBlendFunc(GL_DST_COLOR, GL_ZERO); break;
    case WVZ_BLEND_SCREEN:   glBlendFunc(GL_ONE_MINUS_DST_COLOR, GL_ONE); break;
    }
    glEnable(GL_BLEND);
}

static void bind_audio_textures(const WvzRenderer *r) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, r->tex_spectrum);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, r->tex_spectrum_raw);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, r->tex_wave);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, r->tex_spectrogram);
}

/* Create one R16F audio texture (w x h) and clear it via zeros (>= w*h). */
static GLuint make_audio_tex(int w, int h, const float *zeros) {
    GLuint tex = gl_make_texture(GL_R16F, w, h, GL_LINEAR, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_FLOAT, zeros);
    return tex;
}

/* Bind the particle read-side state pair to the state texture units. */
static void bind_part_state(const RPart *ps) {
    glActiveTexture(GL_TEXTURE0 + WVZ_TU_STATE0);
    glBindTexture(GL_TEXTURE_2D, ps->state_tex[ps->read][0]);
    glActiveTexture(GL_TEXTURE0 + WVZ_TU_STATE1);
    glBindTexture(GL_TEXTURE_2D, ps->state_tex[ps->read][1]);
}

/* Framebuffer to render INTO: the write side (cur) when double-buffered,
 * else the single side 0. The read side is its inverse (1 - cur). */
static GLuint rbuf_write_fbo(const RBuf *tb) {
    return tb->fbo[tb->double_buffered ? tb->cur : 0];
}

/* The GL texture a pass input resolves to (bi = buffer index, <0 == `self`).
 * A buffer read while it is also the target — `self`, or naming itself as an
 * input — samples its previous-frame side; other reads see the current frame. */
static GLuint resolve_input_tex(const WvzRenderer *r, const RPass *pp, int bi) {
    if (bi < 0) {
        /* `self`: the target buffer as it was last frame. */
        if (pp->target < 0) return 0;
        const RBuf *tb = &r->bufs[pp->target];
        return tb->tex[tb->double_buffered ? 1 - tb->cur : 0];
    }
    const RBuf *ib = &r->bufs[bi];
    if (!ib->double_buffered) return ib->tex[0];
    if (bi == pp->target)     return ib->tex[1 - ib->cur];  /* own target → last frame */
    return ib->tex[ib->cur];                                /* current frame contents */
}

/* Current program must be bound. iRes/iAspect describe the render TARGET. */
static void upload_builtins(const BuiltinLocs *b, const WvzAudioFeatures *f,
                            float time, float dt, int frame, float gain,
                            int rw, int rh, int sgram_row) {
    if (b->iTime >= 0)        glUniform1f(b->iTime, time);
    if (b->iDt >= 0)          glUniform1f(b->iDt, dt);
    if (b->iFrame >= 0)       glUniform1i(b->iFrame, frame);
    if (b->iRes >= 0)         glUniform2f(b->iRes, (float)rw, (float)rh);
    if (b->iAspect >= 0)      glUniform1f(b->iAspect, rh > 0 ? (float)rw / (float)rh : 1.f);
#define X(field, uni) if (b->uni >= 0) glUniform1f(b->uni, f->field);
    WVZ_AUDIO_FEATURES(X)
#undef X
    if (b->iGain >= 0)        glUniform1f(b->iGain, gain);
    if (b->iSpectrum >= 0)    glUniform1i(b->iSpectrum, 0);
    if (b->iSpectrumRaw >= 0) glUniform1i(b->iSpectrumRaw, 1);
    if (b->iWave >= 0)        glUniform1i(b->iWave, 2);
    if (b->iSpectrogram >= 0) glUniform1i(b->iSpectrogram, 3);
    if (b->iSgramRow >= 0)    glUniform1i(b->iSgramRow, sgram_row);
}

static void upload_sig_uniforms(const GLint *locs, const SigRt *rt, int n) {
    for (int i = 0; i < n; i++)
        if (locs[i] >= 0) glUniform1f(locs[i], sigrt_uniform_value(rt, i));
}

/* Shader-build guards: each reports "<name>: <*e, or fallback>" and frees *e.
 * gen_ok checks a glslgen codegen result (NULL == failure); link_ok checks a
 * gl_make_program result (0 == failure). Sources are freed by the caller so the
 * non-heap pass VS and the draw_vs ownership stay explicit. Returns ok. */
static bool gen_ok(const char *src, const char *name, const char *fallback,
                   char **e, char **err) {
    if (src) return true;
    wvz_errf(err, "%s: %s", name, *e ? *e : fallback);
    free(*e);
    *e = NULL;
    return false;
}

static bool link_ok(GLuint prog, const char *name, const char *fallback,
                    char **e, char **err) {
    if (prog) return true;
    wvz_errf(err, "%s: %s", name, *e ? *e : fallback);
    free(*e);
    *e = NULL;
    return false;
}

/* Cache the four state-texture uniform locations shared by both particle
 * programs (uState0/uState1/uCount/uTexW). */
static PartStateLocs cache_part_state_locs(GLuint prog) {
    PartStateLocs l;
    l.state0 = glGetUniformLocation(prog, "uState0");
    l.state1 = glGetUniformLocation(prog, "uState1");
    l.count  = glGetUniformLocation(prog, "uCount");
    l.texw   = glGetUniformLocation(prog, "uTexW");
    return l;
}

/* ---------------- creation ---------------- */

static bool pass_init(WvzRenderer *r, RPass *pp, const WvzPreset *p,
                      const WvzPass *d, const SigRt *rt, char **err) {
    pp->decl = d;
    pp->target = buf_index(p, d->target);
    if (d->target && pp->target < 0) {
        wvz_errf(err, "%s: unknown target buffer '%s'", d->name, d->target);
        return false;
    }

    char *e = NULL;
    char *fs = glslgen_pass_fs(p, d, rt, &e);
    if (!gen_ok(fs, d->name, "shader generation failed", &e, err)) return false;
    pp->prog = gl_make_program(WVZ_PASS_VS, fs, &e);
    free(fs);
    if (!link_ok(pp->prog, d->name, "shader compile/link failed", &e, err)) return false;

    cache_builtins(pp->prog, &pp->bl);
    pp->sig_locs = cache_sig_locs(pp->prog, rt, r->n_sig);
    /* Present only in the image-pass wrapper (target == screen); -1 elsewhere. */
    pp->u_transparent = glGetUniformLocation(pp->prog, "uTransparent");
    pp->u_opacity = glGetUniformLocation(pp->prog, "uOpacity");
    pp->u_premult = glGetUniformLocation(pp->prog, "uPremult");
    pp->in_locs = XMALLOC_N(GLint, d->n_inputs);
    pp->in_buf = XMALLOC_N(int, d->n_inputs);
    for (int k = 0; k < d->n_inputs; k++) {
        bool is_self = strcmp(d->inputs[k], "self") == 0;
        const char *uname = is_self ? "self_tex" : d->inputs[k];
        pp->in_locs[k] = glGetUniformLocation(pp->prog, uname);
        pp->in_buf[k] = is_self ? -1 : buf_index(p, d->inputs[k]);
        if (!is_self && pp->in_buf[k] < 0) {
            wvz_errf(err, "%s: unknown input buffer '%s'", d->name, d->inputs[k]);
            return false;
        }
    }
    return true;
}

static bool part_init(WvzRenderer *r, RPart *ps, const WvzPreset *p,
                      const WvzParticles *d, const SigRt *rt, char **err) {
    ps->decl = d;
    ps->count = d->count;
    ps->tex_w = WVZ_PART_TEX_W;
    ps->tex_h = (d->count + WVZ_PART_TEX_W - 1) / WVZ_PART_TEX_W;
    if (ps->tex_h < 1) ps->tex_h = 1;
    ps->target = buf_index(p, d->target);
    if (ps->target < 0) {
        wvz_errf(err, "%s: unknown target buffer '%s'", d->name,
                 d->target ? d->target : "(none)");
        return false;
    }

    char *e = NULL;
    char *upd_fs = glslgen_particle_update_fs(d, rt);
    ps->upd_prog = gl_make_program(WVZ_PASS_VS, upd_fs, &e);
    free(upd_fs);
    if (!link_ok(ps->upd_prog, d->name, "update compile/link failed", &e, err))
        return false;

    char *draw_vs = glslgen_particle_draw_vs(d, rt);
    char *draw_fs = glslgen_particle_draw_fs(d);
    ps->draw_prog = gl_make_program(draw_vs, draw_fs, &e);
    free(draw_vs);
    free(draw_fs);
    if (!link_ok(ps->draw_prog, d->name, "draw compile/link failed", &e, err))
        return false;

    /* State texture pairs: zero == dead (life <= 0). */
    float *zeros = xmalloc((size_t)ps->tex_w * (size_t)ps->tex_h * 4 * sizeof(float));
    for (int s = 0; s < 2; s++) {
        for (int j = 0; j < 2; j++) {
            ps->state_tex[s][j] = gl_make_texture(GL_RGBA32F, ps->tex_w, ps->tex_h,
                                                  GL_NEAREST, GL_CLAMP_TO_EDGE);
            glBindTexture(GL_TEXTURE_2D, ps->state_tex[s][j]);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, ps->tex_w, ps->tex_h,
                            GL_RGBA, GL_FLOAT, zeros);
        }
        glGenFramebuffers(1, &ps->fbo[s]);
        glBindFramebuffer(GL_FRAMEBUFFER, ps->fbo[s]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, ps->state_tex[s][0], 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1,
                               GL_TEXTURE_2D, ps->state_tex[s][1], 0);
        static const GLenum draw_bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
        glDrawBuffers(2, draw_bufs);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            fprintf(stderr, "wayviz: %s: particle state framebuffer incomplete\n",
                    d->name);
    }
    free(zeros);

    cache_builtins(ps->upd_prog, &ps->upd_bl);
    cache_builtins(ps->draw_prog, &ps->draw_bl);
    ps->upd_sig_locs = cache_sig_locs(ps->upd_prog, rt, r->n_sig);
    ps->draw_sig_locs = cache_sig_locs(ps->draw_prog, rt, r->n_sig);
    ps->upd_loc  = cache_part_state_locs(ps->upd_prog);
    ps->draw_loc = cache_part_state_locs(ps->draw_prog);
    ps->u_spawn_start  = glGetUniformLocation(ps->upd_prog, "uSpawnStart");
    ps->u_spawn_count  = glGetUniformLocation(ps->upd_prog, "uSpawnCount");
    ps->u_spawn_serial = glGetUniformLocation(ps->upd_prog, "uSpawnSerial");
    ps->read = 0;
    return true;
}

WvzRenderer *renderer_create(const WvzPreset *p, const SigRt *rt, char **err) {
    WvzRenderer *r = xmalloc(sizeof *r);
    r->n_sig = sigrt_uniform_count(rt);
    r->sgram_row = WVZ_SGRAM_ROWS - 1;  /* first frame writes row 0 */
    r->transparent = 0.0f;              /* opaque until renderer_set_transparency */
    r->opacity = 1.0f;
    r->premult = 1.0f;

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);

    r->vao = gl_empty_vao();
    glBindVertexArray(r->vao);

    /* Buffers: fixed-size allocate now, window-relative lazily in draw. */
    r->n_bufs = p->n_buffers;
    r->bufs = XMALLOC_N(RBuf, r->n_bufs);
    for (int i = 0; i < r->n_bufs; i++) {
        RBuf *rb = &r->bufs[i];
        rb->decl = &p->buffers[i];
        rb->double_buffered = p->buffers[i].persistent;
        if (rb->decl->width > 0) {
            int w = rb->decl->width;
            int h = rb->decl->height > 0 ? rb->decl->height : 1;
            rbuf_alloc(rb, w, h);
        }
    }

    /* Audio textures (contents undefined after TexStorage — zero them).
     * zeros sized to the largest (the spectrogram ring). */
    {
        float *zeros = xmalloc((size_t)WVZ_SPEC_BINS * WVZ_SGRAM_ROWS * sizeof(float));
        r->tex_spectrum     = make_audio_tex(WVZ_SPEC_BINS, 1, zeros);
        r->tex_spectrum_raw = make_audio_tex(WVZ_SPEC_BINS, 1, zeros);
        r->tex_wave         = make_audio_tex(WVZ_WAVE_SIZE, 1, zeros);
        r->tex_spectrogram  = make_audio_tex(WVZ_SPEC_BINS, WVZ_SGRAM_ROWS, zeros);
        free(zeros);
    }

    /* Items: compile shaders, allocate particle state, cache locations. */
    int np = 0, nps = 0;
    for (int i = 0; i < p->n_items; i++) {
        if (p->items[i].kind == WVZ_ITEM_PASS) np++;
        else nps++;
    }
    r->passes = XMALLOC_N(RPass, np);
    r->parts = XMALLOC_N(RPart, nps);
    r->items = XMALLOC_N(RItem, p->n_items);
    r->n_passes = np;
    r->n_parts = nps;
    r->n_items = p->n_items;

    int pi = 0, si = 0;
    for (int i = 0; i < p->n_items; i++) {
        const WvzItem *it = &p->items[i];
        if (it->kind == WVZ_ITEM_PASS) {
            r->items[i] = (RItem){ WVZ_ITEM_PASS, pi };
            if (!pass_init(r, &r->passes[pi], p, &it->pass, rt, err)) {
                renderer_destroy(r);
                return NULL;
            }
            pi++;
        } else {
            r->items[i] = (RItem){ WVZ_ITEM_PARTICLES, si };
            if (!part_init(r, &r->parts[si], p, &it->particles, rt, err)) {
                renderer_destroy(r);
                return NULL;
            }
            si++;
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    gl_check("renderer_create");
    return r;
}

void renderer_set_transparency(WvzRenderer *r, bool transparent, float opacity,
                               bool premult) {
    if (!r) return;
    r->transparent = transparent ? 1.0f : 0.0f;
    r->opacity = wvz_saturate(opacity);
    r->premult = premult ? 1.0f : 0.0f;
}

void renderer_destroy(WvzRenderer *r) {
    if (!r) return;
    for (int i = 0; i < r->n_passes; i++) {
        RPass *pp = &r->passes[i];
        if (pp->prog) glDeleteProgram(pp->prog);
        free(pp->sig_locs);
        free(pp->in_locs);
        free(pp->in_buf);
    }
    for (int i = 0; i < r->n_parts; i++) {
        RPart *ps = &r->parts[i];
        if (ps->upd_prog) glDeleteProgram(ps->upd_prog);
        if (ps->draw_prog) glDeleteProgram(ps->draw_prog);
        for (int s = 0; s < 2; s++) {
            for (int j = 0; j < 2; j++)
                if (ps->state_tex[s][j])
                    glDeleteTextures(1, &ps->state_tex[s][j]);
            if (ps->fbo[s]) glDeleteFramebuffers(1, &ps->fbo[s]);
        }
        free(ps->upd_sig_locs);
        free(ps->draw_sig_locs);
    }
    for (int i = 0; i < r->n_bufs; i++)
        rbuf_release(&r->bufs[i]);
    GLuint audio_tex[4] = { r->tex_spectrum, r->tex_spectrum_raw,
                            r->tex_wave, r->tex_spectrogram };
    glDeleteTextures(4, audio_tex);
    if (r->vao) glDeleteVertexArrays(1, &r->vao);
    free(r->passes);
    free(r->parts);
    free(r->items);
    free(r->bufs);
    free(r);
}

/* ---------------- per-frame draw ---------------- */

void renderer_draw(WvzRenderer *r, const SigRt *rt,
                   const WvzAudioFeatures *f,
                   int screen_w, int screen_h,
                   float time, float dt, int frame, float gain) {
    if (screen_w <= 0 || screen_h <= 0) return;

    glBindVertexArray(r->vao);
    glDisable(GL_BLEND);

    /* 1. (Re)allocate window-relative buffers on size change. */
    for (int i = 0; i < r->n_bufs; i++) {
        RBuf *rb = &r->bufs[i];
        int w, h;
        if (rb->decl->width > 0) {
            w = rb->decl->width;
            h = rb->decl->height;
        } else {
            w = (int)lroundf(rb->decl->scale * (float)screen_w);
            h = (int)lroundf(rb->decl->scale * (float)screen_h);
        }
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        if (w != rb->w || h != rb->h)
            rbuf_alloc(rb, w, h);
    }

    /* 2. Audio texture upload (one new spectrogram row, advancing ring). */
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, r->tex_spectrum);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, WVZ_SPEC_BINS, 1,
                    GL_RED, GL_FLOAT, f->spectrum);
    glBindTexture(GL_TEXTURE_2D, r->tex_spectrum_raw);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, WVZ_SPEC_BINS, 1,
                    GL_RED, GL_FLOAT, f->spectrum_raw);
    glBindTexture(GL_TEXTURE_2D, r->tex_wave);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, WVZ_WAVE_SIZE, 1,
                    GL_RED, GL_FLOAT, f->wave);
    r->sgram_row = (r->sgram_row + 1) % WVZ_SGRAM_ROWS;
    glBindTexture(GL_TEXTURE_2D, r->tex_spectrogram);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, r->sgram_row, WVZ_SPEC_BINS, 1,
                    GL_RED, GL_FLOAT, f->spectrum);

    /* 3. Carry persistent buffers forward; clear non-persistent ones. */
    for (int i = 0; i < r->n_bufs; i++) {
        RBuf *rb = &r->bufs[i];
        if (rb->double_buffered) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, rb->fbo[1 - rb->cur]);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rb->fbo[rb->cur]);
            glBlitFramebuffer(0, 0, rb->w, rb->h, 0, 0, rb->w, rb->h,
                              GL_COLOR_BUFFER_BIT, GL_NEAREST);
        } else {
            glBindFramebuffer(GL_FRAMEBUFFER, rb->fbo[0]);
            clear_transparent();
        }
    }

    /* 4. Particle updates (ping-pong state), in item order. */
    for (int i = 0; i < r->n_items; i++) {
        if (r->items[i].kind != WVZ_ITEM_PARTICLES) continue;
        RPart *ps = &r->parts[r->items[i].idx];

        ps->acc += sigrt_spawn_rate(rt, r->items[i].idx) * dt;
        if (ps->acc < 0.f) ps->acc = 0.f;
        if (ps->acc > WVZ_SPAWN_ACC_MAX) ps->acc = WVZ_SPAWN_ACC_MAX;
        int n = (int)ps->acc;
        ps->acc -= (float)n;
        if (n > ps->count) n = ps->count;

        int write = 1 - ps->read;
        glBindFramebuffer(GL_FRAMEBUFFER, ps->fbo[write]);
        glViewport(0, 0, ps->tex_w, ps->tex_h);
        glDisable(GL_BLEND);
        glUseProgram(ps->upd_prog);
        bind_audio_textures(r);
        bind_part_state(ps);

        const RBuf *tb = &r->bufs[ps->target];
        upload_builtins(&ps->upd_bl, f, time, dt, frame, gain,
                        tb->w, tb->h, r->sgram_row);
        upload_sig_uniforms(ps->upd_sig_locs, rt, r->n_sig);
        if (ps->upd_loc.state0 >= 0) glUniform1i(ps->upd_loc.state0, WVZ_TU_STATE0);
        if (ps->upd_loc.state1 >= 0) glUniform1i(ps->upd_loc.state1, WVZ_TU_STATE1);
        if (ps->upd_loc.count >= 0) glUniform1i(ps->upd_loc.count, ps->count);
        if (ps->upd_loc.texw >= 0) glUniform1i(ps->upd_loc.texw, ps->tex_w);
        if (ps->u_spawn_start >= 0) glUniform1i(ps->u_spawn_start, ps->cursor);
        if (ps->u_spawn_count >= 0) glUniform1i(ps->u_spawn_count, n);
        ps->serial++;
        if (ps->u_spawn_serial >= 0) glUniform1i(ps->u_spawn_serial, ps->serial);
        ps->cursor = (ps->cursor + n) % ps->count;

        glDrawArrays(GL_TRIANGLES, 0, 3);
        ps->read = write;       /* freshly written state becomes the read side */
    }

    /* 5. Render items in declaration order; image (target < 0) is last. */
    for (int i = 0; i < r->n_items; i++) {
        const RItem *it = &r->items[i];
        if (it->kind == WVZ_ITEM_PASS) {
            RPass *pp = &r->passes[it->idx];
            int tw, th;
            if (pp->target < 0) {
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                tw = screen_w;
                th = screen_h;
            } else {
                RBuf *tb = &r->bufs[pp->target];
                glBindFramebuffer(GL_FRAMEBUFFER, rbuf_write_fbo(tb));
                tw = tb->w;
                th = tb->h;
            }
            glViewport(0, 0, tw, th);
            set_blend(pp->decl->blend);
            glUseProgram(pp->prog);
            bind_audio_textures(r);

            for (int k = 0; k < pp->decl->n_inputs; k++) {
                GLuint tex = resolve_input_tex(r, pp, pp->in_buf[k]);
                glActiveTexture(GL_TEXTURE0 + WVZ_TU_INPUT0 + (GLenum)k);
                glBindTexture(GL_TEXTURE_2D, tex);
                if (pp->in_locs[k] >= 0) glUniform1i(pp->in_locs[k], WVZ_TU_INPUT0 + k);
            }
            upload_builtins(&pp->bl, f, time, dt, frame, gain,
                            tw, th, r->sgram_row);
            upload_sig_uniforms(pp->sig_locs, rt, r->n_sig);
            if (pp->u_transparent >= 0) glUniform1f(pp->u_transparent, r->transparent);
            if (pp->u_opacity >= 0)     glUniform1f(pp->u_opacity, r->opacity);
            if (pp->u_premult >= 0)     glUniform1f(pp->u_premult, r->premult);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        } else {
            RPart *ps = &r->parts[it->idx];
            RBuf *tb = &r->bufs[ps->target];
            glBindFramebuffer(GL_FRAMEBUFFER, rbuf_write_fbo(tb));
            glViewport(0, 0, tb->w, tb->h);
            set_blend(ps->decl->blend);
            glUseProgram(ps->draw_prog);
            bind_audio_textures(r);
            bind_part_state(ps);
            upload_builtins(&ps->draw_bl, f, time, dt, frame, gain,
                            tb->w, tb->h, r->sgram_row);
            upload_sig_uniforms(ps->draw_sig_locs, rt, r->n_sig);
            if (ps->draw_loc.state0 >= 0) glUniform1i(ps->draw_loc.state0, WVZ_TU_STATE0);
            if (ps->draw_loc.state1 >= 0) glUniform1i(ps->draw_loc.state1, WVZ_TU_STATE1);
            if (ps->draw_loc.count >= 0) glUniform1i(ps->draw_loc.count, ps->count);
            if (ps->draw_loc.texw >= 0) glUniform1i(ps->draw_loc.texw, ps->tex_w);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, ps->count);
        }
    }

    /* 6. Swap double-buffered pairs: next frame reads this frame's output. */
    for (int i = 0; i < r->n_bufs; i++)
        if (r->bufs[i].double_buffered)
            r->bufs[i].cur ^= 1;

    glDisable(GL_BLEND);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}
