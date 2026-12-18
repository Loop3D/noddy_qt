/* ============================================================================
 * [Qt port ADDITION] Export of the current Noddy model as SimPEG inversion
 * files (Tools > Export Block > SimPEG Inversion Files...).
 *
 * SimPEG (simpeg.xyz) is a Python library, not a program with an input file,
 * so this export writes the data, mesh and true models in the UBC-GIF formats
 * that SimPEG (and discretize) read, and a ready-to-run Python script for
 * each inversion. Like the FROST export it first runs Noddy's own anomaly
 * calculation with the current Geophysics Options. Into a directory chosen
 * (or created) in the dialog:
 *   noddy_anomalies.grv / .mag  Noddy's anomaly grids (its own ASCII format)
 *   mesh.msh                    UBC tensor mesh: the geophysics cells of the
 *                               block plus horizontal padding cells
 *   data_grav.obs               UBC grav3d observations (mGal)
 *   data_magn.obs               UBC mag3d observations (nT, total field)
 *   true_density.den            true model, density contrast (g/cc, SimPEG's
 *                               unit; relative to the mean of the block)
 *   true_susceptibility.sus     true model, susceptibility (SI)
 *   simpeg_grav.py              gravity inversion script
 *   simpeg_magn.py              magnetic inversion script
 *
 * Run:  python simpeg_magn.py   (in an environment with simpeg installed:
 * pip install simpeg). Results go to OUTPUT_grav / OUTPUT_magn as UBC
 * models with predicted data. All paths are relative, so the folder can be
 * moved or zipped; the scripts find their files beside themselves.
 *
 * Conventions:
 *  - observation points are the centres of the geophysics cells, at the
 *    survey altitude above the block top (1 m for a ground survey, so the
 *    stations are not on the top face of the cells).
 *  - the core of the mesh is the Noddy block at the geophysics cube size;
 *    padding cells grow by SIMPEG_PAD_GROWTH out to the depth of the block on
 *    each side, and have zero density contrast and susceptibility in the true
 *    models. No vertical padding.
 *  - SimPEG's integral simulation stores the full sensitivity matrix
 *    (data x cells), so the scripts use every DATA_STRIDE-th station in x and
 *    y, chosen here to keep that matrix under SIMPEG_MAX_SENSITIVITY_GB.
 *  - Noddy's gravity comes from absolute densities, so the scripts remove a
 *    plane from the gravity data before inverting it.
 *  - flat ground and induced magnetisation: Noddy's topography, remanence and
 *    anisotropy are in the data but not in the inversion.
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

#define SIMPEG_PAD_GROWTH          1.3
#define SIMPEG_GROUND_HEIGHT       1.0    /* m above the block top for a ground survey */
#define SIMPEG_GRAV_STD            0.04   /* mGal, as FROST-q's default noise level */
#define SIMPEG_MAGN_STD            5.0    /* nT */
#define SIMPEG_MAX_SENSITIVITY_GB  4.0    /* float64 sensitivity matrix */

/* Number of padding cells, growing from the cube size, to cover `distance`. */
static int paddingCells (double cell, double distance, double *pad, int maxPad)
{
   int n = 0;
   double cur = cell, total = 0.0;

   while (total < distance && n < maxPad)
   {
      cur *= SIMPEG_PAD_GROWTH;
      total += cur;
      pad[n++] = cur;
   }
   return n;
}

/* A list of cell widths in UBC form, runs of equal widths as n*w. */
static void writeWidths (FILE *f, const double *w, int n)
{
   int i = 0, j;

   while (i < n)
   {
      for (j = i + 1; j < n && fabs (w[j] - w[i]) < 1.0e-6 * w[i]; j++)
         ;
      if (j - i > 1)
         fprintf (f, "%d*%.6g ", j - i, w[i]);
      else
         fprintf (f, "%.6g ", w[i]);
      i = j;
   }
   fprintf (f, "\n");
}

static int writeObs (const char *path, const NODDY_GRID *g, int magnetic, double sensorZ, double std)
{
   FILE *f;
   int i, j;
   double x, y;

   if (!(f = fopen (path, "w")))
      return FALSE;
   if (magnetic)
   {
      /* inducing field, then the direction the anomaly is projected on
      ** (the field itself: total-field anomaly) */
      fprintf (f, "%g %g %g\n", g->inc, g->dec, g->intensity);
      fprintf (f, "%g %g 1\n", g->inc, g->dec);
   }
   fprintf (f, "%d\n", g->nx * g->ny);
   for (j = g->ny - 1; j >= 0; j--)            /* south to north */
      for (i = 0; i < g->nx; i++)
      {
         x = g->west + (i + 0.5) * g->cell;
         y = g->north - (j + 0.5) * g->cell;
         fprintf (f, "%.3f %.3f %.3f %.8g %g\n", x, y, sensorZ, (double) g->values[j * g->nx + i], std);
      }
   if (ferror (f))
   {
      fclose (f);
      return FALSE;
   }
   return fclose (f) == 0;
}

/* UBC model file: one value per cell, z fastest (top down), then x (west to
** east), then y (south to north); padding cells are 0. scale: unit factor. */
static int writeModel (const char *path, const NODDY_TRUE_MODEL *m, const float *v, int nPad,
                       double scale)
{
   FILE *f;
   int nxm = m->nx + 2 * nPad, nym = m->ny + 2 * nPad, i, j, k, cx, cy;

   if (!(f = fopen (path, "w")))
      return FALSE;
   for (j = 0; j < nym; j++)
      for (i = 0; i < nxm; i++)
         for (k = 0; k < m->nz; k++)
         {
            cx = i - nPad;
            cy = j - nPad;                      /* from the south */
            if (cx < 0 || cx >= m->nx || cy < 0 || cy >= m->ny)
               fprintf (f, "0\n");
            else
               fprintf (f, "%.8g\n", scale * v[((size_t) k * m->ny + (m->ny - 1 - cy)) * m->nx + cx]);
         }
   if (ferror (f))
   {
      fclose (f);
      return FALSE;
   }
   return fclose (f) == 0;
}

static int writeMesh (const char *path, const NODDY_TRUE_MODEL *m, const double *pad, int nPad)
{
   FILE *f;
   int nxm = m->nx + 2 * nPad, nym = m->ny + 2 * nPad, i;
   double *w, padTotal = 0.0;
   int ok;

   if (!(w = (double *) malloc (sizeof (double) * (nxm + nym + m->nz))))
      return FALSE;
   for (i = 0; i < nPad; i++)
      padTotal += pad[i];
   if (!(f = fopen (path, "w")))
   {
      free (w);
      return FALSE;
   }
   fprintf (f, "%d %d %d\n", nxm, nym, m->nz);
   fprintf (f, "%.3f %.3f %.3f\n", m->west - padTotal, m->north - m->ny * m->cell - padTotal, m->top);
   for (i = 0; i < nxm; i++)
      w[i] = (i < nPad) ? pad[nPad - 1 - i] : (i < nPad + m->nx) ? m->cell : pad[i - nPad - m->nx];
   writeWidths (f, w, nxm);
   for (i = 0; i < nym; i++)
      w[i] = (i < nPad) ? pad[nPad - 1 - i] : (i < nPad + m->ny) ? m->cell : pad[i - nPad - m->ny];
   writeWidths (f, w, nym);
   for (i = 0; i < m->nz; i++)
      w[i] = m->cell;
   writeWidths (f, w, m->nz);
   free (w);
   ok = !ferror (f);
   if (fclose (f) != 0)
      ok = FALSE;
   return ok;
}

/* The inversion script. Written for SimPEG 0.22 or later. */
static int writeScript (const char *path, int gravity, int stride, double refDensity,
                        int nData, long nCells, const char *history)
{
   FILE *f;
   const char *tag = gravity ? "grav" : "magn";

   if (!(f = fopen (path, "w")))
      return FALSE;
   fprintf (f,
"\"\"\"SimPEG %s inversion of a Noddy model.\n"
"\n"
"Written by Noddy (Tools > Export Block > SimPEG Inversion Files) from %s.\n"
"Run it in an environment with SimPEG 0.22 or later (pip install simpeg):\n"
"\n"
"    python simpeg_%s.py\n"
"\n"
"Reads mesh.msh and data_%s.obs beside this script, inverts the data and writes to OUTPUT_%s:\n"
"    recovered_%s        the recovered model (UBC, on mesh.msh)\n"
"    predicted_%s.obs    the stations used: x y z, predicted and observed data (the observed\n"
"                          gravity with the plane removed)\n"
"Compare the model with %s, the Noddy model on the same mesh.\n"
"\"\"\"\n",
            gravity ? "gravity" : "magnetic", history && strlen (history) ? history : "the current history",
            tag, tag, tag,
            gravity ? "density.den" : "susceptibility.sus", tag,
            gravity ? "true_density.den (density contrast in g/cc, relative to the mean of the block)"
                    : "true_susceptibility.sus (SI)");
   fprintf (f,
"import os\n"
"\n"
"import numpy as np\n"
"from discretize import TensorMesh\n"
"from simpeg import (data_misfit, directives, inverse_problem, inversion, maps, optimization,\n"
"                    regularization)\n"
"from simpeg.utils import io_utils\n"
"\n"
"HERE = os.path.dirname(os.path.abspath(__file__))\n"
"OUT = os.path.join(HERE, \"OUTPUT_%s\")\n"
"\n"
"# Every DATA_STRIDE-th station in x and y is used: SimPEG stores the whole sensitivity\n"
"# matrix (stations x %ld cells, 8 bytes each), and with this stride it is about %.2g GB.\n"
"# Use 1 for all %d stations if you have the memory.\n"
"DATA_STRIDE = %d\n"
"MAX_ITERATIONS = 30\n"
"\n",
            tag, nCells,
            8.0 * nCells * (double) ((nData + stride * stride - 1) / (stride * stride)) / 1.0e9,
            nData, stride);
   if (gravity)
      fprintf (f,
"# Noddy's gravity is that of the absolute densities of the block (mean %.0f kg/m3), so it sits\n"
"# on a large offset: a plane is removed before the inversion. Densities are in g/cc.\n"
"REMOVE_PLANE = True\n"
"\n", refDensity);
   fprintf (f,
"\n"
"def subsample(data, stride):\n"
"    \"\"\"Every stride-th station of a regular grid of stations, in x and y.\"\"\"\n"
"    xyz = data.survey.receiver_locations\n"
"    xs, ys = np.unique(np.round(xyz[:, 0], 3)), np.unique(np.round(xyz[:, 1], 3))\n"
"    ix = np.searchsorted(xs, np.round(xyz[:, 0], 3))\n"
"    iy = np.searchsorted(ys, np.round(xyz[:, 1], 3))\n"
"    return (ix %% stride == 0) & (iy %% stride == 0)\n"
"\n"
"\n"
"def main():\n"
"    os.makedirs(OUT, exist_ok=True)\n"
"    mesh = TensorMesh.read_UBC(os.path.join(HERE, \"mesh.msh\"))\n");
   if (gravity)
      fprintf (f,
"    from simpeg.potential_fields import gravity as pf\n"
"    full = io_utils.read_grav3d_ubc(os.path.join(HERE, \"data_grav.obs\"))\n"
"    keep = subsample(full, DATA_STRIDE)\n"
"    xyz = full.survey.receiver_locations[keep]\n"
"    dobs = full.dobs[keep].copy()\n"
"    if REMOVE_PLANE:\n"
"        a = np.c_[np.ones(len(xyz)), xyz[:, 0] - xyz[:, 0].mean(), xyz[:, 1] - xyz[:, 1].mean()]\n"
"        dobs -= a @ np.linalg.lstsq(a, dobs, rcond=None)[0]\n"
"    receivers = pf.receivers.Point(xyz, components=\"gz\")\n"
"    survey = pf.survey.Survey(pf.sources.SourceField(receiver_list=[receivers]))\n"
"    unit = \"g/cc\"\n");
   else
      fprintf (f,
"    from simpeg.potential_fields import magnetics as pf\n"
"    full = io_utils.read_mag3d_ubc(os.path.join(HERE, \"data_magn.obs\"))\n"
"    keep = subsample(full, DATA_STRIDE)\n"
"    xyz = full.survey.receiver_locations[keep]\n"
"    dobs = full.dobs[keep].copy()\n"
"    field = full.survey.source_field\n"
"    receivers = pf.receivers.Point(xyz, components=\"tmi\")\n"
"    survey = pf.survey.Survey(pf.sources.UniformBackgroundField(\n"
"        receiver_list=[receivers], amplitude=field.amplitude, inclination=field.inclination,\n"
"        declination=field.declination))\n"
"    unit = \"SI\"\n");
   fprintf (f,
"    from simpeg.data import Data\n"
"    data = Data(survey, dobs=dobs, standard_deviation=full.standard_deviation[keep])\n"
"    print(\"%%d of %%d stations (stride %%d); mesh %%d cells\" %% (len(dobs), full.nD, DATA_STRIDE, mesh.n_cells))\n"
"\n"
"    model_map = maps.IdentityMap(nP=mesh.n_cells)\n");
   if (gravity)
      fprintf (f,
"    simulation = pf.simulation.Simulation3DIntegral(survey=survey, mesh=mesh, rhoMap=model_map,\n"
"                                                    active_cells=np.ones(mesh.n_cells, bool),\n"
"                                                    store_sensitivities=\"ram\")\n");
   else
      fprintf (f,
"    simulation = pf.simulation.Simulation3DIntegral(survey=survey, mesh=mesh, chiMap=model_map,\n"
"                                                    active_cells=np.ones(mesh.n_cells, bool),\n"
"                                                    model_type=\"scalar\", store_sensitivities=\"ram\")\n");
   fprintf (f,
"\n"
"    misfit = data_misfit.L2DataMisfit(data=data, simulation=simulation)\n"
"    reg = regularization.WeightedLeastSquares(mesh, mapping=maps.IdentityMap(nP=mesh.n_cells))\n"
"    opt = optimization.ProjectedGNCG(maxIter=MAX_ITERATIONS, lower=-np.inf, upper=np.inf, maxIterLS=20,\n"
"                                     cg_maxiter=10, cg_rtol=1e-3)\n"
"    problem = inverse_problem.BaseInvProblem(misfit, reg, opt)\n"
"    steps = [\n"
"        directives.UpdateSensitivityWeights(every_iteration=False),\n"
"        directives.BetaEstimate_ByEig(beta0_ratio=10.0),\n"
"        directives.BetaSchedule(coolingFactor=2, coolingRate=1),\n"
"        directives.TargetMisfit(chifact=1.0),\n"
"        directives.UpdatePreconditioner(),\n"
"    ]\n"
"    inv = inversion.BaseInversion(problem, directiveList=steps)\n"
"    recovered = inv.run(np.zeros(mesh.n_cells))\n"
"\n"
"    name = os.path.join(OUT, \"recovered_%s\")\n"
"    mesh.write_model_UBC(name, recovered)\n"
"    predicted = simulation.dpred(recovered)\n"
"    with open(os.path.join(OUT, \"predicted_%s.obs\"), \"w\") as fh:\n"
"        fh.write(\"%%d\\n\" %% len(predicted))\n"
"        for (x, y, z), p, o in zip(xyz, predicted, dobs):\n"
"            fh.write(\"%%.3f %%.3f %%.3f %%.6g %%.6g\\n\" %% (x, y, z, p, o))\n"
"    rms = float(np.sqrt(np.mean((predicted - dobs) ** 2)))\n"
"    print(\"rms misfit %%.4g; model %%.4g to %%.4g %%s; written to %%s\" %% (rms, recovered.min(), recovered.max(),\n"
"                                                                     unit, OUT))\n"
"\n"
"\n"
"if __name__ == \"__main__\":\n"
"    main()\n",
            gravity ? "density.den" : "susceptibility.sus", tag);
   if (ferror (f))
   {
      fclose (f);
      return FALSE;
   }
   return fclose (f) == 0;
}

/* Smallest stride (stations used every stride-th in x and y) that keeps the
** float64 sensitivity matrix under SIMPEG_MAX_SENSITIVITY_GB. */
static int chooseStride (int nx, int ny, long nCells)
{
   int s;
   double n;

   for (s = 1; s < 64; s++)
   {
      n = (double) ((nx + s - 1) / s) * (double) ((ny + s - 1) / s);
      if (8.0 * n * (double) nCells <= SIMPEG_MAX_SENSITIVITY_GB * 1.0e9)
         break;
   }
   return s;
}

/* ======================================================================
FUNCTION        exportSimpegFiles
DESCRIPTION
     asks for a folder name, calculates the gravity and magnetic anomalies
     of the current model with Noddy and writes them, a UBC mesh, the true
     models and SimPEG inversion scripts into that folder
RETURNED
     TRUE on success
====================================================================== */
int
exportSimpegFiles (void)
{
   FILE_SPEC cur;
   char dir[1100], path[1200], error[1300] = "";
   NODDY_GRID grv, mag;
   NODDY_TRUE_MODEL m;
   double pad[1000], sensorZ;
   int nPad, stride, ok = FALSE;
   long nCells;

   memset (&m, 0, sizeof (m));
   if (!noddyExportAnomalies ("Export SimPEG files to folder (file name is ignored) ...", dir, &grv, &mag))
      return FALSE;
   if (!noddyTrueModel (&m, error))
   {
      xvt_dm_post_error ("Error, %s", error);
      goto cleanup;
   }
   if (m.nx != mag.nx || m.ny != mag.ny)
   {
      xvt_dm_post_error ("Error, the anomaly grid (%d x %d) does not match the block (%d x %d cells)",
                         mag.nx, mag.ny, m.nx, m.ny);
      goto cleanup;
   }
   getCurrentFileName (&cur);

   nPad = paddingCells (m.cell, m.nz * m.cell, pad, 1000);
   nCells = (long) (m.nx + 2 * nPad) * (m.ny + 2 * nPad) * m.nz;
   stride = chooseStride (m.nx, m.ny, nCells);
   sensorZ = m.top + (mag.airgap > 0.0 ? mag.airgap : SIMPEG_GROUND_HEIGHT);

   sprintf (path, "%s/mesh.msh", dir);
   if (!writeMesh (path, &m, pad, nPad))
      goto writeError;
   sprintf (path, "%s/data_grav.obs", dir);
   if (!writeObs (path, &grv, FALSE, sensorZ, SIMPEG_GRAV_STD))
      goto writeError;
   sprintf (path, "%s/data_magn.obs", dir);
   if (!writeObs (path, &mag, TRUE, sensorZ, SIMPEG_MAGN_STD))
      goto writeError;
   sprintf (path, "%s/true_density.den", dir);          /* kg/m3 -> g/cc */
   if (!writeModel (path, &m, m.rho, nPad, 1.0e-3))
      goto writeError;
   sprintf (path, "%s/true_susceptibility.sus", dir);
   if (!writeModel (path, &m, m.sus, nPad, 1.0))
      goto writeError;
   sprintf (path, "%s/simpeg_grav.py", dir);
   if (!writeScript (path, TRUE, stride, m.refDensity, m.nx * m.ny, nCells, cur.name))
      goto writeError;
   sprintf (path, "%s/simpeg_magn.py", dir);
   if (!writeScript (path, FALSE, stride, m.refDensity, m.nx * m.ny, nCells, cur.name))
      goto writeError;

   ok = TRUE;
   xvt_dm_post_note ("SimPEG files written to %s\n\nMesh %d x %d x %d (core %d x %d, %d padding cells each side); "
                     "%d stations (the scripts use every %d in x and y).\n"
                     "True models relative to the mean density %.0f kg/m3.\n\n"
                     "Run:  python simpeg_magn.py  (or simpeg_grav.py) with SimPEG installed.%s",
                     dir, m.nx + 2 * nPad, m.ny + 2 * nPad, m.nz, m.nx, m.ny, nPad,
                     m.nx * m.ny, stride, m.refDensity,
                     (geologyOptions.useTopography || geophysicsOptions.drapedSurvey)
                        ? "\n\nThe inversion assumes flat ground: the topography is not in its model." : "");
   goto cleanup;

writeError:
   xvt_dm_post_error ("Error, could not write %s", path);

cleanup:
   noddyFreeTrueModel (&m);
   noddyFreeGrid (&grv);
   noddyFreeGrid (&mag);
   return ok;
}
