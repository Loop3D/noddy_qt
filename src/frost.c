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
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern GEOLOGY_OPTIONS geologyOptions;
extern GEOPHYSICS_OPTIONS geophysicsOptions;

#define FROST_EPSG               32629   /* SGTool's projection for Noddy grids */
#define FROST_GROUND_HEIGHT      1.0     /* m; FROST needs a positive sensor height */
#define FROST_NOISE_FRACTION     0.01    /* noise std = 1 % of the data range */
#define FROST_BASE_NAME          "noddy_anomalies"

typedef struct
{
   int nx, ny;                   /* nodes west-east, south-north */
   double cell;                  /* node spacing (m) */
   double west, north;           /* outer edges of the grid */
   double swZ, neZ;              /* base and top of the block */
   double inc, dec, intensity;   /* field of the calculation */
   double airgap;                /* survey altitude (0 for ground) */
   double vmin, vmax;
   float *values;                /* nx*ny, row 0 = north */
} FROST_GRID;

static void toSlashes (char *s)
{
   for (; *s; s++)
      if (*s == '\\')
         *s = '/';
}

/* Reads a Noddy anomaly file (written by writeAnomFile in calcanom.c) */
static int readAnomGrid (const char *path, FROST_GRID *g)
{
   FILE *f;
   int fileId, csize, xmax, ymax, zmax, sizeX, sizeY, binary, i;
   float dat[3], position[6], grid, airgap;
   double v;

   memset (g, 0, sizeof (FROST_GRID));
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

static void putDouble (FILE *f, double d)
{
   unsigned char b[8];
   int i;
   memcpy (b, &d, 8);   /* x86/ARM hosts are little-endian */
   for (i = 0; i < 8; i++)
      fputc (b[i], f);
}

static void putFloat (FILE *f, float d)
{
   unsigned char b[4];
   int i;
   memcpy (b, &d, 4);
   for (i = 0; i < 4; i++)
      fputc (b[i], f);
}

static void ifdEntry (FILE *f, unsigned tag, unsigned type, unsigned long count, unsigned long value)
{
   put16 (f, tag);  put16 (f, type);  put32 (f, count);
   if (type == 3 && count == 1)     /* SHORT held in the first two bytes */
   {
      put16 (f, (unsigned) value);  put16 (f, 0);
   }
   else
      put32 (f, value);
}

/* Single-band float32 GeoTIFF, uncompressed, one strip, north-up. */
static int writeGeoTiff (const char *path, const FROST_GRID *g, const char *metadataXml)
{
   FILE *f;
   unsigned long dataBytes = (unsigned long) g->nx * g->ny * 4;
   unsigned long offScale, offTie, offKeys, offMeta, offIfd, metaLen;
   unsigned short keys[] = { 1, 1, 0, 4,
                             1024, 0, 1, 1,                 /* GTModelType: projected */
                             1025, 0, 1, 1,                 /* GTRasterType: PixelIsArea */
                             3072, 0, 1, FROST_EPSG,        /* ProjectedCSType */
                             3076, 0, 1, 9001 };            /* ProjLinearUnits: metre */
   int nKeys = sizeof (keys) / sizeof (keys[0]), i, nEntries = 15;

   metaLen = (unsigned long) strlen (metadataXml) + 1;
   offScale = 8 + dataBytes;
   offTie = offScale + 3 * 8;
   offKeys = offTie + 6 * 8;
   offMeta = offKeys + nKeys * 2;
   offIfd = offMeta + metaLen;
   if (offIfd & 1)
      offIfd++;

   if (!(f = fopen (path, "wb")))
      return FALSE;
   fputc ('I', f);  fputc ('I', f);  put16 (f, 42);  put32 (f, offIfd);
   for (i = 0; i < g->nx * g->ny; i++)
      putFloat (f, g->values[i]);
   putDouble (f, g->cell);  putDouble (f, g->cell);  putDouble (f, 0.0);
   putDouble (f, 0.0);  putDouble (f, 0.0);  putDouble (f, 0.0);
   putDouble (f, g->west);  putDouble (f, g->north);  putDouble (f, 0.0);
   for (i = 0; i < nKeys; i++)
      put16 (f, keys[i]);
   fwrite (metadataXml, 1, metaLen, f);
   if ((offMeta + metaLen) & 1)
      fputc (0, f);

   put16 (f, nEntries);                 /* tags in ascending order */
   ifdEntry (f, 256, 4, 1, g->nx);      /* ImageWidth */
   ifdEntry (f, 257, 4, 1, g->ny);      /* ImageLength */
   ifdEntry (f, 258, 3, 1, 32);         /* BitsPerSample */
   ifdEntry (f, 259, 3, 1, 1);          /* Compression: none */
   ifdEntry (f, 262, 3, 1, 1);          /* Photometric: min is black */
   ifdEntry (f, 273, 4, 1, 8);          /* StripOffsets */
   ifdEntry (f, 277, 3, 1, 1);          /* SamplesPerPixel */
   ifdEntry (f, 278, 4, 1, g->ny);      /* RowsPerStrip */
   ifdEntry (f, 279, 4, 1, dataBytes);  /* StripByteCounts */
   ifdEntry (f, 284, 3, 1, 1);          /* PlanarConfiguration */
   ifdEntry (f, 339, 3, 1, 3);          /* SampleFormat: IEEE float */
   ifdEntry (f, 33550, 12, 3, offScale);   /* ModelPixelScale */
   ifdEntry (f, 33922, 12, 6, offTie);     /* ModelTiepoint */
   ifdEntry (f, 34735, 3, nKeys, offKeys); /* GeoKeyDirectory */
   ifdEntry (f, 42112, 2, metaLen, offMeta); /* GDAL_METADATA */
   put32 (f, 0);
   if (ferror (f))
   {
      fclose (f);
      return FALSE;
   }
   return fclose (f) == 0;
}

static void metadataXml (char *xml, const FROST_GRID *g, const char *kind, const char *units)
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

/* ---------------------------------------------------------------- parameter file */
static void section (FILE *f, const char *title)
{
   fprintf (f, "\n# ======================================================================\n");
   fprintf (f, "# %s\n", title);
   fprintf (f, "# ======================================================================\n");
}

#define KV(f, key, fmt, ...) fprintf (f, "%-40s = " fmt "\n", key, __VA_ARGS__)

static int writeFrostParamFile (const char *dir, const char *fileName, int gravity,
                                const FROST_GRID *g, const char *history)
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

/* ======================================================================
FUNCTION        exportFrostFiles
DESCRIPTION
     asks for a folder name, calculates the gravity and magnetic anomalies
     of the current model with Noddy and writes them as GeoTIFFs with
     FROST-q parameter files into that folder
RETURNED
     TRUE on success
====================================================================== */
int
exportFrostFiles (void)
{
   FILE_SPEC fs, cur;
   char dir[1100], path[1200], grvPath[1200], magPath[1200], xml[2048];
   FROST_GRID grv, mag;
   int ok = FALSE;

   memset (&grv, 0, sizeof (grv));
   memset (&mag, 0, sizeof (mag));

                                       /* ************************* */
                                       /* Choose (or create) the output directory */
   memset (&fs, 0, sizeof (fs));
   getDefaultDirectory (&(fs.dir));
   strcpy (fs.name, "paramfile.txt");
   /* Only the folder of the chosen file is used, as in the Tomofast-x export. */
   switch (xvt_dm_post_file_save (&fs, "Export FROST files to folder (file name is ignored) ..."))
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
      sprintf (path, "%s/.frost_test", dir);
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
   ** stratigraphy, so a missing grid is reported below */
   if (!readAnomGrid (grvPath, &grv) || !readAnomGrid (magPath, &mag))
   {
      xvt_dm_post_error ("Error, the anomalies could not be calculated or read back from %s", dir);
      goto cleanup;
   }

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
   if (!writeFrostParamFile (dir, "paramfile_grav.txt", TRUE, &grv, cur.name)
    || !writeFrostParamFile (dir, "paramfile_magn.txt", FALSE, &mag, cur.name))
   {
      xvt_dm_post_error ("Error, could not write the parameter files in %s", dir);
      goto cleanup;
   }

   ok = TRUE;
   xvt_dm_post_note ("FROST files written to %s\n\n%d x %d data points of %g m; model %d layers of %g m.\n"
                     "Gravity %.4g to %.4g mGal, magnetics %.4g to %.4g nT.\n\n"
                     "Run:  python frost_run.py paramfile_magn.txt  (or paramfile_grav.txt),\n"
                     "or load a parameter file in the FROST-q plugin.%s",
                     dir, mag.nx, mag.ny, mag.cell,
                     (int) floor ((mag.neZ - mag.swZ) / mag.cell + 0.5), mag.cell,
                     grv.vmin, grv.vmax, mag.vmin, mag.vmax,
                     (geologyOptions.useTopography || geophysicsOptions.drapedSurvey)
                        ? "\n\nFROST assumes flat ground: the topography is not in its model." : "");

cleanup:
   free (grv.values);
   free (mag.values);
   return ok;
}
