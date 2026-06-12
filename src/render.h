/* wayviz — renderer: pass graph, buffers, particles, audio textures.
 *
 * renderer_create() (requires a current GLES 3 context):
 *  - generates + compiles every pass/particle shader via glslgen,
 *  - allocates buffer textures/FBOs (double pair for buffers read as
 *    `self`), particle state texture pairs (RGBA32F, width
 *    WVZ_PART_TEX_W = 256, height = ceil(count/256)), audio textures:
 *      iSpectrum / iSpectrumRaw / iWave : 1024x1 R16F (wave holds -1..1)
 *      iSpectrogram                     : 1024x256 R16F ring
 *  - caches uniform locations.
 *
 * renderer_draw(), per frame:
 *  1. lazily (re)allocate window-relative buffers on size change;
 *  2. upload audio textures (one new spectrogram row, advancing ring);
 *  3. for each particles system: accumulate sigrt_spawn_rate()*dt,
 *     emit floor() of it (ring cursor, serial++), run the update pass
 *     on the ping-pong state textures;
 *  4. run items in order: clear non-persistent targets once at first
 *     use this frame; bind inputs (a buffer read while also being the
 *     target uses its previous-frame texture; `self` likewise); set
 *     blend per docs §5; draw fullscreen triangle or instanced quads;
 *  5. the image pass renders to the default framebuffer (screen size);
 *  6. swap `self` ping-pong pairs.
 *
 * Buffer sizing: width>0 → fixed; else round(scale × screen size).
 * Particle aspect: from the system's target buffer.
 * Uniform upload uses sigrt uniform list + builtins (glslgen.h order
 * is irrelevant — lookup is by name; missing locations are skipped).
 */
#pragma once
#include "lang.h"
#include "sigrt.h"
#include "dsp.h"

#define WVZ_PART_TEX_W 256

typedef struct WvzRenderer WvzRenderer;

WvzRenderer *renderer_create(const WvzPreset *p, const SigRt *rt, char **err);
void renderer_destroy(WvzRenderer *r);

/* Transparent-background compositing for the image (screen) pass. When
 * transparent is true the final straight alpha is keyed to pixel luminance
 * (dark areas become see-through, bright effects stay solid); opacity (clamped
 * 0..1) further scales the alpha. premult=true emits premultiplied rgb (clean
 * `over` compositing, as Wayland nominally expects); premult=false leaves rgb
 * straight so bright effects ADD over the desktop (the brighter "glow" look).
 * Defaults (false, 1.0, true) are fully opaque and byte-identical to before.
 * Re-apply after each hot reload (new renderer). */
void renderer_set_transparency(WvzRenderer *r, bool transparent, float opacity,
                               bool premult);

void renderer_draw(WvzRenderer *r, const SigRt *rt,
                   const WvzAudioFeatures *f,
                   int screen_w, int screen_h,
                   float time, float dt, int frame, float gain);
