/* wayviz — the GLSL stdlib injected into every generated shader.
 *
 * stdlib_glsl.c defines WVZ_GLSL_STDLIB: a single GLSL source fragment
 * implementing docs/LANGUAGE.md §7 EXACTLY (same names, signatures and
 * semantics). It is inserted after the uniform declarations listed in
 * glslgen.h, so it may reference the builtin uniforms (iSpectrum, iRes,
 * iSgramRow, iAspect, iTime, ...) but nothing user-defined.
 *
 * Conventions it must follow:
 *  - GLSL ES 3.00 compatible; no extensions; float literals everywhere.
 *  - spectrum()/spectrumRaw()/wave() sample the 1024x1 textures at
 *    (x, 0.5); wave() returns the raw (already -1..1) red value.
 *  - spectrogram(x, age): ROWS = 256.0 (must equal WVZ_SGRAM_ROWS in
 *    dsp.h); row = mod(float(iSgramRow) - age*(ROWS-1.0) + ROWS, ROWS);
 *    sample (x, (row+0.5)/ROWS).
 *  - glow(d,r,k) = pow(r / max(abs(d), 1e-4), k)
 *  - fill/stroke use fwidth-free AA: smoothstep over a 1.5px estimate
 *    (2.0/iRes.y) so they work in any context.
 *  - kale(p,n) folds the angle into a sector of 2π/n (mirrored).
 *  - curl(p) = perpendicular gradient of vnoise, central differences.
 *  - blur9: 9-tap separable Gaussian, weights 0.227027 0.1945946
 *    0.1216216 0.054054 0.016216 (offsets 0,±1.3846,±3.2308 × dirpx).
 *  - palettes built on pal(); aces() is the Narkowicz fit.
 */
#pragma once

extern const char WVZ_GLSL_STDLIB[];
