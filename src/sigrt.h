/* wayviz — signal runtime: compiles and evaluates the CPU signal language.
 *
 * sigrt_create() semantically validates every signal expression and every
 * particle spawn expression in the preset:
 *   - identifiers must be a builtin feature, a param, or an earlier signal
 *     (forward references and unknown names are errors, with line:col);
 *   - signals/params must not shadow builtin feature names or each other;
 *   - function names and arities per docs/LANGUAGE.md §3.2/§3.3;
 *   - each stateful call site gets a state slot (expr->call.state_slot).
 *
 * Builtin feature identifiers (§3.1), in FEATURE_NAMES order: time dt frame
 * gain rms peak loud drop rawrms sub bass lowmid mid highmid presence air flux
 * bassflux onset beat beatcount bpm — plus constants pi tau e.
 *
 * Evaluation (per frame): params first (constant), then signals in
 * declaration order, then particle spawn rates. Division by zero yields 0.
 * Stateful functions follow §3.3 exactly; state zero-initialized at create.
 * rand() uses an internal xorshift PRNG seeded from create time.
 *
 * The uniform list exposed below is params followed by signals; the
 * renderer uploads each as a float uniform under its own name.
 */
#pragma once
#include <stdbool.h>
#include "lang.h"
#include "dsp.h"

typedef struct SigRt SigRt;

SigRt *sigrt_create(const WvzPreset *p, char **err);
void sigrt_destroy(SigRt *rt);

/* Evaluate one frame. `time` is the (pausable) preset clock. */
void sigrt_eval(SigRt *rt, const WvzAudioFeatures *f,
                float time, float dt, int frame, float gain);

/* Uniforms = params then signals, stable order. */
int sigrt_uniform_count(const SigRt *rt);
const char *sigrt_uniform_name(const SigRt *rt, int i);
float sigrt_uniform_value(const SigRt *rt, int i);

/* Lookup by name (params, signals). Returns 0 / false when absent. */
float sigrt_get(const SigRt *rt, const char *name);
bool sigrt_has(const SigRt *rt, const char *name);

/* Spawn rate (particles/sec) of the i-th `particles` block in declaration
 * order, as evaluated by the last sigrt_eval(). */
float sigrt_spawn_rate(const SigRt *rt, int particles_index);
