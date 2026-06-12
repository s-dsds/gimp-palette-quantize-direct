/*
 * quantize-core.c  — see quantize-core.h.
 *
 * This is a near-verbatim lift of the matching / dithering / alpha algorithms
 * from the GEGL op (sibling project's gegl-palette-quantize.c), reorganized so
 * the per-pixel match loop can be split across threads. Keep the two in sync if
 * you change the algorithms (they intentionally produce identical output).
 */

#include "quantize-core.h"

#include <babl/babl.h>
#include <math.h>
#include <string.h>

struct _PqCache
{
  gint        metric;
  guint       n;
  gfloat     *srgb;          /* n*3, sRGB 0..1 — written to the output      */
  gfloat     *coord;         /* n*3, palette in the metric space            */
  const Babl *fish;          /* "R'G'B' float" -> metric (linear/Lab only)  */
  gfloat      amp;           /* ordered-dither amplitude                    */
  gfloat      bg[3];         /* composite background (sRGB)                 */
  gfloat      dir_col[4][3]; /* directional colors: 0=top 1=right 2=bot 3=left */
  gfloat      dir;           /* direction, radians                          */
  gfloat      relief;
  gfloat      width;
  gfloat      threshold;
};

/* ----------------------------------------------------------------- dithering */

static const gint bayer8[8][8] = {
  {  0, 32,  8, 40,  2, 34, 10, 42 },
  { 48, 16, 56, 24, 50, 18, 58, 26 },
  { 12, 44,  4, 36, 14, 46,  6, 38 },
  { 60, 28, 52, 20, 62, 30, 54, 22 },
  {  3, 35, 11, 43,  1, 33,  9, 41 },
  { 51, 19, 59, 27, 49, 17, 57, 25 },
  { 15, 47,  7, 39, 13, 45,  5, 37 },
  { 63, 31, 55, 23, 61, 29, 53, 21 }
};

static inline gfloat
ign (gint x, gint y)
{
  gfloat f = 0.06711056f * (gfloat) x + 0.00583715f * (gfloat) y;
  return fmodf (52.9829189f * fmodf (f, 1.0f), 1.0f);
}

static inline gfloat
ordered_offset (gint pattern, gint x, gint y, gfloat amp)
{
  switch (pattern)
    {
    case 1:  return (((bayer8[y & 7][x & 7] + 0.5f) / 64.0f) - 0.5f) * amp;
    case 2:  return (ign (x, y) - 0.5f) * amp;
    default: return 0.0f;
    }
}

typedef struct { gint dx, dy, w; } DiffTap;

static const DiffTap K_FS[]  = { {1,0,7},{-1,1,3},{0,1,5},{1,1,1} };
static const DiffTap K_ATK[] = { {1,0,1},{2,0,1},{-1,1,1},{0,1,1},{1,1,1},{0,2,1} };
static const DiffTap K_JJN[] = { {1,0,7},{2,0,5},{-2,1,3},{-1,1,5},{0,1,7},{1,1,5},
                                 {2,1,3},{-2,2,1},{-1,2,3},{0,2,5},{1,2,3},{2,2,1} };
static const DiffTap K_STK[] = { {1,0,8},{2,0,4},{-2,1,2},{-1,1,4},{0,1,8},{1,1,4},
                                 {2,1,2},{-2,2,1},{-1,2,2},{0,2,4},{1,2,2},{2,2,1} };
static const DiffTap K_SIE[] = { {1,0,5},{2,0,3},{-2,1,2},{-1,1,4},{0,1,5},{1,1,4},
                                 {2,1,3},{-1,2,2},{0,2,3},{1,2,2} };

static void
diffusion_kernel (gint dither, const DiffTap **taps, gint *n, gint *divisor)
{
  switch (dither)
    {
    case PQ_DITHER_ATKINSON: *taps = K_ATK; *n = G_N_ELEMENTS (K_ATK); *divisor = 8;  break;
    case PQ_DITHER_JJN:      *taps = K_JJN; *n = G_N_ELEMENTS (K_JJN); *divisor = 48; break;
    case PQ_DITHER_STUCKI:   *taps = K_STK; *n = G_N_ELEMENTS (K_STK); *divisor = 42; break;
    case PQ_DITHER_SIERRA:   *taps = K_SIE; *n = G_N_ELEMENTS (K_SIE); *divisor = 32; break;
    case PQ_DITHER_FS:
    default:                 *taps = K_FS;  *n = G_N_ELEMENTS (K_FS);  *divisor = 16; break;
    }
}

static inline gboolean
is_error_diffusion (gint dither)
{
  return dither >= PQ_DITHER_FS;
}

gboolean
pq_needs_whole_image (gint dither, gint alpha)
{
  return is_error_diffusion (dither) || alpha >= PQ_ALPHA_DIR_PAINT;
}

/* ------------------------------------------------------------------- metrics */

static const gchar *
metric_format (gint metric)
{
  switch (metric)
    {
    case PQ_METRIC_LINEAR: return "RGB float";
    case PQ_METRIC_LAB:    return "CIE Lab float";
    case PQ_METRIC_OKLAB:  return "Oklab float";   /* not used; manual instead */
    case PQ_METRIC_SRGB:
    default:               return "R'G'B' float";
    }
}

static inline gfloat
srgb_to_linear (gfloat c)
{
  return (c <= 0.04045f) ? c / 12.92f : powf ((c + 0.055f) / 1.055f, 2.4f);
}

/* Manual OKLab from sRGB (babl's "Oklab float" is broken in this stack). */
static void
rgb_to_oklab (const gfloat *rgb, gfloat *o)
{
  gfloat r = srgb_to_linear (rgb[0]);
  gfloat g = srgb_to_linear (rgb[1]);
  gfloat b = srgb_to_linear (rgb[2]);

  gfloat l = 0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b;
  gfloat m = 0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b;
  gfloat s = 0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b;

  l = cbrtf (l); m = cbrtf (m); s = cbrtf (s);

  o[0] = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
  o[1] = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
  o[2] = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
}

/* babl_process on a const fish is thread-safe; rgb_to_oklab is pure — so this
 * may be called concurrently on disjoint slices. */
static void
convert_to_metric (const PqCache *c, const gfloat *srgb, gfloat *out, glong n)
{
  switch (c->metric)
    {
    case PQ_METRIC_OKLAB:
      for (glong i = 0; i < n; i++)
        rgb_to_oklab (srgb + i * 3, out + i * 3);
      break;
    case PQ_METRIC_SRGB:
      memcpy (out, srgb, (gsize) n * 3 * sizeof (gfloat));
      break;
    default:
      babl_process (c->fish, srgb, out, n);
      break;
    }
}

static inline gfloat
sqdist3 (const gfloat *a, const gfloat *b)
{
  gfloat d0 = a[0] - b[0];
  gfloat d1 = a[1] - b[1];
  gfloat d2 = a[2] - b[2];
  return d0 * d0 + d1 * d1 + d2 * d2;
}

static inline guint
nearest_exact (const gfloat *p, const PqCache *c)
{
  guint  best   = 0;
  gfloat best_d = G_MAXFLOAT;

  for (guint i = 0; i < c->n; i++)
    {
      gfloat d = sqdist3 (p, c->coord + i * 3);
      if (d < best_d) { best_d = d; best = i; }
    }
  return best;
}

/* --------------------------------------------------------------------- cache */

PqCache *
pq_cache_new (const gfloat *srgb, guint n, gint metric)
{
  PqCache    *c;
  const Babl *fmt;

  if (n == 0)
    return NULL;

  c = g_new0 (PqCache, 1);
  fmt = babl_format (metric_format (metric));

  c->metric = metric;
  c->n      = n;
  c->srgb   = g_new (gfloat, (gsize) n * 3);
  c->coord  = g_new (gfloat, (gsize) n * 3);
  c->fish   = babl_fish (babl_format ("R'G'B' float"), fmt);

  c->bg[0] = c->bg[1] = c->bg[2] = 1.0f;
  c->dir_col[0][0] = c->dir_col[0][1] = c->dir_col[0][2] = 1.0f;
  c->dir_col[1][0] = c->dir_col[1][1] = c->dir_col[1][2] = 0.5f;
  c->dir_col[2][0] = c->dir_col[2][1] = c->dir_col[2][2] = 0.0f;
  c->dir_col[3][0] = c->dir_col[3][1] = c->dir_col[3][2] = 0.5f;
  c->dir       = 0.0f;
  c->relief    = 0.5f;
  c->width     = 4.0f;
  c->threshold = 0.5f;

  memcpy (c->srgb, srgb, (gsize) n * 3 * sizeof (gfloat));
  convert_to_metric (c, c->srgb, c->coord, n);

  c->amp = 0.0f;
  if (n > 1)
    {
      gfloat acc = 0.0f;
      for (guint i = 0; i < n; i++)
        {
          gfloat best = G_MAXFLOAT;
          for (guint j = 0; j < n; j++)
            if (j != i)
              {
                gfloat d = sqdist3 (c->coord + i * 3, c->coord + j * 3);
                if (d < best) best = d;
              }
          acc += sqrtf (best);
        }
      c->amp = acc / n;
    }

  return c;
}

void
pq_cache_free (PqCache *c)
{
  if (! c)
    return;
  g_free (c->srgb);
  g_free (c->coord);
  g_free (c);
}

void
pq_cache_set_background (PqCache *c, const gfloat bg[3])
{
  c->bg[0] = bg[0]; c->bg[1] = bg[1]; c->bg[2] = bg[2];
}

void
pq_cache_set_directional (PqCache *c, const gfloat dir_col[4][3],
                          gfloat direction_rad, gfloat width,
                          gfloat relief, gfloat threshold)
{
  for (gint i = 0; i < 4; i++)
    for (gint k = 0; k < 3; k++)
      c->dir_col[i][k] = dir_col[i][k];
  c->dir       = direction_rad;
  c->width     = width;
  c->relief    = relief;
  c->threshold = threshold;
}

/* ----------------------------------------------- directional source building */

static void
blur_alpha (const gfloat *buf, glong w, glong h, gint r, gint iters, gfloat *hgt)
{
  gfloat *tmp;
  gfloat  inv;

  for (gsize i = 0; i < (gsize) w * h; i++)
    hgt[i] = buf[i * 4 + 3];

  if (r < 1 || iters < 1)
    return;

  tmp = g_new (gfloat, (gsize) w * h);
  inv = 1.0f / (2.0f * r + 1.0f);

  for (gint it = 0; it < iters; it++)
    {
      for (glong y = 0; y < h; y++)
        {
          const gfloat *row = hgt + (gsize) y * w;
          gfloat       *out = tmp + (gsize) y * w;
          gfloat        acc = 0.0f;
          for (glong k = -r; k <= r; k++)
            acc += row[CLAMP (k, 0, w - 1)];
          for (glong x = 0; x < w; x++)
            {
              out[x] = acc * inv;
              acc += row[CLAMP (x + r + 1, 0, w - 1)] - row[CLAMP (x - r, 0, w - 1)];
            }
        }
      for (glong x = 0; x < w; x++)
        {
          gfloat acc = 0.0f;
          for (glong k = -r; k <= r; k++)
            acc += tmp[(gsize) CLAMP (k, 0, h - 1) * w + x];
          for (glong y = 0; y < h; y++)
            {
              hgt[(gsize) y * w + x] = acc * inv;
              acc += tmp[(gsize) CLAMP (y + r + 1, 0, h - 1) * w + x]
                   - tmp[(gsize) CLAMP (y - r, 0, h - 1) * w + x];
            }
        }
    }
  g_free (tmp);
}

static void
blend_dir (const PqCache *c, gfloat vx, gfloat vy, gfloat out[3])
{
  gfloat ca = cosf (-c->dir), sa = sinf (-c->dir);
  gfloat rx = vx * ca - vy * sa;
  gfloat ry = vx * sa + vy * ca;
  gfloat wR = fmaxf (0.0f, rx), wL = fmaxf (0.0f, -rx);
  gfloat wT = fmaxf (0.0f, -ry), wB = fmaxf (0.0f, ry);
  gfloat sum = wR + wL + wT + wB;

  if (sum < 1e-6f)
    {
      for (gint k = 0; k < 3; k++)
        out[k] = 0.25f * (c->dir_col[0][k] + c->dir_col[1][k] +
                          c->dir_col[2][k] + c->dir_col[3][k]);
      return;
    }

  for (gint k = 0; k < 3; k++)
    out[k] = (c->dir_col[0][k] * wT + c->dir_col[1][k] * wR +
              c->dir_col[2][k] * wB + c->dir_col[3][k] * wL) / sum;
}

static void
build_src_normal (const PqCache *c, const gfloat *buf, gfloat *src,
                  glong w, glong h, gint amode)
{
  gint    r     = (gint) (c->width + 0.5f);
  gfloat *hgt   = g_new (gfloat, (gsize) w * h);
  gfloat  bgain = 1.5f * (c->width + 1.0f);
  gfloat  Lx    = cosf (c->dir);
  gfloat  Ly    = -sinf (c->dir);

  blur_alpha (buf, w, h, r, 3, hgt);

  for (glong y = 0; y < h; y++)
    for (glong x = 0; x < w; x++)
      {
        gsize         p   = (gsize) y * w + x;
        const gfloat *px  = buf + p * 4;
        gfloat       *d   = src + p * 3;
        glong         xm  = CLAMP (x - 1, 0, w - 1);
        glong         xp  = CLAMP (x + 1, 0, w - 1);
        glong         ym  = CLAMP (y - 1, 0, h - 1) * w;
        glong         yp  = CLAMP (y + 1, 0, h - 1) * w;
        glong         yc  = y * w;
        gfloat gx = (hgt[ym + xp] + 2.0f * hgt[yc + xp] + hgt[yp + xp] -
                     hgt[ym + xm] - 2.0f * hgt[yc + xm] - hgt[yp + xm]) * 0.125f;
        gfloat gy = (hgt[yp + xm] + 2.0f * hgt[yp + x]  + hgt[yp + xp] -
                     hgt[ym + xm] - 2.0f * hgt[ym + x]  - hgt[ym + xp]) * 0.125f;
        gfloat nx = -gx, ny = -gy;
        gfloat mag = sqrtf (nx * nx + ny * ny);

        if (amode == PQ_ALPHA_BEVEL)
          {
            gfloat s = (nx * Lx + ny * Ly) * bgain;
            const gfloat *hl = c->dir_col[0];
            const gfloat *sh = c->dir_col[2];
            if (s >= 0.0f)
              {
                gfloat wgt = CLAMP (s, 0.0f, 1.0f) * c->relief;
                d[0] = px[0] + (hl[0] - px[0]) * wgt;
                d[1] = px[1] + (hl[1] - px[1]) * wgt;
                d[2] = px[2] + (hl[2] - px[2]) * wgt;
              }
            else
              {
                gfloat wgt = CLAMP (-s, 0.0f, 1.0f) * c->relief;
                d[0] = px[0] + (sh[0] - px[0]) * wgt;
                d[1] = px[1] + (sh[1] - px[1]) * wgt;
                d[2] = px[2] + (sh[2] - px[2]) * wgt;
              }
          }
        else
          {
            gfloat col[3];
            gfloat wgt = (amode == PQ_ALPHA_DIR_TINT) ? c->relief : 1.0f;
            if (mag > 1e-6f) blend_dir (c, nx / mag, ny / mag, col);
            else             blend_dir (c, 0.0f, 0.0f, col);
            d[0] = px[0] + (col[0] - px[0]) * wgt;
            d[1] = px[1] + (col[1] - px[1]) * wgt;
            d[2] = px[2] + (col[2] - px[2]) * wgt;
          }
      }
  g_free (hgt);
}

static void
build_src (const PqCache *c, const gfloat *buf, gfloat *src,
           glong w, glong h, gint amode)
{
  if (amode == PQ_ALPHA_DIR_PAINT ||
      amode == PQ_ALPHA_DIR_TINT  ||
      amode == PQ_ALPHA_BEVEL)
    {
      build_src_normal (c, buf, src, w, h, amode);
      return;
    }

  for (glong y = 0; y < h; y++)
    for (glong x = 0; x < w; x++)
      {
        gsize         p  = (gsize) y * w + x;
        const gfloat *px = buf + p * 4;
        gfloat        a  = px[3];
        gfloat       *d  = src + p * 3;

        if (amode == PQ_ALPHA_COMPOSITE && a < 1.0f)
          {
            gfloat ia = 1.0f - a;
            d[0] = px[0] * a + c->bg[0] * ia;
            d[1] = px[1] * a + c->bg[1] * ia;
            d[2] = px[2] * a + c->bg[2] * ia;
          }
        else
          {
            d[0] = px[0]; d[1] = px[1]; d[2] = px[2];
          }
      }
}

static inline gfloat
out_alpha (gint amode, gfloat a)
{
  return (amode == PQ_ALPHA_PRESERVE) ? a : 1.0f;
}

/* ------------------------------------------------ ordered/none (threadable) */

/* Process rows [y0, y1) of the whole-image buffer. `src` is the prebuilt
 * source (whole image); each band converts only its own slice to metric. */
static void
ordered_band (const PqCache *c, gfloat *buf, const gfloat *src,
              glong w, glong y0, glong y1, gint pattern, gint amode, gfloat strength)
{
  glong   bn = (y1 - y0) * w;
  gfloat *cm = g_new (gfloat, (gsize) bn * 3);

  convert_to_metric (c, src + (gsize) y0 * w * 3, cm, bn);

  for (glong y = y0; y < y1; y++)
    for (glong x = 0; x < w; x++)
      {
        gsize         p   = (gsize) y * w + x;
        gsize         lp  = (gsize) (y - y0) * w + x;
        gfloat       *px  = buf + p * 4;
        const gfloat *s   = src + p * 3;
        const gfloat *m   = cm + lp * 3;
        gfloat        a   = px[3];
        const gfloat *q;
        guint         idx;

        if (amode == PQ_ALPHA_PRESERVE)
          {
            if (a <= 0.0f) continue;
          }
        else if (a < c->threshold)
          {
            px[3] = 0.0f;
            continue;
          }

        if (pattern == 0)
          {
            idx = nearest_exact (m, c);
          }
        else
          {
            gfloat off = ordered_offset (pattern, (gint) x, (gint) y, c->amp);
            gfloat mm[3];
            mm[0] = m[0] + off; mm[1] = m[1] + off; mm[2] = m[2] + off;
            idx = nearest_exact (mm, c);
          }

        q = c->srgb + idx * 3;
        px[0] = s[0] + (q[0] - s[0]) * strength;
        px[1] = s[1] + (q[1] - s[1]) * strength;
        px[2] = s[2] + (q[2] - s[2]) * strength;
        px[3] = out_alpha (amode, a);
      }

  g_free (cm);
}

typedef struct
{
  const PqCache *c;
  gfloat        *buf;
  const gfloat  *src;
  glong          w, y0, y1;
  gint           pattern, amode;
  gfloat         strength;
} BandJob;

static gpointer
band_thread (gpointer data)
{
  BandJob *j = data;
  ordered_band (j->c, j->buf, j->src, j->w, j->y0, j->y1,
                j->pattern, j->amode, j->strength);
  return NULL;
}

static void
ordered_threaded (const PqCache *c, gfloat *buf, const gfloat *src,
                  glong w, glong h, gint pattern, gint amode, gfloat strength,
                  gint max_threads)
{
  gint     nthreads;
  glong    rows;
  GThread *threads[64];
  BandJob  jobs[64];
  gint     t, made = 0;

  if (max_threads <= 0)
    max_threads = (gint) g_get_num_processors ();
  nthreads = CLAMP (max_threads, 1, 64);
  /* Don't spin up more threads than rows, and keep bands chunky. */
  if (nthreads > (gint) ((h + 31) / 32))
    nthreads = MAX (1, (gint) ((h + 31) / 32));

  if (nthreads <= 1)
    {
      ordered_band (c, buf, src, w, 0, h, pattern, amode, strength);
      return;
    }

  rows = (h + nthreads - 1) / nthreads;
  for (t = 0; t < nthreads; t++)
    {
      glong y0 = (glong) t * rows;
      glong y1 = MIN (y0 + rows, h);
      if (y0 >= h) break;
      jobs[t] = (BandJob){ c, buf, src, w, y0, y1, pattern, amode, strength };
      threads[t] = g_thread_new ("pq-band", band_thread, &jobs[t]);
      made++;
    }
  for (t = 0; t < made; t++)
    g_thread_join (threads[t]);
}

/* ------------------------------------------------ error diffusion (serial) */

static void
diffuse_run (const PqCache *c, gfloat *buf, const gfloat *src, gfloat *wm,
             glong w, glong h, gint dither, gboolean serpentine,
             gint amode, gfloat strength)
{
  const DiffTap *taps;
  gint           ntaps, divisor;

  diffusion_kernel (dither, &taps, &ntaps, &divisor);

  for (glong y = 0; y < h; y++)
    {
      gboolean l2r = ! (serpentine && (y & 1));

      for (glong k = 0; k < w; k++)
        {
          glong         x   = l2r ? k : (w - 1 - k);
          gsize         p   = (gsize) y * w + x;
          gfloat       *px  = buf + p * 4;
          const gfloat *s   = src + p * 3;
          gfloat       *m   = wm + p * 3;
          gfloat        a   = px[3];
          const gfloat *q;
          guint         idx;
          gfloat        e0, e1, e2;

          if (amode == PQ_ALPHA_PRESERVE)
            {
              if (a <= 0.0f) continue;
            }
          else if (a < c->threshold)
            {
              px[3] = 0.0f;
              continue;
            }

          idx = nearest_exact (m, c);

          e0 = m[0] - c->coord[idx * 3 + 0];
          e1 = m[1] - c->coord[idx * 3 + 1];
          e2 = m[2] - c->coord[idx * 3 + 2];

          for (gint tp = 0; tp < ntaps; tp++)
            {
              gint    dx = l2r ? taps[tp].dx : -taps[tp].dx;
              glong   nx = x + dx;
              glong   ny = y + taps[tp].dy;
              gfloat  wf;
              gfloat *nb;

              if (nx < 0 || nx >= w || ny < 0 || ny >= h)
                continue;

              wf = (gfloat) taps[tp].w / (gfloat) divisor;
              nb = wm + ((gsize) ny * w + nx) * 3;
              nb[0] += e0 * wf;
              nb[1] += e1 * wf;
              nb[2] += e2 * wf;
            }

          q = c->srgb + idx * 3;
          px[0] = s[0] + (q[0] - s[0]) * strength;
          px[1] = s[1] + (q[1] - s[1]) * strength;
          px[2] = s[2] + (q[2] - s[2]) * strength;
          px[3] = out_alpha (amode, a);
        }
    }
}

/* --------------------------------------------------------------- entry point */

void
pq_process (const PqCache *c, gfloat *buf, glong w, glong h,
            gint dither, gboolean serpentine, gint alpha, gfloat strength,
            gint max_threads)
{
  glong   npix;
  gfloat *src;

  if (! c || w <= 0 || h <= 0)
    return;

  strength = CLAMP (strength, 0.0f, 1.0f);
  npix = w * h;
  src  = g_new (gfloat, (gsize) npix * 3);

  build_src (c, buf, src, w, h, alpha);

  if (is_error_diffusion (dither))
    {
      gfloat *wm = g_new (gfloat, (gsize) npix * 3);
      convert_to_metric (c, src, wm, npix);
      diffuse_run (c, buf, src, wm, w, h, dither, serpentine, alpha, strength);
      g_free (wm);
    }
  else
    {
      gint pattern = (dither == PQ_DITHER_ORDERED)   ? 1 :
                     (dither == PQ_DITHER_BLUENOISE) ? 2 : 0;
      ordered_threaded (c, buf, src, w, h, pattern, alpha, strength, max_threads);
    }

  g_free (src);
}
