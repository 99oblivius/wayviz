/* wayviz — WVZ recursive-descent parser: consumes lang_lex.c tokens and builds
 * a validated WvzPreset. See lang.h for the validation contract and the split
 * with sigrt; docs/LANGUAGE.md §1–§6 is the language reference. */
#include "lang.h"
#include "lang_internal.h"

/* Side info kept only during parsing: source positions of target/input
 * values so post-parse validation can point at the offending token. */
typedef struct {
    int tgt_line, tgt_col;
    int *in_line, *in_col;          /* one per pass input */
} ItemAux;

typedef struct {
    WvzLexer lx;
    WvzTok cur;                     /* one-token lookahead */
    const char *path;
    char **err;
    bool failed;                    /* first error wins; everything bails */
    WvzPreset *ps;
    ItemAux *aux;                   /* parallel to ps->items */
    int image_index;                /* index into ps->items, -1 until seen */
    char descbuf[64];               /* scratch for cur_desc(); see perrf sites */
} P;

/* ---------------- error + token plumbing ---------------- */

static void perrf(P *p, int line, int col, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void perrf(P *p, int line, int col, const char *fmt, ...) {
    if (p->failed) return;
    p->failed = true;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *msg = xmalloc((size_t)n + 1);
    vsnprintf(msg, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    wvz_errf(p->err, "%s:%d:%d: %s", p->path, line, col, msg);
    free(msg);
}

static void padv(P *p) {
    if (p->failed) return;
    free(p->cur.str);
    p->cur.str = NULL;
    if (!wvz__lex_next(&p->lx, &p->cur, p->err)) {
        p->failed = true;
        memset(&p->cur, 0, sizeof p->cur);
        p->cur.kind = WVZ_TK_EOF;
        p->cur.line = p->lx.line;
        p->cur.col = p->lx.col;
    }
}

static void pskip_nl(P *p) {
    while (!p->failed && p->cur.kind == WVZ_TK_NEWLINE) padv(p);
}

static bool tok_is(const WvzTok *t, const char *kw) {
    return t->kind == WVZ_TK_IDENT &&
           strlen(kw) == (size_t)t->len &&
           memcmp(t->start, kw, (size_t)t->len) == 0;
}

static char *tok_dup(const WvzTok *t) {
    char *s = xmalloc((size_t)t->len + 1);
    memcpy(s, t->start, (size_t)t->len);
    s[t->len] = '\0';
    return s;
}

static void tok_desc(const WvzTok *t, char *buf, size_t n) {
    if (t->kind == WVZ_TK_IDENT)
        snprintf(buf, n, "'%.*s'", t->len, t->start);
    else if (t->kind == WVZ_TK_NUM)
        snprintf(buf, n, "number '%g'", (double)t->num);
    else
        snprintf(buf, n, "%s", wvz__tok_name(t->kind));
}

/* Describe the current lookahead token into p's scratch buffer. The result is
 * valid until the next cur_desc() call, which is always immediately consumed by
 * the surrounding perrf() — letting "..., got %s" sites drop the local d[64]. */
static const char *cur_desc(P *p) {
    tok_desc(&p->cur, p->descbuf, sizeof p->descbuf);
    return p->descbuf;
}

/* Steal the malloc'd payload of the current WVZ_TK_STRING token. */
static char *steal_str(P *p) {
    char *s = p->cur.str;
    p->cur.str = NULL;
    return s;
}

/* ---------------- expressions (docs §3 grammar) ---------------- */

static WvzExpr *parse_expr(P *p);

static WvzExpr *expr_new(WvzExprKind kind, int line, int col) {
    WvzExpr *e = xmalloc(sizeof *e);
    e->kind = kind;
    e->line = line;
    e->col = col;
    return e;
}

static void expr_free(WvzExpr *e) {
    if (!e) return;
    switch (e->kind) {
    case WVZ_EX_NUM:
        break;
    case WVZ_EX_IDENT:
        free(e->ident);
        break;
    case WVZ_EX_CALL:
        free(e->call.name);
        for (int i = 0; i < e->call.n_args; i++) expr_free(e->call.args[i]);
        free(e->call.args);
        break;
    case WVZ_EX_UNOP:
    case WVZ_EX_BINOP:
        expr_free(e->bin.l);
        expr_free(e->bin.r);
        break;
    case WVZ_EX_TERNARY:
        expr_free(e->ter.cond);
        expr_free(e->ter.a);
        expr_free(e->ter.b);
        break;
    }
    free(e);
}

/* primary := number | ident | ident "(" [expr ("," expr)*] ")" | "(" expr ")" */
static WvzExpr *parse_primary(P *p) {
    if (p->failed) return NULL;
    int line = p->cur.line, col = p->cur.col;

    if (p->cur.kind == WVZ_TK_NUM) {
        WvzExpr *e = expr_new(WVZ_EX_NUM, line, col);
        e->num = p->cur.num;
        padv(p);
        return e;
    }
    if (p->cur.kind == WVZ_TK_IDENT) {
        char *name = tok_dup(&p->cur);
        padv(p);
        if (p->cur.kind != WVZ_TK_LPAREN) {
            WvzExpr *e = expr_new(WVZ_EX_IDENT, line, col);
            e->ident = name;
            return e;
        }
        padv(p);                                    /* '(' */
        WvzExpr **args = NULL;
        int n_args = 0;
        bool ok = true;
        if (p->cur.kind != WVZ_TK_RPAREN) {
            for (;;) {
                WvzExpr *a = parse_expr(p);
                if (!a) { ok = false; break; }
                args = xrealloc(args, sizeof *args * (size_t)(n_args + 1));
                args[n_args++] = a;
                if (p->cur.kind == WVZ_TK_COMMA) { padv(p); continue; }
                break;
            }
        }
        if (ok && p->cur.kind != WVZ_TK_RPAREN) {
            perrf(p, p->cur.line, p->cur.col,
                  "expected ')' to close the call to '%s', got %s", name, cur_desc(p));
            ok = false;
        }
        if (!ok) {
            for (int i = 0; i < n_args; i++) expr_free(args[i]);
            free(args);
            free(name);
            return NULL;
        }
        padv(p);                                    /* ')' */
        WvzExpr *e = expr_new(WVZ_EX_CALL, line, col);
        e->call.name = name;
        e->call.args = args;
        e->call.n_args = n_args;
        e->call.state_slot = -1;
        return e;
    }
    if (p->cur.kind == WVZ_TK_LPAREN) {
        padv(p);
        WvzExpr *e = parse_expr(p);
        if (!e) return NULL;
        if (p->cur.kind != WVZ_TK_RPAREN) {
            perrf(p, p->cur.line, p->cur.col, "expected ')', got %s", cur_desc(p));
            expr_free(e);
            return NULL;
        }
        padv(p);
        return e;
    }
    perrf(p, line, col, "expected an expression, got %s", cur_desc(p));
    return NULL;
}

/* unary := ("-" | "!") unary | postfix */
static WvzExpr *parse_unary(P *p) {
    if (p->failed) return NULL;
    if (p->cur.kind == WVZ_TK_MINUS || p->cur.kind == WVZ_TK_BANG) {
        WvzOp op = p->cur.kind == WVZ_TK_MINUS ? WVZ_OP_NEG : WVZ_OP_NOT;
        int line = p->cur.line, col = p->cur.col;
        padv(p);
        WvzExpr *l = parse_unary(p);
        if (!l) return NULL;
        WvzExpr *e = expr_new(WVZ_EX_UNOP, line, col);
        e->bin.op = op;
        e->bin.l = l;
        e->bin.r = NULL;
        return e;
    }
    return parse_primary(p);
}

/* Left-associative binary level: sub ( <op> sub )* */
static WvzExpr *parse_binlevel(P *p, WvzExpr *(*sub)(P *),
                               const WvzTokKind *toks, const WvzOp *ops, int n) {
    WvzExpr *l = sub(p);
    if (!l) return NULL;
    for (;;) {
        int idx = -1;
        for (int i = 0; i < n; i++)
            if (p->cur.kind == toks[i]) { idx = i; break; }
        if (idx < 0) return l;
        int line = p->cur.line, col = p->cur.col;
        padv(p);
        WvzExpr *r = sub(p);
        if (!r) { expr_free(l); return NULL; }
        WvzExpr *e = expr_new(WVZ_EX_BINOP, line, col);
        e->bin.op = ops[idx];
        e->bin.l = l;
        e->bin.r = r;
        l = e;
    }
}

static WvzExpr *parse_mul(P *p) {
    static const WvzTokKind t[] = { WVZ_TK_STAR, WVZ_TK_SLASH, WVZ_TK_PERCENT };
    static const WvzOp o[] = { WVZ_OP_MUL, WVZ_OP_DIV, WVZ_OP_MOD };
    return parse_binlevel(p, parse_unary, t, o, 3);
}

static WvzExpr *parse_add(P *p) {
    static const WvzTokKind t[] = { WVZ_TK_PLUS, WVZ_TK_MINUS };
    static const WvzOp o[] = { WVZ_OP_ADD, WVZ_OP_SUB };
    return parse_binlevel(p, parse_mul, t, o, 2);
}

static WvzExpr *parse_cmp(P *p) {
    static const WvzTokKind t[] = {
        WVZ_TK_LT, WVZ_TK_GT, WVZ_TK_LE, WVZ_TK_GE, WVZ_TK_EQ, WVZ_TK_NE,
    };
    static const WvzOp o[] = {
        WVZ_OP_LT, WVZ_OP_GT, WVZ_OP_LE, WVZ_OP_GE, WVZ_OP_EQ, WVZ_OP_NE,
    };
    return parse_binlevel(p, parse_add, t, o, 6);
}

static WvzExpr *parse_and(P *p) {
    static const WvzTokKind t[] = { WVZ_TK_ANDAND };
    static const WvzOp o[] = { WVZ_OP_AND };
    return parse_binlevel(p, parse_cmp, t, o, 1);
}

static WvzExpr *parse_or(P *p) {
    static const WvzTokKind t[] = { WVZ_TK_OROR };
    static const WvzOp o[] = { WVZ_OP_OR };
    return parse_binlevel(p, parse_and, t, o, 1);
}

/* expr := or ( "?" expr ":" expr )? */
static WvzExpr *parse_expr(P *p) {
    WvzExpr *cond = parse_or(p);
    if (!cond) return NULL;
    if (p->cur.kind != WVZ_TK_QUESTION) return cond;
    int line = p->cur.line, col = p->cur.col;
    padv(p);
    WvzExpr *a = parse_expr(p);
    if (!a) { expr_free(cond); return NULL; }
    if (p->cur.kind != WVZ_TK_COLON) {
        perrf(p, p->cur.line, p->cur.col, "expected ':' in '?:' expression, got %s", cur_desc(p));
        expr_free(cond);
        expr_free(a);
        return NULL;
    }
    padv(p);
    WvzExpr *b = parse_expr(p);
    if (!b) { expr_free(cond); expr_free(a); return NULL; }
    WvzExpr *e = expr_new(WVZ_EX_TERNARY, line, col);
    e->ter.cond = cond;
    e->ter.a = a;
    e->ter.b = b;
    return e;
}

/* ---------------- name checks ---------------- */

/* Builtin audio features + "self" may never be redeclared. The constants
 * pi/tau/e are resolved (and may be shadow-checked) by sigrt, not here.
 * NOTE: this list must stay in lock-step with sigrt's FEATURE_NAMES (a new
 * builtin added there would otherwise stay a legal user identifier here). */
static const char *const wvz_reserved[] = {
    "time", "dt", "frame", "rms", "peak", "loud", "sub", "bass", "lowmid",
    "mid", "highmid", "presence", "air", "flux", "bassflux", "onset",
    "beat", "beatcount", "bpm", "gain", "self",
};

/* params + signals + buffers live in one uniform namespace. */
static bool uniform_name_ok(P *p, const char *name, int line, int col) {
    for (size_t i = 0; i < sizeof wvz_reserved / sizeof *wvz_reserved; i++) {
        if (strcmp(name, wvz_reserved[i]) == 0) {
            perrf(p, line, col, "'%s' is a reserved name and cannot be redeclared", name);
            return false;
        }
    }
    const WvzPreset *ps = p->ps;
    for (int i = 0; i < ps->n_params; i++)
        if (strcmp(name, ps->params[i].name) == 0) {
            perrf(p, line, col, "name '%s' is already defined as a param", name);
            return false;
        }
    for (int i = 0; i < ps->n_signals; i++)
        if (strcmp(name, ps->signals[i].name) == 0) {
            perrf(p, line, col, "name '%s' is already defined as a signal", name);
            return false;
        }
    for (int i = 0; i < ps->n_buffers; i++)
        if (strcmp(name, ps->buffers[i].name) == 0) {
            perrf(p, line, col, "name '%s' is already defined as a buffer", name);
            return false;
        }
    return true;
}

static bool item_name_ok(P *p, const char *name, int line, int col) {
    if (strcmp(name, "image") == 0) {
        perrf(p, line, col, "'image' is reserved for the image block");
        return false;
    }
    for (int i = 0; i < p->ps->n_items; i++) {
        const WvzItem *it = &p->ps->items[i];
        const char *n = it->kind == WVZ_ITEM_PASS ? it->pass.name : it->particles.name;
        if (strcmp(name, n) == 0) {
            perrf(p, line, col, "a pass or particles system named '%s' already exists", name);
            return false;
        }
    }
    return true;
}

/* ---------------- field value helpers ---------------- */

/* [-] NUMBER (unary minus folded into the value) */
static bool parse_signed_num(P *p, const char *field, float *out) {
    if (p->failed) return false;
    bool neg = false;
    if (p->cur.kind == WVZ_TK_MINUS) { neg = true; padv(p); }
    if (p->cur.kind != WVZ_TK_NUM) {
        perrf(p, p->cur.line, p->cur.col, "expected a number for %s, got %s", field, cur_desc(p));
        return false;
    }
    *out = neg ? -p->cur.num : p->cur.num;
    padv(p);
    return true;
}

static bool parse_pos_int(P *p, const char *field, int *out) {
    int vline = p->cur.line, vcol = p->cur.col;
    float v;
    if (!parse_signed_num(p, field, &v)) return false;
    /* WVZ_FLOAT_INT_MAX (2^24) bounds the range where (float)(int)v != v below
     * reliably detects a non-integer. */
    bool ok = v >= 1.0f && v <= WVZ_FLOAT_INT_MAX;
    if (ok && (float)(int)v != v) ok = false;
    if (!ok) {
        perrf(p, vline, vcol, "%s must be a positive integer", field);
        return false;
    }
    *out = (int)v;
    return true;
}

static int parse_enum(P *p, const char *field, const char *const *names, int n,
                      const char *expected) {
    if (p->failed) return -1;
    if (p->cur.kind == WVZ_TK_IDENT) {
        for (int i = 0; i < n; i++)
            if (tok_is(&p->cur, names[i])) { padv(p); return i; }
        perrf(p, p->cur.line, p->cur.col, "invalid %s '%.*s' (expected %s)",
              field, p->cur.len, p->cur.start, expected);
        return -1;
    }
    perrf(p, p->cur.line, p->cur.col, "expected %s for '%s', got %s", expected, field, cur_desc(p));
    return -1;
}

/* Reject a field that was already set. `seen` is the slot's set-flag (a bool
 * flag, or `ptr != NULL` for pointer-valued fields); reports at the key token. */
static bool dup_field(P *p, bool seen, const WvzTok *key) {
    if (!seen) return false;
    perrf(p, key->line, key->col, "duplicate field '%.*s'", key->len, key->start);
    return true;
}

/* In a field loop: cur is the key ident. Saves the key token, consumes it,
 * and checks the ':' (which is left as the lookahead so raw-mode fields can
 * read the rest of the line directly from the lexer). */
static bool parse_field_key(P *p, WvzTok *key) {
    *key = p->cur;                              /* ident slice into src: stays valid */
    padv(p);
    if (p->failed) return false;
    if (p->cur.kind != WVZ_TK_COLON) {
        perrf(p, p->cur.line, p->cur.col, "expected ':' after field '%.*s', got %s",
              key->len, key->start, cur_desc(p));
        return false;
    }
    return true;
}

/* Read a raw GLSL value while the lookahead is the field's ':'. */
static char *parse_raw_value(P *p, int *code_line) {
    if (p->failed) return NULL;
    char *raw = wvz__lex_raw_value(&p->lx, code_line, p->err);
    if (!raw) { p->failed = true; return NULL; }
    padv(p);                                    /* drop the stale ':' lookahead */
    if (p->failed) { free(raw); return NULL; }
    return raw;
}

/* ---------------- declaration storage ---------------- */

/* Grow *arr from `n` to `n+1` elements and return the zeroed new last slot.
 * Single-sources the realloc-size arithmetic and the (load-bearing, since
 * xrealloc does not zero on grow) memset of the fresh element. */
static void *grow1(void *arr, int n, size_t elem) {
    void **slot = arr;
    *slot = xrealloc(*slot, elem * (size_t)(n + 1));
    void *last = (char *)*slot + elem * (size_t)n;
    memset(last, 0, elem);
    return last;
}

static WvzItem *push_item(P *p, WvzItemKind kind, ItemAux **aux_out) {
    WvzPreset *ps = p->ps;
    WvzItem *it = grow1(&ps->items, ps->n_items, sizeof *ps->items);
    ItemAux *ax = grow1(&p->aux, ps->n_items, sizeof *p->aux);
    ps->n_items++;
    it->kind = kind;
    *aux_out = ax;
    return it;
}

/* Shared opener for the five named declarations: require an IDENT name,
 * dup it, advance past it, then run the namespace-uniqueness check. Returns
 * the malloc'd name, or NULL (already freed / error reported) on failure.
 * `what` is the noun in "expected a <what> name". */
static char *parse_decl_name(P *p, const char *what,
                             bool (*name_ok)(P *, const char *, int, int)) {
    if (p->cur.kind != WVZ_TK_IDENT) {
        perrf(p, p->cur.line, p->cur.col, "expected a %s name, got %s", what, cur_desc(p));
        return NULL;
    }
    int nl = p->cur.line, nc = p->cur.col;
    char *name = tok_dup(&p->cur);
    padv(p);
    if (!name_ok(p, name, nl, nc)) { free(name); return NULL; }
    return name;
}

static void pass_add_input(WvzPass *pa, ItemAux *ax, char *name, int line, int col) {
    int n = pa->n_inputs;
    *(char **)grow1(&pa->inputs, n, sizeof *pa->inputs) = name;
    *(int *)grow1(&ax->in_line, n, sizeof *ax->in_line) = line;
    *(int *)grow1(&ax->in_col, n, sizeof *ax->in_col) = col;
    pa->n_inputs = n + 1;
}

/* ---------------- meta ---------------- */

static void parse_meta(P *p) {
    if (p->cur.kind != WVZ_TK_LBRACE) {
        perrf(p, p->cur.line, p->cur.col, "expected '{' after 'meta', got %s", cur_desc(p));
        return;
    }
    padv(p);
    for (;;) {
        pskip_nl(p);
        if (p->failed) return;
        if (p->cur.kind == WVZ_TK_RBRACE) { padv(p); return; }
        if (p->cur.kind != WVZ_TK_IDENT) {
            perrf(p, p->cur.line, p->cur.col, "expected a field name or '}' in meta, got %s",
                  cur_desc(p));
            return;
        }
        WvzTok key;
        if (!parse_field_key(p, &key)) return;
        padv(p);                                /* consume ':' */
        char **slot = NULL;
        if (tok_is(&key, "name")) slot = &p->ps->name;
        else if (tok_is(&key, "author")) slot = &p->ps->author;
        else if (tok_is(&key, "description")) slot = &p->ps->description;
        if (!slot) {
            perrf(p, key.line, key.col,
                  "unknown field '%.*s' in meta (expected name, author or description)",
                  key.len, key.start);
            return;
        }
        if (dup_field(p, *slot != NULL, &key)) return;
        if (p->failed) return;
        if (p->cur.kind != WVZ_TK_STRING) {
            perrf(p, p->cur.line, p->cur.col, "expected a string value for '%.*s', got %s",
                  key.len, key.start, cur_desc(p));
            return;
        }
        *slot = steal_str(p);
        padv(p);
    }
}

/* ---------------- param / signal ---------------- */

static void parse_param(P *p, int kw_line, int kw_col) {
    char *name = parse_decl_name(p, "param", uniform_name_ok);
    if (!name) return;
    if (p->failed || p->cur.kind != WVZ_TK_ASSIGN) {
        perrf(p, p->cur.line, p->cur.col, "expected '=' after the param name, got %s", cur_desc(p));
        free(name);
        return;
    }
    padv(p);

    WvzPreset *ps = p->ps;
    WvzParam *pa = grow1(&ps->params, ps->n_params, sizeof *ps->params);
    ps->n_params++;
    pa->name = name;
    pa->line = kw_line;

    if (!parse_signed_num(p, "the param value", &pa->value)) return;
    while (tok_is(&p->cur, "min") || tok_is(&p->cur, "max")) {
        bool is_min = tok_is(&p->cur, "min");
        int bl = p->cur.line, bc = p->cur.col;
        padv(p);
        float v;
        if (!parse_signed_num(p, is_min ? "'min'" : "'max'", &v)) return;
        if (is_min) {
            if (pa->has_min) { perrf(p, bl, bc, "duplicate 'min'"); return; }
            pa->has_min = true;
            pa->min = v;
        } else {
            if (pa->has_max) { perrf(p, bl, bc, "duplicate 'max'"); return; }
            pa->has_max = true;
            pa->max = v;
        }
    }
    if (pa->has_min && pa->has_max && pa->min > pa->max) {
        perrf(p, kw_line, kw_col, "param '%s': min (%g) is greater than max (%g)",
              pa->name, (double)pa->min, (double)pa->max);
        return;
    }
    if (!p->failed && p->cur.kind != WVZ_TK_NEWLINE && p->cur.kind != WVZ_TK_EOF) {
        perrf(p, p->cur.line, p->cur.col,
              "expected end of line after the param declaration, got %s", cur_desc(p));
    }
}

static void parse_signal(P *p, int kw_line) {
    char *name = parse_decl_name(p, "signal", uniform_name_ok);
    if (!name) return;
    if (p->failed || p->cur.kind != WVZ_TK_ASSIGN) {
        perrf(p, p->cur.line, p->cur.col, "expected '=' after the signal name, got %s", cur_desc(p));
        free(name);
        return;
    }
    padv(p);

    WvzPreset *ps = p->ps;
    WvzSignal *sg = grow1(&ps->signals, ps->n_signals, sizeof *ps->signals);
    ps->n_signals++;
    sg->name = name;
    sg->line = kw_line;
    sg->expr = parse_expr(p);
    if (!sg->expr) return;
    if (p->cur.kind != WVZ_TK_NEWLINE && p->cur.kind != WVZ_TK_EOF) {
        perrf(p, p->cur.line, p->cur.col,
              "expected end of line after the signal expression, got %s", cur_desc(p));
    }
}

/* ---------------- buffer ---------------- */

static void parse_buffer(P *p, int kw_line) {
    char *name = parse_decl_name(p, "buffer", uniform_name_ok);
    if (!name) return;

    WvzPreset *ps = p->ps;
    WvzBuffer *b = grow1(&ps->buffers, ps->n_buffers, sizeof *ps->buffers);
    ps->n_buffers++;
    b->name = name;
    b->scale = 1.0f;
    b->format = WVZ_FMT_RGBA16F;
    b->filter = WVZ_FILTER_LINEAR;
    b->wrap = WVZ_WRAP_CLAMP;
    b->line = kw_line;

    if (p->failed) return;
    if (p->cur.kind != WVZ_TK_LBRACE) {
        perrf(p, p->cur.line, p->cur.col, "expected '{' after the buffer name, got %s", cur_desc(p));
        return;
    }
    padv(p);

    bool seen_scale = false, seen_w = false, seen_h = false;
    bool seen_format = false, seen_filter = false, seen_wrap = false, seen_persistent = false;
    int wline = 0, wcol = 0, hline = 0, hcol = 0;

    for (;;) {
        pskip_nl(p);
        if (p->failed) return;
        if (p->cur.kind == WVZ_TK_RBRACE) { padv(p); break; }
        if (p->cur.kind != WVZ_TK_IDENT) {
            perrf(p, p->cur.line, p->cur.col,
                  "expected a field name or '}' in buffer '%s', got %s", b->name, cur_desc(p));
            return;
        }
        WvzTok key;
        if (!parse_field_key(p, &key)) return;
        padv(p);                                /* consume ':' */

        if (tok_is(&key, "scale")) {
            if (dup_field(p, seen_scale, &key)) return;
            seen_scale = true;
            int vline = p->cur.line, vcol = p->cur.col;
            if (!parse_signed_num(p, "'scale'", &b->scale)) return;
            if (b->scale <= 0.0f) { perrf(p, vline, vcol, "'scale' must be > 0"); return; }
        } else if (tok_is(&key, "width")) {
            if (dup_field(p, seen_w, &key)) return;
            seen_w = true;
            wline = key.line;
            wcol = key.col;
            if (!parse_pos_int(p, "'width'", &b->width)) return;
        } else if (tok_is(&key, "height")) {
            if (dup_field(p, seen_h, &key)) return;
            seen_h = true;
            hline = key.line;
            hcol = key.col;
            if (!parse_pos_int(p, "'height'", &b->height)) return;
        } else if (tok_is(&key, "format")) {
            if (dup_field(p, seen_format, &key)) return;
            seen_format = true;
            static const char *const names[] = { "rgba8", "rgba16f", "rgba32f" };
            int v = parse_enum(p, "format", names, 3, "rgba8, rgba16f or rgba32f");
            if (v < 0) return;
            b->format = (WvzFormat)v;
        } else if (tok_is(&key, "filter")) {
            if (dup_field(p, seen_filter, &key)) return;
            seen_filter = true;
            static const char *const names[] = { "linear", "nearest" };
            int v = parse_enum(p, "filter", names, 2, "linear or nearest");
            if (v < 0) return;
            b->filter = (WvzFilter)v;
        } else if (tok_is(&key, "wrap")) {
            if (dup_field(p, seen_wrap, &key)) return;
            seen_wrap = true;
            static const char *const names[] = { "clamp", "repeat", "mirror" };
            int v = parse_enum(p, "wrap", names, 3, "clamp, repeat or mirror");
            if (v < 0) return;
            b->wrap = (WvzWrap)v;
        } else if (tok_is(&key, "persistent")) {
            if (dup_field(p, seen_persistent, &key)) return;
            seen_persistent = true;
            static const char *const names[] = { "false", "true" };
            int v = parse_enum(p, "persistent", names, 2, "true or false");
            if (v < 0) return;
            b->persistent = v == 1;
        } else {
            perrf(p, key.line, key.col,
                  "unknown field '%.*s' in buffer '%s' (expected scale, width, height, "
                  "format, filter, wrap or persistent)", key.len, key.start, b->name);
            return;
        }
    }
    if (seen_w != seen_h) {
        if (seen_w) perrf(p, wline, wcol, "'width' requires 'height' as well");
        else perrf(p, hline, hcol, "'height' requires 'width' as well");
    }
}

/* ---------------- pass / image ---------------- */

static void parse_pass_fields(P *p, WvzPass *pa, ItemAux *ax, bool is_image,
                              int kw_line, int kw_col) {
    bool seen_blend = false, seen_inputs = false;
    for (;;) {
        pskip_nl(p);
        if (p->failed) return;
        if (p->cur.kind == WVZ_TK_RBRACE) { padv(p); break; }
        if (p->cur.kind != WVZ_TK_IDENT) {
            perrf(p, p->cur.line, p->cur.col, "expected a field name or '}' in %s, got %s",
                  is_image ? "the image block" : "the pass", cur_desc(p));
            return;
        }
        WvzTok key;
        if (!parse_field_key(p, &key)) return;

        if (tok_is(&key, "shader")) {
            if (dup_field(p, pa->code != NULL, &key)) return;
            pa->code = parse_raw_value(p, &pa->code_line);
            if (!pa->code) return;
            continue;
        }
        padv(p);                                /* consume ':' for token-valued fields */
        if (tok_is(&key, "target")) {
            if (is_image) {
                perrf(p, key.line, key.col,
                      "the image block has no 'target' (it always renders to the screen)");
                return;
            }
            if (dup_field(p, pa->target != NULL, &key)) return;
            if (p->failed) return;
            if (p->cur.kind != WVZ_TK_IDENT) {
                perrf(p, p->cur.line, p->cur.col,
                      "expected a buffer name for 'target', got %s", cur_desc(p));
                return;
            }
            ax->tgt_line = p->cur.line;
            ax->tgt_col = p->cur.col;
            pa->target = tok_dup(&p->cur);
            padv(p);
        } else if (tok_is(&key, "blend")) {
            if (dup_field(p, seen_blend, &key)) return;
            seen_blend = true;
            static const char *const names[] = { "none", "alpha", "add", "multiply", "screen" };
            int v = parse_enum(p, "blend", names, 5, "none, alpha, add, multiply or screen");
            if (v < 0) return;
            pa->blend = (WvzBlend)v;
        } else if (tok_is(&key, "inputs")) {
            if (dup_field(p, seen_inputs, &key)) return;
            seen_inputs = true;
            for (;;) {
                if (p->failed) return;
                if (p->cur.kind != WVZ_TK_IDENT) {
                    perrf(p, p->cur.line, p->cur.col,
                          "expected a buffer name (or 'self') in 'inputs', got %s", cur_desc(p));
                    return;
                }
                int il = p->cur.line, ic = p->cur.col;
                char *in = tok_dup(&p->cur);
                padv(p);
                pass_add_input(pa, ax, in, il, ic);
                if (p->cur.kind == WVZ_TK_COMMA) { padv(p); continue; }
                break;
            }
        } else if (is_image) {
            perrf(p, key.line, key.col,
                  "unknown field '%.*s' in image (expected blend, inputs or shader)",
                  key.len, key.start);
            return;
        } else {
            perrf(p, key.line, key.col,
                  "unknown field '%.*s' in pass '%s' (expected target, blend, inputs or shader)",
                  key.len, key.start, pa->name);
            return;
        }
    }
    if (p->failed) return;
    if (!is_image && !pa->target) {
        perrf(p, kw_line, kw_col, "pass '%s' is missing required field 'target'", pa->name);
        return;
    }
    if (!pa->code) {
        if (is_image)
            perrf(p, kw_line, kw_col, "the image block is missing required field 'shader'");
        else
            perrf(p, kw_line, kw_col, "pass '%s' is missing required field 'shader'", pa->name);
    }
}

/* Common tail of pass/image: require '{' (with the caller's own message),
 * then parse the shared field block. `lbrace_err` is the full text before
 * ", got %s" for the '{' diagnostic. */
static void parse_pass_body(P *p, WvzItem *it, ItemAux *ax, bool is_image,
                            int kw_line, int kw_col, const char *lbrace_err) {
    if (p->failed) return;
    if (p->cur.kind != WVZ_TK_LBRACE) {
        perrf(p, p->cur.line, p->cur.col, "%s, got %s", lbrace_err, cur_desc(p));
        return;
    }
    padv(p);
    parse_pass_fields(p, &it->pass, ax, is_image, kw_line, kw_col);
}

static void parse_pass(P *p, int kw_line, int kw_col) {
    char *name = parse_decl_name(p, "pass", item_name_ok);
    if (!name) return;

    ItemAux *ax = NULL;
    WvzItem *it = push_item(p, WVZ_ITEM_PASS, &ax);
    it->pass.name = name;
    it->pass.blend = WVZ_BLEND_NONE;
    it->pass.line = kw_line;

    parse_pass_body(p, it, ax, false, kw_line, kw_col, "expected '{' after the pass name");
}

static void parse_image(P *p, int kw_line, int kw_col) {
    if (p->image_index >= 0) {
        perrf(p, kw_line, kw_col, "duplicate 'image' block (first one is at line %d)",
              p->ps->items[p->image_index].pass.line);
        return;
    }
    ItemAux *ax = NULL;
    WvzItem *it = push_item(p, WVZ_ITEM_PASS, &ax);
    it->pass.name = xstrdup("image");
    it->pass.target = NULL;                     /* NULL target = the screen */
    it->pass.blend = WVZ_BLEND_NONE;
    it->pass.line = kw_line;
    p->image_index = p->ps->n_items - 1;

    parse_pass_body(p, it, ax, true, kw_line, kw_col, "expected '{' after 'image'");
}

/* ---------------- particles ---------------- */

static void parse_particles(P *p, int kw_line, int kw_col) {
    char *name = parse_decl_name(p, "particles", item_name_ok);
    if (!name) return;

    ItemAux *ax = NULL;
    WvzItem *it = push_item(p, WVZ_ITEM_PARTICLES, &ax);
    WvzParticles *pt = &it->particles;
    pt->name = name;
    pt->blend = WVZ_BLEND_ADD;
    pt->shape = WVZ_SHAPE_GLOW;
    pt->line = kw_line;

    if (p->failed) return;
    if (p->cur.kind != WVZ_TK_LBRACE) {
        perrf(p, p->cur.line, p->cur.col, "expected '{' after the particles name, got %s",
              cur_desc(p));
        return;
    }
    padv(p);

    bool seen_count = false, seen_blend = false, seen_shape = false;
    for (;;) {
        pskip_nl(p);
        if (p->failed) return;
        if (p->cur.kind == WVZ_TK_RBRACE) { padv(p); break; }
        if (p->cur.kind != WVZ_TK_IDENT) {
            perrf(p, p->cur.line, p->cur.col,
                  "expected a field name or '}' in particles '%s', got %s", pt->name, cur_desc(p));
            return;
        }
        WvzTok key;
        if (!parse_field_key(p, &key)) return;

        /* raw GLSL snippet fields read the rest of the line (or """...""") */
        char **slot = NULL;
        if (tok_is(&key, "life")) slot = &pt->life;
        else if (tok_is(&key, "pos")) slot = &pt->pos;
        else if (tok_is(&key, "vel")) slot = &pt->vel;
        else if (tok_is(&key, "acc")) slot = &pt->acc;
        else if (tok_is(&key, "drag")) slot = &pt->drag;
        else if (tok_is(&key, "size")) slot = &pt->size;
        else if (tok_is(&key, "color")) slot = &pt->color;
        if (slot) {
            if (dup_field(p, *slot != NULL, &key)) return;
            *slot = parse_raw_value(p, NULL);   /* particles snippets discard the code line */
            if (!*slot) return;
            continue;
        }

        padv(p);                                /* consume ':' for token-valued fields */
        if (tok_is(&key, "count")) {
            if (dup_field(p, seen_count, &key)) return;
            seen_count = true;
            if (!parse_pos_int(p, "'count'", &pt->count)) return;
        } else if (tok_is(&key, "target")) {
            if (dup_field(p, pt->target != NULL, &key)) return;
            if (p->failed) return;
            if (p->cur.kind != WVZ_TK_IDENT) {
                perrf(p, p->cur.line, p->cur.col,
                      "expected a buffer name for 'target', got %s", cur_desc(p));
                return;
            }
            ax->tgt_line = p->cur.line;
            ax->tgt_col = p->cur.col;
            pt->target = tok_dup(&p->cur);
            padv(p);
        } else if (tok_is(&key, "blend")) {
            if (dup_field(p, seen_blend, &key)) return;
            seen_blend = true;
            if (p->failed) return;
            /* hand-rolled (not parse_enum): the error names "particles" and the
             * valid set is a subset of WvzBlend, so wording stays bespoke. */
            if (tok_is(&p->cur, "add")) { pt->blend = WVZ_BLEND_ADD; padv(p); }
            else if (tok_is(&p->cur, "alpha")) { pt->blend = WVZ_BLEND_ALPHA; padv(p); }
            else if (p->cur.kind == WVZ_TK_IDENT) {
                perrf(p, p->cur.line, p->cur.col,
                      "invalid blend '%.*s' for particles (expected add or alpha)",
                      p->cur.len, p->cur.start);
                return;
            } else {
                perrf(p, p->cur.line, p->cur.col, "expected add or alpha for 'blend', got %s",
                      cur_desc(p));
                return;
            }
        } else if (tok_is(&key, "shape")) {
            if (dup_field(p, seen_shape, &key)) return;
            seen_shape = true;
            static const char *const names[] = { "glow", "circle", "spark", "streak", "rect" };
            int v = parse_enum(p, "shape", names, 5, "glow, circle, spark, streak or rect");
            if (v < 0) return;
            pt->shape = (WvzShape)v;
        } else if (tok_is(&key, "spawn")) {
            if (dup_field(p, pt->spawn != NULL, &key)) return;
            pt->spawn = parse_expr(p);
            if (!pt->spawn) return;
        } else {
            perrf(p, key.line, key.col,
                  "unknown field '%.*s' in particles '%s' (expected count, target, blend, "
                  "shape, spawn, life, pos, vel, acc, drag, size or color)",
                  key.len, key.start, pt->name);
            return;
        }
    }
    if (p->failed) return;
    if (!seen_count)
        perrf(p, kw_line, kw_col, "particles '%s' is missing required field 'count'", pt->name);
    else if (!pt->target)
        perrf(p, kw_line, kw_col, "particles '%s' is missing required field 'target'", pt->name);
    else if (!pt->spawn)
        perrf(p, kw_line, kw_col, "particles '%s' is missing required field 'spawn'", pt->name);
}

/* ---------------- post-parse validation ---------------- */

static void validate_items(P *p) {
    WvzPreset *ps = p->ps;
    for (int i = 0; i < ps->n_items && !p->failed; i++) {
        WvzItem *it = &ps->items[i];
        const ItemAux *ax = &p->aux[i];

        if (it->kind == WVZ_ITEM_PARTICLES) {
            if (!wvz_find_buffer(ps, it->particles.target))
                perrf(p, ax->tgt_line, ax->tgt_col, "unknown target buffer '%s'",
                      it->particles.target);
            continue;
        }

        WvzPass *pa = &it->pass;
        bool is_image = pa->target == NULL;
        WvzBuffer *tgt = NULL;
        if (!is_image) {
            tgt = wvz_find_buffer(ps, pa->target);
            if (!tgt) {
                perrf(p, ax->tgt_line, ax->tgt_col, "unknown target buffer '%s'", pa->target);
                return;
            }
        }
        for (int j = 0; j < pa->n_inputs && !p->failed; j++) {
            const char *in = pa->inputs[j];
            int il = ax->in_line[j], ic = ax->in_col[j];
            for (int k = 0; k < j; k++) {       /* reject a buffer listed twice in inputs */
                if (strcmp(in, pa->inputs[k]) == 0) {
                    perrf(p, il, ic, "duplicate input '%s'", in);
                    break;
                }
            }
            if (p->failed) break;
            if (strcmp(in, "self") == 0) {
                if (is_image)
                    perrf(p, il, ic, "'self' is not a valid input for the image block");
                else if (!tgt->persistent)
                    perrf(p, il, ic, "input 'self' requires the target buffer '%s' to be "
                          "persistent (set persistent: true)", pa->target);
            } else if (!is_image && strcmp(in, pa->target) == 0) {
                perrf(p, il, ic, "input '%s' is this pass's own target; use 'self' to read "
                      "its previous-frame contents", in);
            } else if (!wvz_find_buffer(ps, in)) {
                perrf(p, il, ic, "unknown input buffer '%s'", in);
            }
        }
    }
}

/* ---------------- top level ---------------- */

static void free_aux(P *p) {
    for (int i = 0; i < p->ps->n_items; i++) {
        free(p->aux[i].in_line);
        free(p->aux[i].in_col);
    }
    free(p->aux);
    p->aux = NULL;
}

static WvzPreset *do_parse(const char *src, const char *path, char **err) {
    P p;
    memset(&p, 0, sizeof p);
    p.path = path;
    p.err = err;
    p.image_index = -1;
    p.ps = xmalloc(sizeof *p.ps);
    p.ps->src_path = xstrdup(path);
    wvz__lex_init(&p.lx, src, path);
    padv(&p);                                   /* load the first token */

    while (!p.failed) {
        pskip_nl(&p);
        if (p.failed || p.cur.kind == WVZ_TK_EOF) break;
        if (p.cur.kind != WVZ_TK_IDENT) {
            perrf(&p, p.cur.line, p.cur.col,
                  "expected a declaration (meta, param, signal, buffer, pass, particles "
                  "or image), got %s", cur_desc(&p));
            break;
        }
        int kl = p.cur.line, kc = p.cur.col;
        if (tok_is(&p.cur, "meta")) { padv(&p); parse_meta(&p); }
        else if (tok_is(&p.cur, "param")) { padv(&p); parse_param(&p, kl, kc); }
        else if (tok_is(&p.cur, "signal")) { padv(&p); parse_signal(&p, kl); }
        else if (tok_is(&p.cur, "buffer")) { padv(&p); parse_buffer(&p, kl); }
        else if (tok_is(&p.cur, "pass")) { padv(&p); parse_pass(&p, kl, kc); }
        else if (tok_is(&p.cur, "particles")) { padv(&p); parse_particles(&p, kl, kc); }
        else if (tok_is(&p.cur, "image")) { padv(&p); parse_image(&p, kl, kc); }
        else {
            perrf(&p, kl, kc, "unknown declaration '%.*s' (expected meta, param, signal, "
                  "buffer, pass, particles or image)", p.cur.len, p.cur.start);
            break;
        }
    }

    if (!p.failed && p.image_index < 0)
        perrf(&p, p.cur.line, p.cur.col,
              "missing 'image' block (exactly one is required)");
    if (!p.failed)
        validate_items(&p);

    free(p.cur.str);
    free_aux(&p);
    if (p.failed) {
        wvz_preset_free(p.ps);
        return NULL;
    }

    /* Consumers rely on the image item being the last slot of items[] (lang.h).
     * If it was declared earlier, shift the items after it down by one and drop
     * it back in at the end, preserving the relative order of all the others. */
    int last = p.ps->n_items - 1;
    if (p.image_index != last) {
        WvzItem img = p.ps->items[p.image_index];
        memmove(&p.ps->items[p.image_index], &p.ps->items[p.image_index + 1],
                sizeof(WvzItem) * (size_t)(last - p.image_index));
        p.ps->items[last] = img;
    }
    return p.ps;
}

/* ---------------- public API ---------------- */

WvzPreset *wvz_parse_string(const char *src, const char *path_for_errors, char **err) {
    return do_parse(src, path_for_errors ? path_for_errors : "<preset>", err);
}

WvzPreset *wvz_parse_file(const char *path, char **err) {
    char *src = wvz_read_file(path, err);
    if (!src) return NULL;
    WvzPreset *p = do_parse(src, path, err);
    free(src);
    return p;
}

void wvz_preset_free(WvzPreset *p) {
    if (!p) return;
    free(p->name);
    free(p->author);
    free(p->description);
    for (int i = 0; i < p->n_params; i++) free(p->params[i].name);
    free(p->params);
    for (int i = 0; i < p->n_signals; i++) {
        free(p->signals[i].name);
        expr_free(p->signals[i].expr);
    }
    free(p->signals);
    for (int i = 0; i < p->n_buffers; i++) free(p->buffers[i].name);
    free(p->buffers);
    for (int i = 0; i < p->n_items; i++) {
        WvzItem *it = &p->items[i];
        if (it->kind == WVZ_ITEM_PASS) {
            free(it->pass.name);
            free(it->pass.target);
            for (int j = 0; j < it->pass.n_inputs; j++) free(it->pass.inputs[j]);
            free(it->pass.inputs);
            free(it->pass.code);
        } else {
            free(it->particles.name);
            free(it->particles.target);
            expr_free(it->particles.spawn);
            free(it->particles.life);
            free(it->particles.pos);
            free(it->particles.vel);
            free(it->particles.acc);
            free(it->particles.drag);
            free(it->particles.size);
            free(it->particles.color);
        }
    }
    free(p->items);
    free(p->src_path);
    free(p);
}

WvzBuffer *wvz_find_buffer(const WvzPreset *p, const char *name) {
    if (!p || !name) return NULL;
    for (int i = 0; i < p->n_buffers; i++)
        if (strcmp(p->buffers[i].name, name) == 0) return &p->buffers[i];
    return NULL;
}
