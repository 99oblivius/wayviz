/* wayviz — WVZ lexer: tokens, strings, and raw GLSL value mode.
 * See docs/LANGUAGE.md §1 and lang_internal.h for the contract. */
#include "lang_internal.h"
#include <ctype.h>

void wvz__lex_init(WvzLexer *lx, const char *src, const char *path) {
    lx->src = src;
    lx->pos = src;
    lx->path = path;
    lx->line = 1;
    lx->col = 1;
}

static int peekc(const WvzLexer *lx) {
    return (unsigned char)*lx->pos;
}

static void advc(WvzLexer *lx) {
    int c = (unsigned char)*lx->pos;
    if (!c) return;
    lx->pos++;
    if (c == '\n') {
        lx->line++;
        lx->col = 1;
    } else {
        lx->col++;
    }
}

#define WVZ_TRIPLE_LEN 3                                /* length of the """ fence */

static bool at_triple(const WvzLexer *lx) {
    return lx->pos[0] == '"' && lx->pos[1] == '"' && lx->pos[2] == '"';
}

static void advn(WvzLexer *lx, int n) {                 /* advance over n chars */
    while (n-- > 0) advc(lx);
}

static bool is_inline_space(int c) {                    /* horizontal space, not '\n' */
    return c == ' ' || c == '\t' || c == '\r';
}

/* Skip a '#' line comment: consume up to (but not including) the newline. */
static void skip_line_comment(WvzLexer *lx) {
    while (peekc(lx) && peekc(lx) != '\n') advc(lx);
}

/* Emit a one- or two-character operator: if the next char is `second`,
 * consume it and produce `two`, otherwise produce `one`. The leading
 * operator char is assumed already pending (not yet consumed). */
static bool two_char(WvzLexer *lx, char second, WvzTokKind two, WvzTokKind one, WvzTok *t) {
    advc(lx);
    if (peekc(lx) == second) { advc(lx); t->kind = two; }
    else                       t->kind = one;
    return true;
}

/* """...""": verbatim, no escapes. One leading newline after the opening
 * quotes is stripped (so `shader: """\n<code>` starts on the next line);
 * *content_line receives the line of the first content character. */
static char *lex_triple(WvzLexer *lx, int *content_line, char **err) {
    int qline = lx->line, qcol = lx->col;
    advn(lx, WVZ_TRIPLE_LEN);                            /* opening """ */
    if (peekc(lx) == '\r' && lx->pos[1] == '\n') advc(lx);
    if (peekc(lx) == '\n') advc(lx);
    if (content_line) *content_line = lx->line;
    const char *start = lx->pos;
    while (*lx->pos) {
        if (at_triple(lx)) {
            size_t n = (size_t)(lx->pos - start);
            char *s = xmalloc(n + 1);
            memcpy(s, start, n);
            s[n] = '\0';
            advn(lx, WVZ_TRIPLE_LEN);                    /* closing """ */
            return s;
        }
        advc(lx);
    }
    wvz_errf(err, "%s:%d:%d: unterminated \"\"\" block", lx->path, qline, qcol);
    return NULL;
}

/* "..." — single line; \" \\ \n \t \r escapes are processed, any other
 * backslash sequence is kept literally. */
static bool lex_string(WvzLexer *lx, WvzTok *t, char **err) {
    int qline = lx->line, qcol = lx->col;
    advc(lx);                                           /* opening quote */
    StrBuf sb;
    sb_init(&sb);
    for (;;) {
        int c = peekc(lx);
        if (!c || c == '\n') {
            sb_free(&sb);
            wvz_errf(err, "%s:%d:%d: unterminated string", lx->path, qline, qcol);
            return false;
        }
        if (c == '"') {
            advc(lx);
            break;
        }
        if (c == '\\') {
            advc(lx);
            int e = peekc(lx);
            if (!e || e == '\n') {
                sb_free(&sb);
                wvz_errf(err, "%s:%d:%d: unterminated string", lx->path, qline, qcol);
                return false;
            }
            advc(lx);
            char out;
            switch (e) {
            case 'n':  out = '\n'; break;
            case 't':  out = '\t'; break;
            case 'r':  out = '\r'; break;
            case '\\': out = '\\'; break;
            case '"':  out = '"';  break;
            default: {                       /* unknown escape: keep \x verbatim */
                char two[2] = { '\\', (char)e };
                sb_appendn(&sb, two, 2);
                continue;
            }
            }
            sb_appendn(&sb, &out, 1);
            continue;
        }
        char ch = (char)c;
        sb_appendn(&sb, &ch, 1);
        advc(lx);
    }
    t->kind = WVZ_TK_STRING;
    t->line = qline;
    t->col = qcol;
    t->str = sb_finish(&sb);
    return true;
}

bool wvz__lex_next(WvzLexer *lx, WvzTok *t, char **err) {
    memset(t, 0, sizeof *t);
    for (;;) {
        int c = peekc(lx);
        if (is_inline_space(c)) {
            advc(lx);
            continue;
        }
        if (c == '#') {
            skip_line_comment(lx);
            continue;
        }
        break;
    }
    t->line = lx->line;
    t->col = lx->col;
    int c = peekc(lx);
    if (c == 0) {
        t->kind = WVZ_TK_EOF;
        return true;
    }
    if (c == '\n') {
        advc(lx);
        t->kind = WVZ_TK_NEWLINE;
        return true;
    }
    if (isalpha(c) || c == '_') {
        const char *s = lx->pos;
        while (isalnum(peekc(lx)) || peekc(lx) == '_') advc(lx);
        t->kind = WVZ_TK_IDENT;
        t->start = s;
        t->len = (int)(lx->pos - s);
        return true;
    }
    if (isdigit(c) || (c == '.' && isdigit((unsigned char)lx->pos[1]))) {
        char *end = NULL;
        float v = strtof(lx->pos, &end);
        /* A numeric literal never spans a newline, so col can be bumped
         * directly; this is the only mutation of pos/col outside advc(). */
        lx->col += (int)(end - lx->pos);
        lx->pos = end;
        t->kind = WVZ_TK_NUM;
        t->num = v;
        return true;
    }
    if (c == '"') {
        if (at_triple(lx)) {
            /* Triple-quoted: reuse the start position already in t->line/col. */
            char *s = lex_triple(lx, NULL, err);
            if (!s) return false;
            t->kind = WVZ_TK_STRING;
            t->str = s;
            return true;
        }
        return lex_string(lx, t, err);
    }
    switch (c) {
    case '{': advc(lx); t->kind = WVZ_TK_LBRACE;   return true;
    case '}': advc(lx); t->kind = WVZ_TK_RBRACE;   return true;
    case '(': advc(lx); t->kind = WVZ_TK_LPAREN;   return true;
    case ')': advc(lx); t->kind = WVZ_TK_RPAREN;   return true;
    case ',': advc(lx); t->kind = WVZ_TK_COMMA;    return true;
    case ':': advc(lx); t->kind = WVZ_TK_COLON;    return true;
    case '?': advc(lx); t->kind = WVZ_TK_QUESTION; return true;
    case '+': advc(lx); t->kind = WVZ_TK_PLUS;     return true;
    case '-': advc(lx); t->kind = WVZ_TK_MINUS;    return true;
    case '*': advc(lx); t->kind = WVZ_TK_STAR;     return true;
    case '/': advc(lx); t->kind = WVZ_TK_SLASH;    return true;
    case '%': advc(lx); t->kind = WVZ_TK_PERCENT;  return true;
    case '=': return two_char(lx, '=', WVZ_TK_EQ, WVZ_TK_ASSIGN, t);
    case '!': return two_char(lx, '=', WVZ_TK_NE, WVZ_TK_BANG,   t);
    case '<': return two_char(lx, '=', WVZ_TK_LE, WVZ_TK_LT,     t);
    case '>': return two_char(lx, '=', WVZ_TK_GE, WVZ_TK_GT,     t);
    case '&':
        advc(lx);
        if (peekc(lx) == '&') { advc(lx); t->kind = WVZ_TK_ANDAND; return true; }
        wvz_errf(err, "%s:%d:%d: stray '&' (use '&&')", lx->path, t->line, t->col);
        return false;
    case '|':
        advc(lx);
        if (peekc(lx) == '|') { advc(lx); t->kind = WVZ_TK_OROR; return true; }
        wvz_errf(err, "%s:%d:%d: stray '|' (use '||')", lx->path, t->line, t->col);
        return false;
    default:
        break;
    }
    /* c is an unsigned-char value (from peekc), so isprint(c) is well-defined. */
    if (isprint(c))
        wvz_errf(err, "%s:%d:%d: unexpected character '%c'", lx->path, t->line, t->col, c);
    else
        wvz_errf(err, "%s:%d:%d: unexpected byte 0x%02X", lx->path, t->line, t->col, c);
    return false;
}

char *wvz__lex_raw_value(WvzLexer *lx, int *code_line, char **err) {
    while (is_inline_space(peekc(lx))) advc(lx);
    if (at_triple(lx)) return lex_triple(lx, code_line, err);
    int line = lx->line, col = lx->col;
    const char *start = lx->pos;
    const char *end = start;                /* one past the last non-space */
    for (;;) {
        int c = peekc(lx);
        if (!c || c == '\n' || c == '#') break;
        if (!is_inline_space(c)) end = lx->pos + 1;
        advc(lx);
    }
    if (peekc(lx) == '#')
        skip_line_comment(lx);
    if (end == start) {
        wvz_errf(err, "%s:%d:%d: expected a value", lx->path, line, col);
        return NULL;
    }
    size_t n = (size_t)(end - start);
    char *s = xmalloc(n + 1);
    memcpy(s, start, n);
    s[n] = '\0';
    if (code_line) *code_line = line;
    return s;
}

const char *wvz__tok_name(WvzTokKind k) {
    switch (k) {
    case WVZ_TK_EOF:      return "end of file";
    case WVZ_TK_NEWLINE:  return "end of line";
    case WVZ_TK_NUM:      return "number";
    case WVZ_TK_IDENT:    return "identifier";
    case WVZ_TK_STRING:   return "string";
    case WVZ_TK_LBRACE:   return "'{'";
    case WVZ_TK_RBRACE:   return "'}'";
    case WVZ_TK_LPAREN:   return "'('";
    case WVZ_TK_RPAREN:   return "')'";
    case WVZ_TK_COMMA:    return "','";
    case WVZ_TK_COLON:    return "':'";
    case WVZ_TK_ASSIGN:   return "'='";
    case WVZ_TK_QUESTION: return "'?'";
    case WVZ_TK_PLUS:     return "'+'";
    case WVZ_TK_MINUS:    return "'-'";
    case WVZ_TK_STAR:     return "'*'";
    case WVZ_TK_SLASH:    return "'/'";
    case WVZ_TK_PERCENT:  return "'%'";
    case WVZ_TK_LT:       return "'<'";
    case WVZ_TK_GT:       return "'>'";
    case WVZ_TK_LE:       return "'<='";
    case WVZ_TK_GE:       return "'>='";
    case WVZ_TK_EQ:       return "'=='";
    case WVZ_TK_NE:       return "'!='";
    case WVZ_TK_ANDAND:   return "'&&'";
    case WVZ_TK_OROR:     return "'||'";
    case WVZ_TK_BANG:     return "'!'";
    }
    return "token";
}
