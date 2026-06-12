/*
 * gimp-palette-quantize-direct.c
 *
 * GIMP 3.2+ plug-in that quantizes the selected drawable to a chosen GIMP
 * palette DESTRUCTIVELY, doing the pixel work itself (no separate GEGL
 * operation). It is the single-binary, self-contained counterpart to the
 * GEGL-op version in the sibling project.
 *
 * Differences from the GEGL-op version:
 *   - Single binary; no gegl-0.4/plug-ins .so to install.
 *   - Destructive only: applies once and bakes the result (no on-canvas,
 *     re-editable, non-destructive filter — that is what requires a GEGL op).
 *   - Owns its whole dialog, so it can show the palette swatches and let you
 *     exclude individual colors before quantizing.
 *   - Does its own multithreading (the GEGL version got that for free).
 *
 * The actual quantization math lives in quantize-core.c (kept identical to the
 * GEGL op's algorithms).
 */

#include <glib.h>
#include <math.h>
#include <string.h>
#include <libgimp/gimp.h>
#include <libgimp/gimpui.h>
#include <gegl.h>
#include <babl/babl.h>

#include "quantize-core.h"

#define PLUG_IN_PROC   "plug-in-palette-quantize-direct"
#define PLUG_IN_BINARY "gimp-palette-quantize-direct"

struct _PaletteQuantizeDirect
{
  GimpPlugIn parent_instance;
};

#define PALETTE_QUANTIZE_TYPE (palette_quantize_direct_get_type ())
G_DECLARE_FINAL_TYPE (PaletteQuantizeDirect, palette_quantize_direct,
                      PALETTE, QUANTIZE_DIRECT, GimpPlugIn)

static GList          * pqd_query_procedures (GimpPlugIn          *plug_in);
static GimpProcedure  * pqd_create_procedure (GimpPlugIn          *plug_in,
                                              const gchar         *name);
static GimpValueArray * pqd_run              (GimpProcedure       *procedure,
                                              GimpRunMode          run_mode,
                                              GimpImage           *image,
                                              GimpDrawable       **drawables,
                                              GimpProcedureConfig *config,
                                              gpointer             run_data);

G_DEFINE_TYPE (PaletteQuantizeDirect, palette_quantize_direct, GIMP_TYPE_PLUG_IN)
GIMP_MAIN (PALETTE_QUANTIZE_TYPE)

/* Per-palette-color inclusion flags, owned by the dialog and read by run().
 * NULL / mismatched length => use every palette color. */
static gboolean *g_included   = NULL;
static gint      g_included_n = 0;

static void
palette_quantize_direct_class_init (PaletteQuantizeDirectClass *klass)
{
  GimpPlugInClass *plug_in_class = GIMP_PLUG_IN_CLASS (klass);

  plug_in_class->query_procedures = pqd_query_procedures;
  plug_in_class->create_procedure = pqd_create_procedure;
}

static void
palette_quantize_direct_init (PaletteQuantizeDirect *self)
{
  (void) self;
}

static GList *
pqd_query_procedures (GimpPlugIn *plug_in)
{
  (void) plug_in;
  return g_list_append (NULL, g_strdup (PLUG_IN_PROC));
}

/* nick -> enum id (mirrors quantize-core.h). */
static gint
metric_id (const gchar *s)
{
  if (! g_strcmp0 (s, "linear"))  return PQ_METRIC_LINEAR;
  if (! g_strcmp0 (s, "cie-lab")) return PQ_METRIC_LAB;
  if (! g_strcmp0 (s, "oklab"))   return PQ_METRIC_OKLAB;
  return PQ_METRIC_SRGB;
}

static gint
dither_id (const gchar *s)
{
  static const gchar *names[] = { "none", "ordered", "blue-noise",
                                  "floyd-steinberg", "atkinson", "jarvis",
                                  "stucki", "sierra" };
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    if (! g_strcmp0 (s, names[i]))
      return (gint) i;
  return PQ_DITHER_NONE;
}

static gint
alpha_id (const gchar *s)
{
  static const gchar *names[] = { "preserve", "opaque", "composite",
                                  "dir-paint", "dir-tint", "bevel" };
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    if (! g_strcmp0 (s, names[i]))
      return (gint) i;
  return PQ_ALPHA_OPAQUE;
}

static GimpProcedure *
pqd_create_procedure (GimpPlugIn  *plug_in,
                      const gchar *name)
{
  GimpProcedure *procedure = NULL;

  if (g_strcmp0 (name, PLUG_IN_PROC) != 0)
    return NULL;

  procedure = gimp_image_procedure_new (plug_in, name,
                                        GIMP_PDB_PROC_TYPE_PLUGIN,
                                        pqd_run, NULL, NULL);

  gimp_procedure_set_image_types (procedure, "RGB*");
  gimp_procedure_set_sensitivity_mask (procedure,
                                       GIMP_PROCEDURE_SENSITIVE_DRAWABLE);
  gimp_procedure_set_menu_label (procedure, "Quantize to Palette (direct)...");
  gimp_procedure_add_menu_path (procedure, "<Image>/Filters/Color/");
  gimp_procedure_set_documentation (procedure,
                                    "Quantize the drawable to a GIMP palette (destructive, in-process)",
                                    "Maps every visible pixel of the selected drawable to the nearest "
                                    "color in a chosen GIMP palette, applied destructively. You can "
                                    "exclude individual palette colors in the dialog.",
                                    NULL);
  gimp_procedure_set_attribution (procedure, "sylvodsds", "sylvodsds", "2026");

  gimp_procedure_add_palette_argument (procedure, "palette", "_Palette",
                                       "Palette whose colors should be enforced",
                                       FALSE, NULL, TRUE, G_PARAM_READWRITE);

  {
    GimpChoice *metric = gimp_choice_new ();
    gimp_choice_add (metric, "srgb",    0, "sRGB Euclidean",       "Nearest color in sRGB (fast)");
    gimp_choice_add (metric, "linear",  1, "Linear RGB",           "Nearest color in linear-light RGB");
    gimp_choice_add (metric, "cie-lab", 2, "CIE Lab (perceptual)", "Nearest color in CIE Lab");
    gimp_choice_add (metric, "oklab",   3, "OKLab (perceptual)",   "Nearest color in OKLab");
    gimp_procedure_add_choice_argument (procedure, "metric", "_Metric",
                                        "Color space used to pick the nearest palette color",
                                        metric, "srgb", G_PARAM_READWRITE);
  }

  {
    GimpChoice *dither = gimp_choice_new ();
    gimp_choice_add (dither, "none",            0, "None",                 "Hard nearest-color quantization");
    gimp_choice_add (dither, "ordered",         1, "Ordered (Bayer 8x8)",  "Position-based ordered dithering");
    gimp_choice_add (dither, "blue-noise",      2, "Blue noise",           "Ordered dithering with a natural noise");
    gimp_choice_add (dither, "floyd-steinberg", 3, "Floyd-Steinberg",      "Error diffusion");
    gimp_choice_add (dither, "atkinson",        4, "Atkinson",             "Error diffusion, clean flats");
    gimp_choice_add (dither, "jarvis",          5, "Jarvis-Judice-Ninke",  "Large-kernel error diffusion");
    gimp_choice_add (dither, "stucki",          6, "Stucki",               "Large-kernel error diffusion");
    gimp_choice_add (dither, "sierra",          7, "Sierra",               "Balanced error diffusion");
    gimp_procedure_add_choice_argument (procedure, "dither", "_Dithering",
                                        "Dithering method used to distribute quantization error",
                                        dither, "none", G_PARAM_READWRITE);
  }

  gimp_procedure_add_boolean_argument (procedure, "serpentine", "Serpe_ntine scan",
                                       "Alternate row direction for error-diffusion dithers",
                                       FALSE, G_PARAM_READWRITE);

  {
    GimpChoice *alpha = gimp_choice_new ();
    gimp_choice_add (alpha, "preserve",  0, "Preserve alpha",            "Quantize color, keep original alpha");
    gimp_choice_add (alpha, "opaque",    1, "Opaque (ignore alpha)",     "Quantize own color, output opaque");
    gimp_choice_add (alpha, "composite", 2, "Composite over background", "Blend over background, then quantize");
    gimp_choice_add (alpha, "dir-paint", 3, "Directional paint (by shape)", "Color each stroke by its surface normal");
    gimp_choice_add (alpha, "dir-tint",  4, "Directional tint (by shape)",  "Directional paint blended over original");
    gimp_choice_add (alpha, "bevel",     5, "Bevel / emboss",            "3D bevel: highlight lit side, shadow opposite");
    gimp_procedure_add_choice_argument (procedure, "alpha", "_Alpha",
                                        "How to treat alpha so the visible color is an exact palette color",
                                        alpha, "opaque", G_PARAM_READWRITE);
  }

  {
    GeglColor *white;
    gegl_init (NULL, NULL);
    white = gegl_color_new ("white");
    gimp_procedure_add_color_argument (procedure, "background", "_Background",
                                       "Backdrop color for the 'composite over background' mode",
                                       FALSE, white, G_PARAM_READWRITE);
  }

  {
    GeglColor *c_top    = gegl_color_new ("white");
    GeglColor *c_right  = gegl_color_new ("gray");
    GeglColor *c_bottom = gegl_color_new ("black");
    GeglColor *c_left   = gegl_color_new ("gray");
    gimp_procedure_add_color_argument (procedure, "color-top", "Top color",
                                       "Directional color toward the top / light", FALSE, c_top, G_PARAM_READWRITE);
    gimp_procedure_add_color_argument (procedure, "color-right", "Right color",
                                       "Directional color toward the right", FALSE, c_right, G_PARAM_READWRITE);
    gimp_procedure_add_color_argument (procedure, "color-bottom", "Bottom color",
                                       "Directional color toward the bottom / shadow", FALSE, c_bottom, G_PARAM_READWRITE);
    gimp_procedure_add_color_argument (procedure, "color-left", "Left color",
                                       "Directional color toward the left", FALSE, c_left, G_PARAM_READWRITE);
  }

  gimp_procedure_add_double_argument (procedure, "direction", "_Direction",
                                      "Lighting direction in degrees (directional modes)",
                                      0.0, 360.0, 0.0, G_PARAM_READWRITE);
  gimp_procedure_add_double_argument (procedure, "width", "_Width",
                                      "Spread/bevel width in pixels (directional / bevel modes)",
                                      0.0, 64.0, 4.0, G_PARAM_READWRITE);
  gimp_procedure_add_double_argument (procedure, "relief", "_Relief",
                                      "Strength of the directional tint / bevel shading",
                                      0.0, 1.0, 0.5, G_PARAM_READWRITE);
  gimp_procedure_add_double_argument (procedure, "threshold", "Alpha _threshold",
                                      "Hard-edge coverage cutoff (all modes except Preserve)",
                                      0.0, 1.0, 0.5, G_PARAM_READWRITE);
  gimp_procedure_add_double_argument (procedure, "strength", "_Strength",
                                      "Blend between the original color and nearest palette color",
                                      0.0, 1.0, 1.0, G_PARAM_READWRITE);

  return procedure;
}

/* ---------------------------------------------------------------- dialog UI */

static void
arg_set_visible (GimpProcedureDialog *dialog, const gchar *prop, gboolean visible)
{
  GtkWidget *w = gimp_procedure_dialog_get_widget (dialog, prop, G_TYPE_NONE);
  if (w)
    {
      gtk_widget_set_no_show_all (w, TRUE);
      gtk_widget_set_visible (w, visible);
    }
}

static void
update_arg_visibility (GimpProcedureConfig *config,
                       GParamSpec          *pspec,
                       gpointer             user_data)
{
  GimpProcedureDialog *dialog = GIMP_PROCEDURE_DIALOG (user_data);
  gchar               *alpha  = NULL;
  gchar               *dither = NULL;
  gboolean             paint_tint, bevel, dir, composite, uses_relief;
  gboolean             not_preserve, diffuse;

  (void) pspec;

  g_object_get (config, "alpha", &alpha, "dither", &dither, NULL);

  paint_tint   = (g_strcmp0 (alpha, "dir-paint") == 0 ||
                  g_strcmp0 (alpha, "dir-tint")  == 0);
  bevel        = (g_strcmp0 (alpha, "bevel") == 0);
  dir          = paint_tint || bevel;
  composite    = (g_strcmp0 (alpha, "composite") == 0);
  uses_relief  = (g_strcmp0 (alpha, "dir-tint") == 0) || bevel;
  not_preserve = (g_strcmp0 (alpha, "preserve") != 0);
  diffuse      = ! (g_strcmp0 (dither, "none")       == 0 ||
                    g_strcmp0 (dither, "ordered")    == 0 ||
                    g_strcmp0 (dither, "blue-noise") == 0);

  arg_set_visible (dialog, "background",   composite);
  arg_set_visible (dialog, "color-top",    dir);
  arg_set_visible (dialog, "color-bottom", dir);
  arg_set_visible (dialog, "color-right",  paint_tint);
  arg_set_visible (dialog, "color-left",   paint_tint);
  arg_set_visible (dialog, "direction",    dir);
  arg_set_visible (dialog, "width",        dir);
  arg_set_visible (dialog, "relief",       uses_relief);
  arg_set_visible (dialog, "threshold",    not_preserve);
  arg_set_visible (dialog, "serpentine",   diffuse);

  g_free (alpha);
  g_free (dither);
}

/* A compact palette swatch grid drawn on a single canvas (far denser than a
 * grid of toggle buttons). It mirrors the palette's own column count (the same
 * layout the Palette Editor uses) so it reads as a reference, sizes cells to fit
 * the dialog width, and is shown at its natural height (the viewport only
 * scrolls for very large palettes). Click a swatch to exclude/include it;
 * excluded swatches are dimmed with an X. Flags live in g_included[]. */
#define PQ_CELL_MAX 26.0   /* don't let swatches grow bigger than this */

typedef struct
{
  GtkWidget           *area;
  GimpProcedureConfig *config;
  GimpPalette         *palette;  /* kept ref, for per-entry name lookups */
  gfloat              *rgb;       /* n*3, owned (freed on rebuild) */
  gint                 n;
  gint                 pal_cols;  /* palette's column hint (0 = auto by width) */
  gint                 last_h;
} PaletteGrid;

static inline gboolean
grid_included (gint i)
{
  return ! (g_included && i < g_included_n) || g_included[i];
}

/* Columns: the palette's own column count when it sets one (matches the Palette
 * Editor), otherwise a width-based fallback. */
static gint
grid_cols (PaletteGrid *g)
{
  if (g->pal_cols > 0)
    return g->pal_cols;
  return MAX (1, gtk_widget_get_allocated_width (g->area) / 20);
}

/* Cell size: fill the width with grid_cols() columns, capped so a small
 * palette's swatches don't become huge. */
static gdouble
grid_cell (PaletteGrid *g)
{
  gdouble cell = (gdouble) gtk_widget_get_allocated_width (g->area) / grid_cols (g);
  return CLAMP (cell, 1.0, PQ_CELL_MAX);
}

static gint
grid_index_at (PaletteGrid *g, gdouble px, gdouble py)
{
  gint    cols = grid_cols (g);
  gdouble cell = grid_cell (g);
  gint    c = (gint) (px / cell);
  gint    r = (gint) (py / cell);
  gint    i;
  if (c < 0 || c >= cols) return -1;
  i = r * cols + c;
  return (i >= 0 && i < g->n) ? i : -1;
}

static gboolean
grid_draw (GtkWidget *w, cairo_t *cr, gpointer data)
{
  PaletteGrid *g    = data;
  gint         cols = grid_cols (g);
  gdouble      cell = grid_cell (g);
  gdouble      s    = MAX (1.0, cell - 2.0);
  (void) w;

  for (gint i = 0; i < g->n; i++)
    {
      gint    c = i % cols, r = i / cols;
      gdouble x = c * cell, y = r * cell;

      cairo_set_source_rgb (cr, g->rgb[i*3], g->rgb[i*3+1], g->rgb[i*3+2]);
      cairo_rectangle (cr, x + 1, y + 1, s, s);
      cairo_fill (cr);

      if (! grid_included (i))
        {
          cairo_set_source_rgba (cr, 0, 0, 0, 0.6);
          cairo_rectangle (cr, x + 1, y + 1, s, s); cairo_fill (cr);
          cairo_set_source_rgb (cr, 1, 1, 1); cairo_set_line_width (cr, 1.0);
          cairo_move_to (cr, x + 3, y + 3);
          cairo_line_to (cr, x + cell - 3, y + cell - 3);
          cairo_move_to (cr, x + cell - 3, y + 3);
          cairo_line_to (cr, x + 3, y + cell - 3);
          cairo_stroke (cr);
        }
      else
        {
          cairo_set_source_rgba (cr, 0, 0, 0, 0.25); cairo_set_line_width (cr, 1.0);
          cairo_rectangle (cr, x + 1.5, y + 1.5, s - 1, s - 1); cairo_stroke (cr);
        }
    }
  return FALSE;
}

static gboolean
grid_press (GtkWidget *w, GdkEventButton *e, gpointer data)
{
  PaletteGrid *g = data;
  gint i = grid_index_at (g, e->x, e->y);
  if (i >= 0 && g_included && i < g_included_n)
    {
      g_included[i] = ! g_included[i];
      gtk_widget_queue_draw (w);
    }
  return TRUE;
}

static gboolean
grid_tooltip (GtkWidget *w, gint x, gint y, gboolean kb, GtkTooltip *tip, gpointer data)
{
  PaletteGrid *g = data;
  gint   i = grid_index_at (g, x, y);
  gchar *name = NULL;
  gchar *txt;
  gchar  hex[8];
  (void) w; (void) kb;
  if (i < 0) return FALSE;

  g_snprintf (hex, sizeof hex, "#%02x%02x%02x",
              (guint) (CLAMP (g->rgb[i*3],   0.0f, 1.0f) * 255.0f + 0.5f),
              (guint) (CLAMP (g->rgb[i*3+1], 0.0f, 1.0f) * 255.0f + 0.5f),
              (guint) (CLAMP (g->rgb[i*3+2], 0.0f, 1.0f) * 255.0f + 0.5f));

  if (g->palette &&
      gimp_palette_get_entry_name (g->palette, i, &name) && name && *name)
    txt = g_strdup_printf ("%s  %s%s", name, hex,
                           grid_included (i) ? "" : "  (excluded)");
  else
    txt = g_strdup_printf ("%s%s", hex,
                           grid_included (i) ? "" : "  (excluded)");

  gtk_tooltip_set_text (tip, txt);
  g_free (txt);
  g_free (name);
  return TRUE;
}

static void
grid_update_height (PaletteGrid *g)
{
  gint cols = grid_cols (g);
  gint rows = (g->n + cols - 1) / cols;
  gint h    = MAX (1, (gint) (rows * grid_cell (g) + 0.999));
  if (h != g->last_h)   /* guard against the set_size_request->reallocate loop */
    {
      g->last_h = h;
      gtk_widget_set_size_request (g->area, -1, h);
    }
}

static void
grid_size_allocate (GtkWidget *w, GdkRectangle *alloc, gpointer data)
{
  (void) w; (void) alloc;
  grid_update_height ((PaletteGrid *) data);
}

/* (Re)load the grid from the selected palette; all colors start included. */
static void
grid_rebuild (PaletteGrid *g)
{
  gfloat *fmap;
  gint    n = 0;
  gsize   nbytes = 0;

  g_clear_pointer (&g_included, g_free);
  g_included_n = 0;
  g_clear_pointer (&g->rgb, g_free);
  g_clear_object (&g->palette);
  g->n = 0;
  g->pal_cols = 0;

  g_object_get (g->config, "palette", &g->palette, NULL);
  if (GIMP_IS_PALETTE (g->palette))
    {
      fmap = (gfloat *) gimp_palette_get_colormap (g->palette,
                                                   babl_format ("R'G'B' float"),
                                                   &n, &nbytes);
      if (fmap && n > 0)
        {
          g->rgb       = fmap;
          g->n         = n;
          g->pal_cols  = gimp_palette_get_columns (g->palette);
          g_included   = g_new (gboolean, n);
          g_included_n = n;
          for (gint i = 0; i < n; i++) g_included[i] = TRUE;
        }
      else
        {
          g_free (fmap);
        }
    }

  g->last_h = -1;
  grid_update_height (g);
  gtk_widget_queue_draw (g->area);
}

static void
on_palette_changed (GimpProcedureConfig *config, GParamSpec *pspec, gpointer data)
{
  (void) config; (void) pspec;
  grid_rebuild ((PaletteGrid *) data);
}

static gboolean
show_dialog (GimpProcedure *procedure, GimpProcedureConfig *config)
{
  GtkWidget   *dialog;
  GtkWidget   *frame, *scroll, *content;
  PaletteGrid  grid;
  gboolean     run;

  gimp_ui_init (PLUG_IN_BINARY);

  dialog = gimp_procedure_dialog_new (procedure, config,
                                      "Quantize to Palette (direct)");
  gimp_procedure_dialog_fill (GIMP_PROCEDURE_DIALOG (dialog),
                              "palette", "metric", "dither", "serpentine",
                              "alpha", "background",
                              "color-top", "color-right", "color-bottom", "color-left",
                              "direction", "width", "relief", "threshold",
                              "strength", NULL);

  /* Compact palette swatch grid (click a color to exclude/include it). */
  grid.config  = config;
  grid.palette = NULL;
  grid.rgb     = NULL;
  grid.n       = 0;
  grid.pal_cols= 0;
  grid.last_h  = -1;
  grid.area    = gtk_drawing_area_new ();
  gtk_widget_add_events (grid.area, GDK_BUTTON_PRESS_MASK);
  gtk_widget_set_has_tooltip (grid.area, TRUE);
  g_signal_connect (grid.area, "draw",               G_CALLBACK (grid_draw),          &grid);
  g_signal_connect (grid.area, "button-press-event", G_CALLBACK (grid_press),         &grid);
  g_signal_connect (grid.area, "query-tooltip",      G_CALLBACK (grid_tooltip),       &grid);
  g_signal_connect (grid.area, "size-allocate",      G_CALLBACK (grid_size_allocate), &grid);

  /* Size to the grid's natural height (no scrollbar) up to a cap, beyond which
   * (very large palettes) it scrolls so the dialog can't grow off-screen. */
  scroll = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (scroll), 380);
  gtk_container_add (GTK_CONTAINER (scroll), grid.area);

  frame = gtk_frame_new ("Palette colors (click to exclude/include)");
  gtk_container_add (GTK_CONTAINER (frame), scroll);

  content = gtk_dialog_get_content_area (GTK_DIALOG (dialog));
  gtk_box_pack_start (GTK_BOX (content), frame, FALSE, FALSE, 6);
  gtk_widget_show_all (frame);

  grid_rebuild (&grid);

  g_signal_connect (config, "notify::palette",
                    G_CALLBACK (on_palette_changed), &grid);
  g_signal_connect (config, "notify::alpha",
                    G_CALLBACK (update_arg_visibility), dialog);
  g_signal_connect (config, "notify::dither",
                    G_CALLBACK (update_arg_visibility), dialog);
  update_arg_visibility (config, NULL, GIMP_PROCEDURE_DIALOG (dialog));

  run = gimp_procedure_dialog_run (GIMP_PROCEDURE_DIALOG (dialog));

  g_signal_handlers_disconnect_by_func (config, G_CALLBACK (on_palette_changed), &grid);
  g_signal_handlers_disconnect_by_func (config, G_CALLBACK (update_arg_visibility), dialog);
  gtk_widget_destroy (dialog);

  g_free (grid.rgb);
  g_clear_object (&grid.palette);

  return run;
}

/* -------------------------------------------------------------------- run() */

static void
color_to_rgb (GeglColor *c, gfloat rgb[3], const gchar *fallback)
{
  GeglColor *tmp = NULL;
  if (! c)
    c = tmp = gegl_color_new (fallback);
  gegl_color_get_pixel (c, babl_format ("R'G'B' float"), rgb);
  if (tmp)
    g_object_unref (tmp);
}

static GimpValueArray *
pqd_run (GimpProcedure       *procedure,
         GimpRunMode          run_mode,
         GimpImage           *image,
         GimpDrawable       **drawables,
         GimpProcedureConfig *config,
         gpointer             run_data)
{
  GError       *error = NULL;
  GimpDrawable *drawable;
  GimpPalette  *palette = NULL;
  gchar        *metric = NULL, *dither = NULL, *alpha = NULL;
  gboolean      serpentine = FALSE;
  gdouble       strength = 1.0, direction = 0.0, width = 4.0, relief = 0.5, threshold = 0.5;
  GeglColor    *background = NULL, *c_top = NULL, *c_right = NULL, *c_bottom = NULL, *c_left = NULL;
  gfloat       *fmap = NULL, *cols = NULL;
  gint          n_colors = 0; gsize nbytes = 0; guint n_inc = 0;
  PqCache      *cache = NULL;
  gfloat        bg[3], dir_col[4][3];
  gint          x, y, w, h, n_drawables;
  GeglBuffer   *src_buf = NULL, *shadow = NULL;
  const Babl   *fmt;
  GeglRectangle roi;
  gfloat       *buf = NULL;

  (void) run_data;

  gegl_init (NULL, NULL);

  n_drawables = gimp_core_object_array_get_length ((GObject **) drawables);
  if (n_drawables != 1)
    {
      g_set_error (&error, GIMP_PLUG_IN_ERROR, 0,
                   "Select exactly one layer before running this filter.");
      return gimp_procedure_new_return_values (procedure, GIMP_PDB_CALLING_ERROR, error);
    }
  drawable = drawables[0];

  if (run_mode == GIMP_RUN_INTERACTIVE)
    {
      if (! show_dialog (procedure, config))
        return gimp_procedure_new_return_values (procedure, GIMP_PDB_CANCEL, NULL);
    }

  g_object_get (config,
                "palette", &palette, "metric", &metric, "dither", &dither,
                "serpentine", &serpentine, "alpha", &alpha,
                "background", &background,
                "color-top", &c_top, "color-right", &c_right,
                "color-bottom", &c_bottom, "color-left", &c_left,
                "direction", &direction, "width", &width,
                "relief", &relief, "threshold", &threshold, "strength", &strength,
                NULL);

  if (! GIMP_IS_PALETTE (palette))
    {
      g_set_error (&error, GIMP_PLUG_IN_ERROR, 0, "No valid palette was selected.");
      goto cleanup_calling;
    }

  fmap = (gfloat *) gimp_palette_get_colormap (palette,
                                               babl_format ("R'G'B' float"),
                                               &n_colors, &nbytes);
  if (! fmap || n_colors <= 0)
    {
      g_set_error (&error, GIMP_PLUG_IN_ERROR, 0, "The selected palette contains no colors.");
      goto cleanup_calling;
    }

  /* Honor the dialog's per-color exclusions when they match this palette. */
  cols = g_new (gfloat, (gsize) n_colors * 3);
  for (gint i = 0; i < n_colors; i++)
    {
      gboolean inc = ! (g_included && g_included_n == n_colors) || g_included[i];
      if (inc)
        {
          cols[n_inc * 3 + 0] = fmap[i * 3 + 0];
          cols[n_inc * 3 + 1] = fmap[i * 3 + 1];
          cols[n_inc * 3 + 2] = fmap[i * 3 + 2];
          n_inc++;
        }
    }
  if (n_inc == 0)   /* everything excluded -> fall back to the full palette */
    {
      memcpy (cols, fmap, (gsize) n_colors * 3 * sizeof (gfloat));
      n_inc = n_colors;
    }

  cache = pq_cache_new (cols, n_inc, metric_id (metric));
  if (! cache)
    {
      g_set_error (&error, GIMP_PLUG_IN_ERROR, 0, "Could not build the palette.");
      goto cleanup_calling;
    }

  color_to_rgb (background, bg, "white");
  color_to_rgb (c_top,    dir_col[0], "white");
  color_to_rgb (c_right,  dir_col[1], "gray");
  color_to_rgb (c_bottom, dir_col[2], "black");
  color_to_rgb (c_left,   dir_col[3], "gray");
  pq_cache_set_background (cache, bg);
  pq_cache_set_directional (cache, dir_col,
                            (gfloat) (direction * G_PI / 180.0),
                            (gfloat) width, (gfloat) relief, (gfloat) threshold);

  if (! gimp_drawable_mask_intersect (drawable, &x, &y, &w, &h))
    {
      /* nothing selected/visible to process; treat as success */
      goto cleanup_success;
    }

  fmt     = babl_format ("R'G'B'A float");
  src_buf = gimp_drawable_get_buffer (drawable);
  roi     = *GEGL_RECTANGLE (x, y, w, h);
  buf     = g_new (gfloat, (gsize) w * h * 4);
  gegl_buffer_get (src_buf, &roi, 1.0, fmt, buf, GEGL_AUTO_ROWSTRIDE, GEGL_ABYSS_CLAMP);

  pq_process (cache, buf, w, h,
              dither_id (dither), serpentine, alpha_id (alpha),
              (gfloat) strength, 0 /* autodetect threads */);

  gimp_image_undo_group_start (image);
  shadow = gimp_drawable_get_shadow_buffer (drawable);
  gegl_buffer_set (shadow, &roi, 0, fmt, buf, GEGL_AUTO_ROWSTRIDE);
  gegl_buffer_flush (shadow);
  gimp_drawable_merge_shadow (drawable, TRUE);
  gimp_drawable_update (drawable, x, y, w, h);
  gimp_image_undo_group_end (image);
  gimp_displays_flush ();

cleanup_success:
  g_clear_object (&src_buf);
  g_clear_object (&shadow);
  g_free (buf);
  g_free (cols);
  g_free (fmap);
  pq_cache_free (cache);
  g_clear_object (&palette);
  g_clear_object (&background);
  g_clear_object (&c_top); g_clear_object (&c_right);
  g_clear_object (&c_bottom); g_clear_object (&c_left);
  g_free (metric); g_free (dither); g_free (alpha);
  return gimp_procedure_new_return_values (procedure, GIMP_PDB_SUCCESS, NULL);

cleanup_calling:
  g_free (cols);
  g_free (fmap);
  pq_cache_free (cache);
  g_clear_object (&palette);
  g_clear_object (&background);
  g_clear_object (&c_top); g_clear_object (&c_right);
  g_clear_object (&c_bottom); g_clear_object (&c_left);
  g_free (metric); g_free (dither); g_free (alpha);
  return gimp_procedure_new_return_values (procedure, GIMP_PDB_CALLING_ERROR, error);
}
