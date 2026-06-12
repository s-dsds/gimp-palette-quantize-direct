# Palette Quantize (direct) — single-binary, destructive GIMP 3 plug-in

This is a **fork** of the GEGL-op-based `gimp-palette-quantize` (sibling
directory). It does the same palette quantization, dithering, alpha and
bevel/directional work, but as a **single plug-in binary that processes the
drawable itself** — no separate GEGL operation.

Menu: **Filters > Color > Quantize to Palette (direct)…**

## Why this exists / how it differs

The original investigation question was *"is GEGL required, and would a direct
plug-in be faster?"* Findings:

- **GEGL is required only for non-destructive, on-canvas, re-editable filters.**
  In GIMP 3.2 those *are* GEGL operations. This fork is therefore
  **destructive**: it applies once and bakes the result.
- **Raw throughput is dominated by the nearest-color matching loop.** GEGL's
  win is *free multithreading*. A naive direct loop is ~4× slower. This fork
  adds its **own multithreading**, so it is actually faster than the GEGL op for
  a one-shot bake:

  | Path (2000×2000, 64 colors, none/opaque/sRGB) | Mpix/s |
  |---|---|
  | GEGL op (multithreaded) | 16.5 |
  | this fork, 1 thread | 8.5 |
  | **this fork, all threads** | **49.4** |

- It **owns its whole dialog**, so it shows the **palette swatches** and lets you
  **exclude individual colors** before quantizing (the "remove some colors"
  wish) — something the live GEGL filter's auto-generated UI can't do (that one
  only knows the palette as a `#rrggbb;…` string).

### Trade-offs vs. the GEGL version

| | GEGL op version | this direct fork |
|---|---|---|
| Non-destructive, on-canvas, re-editable | ✅ | ❌ (destructive) |
| Single binary, no `gegl-0.4/plug-ins` `.so` | ❌ | ✅ |
| Palette swatch view + exclude colors in dialog | ❌ | ✅ |
| Multithreaded | ✅ (via GEGL) | ✅ (own thread pool) |
| One-shot speed (no re-render on zoom/pan) | — | ✅ |

Use the GEGL version when you want a live, adjustable filter; use this one to
bake a palette fast with full control over which colors are allowed.

## Correctness

The math is a near-verbatim lift of the GEGL op's algorithms (`quantize-core.c`)
and produces **bit-identical** output for the position-based modes
(none / ordered / blue-noise) across all metrics and alpha modes. Error
diffusion is *equivalent in quality* (same density, mean-preserving, no seams)
but not bit-identical, because a single whole-image raster pass decomposes the
diffusion differently from GEGL's internal tiling.

> Keep `quantize-core.c` in sync with the sibling project's
> `gegl-palette-quantize.c` if you change the algorithms.

## Features

Same as the GEGL version: metric (sRGB / linear / CIE Lab / OKLab), dithering
(none / ordered / blue-noise / Floyd-Steinberg / Atkinson / Jarvis / Stucki /
Sierra + serpentine), alpha (opaque [default] / preserve / composite /
directional paint / directional tint / bevel), hard-edge threshold, strength,
and the four directional colors + direction / width / relief. Exact O(n)
matching, ties → lowest index, designed for palettes ≤ 256 colors.

Operates on **RGB/RGBA** drawables and respects the current selection.

## Build & install (Flatpak GIMP)

```bash
./build-install-flatpak.sh        # deps + build + install + verify
```

Installs one binary to `~/.config/GIMP/<ver>/plug-ins/gimp-palette-quantize-direct/`.
Restart GIMP. (For a native GIMP 3 dev environment: `meson setup build &&
meson compile -C build`, then copy `build/src/gimp-palette-quantize-direct` into
your GIMP `plug-ins` dir.)
