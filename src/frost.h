/* ============================================================================
 * [Qt port ADDITION] Shared by the FROST (frost.c) and SimPEG (simpeg.c)
 * exports: Noddy's anomaly grids read back from disk, and the true model of
 * the block on its geophysics cells.
 * ============================================================================
 */
#ifndef NODDY_FROST_H
#define NODDY_FROST_H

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
} NODDY_GRID;

typedef struct
{
   int nx, ny, nz;               /* geophysics cells of the block */
   double cell;                  /* cube size (m) */
   double west, north, top;      /* outer edges (with false easting/northing) */
   double refDensity;            /* mean density of the block (kg/m3) */
   float *rho;                   /* density - refDensity (kg/m3) */
   float *sus;                   /* susceptibility (SI) */
} NODDY_TRUE_MODEL;              /* values[(layer*ny + row)*nx + col]: layer 0 at
                                 ** the top, row 0 at the north edge */

/* Asks for a folder (title of the dialog), calculates the anomalies with the
** current Geophysics Options into <dir>/noddy_anomalies.grv/.mag and reads
** them back. dir receives the folder (forward slashes). */
int noddyExportAnomalies (const char *title, char *dir, NODDY_GRID *grv, NODDY_GRID *mag);
int noddyTrueModel (NODDY_TRUE_MODEL *m, char *error);
/* Reads a Noddy anomaly file (.grv / .mag) */
int noddyReadAnomGrid (const char *path, NODDY_GRID *g);
void noddyFreeTrueModel (NODDY_TRUE_MODEL *m);
void noddyFreeGrid (NODDY_GRID *g);

#endif
