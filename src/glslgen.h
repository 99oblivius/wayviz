/* wayviz — GLSL code generation for passes and particle systems.
 *
 * Every generated source is complete GLSL ES ("#version 300 es"), laid out as:
 *   1. version + precision (highp float/int/sampler2D)
 *   2. builtin uniform declarations (see BUILTIN_UNIFORMS in glslgen.c)
 *   3. one `uniform float <name>;` per sigrt uniform (params + signals)
 *   4. for passes: one `uniform sampler2D <input>;` per inputs[] entry
 *      ("self" is declared/bound as `self_tex`)
 *   5. WVZ_GLSL_STDLIB (stdlib_glsl.h)
 *   6. user code / generated body
 *
 * Pass fragment: user code must define `vec4 render(vec2 uv)`; a generated
 * main calls it. A `#line <code_line>` directive precedes the user code so
 * driver errors point into the .wvz file.
 *
 * Particles (state layout in render.h) — per system, three shaders are
 * generated: an update fragment shader (MRT) that integrates / respawns
 * particle state, an instanced draw vertex shader that fetches state and
 * positions the quad, and a draw fragment shader that applies the shape mask.
 * The generated integration math mirrors the docs; read the emitted source.
 *
 * All sources are malloc'd; caller frees. NULL with *err set on failure
 * (e.g. a pass body lacking `render`).
 */
#pragma once
#include "lang.h"
#include "sigrt.h"

/* Fullscreen-triangle vertex shader (gl_VertexID trick) used by every
 * pass and by particle update passes; emits `out vec2 v_uv` in [0,1]^2. */
extern const char WVZ_PASS_VS[];

char *glslgen_pass_fs(const WvzPreset *p, const WvzPass *pass,
                      const SigRt *rt, char **err);

/* The particle generators cannot fail (only glslgen_pass_fs validates user
 * shader code), so they take no preset/err: just the system and signal runtime. */
char *glslgen_particle_update_fs(const WvzParticles *ps, const SigRt *rt);
char *glslgen_particle_draw_vs(const WvzParticles *ps, const SigRt *rt);
char *glslgen_particle_draw_fs(const WvzParticles *ps);

/* Concatenated dump of every generated shader in the preset (for
 * `wayviz --dump-glsl`), with banner comments between sections. */
char *glslgen_dump_all(const WvzPreset *p, const SigRt *rt, char **err);
