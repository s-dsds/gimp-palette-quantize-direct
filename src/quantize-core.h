/*
 * quantize-core.h
 *
 * GIMP- and GEGL-operation-independent palette-quantization core. It operates
 * on an interleaved R'G'B'A float buffer (sRGB, straight alpha) and contains
 * the exact same matching / dithering / alpha logic as the GEGL op in the
 * sibling project, restructured so the heavy match path can be multithreaded
 * explicitly (the GEGL op got threading for free from GEGL; a direct plug-in
 * has to do it itself).
 *
 * The enum *values* mirror the GEGL op's enums so behavior is identical.
 */

#ifndef QUANTIZE_CORE_H
#define QUANTIZE_CORE_H

#include <glib.h>

G_BEGIN_DECLS

typedef enum
{
  PQ_METRIC_SRGB,
  PQ_METRIC_LINEAR,
  PQ_METRIC_LAB,
  PQ_METRIC_OKLAB
} PqMetric;

typedef enum
{
  PQ_DITHER_NONE,
  PQ_DITHER_ORDERED,
  PQ_DITHER_BLUENOISE,
  PQ_DITHER_FS,
  PQ_DITHER_ATKINSON,
  PQ_DITHER_JJN,
  PQ_DITHER_STUCKI,
  PQ_DITHER_SIERRA
} PqDither;

typedef enum
{
  PQ_ALPHA_PRESERVE,
  PQ_ALPHA_OPAQUE,
  PQ_ALPHA_COMPOSITE,
  PQ_ALPHA_DIR_PAINT,
  PQ_ALPHA_DIR_TINT,
  PQ_ALPHA_BEVEL
} PqAlpha;

typedef struct _PqCache PqCache;

/* Build a cache from `n` sRGB palette colors (interleaved, n*3 floats in 0..1)
 * in the chosen metric space. Returns NULL only if n == 0. */
PqCache * pq_cache_new            (const gfloat *srgb, guint n, gint metric);
void      pq_cache_free           (PqCache *c);

/* Optional parameters used by some alpha modes (safe defaults are set by _new). */
void      pq_cache_set_background (PqCache *c, const gfloat bg[3]);
void      pq_cache_set_directional(PqCache *c, const gfloat dir_col[4][3],
                                   gfloat direction_rad, gfloat width,
                                   gfloat relief, gfloat threshold);

/* Quantize `buf` (w*h interleaved R'G'B'A float) in place. The non
 * error-diffusion path runs on `max_threads` worker threads (<=0 = autodetect);
 * error-diffusion and the directional source build stay serial (order-dependent
 * / global), matching the GEGL op. */
void      pq_process              (const PqCache *c, gfloat *buf, glong w, glong h,
                                   gint dither, gboolean serpentine, gint alpha,
                                   gfloat strength, gint max_threads);

gboolean  pq_needs_whole_image    (gint dither, gint alpha);

G_END_DECLS

#endif /* QUANTIZE_CORE_H */
