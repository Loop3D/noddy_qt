/* ============================================================================
 * [Qt port ADDITION] Export of the current Noddy model as FROST input files
 * (Tools > Export Block > FROST Inversion Files...), for FROST-q, the QGIS and
 * ArcGIS plugin for FROST (Fourier Reconstruction Of Subsurface Targets,
 * Vitaliy Ogarko).
 *
 * FROST inverts gridded data, so unlike the Tomofast-x export (which writes
 * the model and lets Tomofast-x calculate the data) this export runs Noddy's
 * own anomaly calculation, with the current Geophysics Options, and writes
 * into a directory chosen (or created) in the dialog:
 *   noddy_anomalies.grv / .mag  Noddy's anomaly grids (its own ASCII format)
 *   data_grav.tif               gravity (mGal), GeoTIFF, one node per cell
 *   data_magn.tif               total-field magnetic anomaly (nT), GeoTIFF
 *   paramfile_grav.txt          FROST-q parameter file, gravity inversion
 *   paramfile_magn.txt          FROST-q parameter file, magnetic inversion
 *   true_density.tif            the Noddy model on FROST's cells: density
 *                               contrast (kg/m3, relative to the mean of the
 *                               block), one band per layer, top layer first
 *   true_susceptibility.tif     the same for susceptibility (SI)
 * The true models have the layout of model_layers.tif, the model FROST
 * writes, so the two can be compared directly.
 *
 * Run either with  python frost_run.py paramfile_magn.txt  or load it in the
 * FROST-q plugin (Load Parameters). Paths in the parameter files are relative
 * to the files themselves, so the folder can be moved or zipped.
 *
 * Conventions:
 *  - the grid nodes are the centres of the geophysics cells of the Noddy block
 *    (row 0 of a Noddy anomaly file is the north edge); X/Y include the
 *    project's false easting/northing. FROST puts one column of cells under
 *    each node, so the model cell size is the geophysics cube size.
 *  - the GeoTIFFs are tagged EPSG:32629 (UTM 29N), as SGTool does when it
 *    imports Noddy grids, so GIS software places them without asking; the
 *    coordinates are Noddy's own.
 *  - the GeoTIFFs carry the field (inclination, declination, intensity) in
 *    their metadata, which FROST-q reads when the grid is loaded.
 *  - model layers are the geophysics cube size thick, down to the base of the
 *    Noddy block; the sensor height is the survey altitude (1 m for ground
 *    surveys, as FROST needs a positive height).
 *  - FROST assumes flat ground and induced magnetisation: Noddy's remanence,
 *    anisotropy and topography are in the data but not in FROST's model.
 * ============================================================================
 */
#include "xvt.h"
#include "noddy.h"
#include "nodInc.h"
#include "frost.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern GEOLOGY_OPTIONS geologyOptions;
extern GEOPHYSICS_OPTIONS geophysicsOptions;
extern PROJECT_OPTIONS projectOptions;

#define FROST_EPSG               32629   /* SGTool's projection for Noddy grids */
#define FROST_GROUND_HEIGHT      1.0     /* m; FROST needs a positive sensor height */
#define FROST_NOISE_FRACTION     0.01    /* noise std = 1 % of the data range */
#define FROST_BASE_NAME          "noddy_anomalies"


static void toSlashes (char *s)
{
   for (; *s; s++)
      if (*s == '\\')
         *s = '/';
}

/* Reads a Noddy anomaly file (written by writeAnomFile in calcanom.c) */
int noddyReadAnomGrid (const char *path, NODDY_GRID *g)
{
   FILE *f;
   int fileId, csize, xmax, ymax, zmax, sizeX, sizeY, binary, i;
   float dat[3], position[6], grid, airgap;
   double v;

   memset (g, 0, sizeof (NODDY_GRID));
   if (!(f = fopen (path, "r")))
      return FALSE;
   if (!readGeophysHeader (f, &fileId, &csize, &xmax, &ymax, &zmax, dat, position,
                           &grid, &airgap, &sizeX, &sizeY, &binary)
       || binary || sizeX < 2 || sizeY < 2 || grid <= 0.0)
   {
      fclose (f);
      return FALSE;
   }
   if (!(g->values = (float *) malloc (sizeof (float) * sizeX * sizeY)))
   {
      fclose (f);
      return FALSE;
   }
   for (i = 0; i < sizeX * sizeY; i++)
   {
      if (fscanf (f, "%lf", &v) != 1)
      {
         fclose (f);
         free (g->values);
         g->values = NULL;
         return FALSE;
      }
      g->values[i] = (float) v;
      if (i == 0 || v < g->vmin) g->vmin = v;
      if (i == 0 || v > g->vmax) g->vmax = v;
   }
   fclose (f);

   g->nx = sizeX;
   g->ny = sizeY;
   g->cell = grid;
   /* centred on the block, in case the calculation trimmed a border */
   g->west = position[0] + 0.5 * ((position[3] - position[0]) - sizeX * grid);
   g->north = position[4] - 0.5 * ((position[4] - position[1]) - sizeY * grid);
   g->swZ = position[2];
   g->neZ = position[5];
   g->inc = dat[0];  g->dec = dat[1];  g->intensity = dat[2];
   g->airgap = airgap;
   return TRUE;
}

/* ---------------------------------------------------------------- GeoTIFF */
static void put16 (FILE *f, unsigned v)
{
   fputc (v & 0xff, f);  fputc ((v >> 8) & 0xff, f);
}

static void put32 (FILE *f, unsigned long v)
{
   put16 (f, (unsigned) (v & 0xffff));  put16 (f, (unsigned) ((v >> 16) & 0xffff));
}

static void putFloat (FILE *f, float d)
{
   unsigned char b[4];
   int i;
   memcpy (b, &d, 4);
   for (i = 0; i < 4; i++)
      fputc (b[i], f);
}

/* Growing buffer for the values the IFD points to. */
typedef struct { unsigned char *b; unsigned long n, cap; } TIFF_BUF;

static unsigned long bufAdd (TIFF_BUF *t, const void *data, unsigned long len)
{
   unsigned long at;
   if (t->n & 1)
      t->n++;                               /* word-aligned values */
   if (t->n + len > t->cap)
   {
      unsigned long cap = 2 * (t->n + len) + 64;
      unsigned char *nb = (unsigned char *) realloc (t->b, cap);
      if (!nb)
         return (unsigned long) -1;
      memset (nb + t->cap, 0, cap - t->cap);
      t->b = nb;  t->cap = cap;
   }
   at = t->n;
   memcpy (t->b + at, data, len);
   t->n += len;
   return at;
}

typedef struct { unsigned tag, type; unsigned long count, value; } TIFF_ENTRY;

/* An IFD entry: values that fit in four bytes are held in the entry itself,
** the others in the buffer (at base + their offset in it). */
static void entry (TIFF_ENTRY *e, unsigned tag, unsigned type, unsigned long count,
                   const void *values, TIFF_BUF *t, unsigned long base)
{
   int size = (type == 3) ? 2 : (type == 4) ? 4 : (type == 12) ? 8 : 1;
   e->tag = tag;  e->type = type;  e->count = count;  e->value = 0;
   if (count * size <= 4)
      memcpy (&e->value, values, count * size);   /* little-endian host */
   else
      e->value = base + bufAdd (t, values, count * size);
}

/* Float32 GeoTIFF, uncompressed, one strip per band (band-sequential),
** north-up; values[band][row][col], row 0 = north. */
static int writeGeoTiffBands (const char *path, int nx, int ny, int nb, double cell,
                              double west, double north, const float *values,
                              const char *metadataXml)
{
   FILE *f;
   unsigned long bandBytes = (unsigned long) nx * ny * 4, base, i;
   unsigned short keys[] = { 1, 1, 0, 4,
                             1024, 0, 1, 1,                 /* GTModelType: projected */
                             1025, 0, 1, 1,                 /* GTRasterType: PixelIsArea */
                             3072, 0, 1, FROST_EPSG,        /* ProjectedCSType */
                             3076, 0, 1, 9001 };            /* ProjLinearUnits: metre */
   double scale[3], tie[6];
   unsigned short *bits = NULL, *fmt = NULL, *extra = NULL, one16;
   unsigned long *offsets = NULL, *counts = NULL, one32;
   TIFF_ENTRY e[20];
   TIFF_BUF t = { NULL, 0, 0 };
   int n = 0, k, ok = FALSE;

   bits = (unsigned short *) malloc (sizeof (unsigned short) * (nb + 1));
   fmt = (unsigned short *) malloc (sizeof (unsigned short) * (nb + 1));
   extra = (unsigned short *) calloc (nb + 1, sizeof (unsigned short));
   offsets = (unsigned long *) malloc (sizeof (unsigned long) * (nb + 1));
   counts = (unsigned long *) malloc (sizeof (unsigned long) * (nb + 1));
   if (!bits || !fmt || !extra || !offsets || !counts)
      goto done;
   for (k = 0; k < nb; k++)
   {
      bits[k] = 32;  fmt[k] = 3;   /* IEEE float */
      offsets[k] = 8 + k * bandBytes;
      counts[k] = bandBytes;
   }
   if (sizeof (unsigned long) != 4)          /* LONG values are 4 bytes */
   {
      unsigned int *o4 = (unsigned int *) offsets, *c4 = (unsigned int *) counts;
      for (k = 0; k < nb; k++)
      {
         o4[k] = (unsigned int) (8 + k * bandBytes);
         c4[k] = (unsigned int) bandBytes;
      }
   }
   scale[0] = cell;  scale[1] = cell;  scale[2] = 0.0;
   tie[0] = tie[1] = tie[2] = 0.0;  tie[3] = west;  tie[4] = north;  tie[5] = 0.0;
   base = 8 + nb * bandBytes;

   one32 = nx;  entry (&e[n++], 256, 4, 1, &one32, &t, base);       /* ImageWidth */
   one32 = ny;  entry (&e[n++], 257, 4, 1, &one32, &t, base);       /* ImageLength */
   entry (&e[n++], 258, 3, nb, bits, &t, base);                     /* BitsPerSample */
   one16 = 1;   entry (&e[n++], 259, 3, 1, &one16, &t, base);       /* Compression: none */
   one16 = 1;   entry (&e[n++], 262, 3, 1, &one16, &t, base);       /* Photometric: min is black */
   entry (&e[n++], 273, 4, nb, offsets, &t, base);                  /* StripOffsets */
   one16 = nb;  entry (&e[n++], 277, 3, 1, &one16, &t, base);       /* SamplesPerPixel */
   one32 = ny;  entry (&e[n++], 278, 4, 1, &one32, &t, base);       /* RowsPerStrip */
   entry (&e[n++], 279, 4, nb, counts, &t, base);                   /* StripByteCounts */
   one16 = (nb > 1) ? 2 : 1;
   entry (&e[n++], 284, 3, 1, &one16, &t, base);                    /* PlanarConfiguration */
   if (nb > 1)
      entry (&e[n++], 338, 3, nb - 1, extra, &t, base);             /* ExtraSamples: unspecified */
   entry (&e[n++], 339, 3, nb, fmt, &t, base);                      /* SampleFormat */
   entry (&e[n++], 33550, 12, 3, scale, &t, base);                  /* ModelPixelScale */
   entry (&e[n++], 33922, 12, 6, tie, &t, base);                    /* ModelTiepoint */
   entry (&e[n++], 34735, 3, sizeof (keys) / sizeof (keys[0]), keys, &t, base); /* GeoKeyDirectory */
   entry (&e[n++], 42112, 2, (unsigned long) strlen (metadataXml) + 1, metadataXml, &t, base); /* GDAL_METADATA */
   if (t.n & 1)
      t.n++;

   if (!(f = fopen (path, "wb")))
      goto done;
   fputc ('I', f);  fputc ('I', f);  put16 (f, 42);  put32 (f, base + t.n);
   for (i = 0; i < (unsigned long) nb * nx * ny; i++)
      putFloat (f, values[i]);
   if (t.n)
      fwrite (t.b, 1, t.n, f);
   put16 (f, n);
   for (k = 0; k < n; k++)
   {
      put16 (f, e[k].tag);  put16 (f, e[k].type);  put32 (f, e[k].count);
      fwrite (&e[k].value, 1, 4, f);   /* inline values, little-endian */
   }
   put32 (f, 0);
   ok = !ferror (f);
   if (fclose (f) != 0)
      ok = FALSE;
done:
   free (bits);  free (fmt);  free (extra);  free (offsets);  free (counts);  free (t.b);
   return ok;
}

static int writeGeoTiff (const char *path, const NODDY_GRID *g, const char *metadataXml)
{
   return writeGeoTiffBands (path, g->nx, g->ny, 1, g->cell, g->west, g->north, g->values, metadataXml);
}

static void metadataXml (char *xml, const NODDY_GRID *g, const char *kind, const char *units)
{
   sprintf (xml, "<GDALMetadata>\n"
                 "  <Item name=\"source\">Noddy</Item>\n"
                 "  <Item name=\"data_type\">%s</Item>\n"
                 "  <Item name=\"units\">%s</Item>\n"
                 "  <Item name=\"inclination\">%g</Item>\n"
                 "  <Item name=\"declination\">%g</Item>\n"
                 "  <Item name=\"intensity\">%g</Item>\n"
                 "  <Item name=\"cube_size\">%g</Item>\n"
                 "  <Item name=\"survey_height\">%g</Item>\n"
                 "  <Item name=\"block_base\">%g</Item>\n"
                 "  <Item name=\"block_top\">%g</Item>\n"
                 "  <Item name=\"DESCRIPTION\" sample=\"0\" role=\"description\">%s</Item>\n"
                 "</GDALMetadata>",
            kind, units, g->inc, g->dec, g->intensity, g->cell, g->airgap, g->swZ, g->neZ, kind);
}

/* ---------------------------------------------------------------- true models */
void noddyFreeTrueModel (NODDY_TRUE_MODEL *m)
{
   free (m->rho);
   free (m->sus);
   m->rho = m->sus = NULL;
}

void noddyFreeGrid (NODDY_GRID *g)
{
   free (g->values);
   g->values = NULL;
}

/* The Noddy model on the geophysics cells of the block, in layers of the
** cube size from the block top down (see NODDY_TRUE_MODEL in frost.h). */
int noddyTrueModel (NODDY_TRUE_MODEL *m, char *error)
{
   BLOCK_VIEW_OPTIONS *bv = (BLOCK_VIEW_OPTIONS *) getViewOptions ();
   float ***rho = NULL, ***sus = NULL;
   double c, sum = 0.0;
   int nx, ny, nz, i, j, k, ok = FALSE;
   size_t at;

   memset (m, 0, sizeof (NODDY_TRUE_MODEL));
   if (!bv || (c = bv->geophysicsCubeSize) <= 0.0)
   {
      strcpy (error, "the block has no geophysics cube size");
      return FALSE;
   }
   nx = (int) (bv->lengthX / c);
   ny = (int) (bv->lengthY / c);
   nz = (int) floor (bv->lengthZ / c + 0.5);
   if (nx < 1 || ny < 1 || nz < 1)
   {
      strcpy (error, "the block model has no cells");
      return FALSE;
   }

   /* [z][x][y]: z index nz-1 is the top layer, x index 0 the west edge and
   ** y index 0 the NORTH edge (see tomofast.c) */
   if (!(rho = calcBlockPropertiesData (DENSITY_PROP, bv->originX, bv->originY, bv->originZ, c, nx, ny, nz))
    || !(sus = calcBlockPropertiesData (SUS_X_PROP, bv->originX, bv->originY, bv->originZ, c, nx, ny, nz))
    || !(m->rho = (float *) malloc (sizeof (float) * nx * ny * nz))
    || !(m->sus = (float *) malloc (sizeof (float) * nx * ny * nz)))
   {
      strcpy (error, "not enough memory (or no model) to calculate the true models");
      noddyFreeTrueModel (m);
      goto done;
   }
   for (k = 0; k < nz; k++)
      for (i = 0; i < nx; i++)
         for (j = 0; j < ny; j++)
            sum += rho[k][i][j];
   m->refDensity = sum / ((double) nx * ny * nz);
   for (k = 0; k < nz; k++)                   /* layer k from the top */
      for (j = 0; j < ny; j++)                /* row j from the north */
         for (i = 0; i < nx; i++)
         {
            at = ((size_t) k * ny + j) * nx + i;
            m->rho[at] = (float) (rho[nz-1-k][i][j] - m->refDensity);
            m->sus[at] = (float) (sus[nz-1-k][i][j] * CGS_TO_SI);
         }
   m->nx = nx;  m->ny = ny;  m->nz = nz;  m->cell = c;
   m->west = bv->originX + projectOptions.easting;
   m->north = bv->originY + ny * c + projectOptions.northing;
   m->top = bv->originZ;
   ok = TRUE;

done:
   if (rho)
      destroy3DArray ((char ***) rho, nz, nx, ny);
   if (sus)
      destroy3DArray ((char ***) sus, nz, nx, ny);
   return ok;
}

/* The true models as two multi-band GeoTIFFs (one band per layer, top first):
** density contrast and susceptibility. *refDensity: the mean density. */
static int writeTrueModels (const char *dir, double *refDensity, char *error)
{
   NODDY_TRUE_MODEL m;
   char path[1200], *xml = NULL;
   size_t at;
   int k, ok = FALSE;

   *refDensity = 0.0;
   if (!noddyTrueModel (&m, error))
      return FALSE;
   *refDensity = m.refDensity;
   if (!(xml = (char *) malloc (512 + 120 * (size_t) m.nz)))
   {
      strcpy (error, "not enough memory");
      goto done;
   }

#define BAND_XML(kind, units, extra)                                                     \
   at = sprintf (xml, "<GDALMetadata>\n  <Item name=\"source\">Noddy</Item>\n"           \
                 "  <Item name=\"property\">%s</Item>\n  <Item name=\"units\">%s</Item>\n" \
                 "  <Item name=\"cube_size\">%g</Item>\n%s", kind, units, m.cell, extra); \
   for (k = 0; k < m.nz; k++)                                                            \
      at += sprintf (xml + at, "  <Item name=\"DESCRIPTION\" sample=\"%d\" role=\"description\">"  \
                     "depth %g-%g m</Item>\n", k, k * m.cell, (k + 1) * m.cell);         \
   strcpy (xml + at, "</GDALMetadata>");

   {
      char extra[200];
      sprintf (extra, "  <Item name=\"reference_density\">%g</Item>\n", m.refDensity);
      BAND_XML ("density contrast", "kg/m3", extra)
   }
   sprintf (path, "%s/true_density.tif", dir);
   if (!writeGeoTiffBands (path, m.nx, m.ny, m.nz, m.cell, m.west, m.north, m.rho, xml))
   {
      sprintf (error, "could not write %s", path);
      goto done;
   }
   BAND_XML ("susceptibility", "SI", "")
#undef BAND_XML
   sprintf (path, "%s/true_susceptibility.tif", dir);
   if (!writeGeoTiffBands (path, m.nx, m.ny, m.nz, m.cell, m.west, m.north, m.sus, xml))
   {
      sprintf (error, "could not write %s", path);
      goto done;
   }
   ok = TRUE;

done:
   free (xml);
   noddyFreeTrueModel (&m);
   return ok;
}

/* ---------------------------------------------------------------- parameter file */
static void section (FILE *f, const char *title)
{
   fprintf (f, "\n# ======================================================================\n");
   fprintf (f, "# %s\n", title);
   fprintf (f, "# ======================================================================\n");
}

#define KV(f, key, fmt, ...) fprintf (f, "%-40s = " fmt "\n", key, __VA_ARGS__)

static int writeFrostParamFile (const char *dir, const char *fileName, int gravity,
                                const NODDY_GRID *g, const char *history)
{
   char path[1200];
   FILE *f;
   double depth = g->neZ - g->swZ, height, noise;
   int nz = (int) floor (depth / g->cell + 0.5), k;
   const char *tag = gravity ? "grav" : "magn";

   if (nz < 1)
      nz = 1;
   height = g->airgap > 0.0 ? g->airgap : FROST_GROUND_HEIGHT;
   noise = FROST_NOISE_FRACTION * (g->vmax - g->vmin);
   if (!(noise > 0.0))
      noise = gravity ? 0.01 : 0.1;

   sprintf (path, "%s/%s", dir, fileName);
   if (!(f = fopen (path, "w")))
      return FALSE;

   fprintf (f, "# FROST-q parameter file (FROST: Fourier Reconstruction Of Subsurface Targets)\n");
   fprintf (f, "# Run it with:  python frost_run.py %s\n", fileName);
   fprintf (f, "# Blank values use the FROST defaults. Paths are relative to this file.\n");
   fprintf (f, "# Written by Noddy (Tools > Export Block > FROST Inversion Files) from %s\n",
            history && strlen (history) ? history : "the current history");
   fprintf (f, "# The data are Noddy's %s anomaly of the block (noddy_anomalies%s).\n",
            gravity ? "gravity" : "magnetic", gravity ? ".grv" : ".mag");
   if (geologyOptions.useTopography || geophysicsOptions.drapedSurvey)
      fprintf (f, "# The model uses topography or a draped survey; FROST here assumes flat ground.\n");

   section (f, "GLOBAL");
   KV (f, "global.outputFolderPath", "OUTPUT_%s", tag);
   KV (f, "global.description", "Noddy model, %s inversion", gravity ? "gravity" : "magnetic");
   KV (f, "global.kind", "%s", gravity ? "gravity" : "magnetic");

   section (f, "DATA");
   KV (f, "data.file", "data_%s.tif", tag);
   KV (f, "data.unitsMultiplier", "%d", 1);
   if (gravity)
      fprintf (f, "# Noddy's gravity is that of the absolute densities of the block, so it sits on a large\n"
                  "# offset; FROST inverts for density contrast, so the plane is removed.\n");
   else
      fprintf (f, "# Noddy's anomaly has no regional field, so nothing is removed.\n");
   KV (f, "data.detrend", "%s", gravity ? "plane" : "none");
   fprintf (f, "# Noddy's data have no noise: 1 %% of the data range sets how closely FROST fits them.\n");
   KV (f, "data.noiseStd", "%.4g", noise);
   KV (f, "data.mu", "%s", "");

   section (f, "ELEVATION");
   KV (f, "elevation.dtmFile", "%s", "");
   if (g->airgap <= 0.0)
      fprintf (f, "# Ground survey in Noddy (on top of the block); FROST needs a positive height.\n");
   KV (f, "elevation.sensorHeight", "%g", height);
   KV (f, "elevation.stationElevation", "%s", "");
   KV (f, "elevation.extendByRelief", "%d", 1);
   KV (f, "elevation.levelSpacing", "%s", "");
   KV (f, "elevation.near", "%d", 2);
   KV (f, "elevation.depthFrom", "%s", "ground");

   section (f, "MODEL GRID");
   KV (f, "modelGrid.cellSize", "%g %g", g->cell, g->cell);
   KV (f, "modelGrid.roi", "%.10g %.10g %.10g %.10g", g->west, g->north - g->ny * g->cell,
       g->west + g->nx * g->cell, g->north);
   KV (f, "modelGrid.margin", "%g", 1.0);
   KV (f, "modelGrid.coreCellSizeZ", "%g", g->cell);
   KV (f, "modelGrid.coreDepth", "%g", nz * g->cell);
   KV (f, "modelGrid.fullDepth", "%g", nz * g->cell);
   KV (f, "modelGrid.zCellSizeList", "%s", "");
   KV (f, "modelGrid.zLayerThicknessList", "%s", "");
   fprintf (f, "%-40s =", "modelGrid.zEdges");
   for (k = 0; k <= nz; k++)
      fprintf (f, " %g", k * g->cell);
   fprintf (f, "\n");
   KV (f, "modelGrid.size", "%d %d %d", g->nx, g->ny, nz);

   section (f, "MAGNETIC FIELD");
   KV (f, "forward.magneticField.inclination", "%g", g->inc);
   KV (f, "forward.magneticField.declination", "%g", g->dec);
   KV (f, "forward.magneticField.intensity_nT", "%g", g->intensity);
   KV (f, "forward.magnetisation.inclination", "%s", "");
   KV (f, "forward.magnetisation.declination", "%s", "");

   section (f, "DEPTH WEIGHTING");
   KV (f, "depthWeighting.beta", "%s", "");
   KV (f, "depthWeighting.Z0", "%d", 0);

   section (f, "INVERSION");
   KV (f, "inversion.method", "%s", "iterative");
   KV (f, "inversion.solver", "%s", "pcg");
   KV (f, "inversion.exteriorWeight", "%d", 0);
   KV (f, "inversion.maxIter", "%d", 1000);
   KV (f, "inversion.tol", "%s", "1e-06");
   KV (f, "inversion.lowerBound", "%s", "");
   KV (f, "inversion.upperBound", "%s", "");
   KV (f, "inversion.boundsMethod", "%s", "newton");
   KV (f, "inversion.nSamples", "%d", 0);
   KV (f, "inversion.seed", "%s", "");

   section (f, "FILTER");
   KV (f, "filter.pad", "%d", 4);
   KV (f, "filter.padMode", "%s", "reflect");
   KV (f, "filter.taperWidth", "%s", "");
   KV (f, "filter.keepPadding", "%d", 1);
   KV (f, "filter.checkPad", "%d", 4);

   section (f, "OUTPUT");
   KV (f, "model.unitsMultiplier", "%d", 1);
   KV (f, "output.savePadded", "%d", 0);
   KV (f, "output.depthSlices", "%d", 1);

   section (f, "PLUGIN");
   KV (f, "plugin.dataSourceFile", "data_%s.tif", tag);
   KV (f, "plugin.dtmSourceFile", "%s", "");
   KV (f, "plugin.roiFile", "%s", "");
   fprintf (f, "# Noddy coordinates, tagged as UTM 29N (as SGTool does for Noddy grids).\n");
   KV (f, "plugin.crs", "EPSG:%d", FROST_EPSG);
   KV (f, "plugin.surveyDate", "%s", "2000-01-01");

   if (ferror (f))
   {
      fclose (f);
      return FALSE;
   }
   return fclose (f) == 0;
}

int
noddyExportAnomalies (const char *title, char *dir, NODDY_GRID *grv, NODDY_GRID *mag)
{
   FILE_SPEC fs;
   char path[1200], grvPath[1200], magPath[1200];

   memset (grv, 0, sizeof (NODDY_GRID));
   memset (mag, 0, sizeof (NODDY_GRID));
                                       /* ************************* */
                                       /* Choose (or create) the output directory */
   memset (&fs, 0, sizeof (fs));
   getDefaultDirectory (&(fs.dir));
   strcpy (fs.name, "paramfile.txt");
   /* Only the folder of the chosen file is used, as in the Tomofast-x export. */
   switch (xvt_dm_post_file_save (&fs, (char *) title))
   {
      case FL_OK:
         break;
      case FL_BAD:
         xvt_dm_post_error ("Error getting directory name.");
         return FALSE;
      default:
         return FALSE;
   }
   setDefaultDirectory (&(fs.dir));
   xvt_fsys_set_dir (&fs.dir);
   strcpy (dir, fs.dir.path);
   toSlashes (dir);
   {
      FILE *test;
      sprintf (path, "%s/.export_test", dir);
      if (!(test = fopen (path, "w")))
      {
         xvt_dm_post_error ("Error, could not write to directory %s", dir);
         return FALSE;
      }
      fclose (test);
      remove (path);
   }

                                       /* ************************* */
                                       /* Noddy's anomalies         */
   sprintf (grvPath, "%s/%s%s", dir, FROST_BASE_NAME, GRAVITY_FILE_EXT);
   sprintf (magPath, "%s/%s%s", dir, FROST_BASE_NAME, MAGNETICS_FILE_EXT);
   remove (grvPath);          /* so an aborted calculation leaves no old grids */
   remove (magPath);
   strcpy (path, magPath);    /* calculateAnomalies changes the extension */
   calculateAnomalies (path, ANOM, FALSE);
   if (abortLongJob ())
      return FALSE;
   /* calculateAnomalies writes nothing (and says why) when there is no
   ** stratigraphy */
   if (!noddyReadAnomGrid (grvPath, grv) || !noddyReadAnomGrid (magPath, mag))
   {
      noddyFreeGrid (grv);
      noddyFreeGrid (mag);
      xvt_dm_post_error ("Error, the anomalies could not be calculated or read back from %s", dir);
      return FALSE;
   }
   return TRUE;
}

/* ======================================================================
FUNCTION        exportFrostFiles
DESCRIPTION
     asks for a folder name, calculates the gravity and magnetic anomalies
     of the current model with Noddy and writes them as GeoTIFFs with
     FROST-q parameter files and the true models into that folder
RETURNED
     TRUE on success
====================================================================== */
int
exportFrostFiles (void)
{
   FILE_SPEC cur;
   char dir[1100], path[1200], xml[2048];
   NODDY_GRID grv, mag;
   double refDensity = 0.0;
   char error[1300];
   int ok = FALSE;

   if (!noddyExportAnomalies ("Export FROST files to folder (file name is ignored) ...", dir, &grv, &mag))
      return FALSE;

                                       /* ************************* */
                                       /* GeoTIFFs and parameter files */
   getCurrentFileName (&cur);
   metadataXml (xml, &grv, "gravity", "mGal");
   sprintf (path, "%s/data_grav.tif", dir);
   if (!writeGeoTiff (path, &grv, xml))
   {
      xvt_dm_post_error ("Error, could not write %s", path);
      goto cleanup;
   }
   metadataXml (xml, &mag, "magnetic", "nT");
   sprintf (path, "%s/data_magn.tif", dir);
   if (!writeGeoTiff (path, &mag, xml))
   {
      xvt_dm_post_error ("Error, could not write %s", path);
      goto cleanup;
   }
   if (!writeTrueModels (dir, &refDensity, error))
   {
      xvt_dm_post_error ("Error, %s", error);
      goto cleanup;
   }
   if (!writeFrostParamFile (dir, "paramfile_grav.txt", TRUE, &grv, cur.name)
    || !writeFrostParamFile (dir, "paramfile_magn.txt", FALSE, &mag, cur.name))
   {
      xvt_dm_post_error ("Error, could not write the parameter files in %s", dir);
      goto cleanup;
   }

   ok = TRUE;
   xvt_dm_post_note ("FROST files written to %s\n\n%d x %d data points of %g m; model %d layers of %g m.\n"
                     "Gravity %.4g to %.4g mGal, magnetics %.4g to %.4g nT.\n"
                     "True models: true_density.tif (relative to %.0f kg/m3) and true_susceptibility.tif.\n\n"
                     "Run:  python frost_run.py paramfile_magn.txt  (or paramfile_grav.txt),\n"
                     "or load a parameter file in the FROST-q plugin.%s",
                     dir, mag.nx, mag.ny, mag.cell,
                     (int) floor ((mag.neZ - mag.swZ) / mag.cell + 0.5), mag.cell,
                     grv.vmin, grv.vmax, mag.vmin, mag.vmax, refDensity,
                     (geologyOptions.useTopography || geophysicsOptions.drapedSurvey)
                        ? "\n\nFROST assumes flat ground: the topography is not in its model." : "");

cleanup:
   noddyFreeGrid (&grv);
   noddyFreeGrid (&mag);
   return ok;
}
