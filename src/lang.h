/* wayviz — WVZ preset language: AST and parser API.
 *
 * The parser (lang_lex.c + lang_parse.c) produces a fully validated
 * WvzPreset: syntax, duplicate names, unknown buffer targets/inputs,
 * `self` on non-persistent buffers, exactly-one `image` block, enum
 * field values, and required fields are all checked here. Semantic
 * validation of signal expressions (unknown identifiers, arity,
 * forward references) happens later in sigrt_create().
 *
 * Errors are reported as "path:line:col: message" in *err (malloc'd).
 */
#pragma once
#include <stdbool.h>

/* ---------------- expressions (CPU signal language) ---------------- */

typedef enum {
    WVZ_EX_NUM,
    WVZ_EX_IDENT,
    WVZ_EX_CALL,
    WVZ_EX_UNOP,
    WVZ_EX_BINOP,
    WVZ_EX_TERNARY,
} WvzExprKind;

typedef enum {
    WVZ_OP_ADD, WVZ_OP_SUB, WVZ_OP_MUL, WVZ_OP_DIV, WVZ_OP_MOD,
    WVZ_OP_LT, WVZ_OP_GT, WVZ_OP_LE, WVZ_OP_GE, WVZ_OP_EQ, WVZ_OP_NE,
    WVZ_OP_AND, WVZ_OP_OR,
    WVZ_OP_NEG, WVZ_OP_NOT,            /* unary */
} WvzOp;

typedef struct WvzExpr WvzExpr;
struct WvzExpr {
    WvzExprKind kind;
    int line, col;
    union {
        float num;                      /* WVZ_EX_NUM */
        char *ident;                    /* WVZ_EX_IDENT */
        struct {                        /* WVZ_EX_CALL */
            char *name;
            WvzExpr **args;
            int n_args;
            int state_slot;             /* parser sets -1; sigrt assigns */
        } call;
        struct {                        /* WVZ_EX_UNOP (l only, r==NULL) / WVZ_EX_BINOP */
            WvzOp op;
            WvzExpr *l, *r;             /* unop: operand in l, r == NULL */
        } bin;
        struct {                        /* WVZ_EX_TERNARY */
            WvzExpr *cond, *a, *b;
        } ter;
    };
};

/* ---------------- declarations ---------------- */

typedef enum { WVZ_FMT_RGBA8, WVZ_FMT_RGBA16F, WVZ_FMT_RGBA32F } WvzFormat;
typedef enum { WVZ_FILTER_LINEAR, WVZ_FILTER_NEAREST } WvzFilter;
typedef enum { WVZ_WRAP_CLAMP, WVZ_WRAP_REPEAT, WVZ_WRAP_MIRROR } WvzWrap;
typedef enum {
    WVZ_BLEND_NONE, WVZ_BLEND_ALPHA, WVZ_BLEND_ADD,
    WVZ_BLEND_MULTIPLY, WVZ_BLEND_SCREEN,
} WvzBlend;
typedef enum {
    WVZ_SHAPE_GLOW, WVZ_SHAPE_CIRCLE, WVZ_SHAPE_SPARK,
    WVZ_SHAPE_STREAK, WVZ_SHAPE_RECT,
} WvzShape;

typedef struct {
    char *name;
    float value;
    float min, max;
    bool has_min, has_max;
    int line;
} WvzParam;

typedef struct {
    char *name;
    WvzExpr *expr;
    int line;
} WvzSignal;

typedef struct {
    char *name;
    float scale;                /* used when width == 0 */
    int width, height;          /* 0,0 → scale × window size */
    WvzFormat format;           /* default WVZ_FMT_RGBA16F */
    WvzFilter filter;           /* default WVZ_FILTER_LINEAR */
    WvzWrap wrap;               /* default WVZ_WRAP_CLAMP */
    bool persistent;            /* default false */
    int line;
} WvzBuffer;

typedef struct {
    char *name;                 /* "image" for the image block */
    char *target;               /* buffer name; NULL → screen (image block only) */
    WvzBlend blend;             /* default WVZ_BLEND_NONE */
    char **inputs;              /* buffer names; may contain "self" */
    int n_inputs;
    char *code;                 /* raw GLSL defining: vec4 render(vec2 uv) */
    int code_line;              /* source line of the first line of `code` */
    int line;
} WvzPass;

typedef struct {
    char *name;
    int count;                  /* pool size, required, > 0 */
    char *target;               /* buffer name, required */
    WvzBlend blend;             /* WVZ_BLEND_ADD (default) or WVZ_BLEND_ALPHA */
    WvzShape shape;             /* default WVZ_SHAPE_GLOW */
    WvzExpr *spawn;             /* CPU expr: particles/second, required */
    /* GLSL snippets; NULL → engine default (see docs/LANGUAGE.md §6). */
    char *life, *pos, *vel;     /* spawn context */
    char *acc, *drag;           /* update context */
    char *size, *color;         /* draw context */
    int line;
} WvzParticles;

typedef enum { WVZ_ITEM_PASS, WVZ_ITEM_PARTICLES } WvzItemKind;

typedef struct {
    WvzItemKind kind;
    union {
        WvzPass pass;
        WvzParticles particles;
    };
} WvzItem;

typedef struct {
    /* meta (any may be NULL) */
    char *name, *author, *description;

    WvzParam *params;   int n_params;
    WvzSignal *signals; int n_signals;   /* declaration order */
    WvzBuffer *buffers; int n_buffers;
    WvzItem *items;     int n_items;     /* execution order; the image pass is
                                            always moved to the last slot     */
    char *src_path;
} WvzPreset;

/* Parse + validate. Returns NULL with *err set ("path:line:col: msg"). */
WvzPreset *wvz_parse_file(const char *path, char **err);
WvzPreset *wvz_parse_string(const char *src, const char *path_for_errors, char **err);
void wvz_preset_free(WvzPreset *p);

/* Helpers shared with other modules. */
WvzBuffer *wvz_find_buffer(const WvzPreset *p, const char *name);
