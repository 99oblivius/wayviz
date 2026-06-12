# wayviz

A GPU audio visualizer for Wayland, written in C11. It is built on
wayland-client with EGL/OpenGL ES 3 and native PipeWire capture, and needs no
SDL or X11.

Visuals are programmable. Each one is a preset in WVZ, a small language where
CPU-side audio signals drive GPU render passes and particle systems over HDR
buffers with feedback and bloom. Presets reload on save while music plays.

<p align="center">
  <img src="docs/examples/spectrumring.png" width="49%" alt="spectrumring preset">
  <img src="docs/examples/pulsebars.png" width="49%" alt="pulsebars preset">
</p>

```sh
wayviz presets/bassdrop.wvz
```

## Features

- Wayland window, `--fullscreen`, or `--background` wallpaper mode (wlr-layer-shell).
- Transparent compositing: `--transparent` (luminance key) or `--additive` (glow),
  scaled by `--opacity`, so the desktop shows through.
- PipeWire capture of the default sink, or a chosen node via `--source` that
  re-binds when a stream stops and resumes. Several instances can run at once.
- DSP for bass music: log-frequency spectrum and bands, spectral and bass flux,
  onset/beat detection, a BPM estimate, build-to-drop dynamics, and auto-gain.
- WVZ language: stateful signal operators (`env`, `trigger`, `latch`, `accum`),
  a multi-pass HDR render graph, GPU particles, feedback buffers, and
  spectrum/waveform/spectrogram textures.
- Hot reload that keeps the previous preset when an edit is broken.
- Headless validation: `--check` (parse, codegen, GL compile) and `--dump-glsl`.

## Building

Dependencies (Arch, in `extra`): `wayland`, `wayland-protocols`, `libglvnd`,
`libpipewire`, `libxkbcommon`, plus `gcc`, `make`, `pkg-config`, `wayland-scanner`.

```sh
make            # builds ./wayviz
make test       # parser and signal-runtime unit tests
sudo make install
```

## Usage

```
wayviz [options] <preset.wvz>
wayviz list <audio|monitors>          # enumerate capturable nodes / outputs

--source ID|NAME   capture a specific audio node (default: the default sink)
--monitor NAME     place fullscreen/background on a specific output
--transparent      luminance-key the background transparent
--additive         like --transparent, but effects glow over the desktop
--opacity F        global alpha 0..1 (uniform translucency, or dims --additive)
--background       run as wallpaper (layer-shell)
--fullscreen       start fullscreen
--width/--height   initial window size
--no-vsync         uncapped frame rate
--max-fps N        cap the frame rate to N fps (0 = uncapped)
--fps              print FPS once per second
--check / --dump-glsl   headless validate / print generated GLSL
```

| Key | Action |
|---|---|
| `q` / `Esc` | quit |
| `f` | toggle fullscreen |
| `r` | reload preset |
| `s` | save a PNG screenshot to `~/Pictures` |
| `space` | pause visual time |
| `+` / `-` | gain |

Screenshots are saved as PNG to `~/Pictures`. With `--transparent` or `--additive`
the background is transparent while the visible colors stay true (so the image
reads correctly on any backdrop); otherwise it is opaque.

## Presets

The presets in [`presets/`](presets/) are a starting point, not a fixed set.
They are meant to be read, edited, and added to. For example:

| Preset | What it does |
|---|---|
| `bassdrop.wvz` | sub-bass core with kick shockwaves and ember bursts |
| `hyperglitch.wvz` | spectrogram tunnel with datamosh glitches on onsets |
| `spectrumring.wvz` | inward discrete-frequency ring with peak-hold bars |

The language reference is in [`docs/LANGUAGE.md`](docs/LANGUAGE.md): signal
operators, builtin uniforms, stdlib functions, and pass/particle options, with
recipes. A minimal preset is a signal and a shader:

```wvz
signal punch = env(trigger(bassflux, 1.3, 0.12), 0.3)
image {
  shader: """
    vec4 render(vec2 uv) {
      vec2 p = cuv(uv);
      float d = length(p) - 0.3 - punch * 0.2;
      return vec4(palette_neon(iTime * 0.05) * glow(d, 0.04, 1.4), 1.0);
    }
  """
}
```

## License

[MIT](LICENSE) (c) 2026 99oblivius.
