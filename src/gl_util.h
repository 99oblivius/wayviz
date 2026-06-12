/* wayviz — small OpenGL ES helpers + headless EGL for --check/--dump-glsl. */
#pragma once
#include <stdbool.h>
#include <GLES3/gl32.h>

/* Compile/link with readable error messages (shader info log included,
 * with the offending source line quoted when parseable). NULL/0 + *err. */
GLuint gl_compile_shader(GLenum type, const char *src, char **err);
GLuint gl_make_program(const char *vs_src, const char *fs_src, char **err);

/* VAO for attribute-less draws (fullscreen triangle / instanced quads). */
GLuint gl_empty_vao(void);

/* Create a 2D texture (no mips), levels=1, with the given filter/wrap. */
GLuint gl_make_texture(GLenum internal_fmt, int w, int h,
                       GLint min_mag_filter, GLint wrap);

/* Headless EGL context for `wayviz --check` / `--dump-glsl` (no Wayland needed):
 * tries EGL_MESA_platform_surfaceless, then EGL_DEFAULT_DISPLAY with a small
 * pbuffer. GLES 3.x. Returns false with *err if no GPU context possible. */
bool gl_headless_init(char **err);
void gl_headless_destroy(void);

/* Drains and prints the GL error queue under label `where` (clears errors). */
void gl_check(const char *where);
