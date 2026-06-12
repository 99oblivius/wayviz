/* wayviz — signal runtime: compiles and evaluates the CPU signal language
 * of docs/LANGUAGE.md §3. See sigrt.h for the public contract.
 *
 * Implementation notes (the .c-specific invariants behind that contract):
 *  - resolutions live in a pointer-keyed sorted side table (NodeRef[]),
 *    consulted by bsearch during the per-frame tree-walk;
 *  - expr->call.state_slot is the one AST field reserved for us: it holds
 *    the zero-initialized state-slot index of each stateful call site;
 *  - the ternary operator is LAZY (only the taken branch ticks this frame)
 *    but `&&` / `||` and all call arguments are NOT, so stateful sites
 *    inside them advance every frame;
 *  - every node's result is forced finite via wvz_nz (NaN/inf -> 0).
 */
#include "wayviz.h"

#include <math.h>
#include <stdint.h>
#include <time.h>

#include "sigrt.h"

/* ---------------- builtin features & constants ---------------- */

/* Context features come from the eval context; the scalar audio features are
 * generated from the canonical table in dsp.h (kept in lockstep with the GLSL
 * uniforms in glslgen.c/render.c). */
enum {
    F_TIME, F_DT, F_FRAME, F_GAIN,
#define X(field, uni) F_##field,
    WVZ_AUDIO_FEATURES(X)
#undef X
    F_COUNT_,
};

static const char *const FEATURE_NAMES[F_COUNT_] = {
    [F_TIME] = "time", [F_DT] = "dt", [F_FRAME] = "frame", [F_GAIN] = "gain",
#define X(field, uni) [F_##field] = #field,
    WVZ_AUDIO_FEATURES(X)
#undef X
};

static int feature_index(const char *name) {
    for (int i = 0; i < F_COUNT_; i++)
        if (!strcmp(name, FEATURE_NAMES[i])) return i;
    return -1;
}

#define WVZ_PI  3.14159265358979323846f
#define WVZ_TAU 6.28318530717958647692f
#define WVZ_E   2.71828182845904523536f

static bool const_value(const char *name, float *out) {
    if (!strcmp(name, "pi"))  { *out = WVZ_PI;  return true; }
    if (!strcmp(name, "tau")) { *out = WVZ_TAU; return true; }
    if (!strcmp(name, "e"))   { *out = WVZ_E;   return true; }
    return false;
}

/* ---------------- function table ---------------- */

typedef enum {
    /* pure (docs §3.2) */
    FN_SIN, FN_COS, FN_TAN, FN_ASIN, FN_ACOS, FN_ATAN, FN_ATAN2,
    FN_POW, FN_EXP, FN_LOG, FN_LOG2, FN_SQRT, FN_ABS, FN_SIGN,
    FN_FLOOR, FN_CEIL, FN_ROUND, FN_FRACT, FN_MOD, FN_MIN, FN_MAX,
    FN_CLAMP, FN_MIX, FN_STEP, FN_SMOOTHSTEP, FN_MAP,
    FN_DB2LIN, FN_LIN2DB, FN_BAND,
    /* stateful (docs §3.3) */
    FN_SMOOTH, FN_ENV, FN_GATE, FN_TRIGGER, FN_PULSE,
    FN_ACCUM, FN_ACCUMW, FN_LAG, FN_DELTA, FN_MAXHOLD, FN_AGC,
    FN_LATCH, FN_COUNTER, FN_EVERYN,
    FN_LFO, FN_LFOTRI, FN_LFOSAW, FN_LFOSQ, FN_NOISE, FN_RAND,
} FnId;

typedef struct {
    const char *name;
    FnId id;
    int min_args, max_args;
    bool stateful;
} FnDef;

static const FnDef FN_TABLE[] = {
    { "sin",        FN_SIN,        1, 1, false },
    { "cos",        FN_COS,        1, 1, false },
    { "tan",        FN_TAN,        1, 1, false },
    { "asin",       FN_ASIN,       1, 1, false },
    { "acos",       FN_ACOS,       1, 1, false },
    { "atan",       FN_ATAN,       1, 1, false },
    { "atan2",      FN_ATAN2,      2, 2, false },
    { "pow",        FN_POW,        2, 2, false },
    { "exp",        FN_EXP,        1, 1, false },
    { "log",        FN_LOG,        1, 1, false },
    { "log2",       FN_LOG2,       1, 1, false },
    { "sqrt",       FN_SQRT,       1, 1, false },
    { "abs",        FN_ABS,        1, 1, false },
    { "sign",       FN_SIGN,       1, 1, false },
    { "floor",      FN_FLOOR,      1, 1, false },
    { "ceil",       FN_CEIL,       1, 1, false },
    { "round",      FN_ROUND,      1, 1, false },
    { "fract",      FN_FRACT,      1, 1, false },
    { "mod",        FN_MOD,        2, 2, false },
    { "min",        FN_MIN,        2, 2, false },
    { "max",        FN_MAX,        2, 2, false },
    { "clamp",      FN_CLAMP,      3, 3, false },
    { "mix",        FN_MIX,        3, 3, false },
    { "step",       FN_STEP,       2, 2, false },
    { "smoothstep", FN_SMOOTHSTEP, 3, 3, false },
    { "map",        FN_MAP,        5, 5, false },
    { "db2lin",     FN_DB2LIN,     1, 1, false },
    { "lin2db",     FN_LIN2DB,     1, 1, false },
    { "band",       FN_BAND,       2, 2, false },
    { "smooth",     FN_SMOOTH,     2, 3, true  },
    { "env",        FN_ENV,        2, 3, true  },
    { "gate",       FN_GATE,       2, 3, true  },
    { "trigger",    FN_TRIGGER,    2, 3, true  },
    { "pulse",      FN_PULSE,      2, 2, true  },
    { "accum",      FN_ACCUM,      1, 1, true  },
    { "accumw",     FN_ACCUMW,     2, 2, true  },
    { "lag",        FN_LAG,        2, 2, true  },
    { "delta",      FN_DELTA,      1, 1, true  },
    { "maxhold",    FN_MAXHOLD,    2, 2, true  },
    { "agc",        FN_AGC,        2, 2, true  },
    { "latch",      FN_LATCH,      2, 2, true  },
    { "counter",    FN_COUNTER,    1, 2, true  },
    { "everyn",     FN_EVERYN,     2, 2, true  },
    { "lfo",        FN_LFO,        1, 1, true  },
    { "lfotri",     FN_LFOTRI,     1, 1, true  },
    { "lfosaw",     FN_LFOSAW,     1, 1, true  },
    { "lfosq",      FN_LFOSQ,      1, 1, true  },
    { "noise",      FN_NOISE,      1, 1, true  },
    { "rand",       FN_RAND,       0, 0, true  },
};

static const FnDef *find_fn(const char *name) {
    for (size_t i = 0; i < sizeof FN_TABLE / sizeof FN_TABLE[0]; i++)
        if (!strcmp(name, FN_TABLE[i].name)) return &FN_TABLE[i];
    return NULL;
}

/* ---------------- node resolution side table ---------------- */

typedef enum { R_FEATURE, R_CONST, R_PARAM, R_SIGNAL, R_FN } RefKind;

typedef struct {
    const WvzExpr *node;
    RefKind kind;
    int index;          /* feature id / param idx / signal idx / FnId; 0 for R_CONST */
    float value;        /* R_CONST payload only (other kinds use index) */
} NodeRef;

/* ---------------- state slots ---------------- */

#define LAG_RING 256

typedef union {
    struct { float s; } f1;                     /* single scalar follower */
    struct { float prev, elapsed; } trig;       /* prev sample + time since fire */
    struct { float prev; } delta;               /* prev sample */
    struct { float prev, count; } edge;         /* rising-edge counter (counter, everyn) */
    struct { float ring[LAG_RING]; int w; } lag;
    struct { float phase; } lfo;
    struct { float phase, cur, next; uint32_t rng; int init; } noise;
    struct { uint32_t rng; int init; } rnd;
} Slot;

/* ---------------- runtime ---------------- */

struct SigRt {
    int n_params, n_signals, n_uniforms;
    char **names;               /* n_uniforms: params then signals          */
    float *values;              /* n_uniforms: params constant, signals live */

    WvzExpr **sig_exprs;        /* n_signals, declaration order             */
    WvzExpr **spawn_exprs;      /* n_spawn, particles-item order            */
    float *spawn_rates;
    int n_spawn;

    NodeRef *refs;
    int n_refs, cap_refs;

    Slot *slots;
    int n_slots;

    uint32_t seed;              /* create-time PRNG seed                    */
};

static void add_ref(SigRt *rt, const WvzExpr *node, RefKind kind,
                    int index, float value) {
    if (rt->n_refs == rt->cap_refs) {
        rt->cap_refs = rt->cap_refs ? rt->cap_refs * 2 : 64;
        rt->refs = xrealloc(rt->refs, (size_t)rt->cap_refs * sizeof *rt->refs);
    }
    NodeRef *r = &rt->refs[rt->n_refs++];
    r->node = node;
    r->kind = kind;
    r->index = index;
    r->value = value;
}

static int ref_cmp(const void *a, const void *b) {
    uintptr_t pa = (uintptr_t)((const NodeRef *)a)->node;
    uintptr_t pb = (uintptr_t)((const NodeRef *)b)->node;
    return pa < pb ? -1 : (pa > pb ? 1 : 0);
}

static const NodeRef *find_ref(const SigRt *rt, const WvzExpr *node) {
    NodeRef key;
    key.node = node;
    return bsearch(&key, rt->refs, (size_t)rt->n_refs, sizeof key, ref_cmp);
}

/* ---------------- compilation ---------------- */

typedef struct {
    SigRt *rt;
    const WvzPreset *p;
    const char *path;
    int avail;                  /* signals with index < avail are visible   */
} Comp;

static bool compile_expr(Comp *c, WvzExpr *e, char **err);

static bool compile_ident(Comp *c, WvzExpr *e, char **err) {
    for (int i = 0; i < c->p->n_params; i++) {
        if (!strcmp(e->ident, c->p->params[i].name)) {
            add_ref(c->rt, e, R_PARAM, i, 0.0f);
            return true;
        }
    }
    for (int i = 0; i < c->avail; i++) {
        if (!strcmp(e->ident, c->p->signals[i].name)) {
            add_ref(c->rt, e, R_SIGNAL, i, 0.0f);
            return true;
        }
    }
    int fi = feature_index(e->ident);
    if (fi >= 0) {
        add_ref(c->rt, e, R_FEATURE, fi, 0.0f);
        return true;
    }
    float cv;
    if (const_value(e->ident, &cv)) {
        add_ref(c->rt, e, R_CONST, 0, cv);
        return true;
    }
    /* Not visible yet: the name is a not-yet-compiled signal (self- or
     * forward-reference) or genuinely unknown. Locate it once, then classify:
     * the signal at index `avail` is the one being compiled (self), any later
     * one is a forward reference. (Earlier signals matched the loop above.) */
    for (int i = c->avail; i < c->p->n_signals; i++) {
        if (strcmp(e->ident, c->p->signals[i].name) != 0) continue;
        if (i == c->avail)
            wvz_errf(err, "%s:%d:%d: signal '%s' references itself",
                     c->path, e->line, e->col, e->ident);
        else
            wvz_errf(err, "%s:%d:%d: forward reference to signal '%s'",
                     c->path, e->line, e->col, e->ident);
        return false;
    }
    wvz_errf(err, "%s:%d:%d: unknown identifier '%s'",
             c->path, e->line, e->col, e->ident);
    return false;
}

static bool compile_call(Comp *c, WvzExpr *e, char **err) {
    const FnDef *fd = find_fn(e->call.name);
    if (!fd) {
        wvz_errf(err, "%s:%d:%d: unknown function '%s'",
                 c->path, e->line, e->col, e->call.name);
        return false;
    }
    if (e->call.n_args < fd->min_args || e->call.n_args > fd->max_args) {
        if (fd->min_args == fd->max_args)
            wvz_errf(err, "%s:%d:%d: %s() expects %d argument(s), got %d",
                     c->path, e->line, e->col, fd->name, fd->min_args,
                     e->call.n_args);
        else
            wvz_errf(err, "%s:%d:%d: %s() expects %d or %d arguments, got %d",
                     c->path, e->line, e->col, fd->name, fd->min_args,
                     fd->max_args, e->call.n_args);
        return false;
    }
    e->call.state_slot = fd->stateful ? c->rt->n_slots++ : -1;
    add_ref(c->rt, e, R_FN, (int)fd->id, 0.0f);
    for (int i = 0; i < e->call.n_args; i++)
        if (!compile_expr(c, e->call.args[i], err)) return false;
    return true;
}

static bool compile_expr(Comp *c, WvzExpr *e, char **err) {
    switch (e->kind) {
    case WVZ_EX_NUM:
        return true;
    case WVZ_EX_IDENT:
        return compile_ident(c, e, err);
    case WVZ_EX_CALL:
        return compile_call(c, e, err);
    case WVZ_EX_UNOP:
        return compile_expr(c, e->bin.l, err);
    case WVZ_EX_BINOP:
        return compile_expr(c, e->bin.l, err) && compile_expr(c, e->bin.r, err);
    case WVZ_EX_TERNARY:
        return compile_expr(c, e->ter.cond, err) &&
               compile_expr(c, e->ter.a, err) &&
               compile_expr(c, e->ter.b, err);
    }
    wvz_errf(err, "%s:%d:%d: internal: bad expression kind",
             c->path, e->line, e->col);
    return false;
}

/* signals/params must not shadow builtin feature names or each other */
static bool check_names(const WvzPreset *p, const char *path, char **err) {
    for (int i = 0; i < p->n_params; i++) {
        const WvzParam *pa = &p->params[i];
        if (feature_index(pa->name) >= 0) {
            wvz_errf(err, "%s:%d:1: param '%s' shadows a builtin feature",
                     path, pa->line, pa->name);
            return false;
        }
        for (int j = 0; j < i; j++) {
            if (!strcmp(pa->name, p->params[j].name)) {
                wvz_errf(err, "%s:%d:1: duplicate param '%s'",
                         path, pa->line, pa->name);
                return false;
            }
        }
    }
    for (int i = 0; i < p->n_signals; i++) {
        const WvzSignal *sg = &p->signals[i];
        if (feature_index(sg->name) >= 0) {
            wvz_errf(err, "%s:%d:1: signal '%s' shadows a builtin feature",
                     path, sg->line, sg->name);
            return false;
        }
        for (int j = 0; j < p->n_params; j++) {
            if (!strcmp(sg->name, p->params[j].name)) {
                /* names are equal by the guard above; source each %s from its
                 * own object so the intent (signal vs param) is self-evident. */
                wvz_errf(err, "%s:%d:1: signal '%s' shadows param '%s'",
                         path, sg->line, sg->name, p->params[j].name);
                return false;
            }
        }
        for (int j = 0; j < i; j++) {
            if (!strcmp(sg->name, p->signals[j].name)) {
                wvz_errf(err, "%s:%d:1: duplicate signal '%s'",
                         path, sg->line, sg->name);
                return false;
            }
        }
    }
    return true;
}

/* ---------------- named constants ---------------- */

/* Logic level: a signal counts as boolean-true (and a rising edge crosses)
 * above this threshold; used by gate/pulse/latch/counter/everyn. */
#define LOGIC_LEVEL  0.5f
/* gate(): default lower (release) threshold as a fraction of the upper one. */
#define GATE_DEFAULT_LO_RATIO  0.8f
/* agc(): floor on the peak follower so quiet input can't blow the gain up. */
#define AGC_FLOOR  0.05f
/* uniform [0,1) from the top 24 bits of a wvz_xorshift32 draw */
static float urandf(uint32_t *s) {
    return (float)(wvz_xorshift32(s) >> 8) * (1.0f / WVZ_FLOAT_INT_MAX);
}

/* deterministic per-call-site seed: create-time seed + slot index, mixed */
static uint32_t slot_seed(const SigRt *rt, int slot) {
    uint32_t x = rt->seed + (uint32_t)slot * 0x9E3779B9u;
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x ? x : 0x12345687u;
}

/* ---------------- evaluation ---------------- */

typedef struct {
    SigRt *rt;
    const WvzAudioFeatures *f;
    float time, dt, gain;
    int frame;
} Ev;

static float ev(Ev *ctx, const WvzExpr *e);

/* one-pole coefficient: k(t) = 1 - exp(-dt / max(t, 1e-4)) */
static float kcoef(float dt, float t) {
    return 1.0f - expf(-dt / fmaxf(t, 1e-4f));
}

/* exponential decay factor over dt with time constant t */
static float decayf(float dt, float t) {
    return expf(-dt / fmaxf(t, 1e-4f));
}

/* Decaying peak follower shared by maxhold/agc: hold the running max of x,
 * bleeding toward it with time constant t. Returns the updated peak. */
static float peak_follow(Slot *st, float x, float dt, float t) {
    st->f1.s = fmaxf(x, st->f1.s * decayf(dt, t));
    return st->f1.s;
}

/* Rising edge across LOGIC_LEVEL: true when trig crosses up since last call.
 * Updates *prev in place. Shared by counter/everyn. */
static bool rising_edge(float *prev, float trig) {
    bool edge = *prev <= LOGIC_LEVEL && trig > LOGIC_LEVEL;
    *prev = trig;
    return edge;
}

/* Seed a PRNG slot from its call-site index on first touch. Returns true the
 * first time (so callers can prime any extra state), false thereafter. */
static bool slot_seed_once(int *init, uint32_t *rng, const SigRt *rt, int slot) {
    if (*init) return false;
    *init = 1;
    *rng = slot_seed(rt, slot);
    return true;
}

static float feature_value(const Ev *ctx, int fid) {
    const WvzAudioFeatures *f = ctx->f;
    switch (fid) {
    case F_TIME:      return ctx->time;
    case F_DT:        return ctx->dt;
    case F_FRAME:     return (float)ctx->frame;
    case F_GAIN:      return ctx->gain;
#define X(field, uni) case F_##field: return f ? f->field : 0.0f;
    WVZ_AUDIO_FEATURES(X)
#undef X
    default:          return 0.0f;
    }
}

static float ev_call(Ev *ctx, const WvzExpr *e, FnId id) {
    WvzExpr *const *a = e->call.args;
    const int n = e->call.n_args;
    const float dt = ctx->dt;
    /* st is non-NULL exactly for stateful ops (compile_call assigns a slot iff
     * FnDef.stateful); the stateful arm below dereferences it unconditionally. */
    Slot *st = e->call.state_slot >= 0 ? &ctx->rt->slots[e->call.state_slot]
                                       : NULL;
    switch (id) {
    /* ---- pure ---- */
    case FN_SIN:   return sinf(ev(ctx, a[0]));
    case FN_COS:   return cosf(ev(ctx, a[0]));
    case FN_TAN:   return tanf(ev(ctx, a[0]));
    case FN_ASIN:  return asinf(ev(ctx, a[0]));
    case FN_ACOS:  return acosf(ev(ctx, a[0]));
    case FN_ATAN:  return atanf(ev(ctx, a[0]));
    case FN_ATAN2: {
        float y = ev(ctx, a[0]), x = ev(ctx, a[1]);
        return atan2f(y, x);
    }
    case FN_POW: {
        float x = ev(ctx, a[0]), y = ev(ctx, a[1]);
        return powf(x, y);
    }
    case FN_EXP:   return expf(ev(ctx, a[0]));
    case FN_LOG:   return logf(ev(ctx, a[0]));
    case FN_LOG2:  return log2f(ev(ctx, a[0]));
    case FN_SQRT:  return sqrtf(ev(ctx, a[0]));
    case FN_ABS:   return fabsf(ev(ctx, a[0]));
    case FN_SIGN: {
        float x = ev(ctx, a[0]);
        return x > 0.0f ? 1.0f : (x < 0.0f ? -1.0f : 0.0f);
    }
    case FN_FLOOR: return floorf(ev(ctx, a[0]));
    case FN_CEIL:  return ceilf(ev(ctx, a[0]));
    case FN_ROUND: return roundf(ev(ctx, a[0]));
    case FN_FRACT: {
        float x = ev(ctx, a[0]);
        return x - floorf(x);
    }
    case FN_MOD: {  /* GLSL-style: x - y*floor(x/y); y == 0 -> 0 */
        float x = ev(ctx, a[0]), y = ev(ctx, a[1]);
        return y == 0.0f ? 0.0f : x - y * floorf(x / y);
    }
    case FN_MIN: {
        float x = ev(ctx, a[0]), y = ev(ctx, a[1]);
        return fminf(x, y);
    }
    case FN_MAX: {
        float x = ev(ctx, a[0]), y = ev(ctx, a[1]);
        return fmaxf(x, y);
    }
    case FN_CLAMP: {
        float x = ev(ctx, a[0]), lo = ev(ctx, a[1]), hi = ev(ctx, a[2]);
        return wvz_clampf(x, lo, hi);
    }
    case FN_MIX: {
        float x = ev(ctx, a[0]), y = ev(ctx, a[1]), t = ev(ctx, a[2]);
        return x + (y - x) * t;
    }
    case FN_STEP: {
        float edge = ev(ctx, a[0]), x = ev(ctx, a[1]);
        return x < edge ? 0.0f : 1.0f;
    }
    case FN_SMOOTHSTEP: {
        float lo = ev(ctx, a[0]), hi = ev(ctx, a[1]), x = ev(ctx, a[2]);
        float d = hi - lo;
        float t = d == 0.0f ? 0.0f : wvz_clampf((x - lo) / d, 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }
    case FN_MAP: {
        float x = ev(ctx, a[0]);
        float ia = ev(ctx, a[1]), ib = ev(ctx, a[2]);
        float oa = ev(ctx, a[3]), ob = ev(ctx, a[4]);
        float d = ib - ia;
        float t = d == 0.0f ? 0.0f : (x - ia) / d;
        return oa + (ob - oa) * t;
    }
    case FN_DB2LIN: return powf(10.0f, ev(ctx, a[0]) / 20.0f);
    case FN_LIN2DB: return 20.0f * log10f(fmaxf(ev(ctx, a[0]), 1e-6f));
    case FN_BAND: {
        float lo = ev(ctx, a[0]), hi = ev(ctx, a[1]);
        return ctx->f ? wvz_features_band(ctx->f, lo, hi) : 0.0f;
    }

    /* ---- stateful ---- */
    case FN_SMOOTH: {
        float x = ev(ctx, a[0]);
        float k;
        if (n == 2) {
            k = kcoef(dt, ev(ctx, a[1]));
        } else {
            float atk = ev(ctx, a[1]), rel = ev(ctx, a[2]);
            k = kcoef(dt, x > st->f1.s ? atk : rel);
        }
        st->f1.s += k * (x - st->f1.s);
        return st->f1.s;
    }
    case FN_ENV: {
        float trig = ev(ctx, a[0]);
        if (n == 2) {
            float rel = ev(ctx, a[1]);
            st->f1.s = fmaxf(trig, st->f1.s * decayf(dt, rel));
        } else {
            float atk = ev(ctx, a[1]), rel = ev(ctx, a[2]);
            if (trig > 0.0f)
                st->f1.s += kcoef(dt, atk) * (1.0f - st->f1.s);
            else
                st->f1.s *= decayf(dt, rel);
        }
        return st->f1.s;
    }
    case FN_GATE: {
        float x = ev(ctx, a[0]), hi = ev(ctx, a[1]);
        float lo = n == 3 ? ev(ctx, a[2]) : GATE_DEFAULT_LO_RATIO * hi;
        if (st->f1.s > LOGIC_LEVEL) {
            if (x < lo) st->f1.s = 0.0f;
        } else {
            if (x > hi) st->f1.s = 1.0f;
        }
        return st->f1.s;
    }
    case FN_TRIGGER: {
        float x = ev(ctx, a[0]), th = ev(ctx, a[1]);
        float holdoff = n == 3 ? ev(ctx, a[2]) : 0.0f;
        st->trig.elapsed += dt;
        float out = 0.0f;
        if (st->trig.prev <= th && x > th && st->trig.elapsed >= holdoff) {
            out = 1.0f;
            st->trig.elapsed = 0.0f;
        }
        st->trig.prev = x;
        return out;
    }
    case FN_PULSE: {
        float trig = ev(ctx, a[0]), len = ev(ctx, a[1]);
        if (trig > LOGIC_LEVEL) st->f1.s = len;
        float out = st->f1.s > 0.0f ? 1.0f : 0.0f;
        st->f1.s = fmaxf(st->f1.s - dt, 0.0f);
        return out;
    }
    case FN_ACCUM: {
        st->f1.s += ev(ctx, a[0]) * dt;
        if (!isfinite(st->f1.s)) st->f1.s = 0.0f;
        return st->f1.s;
    }
    case FN_ACCUMW: {
        float rate = ev(ctx, a[0]), period = ev(ctx, a[1]);
        st->f1.s += rate * dt;
        if (period > 0.0f && isfinite(st->f1.s)) {
            st->f1.s = fmodf(st->f1.s, period);
            if (st->f1.s < 0.0f) st->f1.s += period;
        } else {
            st->f1.s = 0.0f;
        }
        return st->f1.s;
    }
    case FN_LAG: {
        float x = ev(ctx, a[0]), t = ev(ctx, a[1]);
        st->lag.ring[st->lag.w] = x;
        long d = lroundf(t / fmaxf(dt, 1e-4f));
        if (d < 0) d = 0;
        if (d > LAG_RING - 1) d = LAG_RING - 1;
        float out = st->lag.ring[(st->lag.w - (int)d + LAG_RING) % LAG_RING];
        st->lag.w = (st->lag.w + 1) % LAG_RING;
        return out;
    }
    case FN_DELTA: {
        float x = ev(ctx, a[0]);
        float out = x - st->delta.prev;
        st->delta.prev = x;
        return out;
    }
    case FN_MAXHOLD: {
        float x = ev(ctx, a[0]), t = ev(ctx, a[1]);
        return peak_follow(st, x, dt, t);
    }
    case FN_AGC: {
        float x = ev(ctx, a[0]), t = ev(ctx, a[1]);
        float p = peak_follow(st, x, dt, t);
        return x / fmaxf(p, AGC_FLOOR);
    }
    case FN_LATCH: {
        float trig = ev(ctx, a[0]), x = ev(ctx, a[1]);
        if (trig > LOGIC_LEVEL) st->f1.s = x;
        return st->f1.s;
    }
    case FN_COUNTER: {
        float trig = ev(ctx, a[0]);
        float nv = n == 2 ? ev(ctx, a[1]) : 0.0f;
        if (rising_edge(&st->edge.prev, trig)) {
            st->edge.count += 1.0f;
            int ni = (int)nv;
            if (ni > 0)
                st->edge.count = fmodf(st->edge.count, (float)ni);
        }
        return st->edge.count;
    }
    case FN_EVERYN: {
        float trig = ev(ctx, a[0]);
        int ni = (int)ev(ctx, a[1]);
        if (ni < 1) ni = 1;
        float out = 0.0f;
        if (rising_edge(&st->edge.prev, trig)) {
            /* edge #0 passes, then every ni-th after that */
            if (((int)st->edge.count % ni) == 0) out = trig;
            st->edge.count += 1.0f;
            if (st->edge.count >= WVZ_FLOAT_INT_MAX)   /* keep count exact as float */
                st->edge.count = fmodf(st->edge.count, (float)ni);
        }
        return out;
    }
    case FN_LFO:
    case FN_LFOTRI:
    case FN_LFOSAW:
    case FN_LFOSQ: {
        float hz = ev(ctx, a[0]);
        st->lfo.phase += hz * dt;
        st->lfo.phase -= floorf(st->lfo.phase);
        if (!isfinite(st->lfo.phase)) st->lfo.phase = 0.0f;
        float p = st->lfo.phase;
        switch (id) {
        case FN_LFO:    return 0.5f + 0.5f * sinf(WVZ_TAU * p);
        case FN_LFOTRI: return 1.0f - fabsf(2.0f * p - 1.0f);
        case FN_LFOSAW: return p;
        default:        return p < 0.5f ? 1.0f : 0.0f;   /* FN_LFOSQ: 50% duty */
        }
    }
    case FN_NOISE: {
        float hz = ev(ctx, a[0]);
        if (slot_seed_once(&st->noise.init, &st->noise.rng, ctx->rt,
                           e->call.state_slot)) {
            st->noise.cur = urandf(&st->noise.rng);
            st->noise.next = urandf(&st->noise.rng);
        }
        st->noise.phase += fmaxf(hz, 0.0f) * dt;
        if (!isfinite(st->noise.phase)) st->noise.phase = 0.0f;
        if (st->noise.phase >= 1.0f) {
            float w = floorf(st->noise.phase);
            st->noise.phase -= w;
            if (w == 1.0f) {
                st->noise.cur = st->noise.next;
            } else {
                st->noise.cur = urandf(&st->noise.rng);
            }
            st->noise.next = urandf(&st->noise.rng);
        }
        float t = st->noise.phase;
        float s = t * t * (3.0f - 2.0f * t);        /* smoothstep blend */
        return st->noise.cur + (st->noise.next - st->noise.cur) * s;
    }
    case FN_RAND: {
        slot_seed_once(&st->rnd.init, &st->rnd.rng, ctx->rt,
                       e->call.state_slot);
        return urandf(&st->rnd.rng);
    }
    }
    return 0.0f;
}

static float ev(Ev *ctx, const WvzExpr *e) {
    float v = 0.0f;
    switch (e->kind) {
    case WVZ_EX_NUM:
        v = e->num;
        break;
    case WVZ_EX_IDENT: {
        const NodeRef *r = find_ref(ctx->rt, e);
        if (!r) break;
        switch (r->kind) {
        case R_FEATURE: v = feature_value(ctx, r->index); break;
        case R_CONST:   v = r->value; break;
        case R_PARAM:   v = ctx->rt->values[r->index]; break;
        case R_SIGNAL:  v = ctx->rt->values[ctx->rt->n_params + r->index]; break;
        default: break;
        }
        break;
    }
    case WVZ_EX_CALL: {
        const NodeRef *r = find_ref(ctx->rt, e);
        /* pass the resolved FnId so ev_call need not look up the name again */
        if (r) v = ev_call(ctx, e, (FnId)r->index);
        break;
    }
    case WVZ_EX_UNOP: {
        float x = ev(ctx, e->bin.l);
        v = e->bin.op == WVZ_OP_NEG ? -x : (x == 0.0f ? 1.0f : 0.0f);
        break;
    }
    case WVZ_EX_BINOP: {
        float l = ev(ctx, e->bin.l);
        float r = ev(ctx, e->bin.r);
        switch (e->bin.op) {
        case WVZ_OP_ADD: v = l + r; break;
        case WVZ_OP_SUB: v = l - r; break;
        case WVZ_OP_MUL: v = l * r; break;
        case WVZ_OP_DIV: v = r == 0.0f ? 0.0f : l / r; break;
        case WVZ_OP_MOD: v = r == 0.0f ? 0.0f : fmodf(l, r); break;
        case WVZ_OP_LT:  v = l <  r ? 1.0f : 0.0f; break;
        case WVZ_OP_GT:  v = l >  r ? 1.0f : 0.0f; break;
        case WVZ_OP_LE:  v = l <= r ? 1.0f : 0.0f; break;
        case WVZ_OP_GE:  v = l >= r ? 1.0f : 0.0f; break;
        case WVZ_OP_EQ:  v = l == r ? 1.0f : 0.0f; break;
        case WVZ_OP_NE:  v = l != r ? 1.0f : 0.0f; break;
        /* both sides always evaluate so stateful calls keep ticking */
        case WVZ_OP_AND: v = (l != 0.0f && r != 0.0f) ? 1.0f : 0.0f; break;
        case WVZ_OP_OR:  v = (l != 0.0f || r != 0.0f) ? 1.0f : 0.0f; break;
        default: break;
        }
        break;
    }
    case WVZ_EX_TERNARY:
        /* lazy: only the taken branch evaluates this frame */
        v = ev(ctx, e->ter.cond) != 0.0f ? ev(ctx, e->ter.a) : ev(ctx, e->ter.b);
        break;
    }
    return wvz_nz(v);
}

/* ---------------- public API ---------------- */

SigRt *sigrt_create(const WvzPreset *p, char **err) {
    const char *path = p->src_path ? p->src_path : "<preset>";
    if (!check_names(p, path, err)) return NULL;

    SigRt *rt = xmalloc(sizeof *rt);
    rt->n_params = p->n_params;
    rt->n_signals = p->n_signals;
    rt->n_uniforms = p->n_params + p->n_signals;
    rt->names = xmalloc((size_t)rt->n_uniforms * sizeof *rt->names);
    rt->values = xmalloc((size_t)rt->n_uniforms * sizeof *rt->values);
    rt->sig_exprs = xmalloc((size_t)p->n_signals * sizeof *rt->sig_exprs);

    for (int i = 0; i < p->n_params; i++) {
        const WvzParam *pa = &p->params[i];
        float v = pa->value;
        if (pa->has_min && v < pa->min) v = pa->min;
        if (pa->has_max && v > pa->max) v = pa->max;
        rt->names[i] = xstrdup(pa->name);
        rt->values[i] = v;
    }
    for (int i = 0; i < p->n_signals; i++) {
        rt->names[rt->n_params + i] = xstrdup(p->signals[i].name);
        rt->values[rt->n_params + i] = 0.0f;
        rt->sig_exprs[i] = p->signals[i].expr;
    }

    rt->n_spawn = 0;
    for (int i = 0; i < p->n_items; i++)
        if (p->items[i].kind == WVZ_ITEM_PARTICLES) rt->n_spawn++;
    rt->spawn_exprs = xmalloc((size_t)rt->n_spawn * sizeof *rt->spawn_exprs);
    rt->spawn_rates = xmalloc((size_t)rt->n_spawn * sizeof *rt->spawn_rates);

    Comp c = { rt, p, path, 0 };
    for (int i = 0; i < p->n_signals; i++) {
        c.avail = i;
        if (!compile_expr(&c, rt->sig_exprs[i], err)) {
            sigrt_destroy(rt);
            return NULL;
        }
    }
    c.avail = p->n_signals;
    int si = 0;
    for (int i = 0; i < p->n_items; i++) {
        if (p->items[i].kind != WVZ_ITEM_PARTICLES) continue;
        rt->spawn_exprs[si] = p->items[i].particles.spawn;
        if (!compile_expr(&c, rt->spawn_exprs[si], err)) {
            sigrt_destroy(rt);
            return NULL;
        }
        si++;
    }

    if (rt->n_refs > 0)
        qsort(rt->refs, (size_t)rt->n_refs, sizeof *rt->refs, ref_cmp);
    rt->slots = xmalloc((size_t)rt->n_slots * sizeof *rt->slots); /* zeroed */

    /* Per-run PRNG seed from the clock. */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    rt->seed = (uint32_t)ts.tv_nsec ^ ((uint32_t)ts.tv_sec * 2654435761u)
             ^ (uint32_t)(uintptr_t)rt;
    if (!rt->seed) rt->seed = 0x9E3779B9u;
    return rt;
}

void sigrt_destroy(SigRt *rt) {
    if (!rt) return;
    if (rt->names)
        for (int i = 0; i < rt->n_uniforms; i++) free(rt->names[i]);
    free(rt->names);
    free(rt->values);
    free(rt->sig_exprs);
    free(rt->spawn_exprs);
    free(rt->spawn_rates);
    free(rt->refs);
    free(rt->slots);
    free(rt);
}

void sigrt_eval(SigRt *rt, const WvzAudioFeatures *f,
                float time, float dt, int frame, float gain) {
    Ev ctx = { .rt = rt, .f = f, .time = time, .dt = dt,
               .gain = gain, .frame = frame };
    for (int i = 0; i < rt->n_signals; i++)
        rt->values[rt->n_params + i] = ev(&ctx, rt->sig_exprs[i]);
    for (int i = 0; i < rt->n_spawn; i++)
        rt->spawn_rates[i] = ev(&ctx, rt->spawn_exprs[i]);
}

int sigrt_uniform_count(const SigRt *rt) {
    return rt->n_uniforms;
}

const char *sigrt_uniform_name(const SigRt *rt, int i) {
    if (i < 0 || i >= rt->n_uniforms) return "";
    return rt->names[i];
}

float sigrt_uniform_value(const SigRt *rt, int i) {
    if (i < 0 || i >= rt->n_uniforms) return 0.0f;
    return rt->values[i];
}

static int uniform_index(const SigRt *rt, const char *name) {
    for (int i = 0; i < rt->n_uniforms; i++)
        if (!strcmp(name, rt->names[i])) return i;
    return -1;
}

float sigrt_get(const SigRt *rt, const char *name) {
    int i = uniform_index(rt, name);
    return i < 0 ? 0.0f : rt->values[i];
}

bool sigrt_has(const SigRt *rt, const char *name) {
    return uniform_index(rt, name) >= 0;
}

float sigrt_spawn_rate(const SigRt *rt, int particles_index) {
    if (particles_index < 0 || particles_index >= rt->n_spawn) return 0.0f;
    return rt->spawn_rates[particles_index];
}
