/* wayviz — small OpenGL ES helpers + headless EGL for --check/--dump-glsl. */
#include "gl_util.h"
#include "wayviz.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>

/* Default headless pbuffer dimension when no size is requested. */
#define WVZ_HEADLESS_DEFAULT_PX 64

/* ------------------------------------------------------------------ */
/* shader compilation                                                  */
/* ------------------------------------------------------------------ */

static const char *shader_kind_name(GLenum type) {
    switch (type) {
    case GL_VERTEX_SHADER:   return "vertex shader";
    case GL_FRAGMENT_SHADER: return "fragment shader";
    case GL_COMPUTE_SHADER:  return "compute shader";
    default:                 return "shader";
    }
}

/* Fetch the GL info log for a shader (is_program=false) or program object.
 * Always returns a heap buffer (NUL-terminated, "" if the log is empty);
 * the caller frees it. */
static char *fetch_info_log(GLuint obj, bool is_program) {
    GLint loglen = 0;
    if (is_program) glGetProgramiv(obj, GL_INFO_LOG_LENGTH, &loglen);
    else            glGetShaderiv(obj, GL_INFO_LOG_LENGTH, &loglen);
    char *log = xmalloc(loglen > 1 ? (size_t)loglen : 1);
    log[0] = '\0';
    if (loglen > 1) {
        if (is_program) glGetProgramInfoLog(obj, loglen, NULL, log);
        else            glGetShaderInfoLog(obj, loglen, NULL, log);
    }
    return log;
}

/* First source line a driver info log refers to (Mesa "0:L(c):" /
 * NVIDIA "0(L) :"); 0 if none. */
static int log_error_line(const char *log) {
    if (!log) return 0;
    for (const char *p = log; *p; p++) {
        if (*p != '0') continue;
        if (p > log) {
            char prev = p[-1];
            if ((prev >= '0' && prev <= '9') || (prev >= 'A' && prev <= 'Z') ||
                (prev >= 'a' && prev <= 'z') || prev == '_' || prev == '.')
                continue;               /* '0' is part of a larger token */
        }
        if (p[1] != ':' && p[1] != '(') continue;
        if (p[2] < '1' || p[2] > '9') continue;
        long n = strtol(p + 2, NULL, 10);
        if (n > 0 && n < 1000000) return (int)n;
    }
    return 0;
}

/* Append "  >> line N: <source text>" for line `line` of src, counting lines
 * the way GLSL does: 1-based, and `#line` directives renumber what follows. */
static void append_source_line(StrBuf *sb, const char *src, int line) {
    const char *p = src;
    const char *hit = NULL, *hit_end = NULL;
    int cur = 1;
    while (*p) {
        const char *end = p;
        while (*end && *end != '\n') end++;
        /* renumbering can repeat a line number; keep the last match */
        if (cur == line) {
            hit = p;
            hit_end = end;
        }
        const char *q = p;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        if (end - q > 5 && strncmp(q, "#line", 5) == 0 &&
            (q[5] == ' ' || q[5] == '\t')) {
            long n = strtol(q + 5, NULL, 10);
            cur = (n > 0 && n < 10000000) ? (int)n : cur + 1;
        } else {
            cur++;
        }
        if (!*end) break;
        p = end + 1;
    }
    if (!hit) return;
    while (hit_end > hit &&
           (hit_end[-1] == '\r' || hit_end[-1] == ' ' || hit_end[-1] == '\t'))
        hit_end--;
    while (hit < hit_end && (*hit == ' ' || *hit == '\t')) hit++;
    if (hit >= hit_end) return;
    int len = (int)(hit_end - hit);
    if (len > 200) len = 200;
    sb_appendf(sb, "  >> line %d: %.*s\n", line, len, hit);
}

GLuint gl_compile_shader(GLenum type, const char *src, char **err) {
    GLuint sh = glCreateShader(type);
    if (!sh) {
        wvz_errf(err, "%s: glCreateShader failed (no current GL context?)",
                 shader_kind_name(type));
        return 0;
    }
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);

    GLint ok = GL_FALSE;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (ok == GL_TRUE) return sh;

    char *log = fetch_info_log(sh, false);
    glDeleteShader(sh);

    StrBuf sb;
    sb_init(&sb);
    sb_appendf(&sb, "%s compilation failed:\n", shader_kind_name(type));
    sb_append(&sb, log[0] ? log : "(empty info log)");
    /* Make sure the quoted source line below starts on a fresh line; the
     * final trim then normalizes the tail. */
    if (sb.data[sb.len - 1] != '\n') sb_append(&sb, "\n");
    int bad = log_error_line(log);
    if (bad > 0) append_source_line(&sb, src, bad);
    while (sb.len > 0 && (sb.data[sb.len - 1] == '\n' || sb.data[sb.len - 1] == ' '))
        sb.data[--sb.len] = '\0';
    wvz_errf(err, "%s", sb.data);
    sb_free(&sb);
    free(log);
    return 0;
}

GLuint gl_make_program(const char *vs_src, const char *fs_src, char **err) {
    GLuint vs = gl_compile_shader(GL_VERTEX_SHADER, vs_src, err);
    if (!vs) return 0;
    GLuint fs = gl_compile_shader(GL_FRAGMENT_SHADER, fs_src, err);
    if (!fs) {
        glDeleteShader(vs);
        return 0;
    }

    GLuint prog = glCreateProgram();
    if (!prog) {
        glDeleteShader(vs);
        glDeleteShader(fs);
        wvz_errf(err, "glCreateProgram failed");
        return 0;
    }
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDetachShader(prog, vs);
    glDetachShader(prog, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (ok == GL_TRUE) return prog;

    char *log = fetch_info_log(prog, true);
    glDeleteProgram(prog);
    wvz_errf(err, "program link failed:\n%s", log[0] ? log : "(empty info log)");
    free(log);
    return 0;
}

/* ------------------------------------------------------------------ */
/* small object helpers                                                */
/* ------------------------------------------------------------------ */

GLuint gl_empty_vao(void) {
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    return vao;
}

GLuint gl_make_texture(GLenum internal_fmt, int w, int h,
                       GLint min_mag_filter, GLint wrap) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, internal_fmt, w, h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_mag_filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, min_mag_filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
    return tex;
}

/* ------------------------------------------------------------------ */
/* headless EGL (for `wayviz --check` / `--dump-glsl`)                 */
/* ------------------------------------------------------------------ */

static EGLDisplay wvz_egl_dpy  = EGL_NO_DISPLAY;
static EGLContext wvz_egl_ctx  = EGL_NO_CONTEXT;
static EGLSurface wvz_egl_surf = EGL_NO_SURFACE;

bool gl_headless_init(char **err) {
    if (wvz_egl_dpy != EGL_NO_DISPLAY) return true;   /* already up */

    EGLDisplay dpy = EGL_NO_DISPLAY;
    const char *client_exts = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (client_exts && strstr(client_exts, "EGL_MESA_platform_surfaceless")) {
        PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
            (PFNEGLGETPLATFORMDISPLAYEXTPROC)
                eglGetProcAddress("eglGetPlatformDisplayEXT");
        if (get_platform_display)
            dpy = get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    }
    if (dpy == EGL_NO_DISPLAY)
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) {
        wvz_errf(err, "headless EGL: no display available (error 0x%04x)",
                 eglGetError());
        return false;
    }

    /* The EGL version is not consulted; pass NULL for both out-params. */
    if (!eglInitialize(dpy, NULL, NULL)) {
        wvz_errf(err, "headless EGL: eglInitialize failed (error 0x%04x)",
                 eglGetError());
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        wvz_errf(err, "headless EGL: eglBindAPI(EGL_OPENGL_ES_API) failed (error 0x%04x)",
                 eglGetError());
        eglTerminate(dpy);
        return false;
    }

    /* Prefer a pbuffer-capable ES3 config; fall back to any ES3 config and
     * rely on a surfaceless makeCurrent. */
    EGLConfig cfg = NULL;
    EGLint n_cfg = 0;
    bool have_pbuffer = false;
    static const EGLint want_pbuffer[] = {
        EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,  /* 8-bit RGB */
        EGL_NONE,
    };
    if (eglChooseConfig(dpy, want_pbuffer, &cfg, 1, &n_cfg) && n_cfg > 0) {
        have_pbuffer = true;
    } else {
        static const EGLint want_any[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_NONE,
        };
        n_cfg = 0;
        if (!eglChooseConfig(dpy, want_any, &cfg, 1, &n_cfg) || n_cfg < 1) {
            wvz_errf(err, "headless EGL: no GLES3-capable EGLConfig found");
            eglTerminate(dpy);
            return false;
        }
    }

    EGLContext ctx = EGL_NO_CONTEXT;
    static const EGLint versions[][2] = { { 3, 2 }, { 3, 1 }, { 3, 0 } };
    for (size_t i = 0;
         i < sizeof versions / sizeof versions[0] && ctx == EGL_NO_CONTEXT; i++) {
        const EGLint attrs[] = {
            EGL_CONTEXT_MAJOR_VERSION, versions[i][0],
            EGL_CONTEXT_MINOR_VERSION, versions[i][1],
            EGL_NONE,
        };
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
    }
    if (ctx == EGL_NO_CONTEXT) {
        /* EGL < 1.5 without EGL_KHR_create_context rejects the minor-version
         * attribute; retry with the legacy client-version request. */
        static const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
    }
    if (ctx == EGL_NO_CONTEXT) {
        wvz_errf(err, "headless EGL: cannot create a GLES 3.x context (error 0x%04x)",
                 eglGetError());
        eglTerminate(dpy);
        return false;
    }

    EGLSurface surf = EGL_NO_SURFACE;
    EGLBoolean current = EGL_FALSE;
    if (have_pbuffer) {
        const EGLint pb_attrs[] = {
            EGL_WIDTH, WVZ_HEADLESS_DEFAULT_PX, EGL_HEIGHT, WVZ_HEADLESS_DEFAULT_PX, EGL_NONE,
        };
        surf = eglCreatePbufferSurface(dpy, cfg, pb_attrs);
        if (surf != EGL_NO_SURFACE)
            current = eglMakeCurrent(dpy, surf, surf, ctx);
    }
    if (!current) {
        if (surf != EGL_NO_SURFACE) {
            eglDestroySurface(dpy, surf);
            surf = EGL_NO_SURFACE;
        }
        current = eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    }
    if (!current) {
        wvz_errf(err, "headless EGL: eglMakeCurrent failed for both pbuffer and "
                      "surfaceless (error 0x%04x)", eglGetError());
        eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
        return false;
    }

    wvz_egl_dpy  = dpy;
    wvz_egl_ctx  = ctx;
    wvz_egl_surf = surf;
    return true;
}

void gl_headless_destroy(void) {
    if (wvz_egl_dpy == EGL_NO_DISPLAY) return;
    eglMakeCurrent(wvz_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (wvz_egl_surf != EGL_NO_SURFACE) eglDestroySurface(wvz_egl_dpy, wvz_egl_surf);
    if (wvz_egl_ctx != EGL_NO_CONTEXT) eglDestroyContext(wvz_egl_dpy, wvz_egl_ctx);
    eglTerminate(wvz_egl_dpy);
    wvz_egl_dpy  = EGL_NO_DISPLAY;
    wvz_egl_ctx  = EGL_NO_CONTEXT;
    wvz_egl_surf = EGL_NO_SURFACE;
}

void gl_check(const char *where) {
    GLenum e;
    while ((e = glGetError()) != GL_NO_ERROR)
        fprintf(stderr, "[gl] %s: 0x%04x\n", where, e);
}
