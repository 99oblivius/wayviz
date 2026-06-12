/* wayviz — internals shared by lang_lex.c and lang_parse.c. Not a public API. */
#pragma once
#include "wayviz.h"

typedef enum {
    WVZ_TK_EOF,
    WVZ_TK_NEWLINE,
    WVZ_TK_NUM,
    WVZ_TK_IDENT,
    WVZ_TK_STRING,
    WVZ_TK_LBRACE, WVZ_TK_RBRACE,
    WVZ_TK_LPAREN, WVZ_TK_RPAREN,
    WVZ_TK_COMMA, WVZ_TK_COLON, WVZ_TK_ASSIGN, WVZ_TK_QUESTION,
    WVZ_TK_PLUS, WVZ_TK_MINUS, WVZ_TK_STAR, WVZ_TK_SLASH, WVZ_TK_PERCENT,
    WVZ_TK_LT, WVZ_TK_GT, WVZ_TK_LE, WVZ_TK_GE, WVZ_TK_EQ, WVZ_TK_NE,
    WVZ_TK_ANDAND, WVZ_TK_OROR, WVZ_TK_BANG,
} WvzTokKind;

typedef struct {
    WvzTokKind kind;
    int line, col;          /* 1-based position of the token start */
    float num;              /* WVZ_TK_NUM */
    const char *start;      /* WVZ_TK_IDENT: slice into the source text */
    int len;
    char *str;              /* WVZ_TK_STRING: malloc'd, owned by the holder */
} WvzTok;

typedef struct {
    const char *src;
    const char *pos;
    const char *path;       /* for "path:line:col:" error messages */
    int line, col;          /* 1-based position of `pos` */
} WvzLexer;

void wvz__lex_init(WvzLexer *lx, const char *src, const char *path);

/* Scan the next token. '#' comments are skipped; newlines are emitted as
 * WVZ_TK_NEWLINE tokens. Returns false on a lexical error with *err set
 * to "path:line:col: message". */
bool wvz__lex_next(WvzLexer *lx, WvzTok *t, char **err);

/* Raw value mode, for GLSL-snippet fields: either the rest of the current
 * line (trimmed; '#' starts a comment) or a """...""" block (verbatim,
 * multi-line, one leading newline stripped). Returns a malloc'd string and
 * sets *code_line to the source line of the first content line; NULL with
 * *err set on error. Must be called while the parser's lookahead token is
 * the field's ':' (i.e. nothing has been lexed past the colon). */
char *wvz__lex_raw_value(WvzLexer *lx, int *code_line, char **err);

/* Human-readable token-kind name for diagnostics ("'{'", "number", ...). */
const char *wvz__tok_name(WvzTokKind k);
