# The WVZ Language — wayviz preset reference

**Version 1** · wayviz compiles `.wvz` preset files into a GPU render graph.
A preset is a complete description of a visualizer: audio-driven *signals*
computed on the CPU each frame, *buffers* (render targets), *passes*
(fragment shaders), *particle systems*, and a final *image* composite.

```
┌──────────┐   ┌──────────┐   ┌─────────────────────────────┐   ┌────────┐
│ PipeWire │ → │ DSP/FFT  │ → │ signals (CPU, your .wvz)    │ → │ GPU    │
│ capture  │   │ features │   │ params → signals → spawn    │   │ passes │
└──────────┘   └──────────┘   └─────────────────────────────┘   └────────┘
```

Presets hot-reload: save the file while wayviz runs and it recompiles in
place. If the new version has an error, the old one keeps running and the
error is printed to stderr with `file:line:col`.

---

## 1. Lexical structure

- **Comments**: `#` to end of line.
- **Identifiers**: `[A-Za-z_][A-Za-z0-9_]*`. Case-sensitive.
- **Numbers**: decimal floats (`1`, `0.5`, `.5`, `2e-3`). All CPU values are 32-bit floats.
- **Strings**: `"..."` single-line, `"""..."""` multi-line raw (used for shader code; no escapes are processed inside `"""`).
- **Blocks**: `name { ... }` with `key: value` fields, one per line.
- Newlines terminate statements; whitespace is otherwise insignificant.

---

## 2. Top-level declarations

A preset file is a sequence of these declarations. **Order matters** for
`signal` (later signals may reference earlier ones) and for `pass`/`particles`
(they execute in declaration order). Exactly one `image` block is required.

| Declaration | Purpose |
|---|---|
| `meta { ... }` | name/author/description (optional) |
| `param NAME = N [min A] [max B]` | named tweakable constant |
| `signal NAME = EXPR` | CPU per-frame value, uploaded as a `float` uniform |
| `buffer NAME { ... }` | offscreen render target |
| `pass NAME { ... }` | fragment-shader pass into a buffer |
| `particles NAME { ... }` | GPU particle system rendered into a buffer |
| `image { ... }` | final composite to the screen (required, exactly one) |

### 2.1 `meta`

```wvz
meta {
  name: "Bass Drop"
  author: "you"
  description: "Heavy riddim visual"
}
```

### 2.2 `param`

```wvz
param intensity = 1.0 min 0.0 max 3.0
param hue_shift = 0.6
```

Params are constants you (or a user editing the preset) tune; with hot
reload they are effectively live knobs. They can be used in any signal
expression and are also uploaded as `float` uniforms to every shader under
their own name. `min`/`max` are optional documentation/clamping bounds.

### 2.3 `signal`

```wvz
signal kick   = trigger(bassflux, 1.4, 0.12)
signal punch  = env(kick, 0.35)
signal energy = smooth(rms, 0.05, 0.5)
signal warp_t = accum(0.2 + punch * 2.5)
```

The right-hand side is an expression in the **signal language** (section 3),
evaluated once per frame on the CPU. Every signal is uploaded as a `float`
uniform with the same name to all shaders and is available to later signal
declarations and to `spawn:` rates. Signals may not shadow built-in feature
names or params; forward references are errors.

---

## 3. The signal language (CPU)

Scalar 32-bit float expressions with C-like syntax:

```
expr   := ternary
ternary:= or ( "?" expr ":" expr )?
or     := and  ( "||" and )*
and    := cmp  ( "&&" cmp )*
cmp    := add  ( ("<" | ">" | "<=" | ">=" | "==" | "!=") add )*
add    := mul  ( ("+" | "-") mul )*
mul    := unary( ("*" | "/" | "%") unary )*
unary  := ("-" | "!") unary | postfix
postfix:= number | ident | call | "(" expr ")"
call   := ident "(" ( expr ("," expr)* )? ")"
```

Comparisons and logic yield `0.0` / `1.0`. `%` is `fmodf`. Division by zero
yields `0.0` (defined, not NaN). Constants: `pi`, `tau`, `e`.

### 3.1 Built-in audio features

All level features are **auto-gain-controlled** (normalized against a slow
running peak) so presets behave consistently across tracks and volumes;
expect a working range of roughly `0..1` with transient overshoot above 1.

| Name | Description |
|---|---|
| `time` | seconds since start (pausable with the `space` key) |
| `dt` | seconds since last frame |
| `frame` | frame counter |
| `rms` | overall loudness (RMS), AGC-normalized |
| `peak` | fast peak level |
| `loud` | slow perceptual loudness (≈600 ms smoothing) |
| `drop` | build→drop loudness contrast from raw (pre-AGC) RMS; idles ~`0`, surges into a drop; range ~`0..1.5`. The "make the drop *hit*" signal. See the note below. |
| `rawrms` | raw broadband RMS over the FFT window — **pre-AGC and un-normalized**, hence *volume-dependent*; the building block for custom macro-dynamics. See the note below. |
| `sub` | 20–60 Hz band energy |
| `bass` | 60–250 Hz |
| `lowmid` | 250–500 Hz |
| `mid` | 500–2000 Hz |
| `highmid` | 2–4 kHz |
| `presence` | 4–8 kHz |
| `air` | 8–16 kHz |
| `flux` | full-spectrum spectral flux (novelty), normalized to its ~3 s running mean; idles around 1, spikes well above it on a hit (trigger thresholds of 1.3–1.5 work well) |
| `bassflux` | spectral flux restricted to < 250 Hz — kick/sub transients |
| `onset` | 1.0 on any detected onset, exponential decay (~150 ms) |
| `beat` | gate: 1.0 for 100 ms after a bass onset qualifies as a beat |
| `beatcount` | number of beats since start |
| `bpm` | tempo estimate (60–200); `0` until confident |
| `gain` | user gain multiplier (`+`/`-` keys), default 1 |

> **Dynamics & separation — which feature to reach for.** Each per-band scalar
> (`sub`…`air`) is normalized against *its own* recent peak. That makes them
> excellent for a band's *shape* (attack, swell) but means they all drift toward
> `1.0` together on a busy track and lose their loudness *relative to one
> another* — drive every effect from them and "everything maxes out at once."
> For frequency **separation** and **macro-dynamics**, prefer the single-master-AGC
> sources: `band(lo,hi)` and `spectrum(x)` preserve the true relative loudness
> across frequency (a dominant sub reads big while mids stay small), and
> `rms`/`loud`/`drop` carry the build-vs-drop arc. Rule of thumb: take **level &
> separation** from `band()`/`spectrum()`, take **triggers** from
> `bassflux`/`flux`, and gate **impact** with `drop`; then apply a `pow()` curve
> (e.g. `pow(x, 2.0)`) to keep low levels subtle and make drops explosive.
> `drop` is just `clamp(smooth(rawrms, 0.1) / max(smooth(rawrms, 4.0), 0.01) - 1.0,
> 0.0, 1.5) * 0.7`; reach for `rawrms` directly (`agc(rawrms, t)`,
> `maxhold(rawrms, t)`, or a `smooth()`-ratio) when you want a different curve.

### 3.2 Pure functions

`sin cos tan asin acos atan atan2(y,x) pow(x,y) exp log log2 sqrt abs sign
floor ceil round fract mod(x,y) min(a,b) max(a,b) clamp(x,a,b) mix(a,b,t)
step(edge,x) smoothstep(a,b,x)`

| Function | Meaning |
|---|---|
| `map(x, a, b, c, d)` | remap `x` from `[a,b]` to `[c,d]` (no clamping) |
| `db2lin(db)` | `10^(db/20)` |
| `lin2db(x)` | `20*log10(max(x, 1e-6))` |
| `band(lo_hz, hi_hz)` | mean normalized spectrum magnitude over an arbitrary Hz band; master-AGC, so bands stay comparable — e.g. `band(55, 90)` for a wobble fundamental (see the §3.1 note) |

### 3.3 Stateful functions

Each **textual call site** owns its own private state, initialized to zero on
(re)load. All time constants are in seconds and are exponential time
constants unless noted.

| Function | Semantics |
|---|---|
| `smooth(x, t)` | one-pole smoothing toward `x` |
| `smooth(x, atk, rel)` | asymmetric: `atk` when rising, `rel` when falling. The classic VU ballistic |
| `env(trig, rel)` | jumps to `max(trig, state)` instantly, decays with `rel`. Feed it a `trigger(...)` to get a percussive envelope |
| `env(trig, atk, rel)` | rises toward 1 with `atk` while `trig > 0`, else decays with `rel` |
| `gate(x, hi)` | Schmitt gate: 1 when `x > hi`, back to 0 when `x < 0.8*hi` |
| `gate(x, hi, lo)` | explicit hysteresis thresholds |
| `trigger(x, th)` | single-frame 1.0 pulse when `x` rises above `th` |
| `trigger(x, th, holdoff)` | with refractory period (seconds) — debounce kicks: `trigger(bassflux, 1.4, 0.15)` |
| `pulse(trig, len)` | 1.0 for `len` seconds after `trig` fires |
| `accum(rate)` | integrates: `state += rate*dt`. **Audio-warped time**: `accum(0.5 + bass*3)`. Loses float precision after hours; prefer `accumw` for cyclic uses |
| `accumw(rate, period)` | accumulate wrapped into `[0, period)` |
| `lag(x, t)` | pure delay of `x` by `t` seconds, quantized to frames (max 255 frames ≈ 4.2 s at 60 fps) |
| `delta(x)` | `x - x_prev_frame` |
| `maxhold(x, t)` | running max with exponential decay `t` |
| `agc(x, t)` | `x / maxhold(x, t)` with safe floor — re-normalize anything |
| `latch(trig, x)` | sample-and-hold `x` when `trig > 0.5`. `latch(kick, rand())` = new random per kick |
| `counter(trig)` | counts rising edges of `trig` |
| `counter(trig, n)` | counting modulo `n` |
| `everyn(trig, n)` | passes every n-th trigger pulse, eats the rest |
| `lfo(hz)` | sine LFO in `[0,1]`, phase-continuous |
| `lfotri(hz)` / `lfosaw(hz)` / `lfosq(hz)` | triangle / rising saw / square, all `[0,1]` |
| `noise(hz)` | smooth value noise in `[0,1]`, new target `hz` times/sec |
| `rand()` | uniform `[0,1)`, fresh every frame |

---

## 4. Buffers

```wvz
buffer scene {            # defaults shown:
  scale: 1.0              #   relative to window size (or: width: 512  height: 512)
  format: rgba16f         #   rgba8 | rgba16f | rgba32f
  filter: linear          #   linear | nearest
  wrap: clamp             #   clamp | repeat | mirror
  persistent: false       #   true = contents survive across frames (feedback/trails)
}
```

- Non-persistent buffers are cleared to transparent black at frame start.
- Persistent buffers keep last frame's contents — combine with a pass that
  reads `self` for trails, feedback zoom, etc.
- Default format is `rgba16f`: HDR headroom is assumed throughout; write
  values above 1.0 freely and tonemap in `image`.

---

## 5. Passes

```wvz
pass tunnel {
  target: scene           # required: a declared buffer
  blend: none             # none | alpha | add | multiply | screen
  inputs: feedbackbuf     # comma-separated buffers, bound as sampler2D uniforms
  shader: """
    vec4 render(vec2 uv) {
      vec2 p = cuv(uv);                       // centered, aspect-corrected
      float d = length(p) - 0.5 - iBass*0.2;
      vec3 col = palette_neon(iTime*0.1) * glow(d, 0.02, 1.2);
      return vec4(col, 1.0);
    }
  """
}
```

- Passes run in declaration order, particles interleaved in that same order.
- `blend` composes the pass output **onto the current target contents**
  (earlier passes this frame, or last frame's if persistent).
  `none` overwrites. `screen` is `1-(1-a)(1-b)`.
- `inputs:` may list any buffer, or the keyword **`self`** — the pass's own
  target *as it was last frame* (the engine double-buffers automatically;
  reading `self` of a non-persistent buffer is an error). Each input becomes
  `uniform sampler2D <name>;` (`self` is bound as `sampler2D self_tex`).

### 5.1 The shader contract

The `shader:` block is file-scope GLSL (ES 3.0). You **must** define:

```glsl
vec4 render(vec2 uv)   // uv in [0,1]^2, y-up; return color (HDR ok)
```

You may define any helper functions, constants and `#define`s. The engine
prepends the version line, precision qualifiers, all uniforms, and the
stdlib (section 7) — do not redeclare them.

### 5.2 Built-in uniforms (available in every shader)

| Uniform | Type | Meaning |
|---|---|---|
| `iTime`, `iDt` | `float` | time / frame delta (CPU `time`, `dt`) |
| `iFrame` | `int` | frame counter |
| `iRes` | `vec2` | resolution of the **current target** in pixels |
| `iAspect` | `float` | `iRes.x / iRes.y` |
| `iRms iPeak iLoud iDrop iRawRms iSub iBass iLowMid iMid iHighMid iPresence iAir iFlux iBassFlux iOnset iBeat iBeatCount iBpm iGain` | `float` | the audio features of §3.1 |
| *your params* | `float` | each `param`, by name |
| *your signals* | `float` | each `signal`, by name |
| `iSpectrum` | `sampler2D` | 1024×1, log-frequency (20 Hz–18 kHz), smoothed, normalized; prefer the `spectrum(x)` helper |
| `iSpectrumRaw` | `sampler2D` | same mapping, no temporal smoothing |
| `iWave` | `sampler2D` | 1024×1 oscilloscope window; prefer `wave(x)` |
| `iSpectrogram` | `sampler2D` | 1024×256 scrolling history; use `spectrogram(x, age)` |
| `iSgramRow` | `int` | newest row in `iSpectrogram` (the `spectrogram()` helper uses it) |

### 5.3 `image`

```wvz
image {
  inputs: scene, glowbuf
  shader: """
    vec4 render(vec2 uv) {
      vec3 col = texture(scene, uv).rgb + texture(glowbuf, uv).rgb;
      col = aces(col * 1.1);
      col *= vignette(uv, 0.35);
      return vec4(col, 1.0);
    }
  """
}
```

Identical to a pass, but its target is the screen (sRGB 8-bit) and it always
runs last. Tonemap here (`aces`/`reinhard`) — everything upstream is HDR.

---

## 6. Particles

GPU-resident pools updated and drawn entirely on the GPU. Fields marked
*GLSL* are raw GLSL expressions (full stdlib + all uniforms available);
`spawn:` is a CPU signal expression. Note: the CPU constants `pi`/`tau`/`e`
exist only in the signal language — in GLSL fields write the literal.

```wvz
particles sparks {
  count: 8192             # pool size (max alive), constant integer
  target: scene           # buffer to render into (required)
  blend: add              # add | alpha
  shape: spark            # glow | circle | spark | streak | rect
  spawn: 50 + kick * 6000          # CPU expr: particles per second
  life:  0.6 + rnd * 1.2           # GLSL float  (spawn context)
  pos:   dir(rnd * 6.2831853) * 0.05     # GLSL vec2   (spawn context)
  vel:   dir(rnd * 6.2831853) * (0.4 + iBass)   # GLSL vec2 (spawn context)
  acc:   -pos * 0.5 + curl(pos * 3.0 + iTime) * 0.8   # GLSL vec2 (update)
  drag:  1.5                       # GLSL float  (update): vel *= exp(-drag*iDt)
  size:  0.015 * (1.0 - t01)       # GLSL float  (draw), radius in centered units
  color: vec4(palette_fire(rnd2) * 2.0, 1.0 - t01)    # GLSL vec4 (draw)
}
```

| Field | Context | Type | Default | Notes |
|---|---|---|---|---|
| `count` | — | const int | required | pool size; slots recycle oldest-first (sustained over-spawn overwrites the oldest live particles) |
| `target` | — | buffer | required | |
| `blend` | — | enum | `add` | |
| `shape` | — | enum | `glow` | see below |
| `spawn` | CPU | signal expr | required | particles/sec; bursts: `kick * 8000` spawns ~`8000*dt`≈130 on the kick frame |
| `life` | spawn | GLSL float | `1.0` | seconds |
| `pos` | spawn | GLSL vec2 | `vec2(0)` | centered coords (§6.2) |
| `vel` | spawn | GLSL vec2 | `vec2(0)` | units/sec |
| `acc` | update | GLSL vec2 | `vec2(0)` | re-evaluated every frame |
| `drag` | update | GLSL float | `0.0` | exponential velocity damping |
| `size` | draw | GLSL float | `0.01` | radius, centered units |
| `color` | draw | GLSL vec4 | `vec4(1)` | rgb may exceed 1 (HDR); a = opacity |

### 6.1 Expression contexts

- **spawn** (`life`, `pos`, `vel`): `float id` (index/count), `float rnd, rnd2,
  rnd3, rnd4` — independent stable randoms in `[0,1)`, re-rolled each respawn —
  plus every uniform/signal and the stdlib.
- **update** (`acc`, `drag`) and **draw** (`size`, `color`): additionally
  `vec2 pos`, `vec2 vel`, `float age` (s), `float life` (s),
  `float t01 = clamp(age/life, 0., 1.)`, and the same `id`/`rnd*`.

### 6.2 Shapes & coordinates

Particles live in **centered coordinates**: `y ∈ [-1, 1]`,
`x ∈ [-iAspect, iAspect]` (same space as `cuv(uv)`).

| Shape | Rendering |
|---|---|
| `glow` | soft inverse-square falloff sprite — the bloom-friendly default |
| `circle` | hard antialiased disc |
| `spark` | glow with a hot bright core |
| `streak` | quad stretched along `vel` — speed lines, rain, warp stars |
| `rect` | solid oriented quad (along `vel` if moving) |

---

## 7. GLSL stdlib

Injected into every shader (passes, particles, image).

### Color

| Function | Description |
|---|---|
| `vec3 hsv2rgb(vec3 hsv)` / `vec3 rgb2hsv(vec3)` | |
| `vec3 pal(float t, vec3 a, vec3 b, vec3 c, vec3 d)` | IQ cosine palette: `a + b*cos(2π*(c*t+d))` |
| `vec3 palette_neon(float t)` | magenta/cyan/electric-blue club palette |
| `vec3 palette_fire(float t)` | black→red→orange→white |
| `vec3 palette_ice(float t)` | deep blue→cyan→white |
| `vec3 palette_acid(float t)` | toxic green/yellow/uv-purple |
| `vec3 palette_synthwave(float t)` | sunset pink/purple/orange |
| `vec3 aces(vec3)` | filmic tonemap (use in `image`) |
| `vec3 reinhard(vec3)` | simple tonemap |
| `float luma(vec3)` | Rec.709 luminance |

### Hash & noise

| Function | Description |
|---|---|
| `float hash11(float)` `float hash21(vec2)` `vec2 hash22(vec2)` | fast deterministic hashes → `[0,1)` |
| `float vnoise(vec2)` | value noise, `[0,1]` |
| `float fbm(vec2)` | 4-octave fbm of `vnoise` |
| `vec2 curl(vec2)` | curl-noise field for organic particle motion |

### SDF & drawing

| Function | Description |
|---|---|
| `float sdCircle(vec2 p, float r)` | |
| `float sdBox(vec2 p, vec2 b)` | |
| `float sdSegment(vec2 p, vec2 a, vec2 b)` | |
| `float sdNgon(vec2 p, float r, float n)` | regular n-gon |
| `float sdRing(vec2 p, float r, float w)` | annulus |
| `float fill(float d)` | AA fill from an SDF (1 inside) |
| `float stroke(float d, float w)` | AA outline of width `w` |
| `float glow(float d, float r, float k)` | `pow(r / abs(d), k)` — the music-viz glow; HDR by design |

### Domain manipulation

| Function | Description |
|---|---|
| `vec2 cuv(vec2 uv)` | `[0,1]²` → centered aspect-correct coords |
| `mat2 rot2(float a)` / `vec2 rot(vec2 p, float a)` | rotation |
| `vec2 dir(float a)` | unit vector `(cos a, sin a)` |
| `vec2 kale(vec2 p, float n)` | fold into `n`-fold kaleidoscope sector |
| `vec2 polar(vec2 p)` | → `(radius, angle/tau in [0,1))` |
| `vec2 tile(vec2 p, float n)` | repeat domain, returns cell-local coords |
| `vec2 fisheye(vec2 uv, float k)` | barrel distortion around center |
| `vec2 shake(float amt, float t)` | jittery offset — screen shake: `uv + shake(kick_env*0.02, iTime)` |

### Audio access

| Function | Description |
|---|---|
| `float spectrum(float x)` | smoothed log-frequency spectrum, `x ∈ [0,1]` ≈ 20 Hz→18 kHz |
| `float spectrumRaw(float x)` | unsmoothed |
| `float wave(float x)` | waveform sample in `[-1,1]` |
| `float spectrogram(float x, float age)` | history: `age ∈ [0,1]` ≈ now→4.3 s ago |
| `float bandTex(float lo, float hi)` | average of `spectrum` over `[lo,hi]` (8 taps) |

### Post & utility

| Function | Description |
|---|---|
| `vec3 chromab(sampler2D t, vec2 uv, float amt)` | radial chromatic aberration |
| `vec4 blur9(sampler2D t, vec2 uv, vec2 dirpx)` | 9-tap separable Gaussian; `dirpx` in pixels, e.g. `vec2(1,0)/iRes` horizontally — chain two passes for bloom |
| `float vignette(vec2 uv, float k)` | multiplicative edge darkening |
| `float grain(vec2 uv, float t)` | animated film grain in `[0,1]` |
| `float tri01(float x)` / `float sqr01(float x)` | triangle / square waves of `fract(x)` |
| `float pulse01(float x, float c, float w)` | smooth bump at `c` of width `w` |

---

## 8. Recipes

**Kick detection** (dubstep/riddim tuned):
```wvz
signal kick  = trigger(bassflux, 1.3, 0.14)
signal punch = env(kick, 0.30)            # percussive envelope
```

**Trails / feedback** — persistent buffer + `self`:
```wvz
buffer trail { persistent: true }
pass fade {
  target: trail
  inputs: self
  shader: """
    vec4 render(vec2 uv) {
      vec2 z = (uv - 0.5) * (1.0 - punch*0.02) + 0.5;   // feedback zoom
      return texture(self_tex, z) * 0.94;                // decay
    }
  """
}
```

**Two-pass bloom**:
```wvz
buffer bloomA { scale: 0.25 }
buffer bloomB { scale: 0.25 }
pass bh { target: bloomA  inputs: scene
  shader: """vec4 render(vec2 uv){ return blur9(scene, uv, vec2(1,0)/iRes); }""" }
pass bv { target: bloomB  inputs: bloomA
  shader: """vec4 render(vec2 uv){ return blur9(bloomA, uv, vec2(0,1)/iRes); }""" }
# then add bloomB onto scene in image
```

**Strobe with per-hit color**:
```wvz
signal hue   = latch(kick, rand())
signal flash = env(kick, 0.08)
# in shader: col += hsv2rgb(vec3(hue, 0.7, 1.0)) * flash * 4.0;
```

**Audio-warped time** — everything speeds up when the bass hits:
```wvz
signal wtime = accum(0.4 + smooth(bass, 0.05, 0.3) * 3.0)
```

**Beat-synced kaleidoscope step**:
```wvz
signal segs = 4 + 2 * counter(everyn(kick, 4), 5)
```

**Impactful drops with low-level action** — keep lows subtle, make the drop slam
(see the §3.1 dynamics note):
```wvz
signal impact = pow(clamp(drop, 0.0, 1.5), 1.3)    # ~0 in steady parts, surges on the drop
signal lows   = pow(band(30, 120), 2.0)            # gentle at low bass, huge on the drop
# in a shader:  col *= 0.5 + lows * 2.0;  col += flash * impact * 6.0;
#               vec2 suv = uv + shake(impact * 0.012, iTime);
```

**Per-frequency separation** — sample the master-normalized spectrum, not the
self-gained bands, so each frequency keeps its real weight:
```wvz
# in a shader, for a bar/point at normalized frequency fx in [0,1] (20 Hz→18 kHz):
#   float h = pow(spectrum(fx), 1.8);     // bass reads tall, mids/air read short
```

**Peak-hold caps** — a persistent buffer remembers each bar's height and lets it
fall slowly (the classic analyzer peak indicator):
```wvz
buffer peaks { persistent: true  filter: nearest }
pass hold {
  target: peaks
  inputs: self
  shader: """
    vec4 render(vec2 uv) {
      float prev = texture(self_tex, uv).r - iDt * 0.4;   // fall rate / sec
      float now  = pow(spectrum(uv.x), 1.8);              // current bar height
      return vec4(max(prev, now), 0.0, 0.0, 1.0);
    }
  """
}
# later passes read texture(peaks, vec2(fx, 0.5)).r for the cap position
```

**Inward circular discrete spectrum** — N bars around a ring, growing toward the
center, frequency mapped to angle:
```wvz
# in a pass shader:
#   vec2 p = cuv(uv);  float ang = atan(p.y, p.x);                 // -pi..pi
#   float bins = 96.0;
#   float fx  = floor((ang / 6.2831853 + 0.5) * bins) / bins;      // discrete sector → freq
#   float h   = pow(spectrum(fx), 1.8) * (0.5 + drop * 0.8);       // bar height (separated + dynamic)
#   float inner = 0.95 - h * 0.55;                                 // bars grow INWARD on loud
#   float bar = step(inner, length(p)) * step(length(p), 0.95);
```

---

## 9. Running

```
wayviz <preset.wvz>            run windowed (toggle fullscreen with f)
wayviz --background <p.wvz>    wallpaper mode (wlr-layer-shell, background layer)
wayviz --fullscreen <p.wvz>    start fullscreen
wayviz --source ID|NAME <p>    capture a specific audio node instead of the default
                               sink's monitor. NAME is a substring of a node
                               name/description; ID matches a node id/serial (see
                               `list audio`). The node is *followed by its stable name*,
                               so the capture re-binds automatically when it stops and
                               restarts (e.g. a browser resuming playback gets a fresh
                               id but the same name); a NAME that isn't playing yet binds
                               when it appears. Sinks are tapped via their monitor;
                               sources and app output streams are tapped directly.
                               Prefer NAME for a selection that survives restarts.
wayviz --monitor NAME <p>      place the surface on a specific output (e.g. DP-1); applies
                               to --fullscreen and --background (see `list monitors`)
wayviz --transparent <p>       transparent background: the final image's alpha is keyed to
                               pixel luminance (dark areas become see-through, bright effects
                               stay solid; premultiplied/clean `over`), so the desktop shows
                               through. Works windowed or with --background; some compositors
                               force fullscreen surfaces opaque. Applies to every preset with
                               no preset changes.
wayviz --additive <p>          same luminance key as --transparent but non-premultiplied, so
                               bright effects ADD/glow over the desktop (brighter, more neon —
                               can over-brighten a light wallpaper)
wayviz --opacity F <p>         global alpha 0..1 (default 1). Alone it makes the whole frame
                               uniformly translucent; with --transparent it scales the
                               luminance key; with --additive it also dims the glow itself.
wayviz list audio             list capturable audio nodes (sinks, sources, app outputs)
                               with id / kind / name — pass one to --source
wayviz list monitors          list connected outputs with name / resolution / position —
                               pass a name to --monitor
wayviz --check <p.wvz>         validate: parse, codegen, GL-compile; exit != 0 on error
wayviz --dump-glsl <p.wvz>     print all generated GLSL
wayviz --width N --height N    initial window size (default 1280×720)
wayviz --no-vsync              uncapped frame rate
wayviz --max-fps N             cap the frame rate to N fps (0 = uncapped; pairs with
                               --no-vsync to throttle below the display refresh)
wayviz --fps                   print FPS to stdout once per second
```

| Key | Action |
|---|---|
| `q` / `Esc` | quit |
| `f` | toggle fullscreen |
| `r` | force reload preset (auto hot-reload is always on) |
| `s` | save a PNG screenshot to `~/Pictures` (transparent bg + true colors with `--transparent`/`--additive`; else opaque) |
| `space` | pause/resume `time` (audio features keep flowing) |
| `+` / `-` | adjust `gain` |

---

## 10. Execution model (precise semantics)

Per frame, in order:

1. Audio thread has been appending captured samples to a ring buffer;
   the render thread drains it, runs the FFT (2048-point, Hann, ~60 Hz hop)
   and updates all features of §3.1.
2. Params are loaded, then **signals evaluate in declaration order**.
3. Particle `spawn` rates evaluate; each system respawns
   `floor(accumulated)` particles into its pool (a ring cursor recycles
   slots oldest-first), then its GPU update pass runs.
4. Render items (passes & particle draws) execute in declaration order;
   non-persistent buffers were cleared at frame start.
5. `image` renders to the swapchain; buffers read as `self` swap.

Stateful signal functions keep state across frames but are **reset on
reload**. Shader compile errors on hot-reload never kill the session.
