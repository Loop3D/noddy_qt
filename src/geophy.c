/* ============================================================================
 * [XVT -> Qt PORT] This file is unchanged calculation/application logic.
 * Its XVT toolkit calls now run against the Qt5-backed compatibility layer
 * in qt_compat/ (see qt_compat/xvt.h and CLAUDE.md) instead of the original
 * proprietary XVT SDK. No calculation or algorithmic code in this file was
 * modified to accomplish this port -- only the underlying GUI toolkit
 * implementation, in qt_compat/, changed.
 * ============================================================================
 */
/* ======================================================================

                      ** PLEASE READ AND NOTE **

     This file is used for both the sequential and parallel versions
     of Noddy, MAKE SURE any changes that are made are compatible
     with both version of Noddy.

     You may use the _MPL defined symbol to conditionally compile
     code that is only associated with a particular version of Noddy.

     _MPL is defined only for the MASPAR Parallel verion of Noddy.

                      THANK-YOU FOR YOUR ATTENTION

====================================================================== */
#ifndef _MPL
#include "xvt.h"
#endif
#include "noddy.h"
#include <math.h>
#include <stdlib.h>   /* [Qt port ADDITION] todo.txt #45: malloc/free */
#include <string.h>   /* strncmp */
#include <sys/time.h>
#include "xoroshiro128plus.h"

#define DEBUG(X)

#define TOLERANCE 0.1
#define STRAT_LIMIT  200      /* number of indivdual strat layers */

                 /* ********************************** */
                 /* External Globals used in this file */
extern GEOLOGY_OPTIONS geologyOptions;
extern GEOPHYSICS_OPTIONS geophysicsOptions;
extern PROJECT_OPTIONS projectOptions;
extern int batchExecution;

                 /* ********************************************* */
                 /* [Qt port ADDITION] todo.txt #44 -- own RNG state
                 ** for optional Gaussian noise on density/susceptibility
                 ** voxels (see assignLayerInBlockModels below). Same
                 ** Box-Muller transform as RandomNoddy.c's petrophysics(),
                 ** lazily seeded once per process run rather than once per
                 ** voxel/layer. */
static xrshr128p_state_t noiseRngState;
static BOOLEAN noiseRngSeeded = FALSE;

static double
gaussianNoiseDraw (void)
{
   double U, V;
   struct timeval tv;

   if (!noiseRngSeeded)
   {
      gettimeofday (&tv, NULL);
      xrshr128p_init ((uint64_t) (tv.tv_sec * 1000000 + tv.tv_usec), &noiseRngState);
      noiseRngSeeded = TRUE;
   }
   U = xrshr128p_next_double (&noiseRngState);
   V = xrshr128p_next_double (&noiseRngState);
   return sqrt (-2.0 * log (U)) * cos (2.0 * 3.1415927 * V);
}

/* [Qt port ADDITION] todo.txt #44 -- multiplier for a single noised
** voxel value: geophysicsOptions.gaussianNoiseSigmaPercent is a
** PERCENTAGE (e.g. 5.0 = 5%), so divide by 100 for the fraction used
** here. Clamped at 0 so a large sigma can never flip density or
** susceptibility negative (user-requested safeguard). */
/* [Qt port change] todo.txt #45 -- the multiplier is now computed per
** mode in noisedValue() below (its PROPORTIONAL branch is this formula). */

/* [Qt port ADDITION] todo.txt #44 follow-up -- reproducible-seed option.
** Called (non-static, see fcnProto.h) at the start of every entry point
** that builds a density/susceptibility volume from scratch (this file's
** doGeophysics, and block.c's calcBlockPropertiesData) so a non-zero
** gaussianNoiseSeed always reproduces the identical noise sequence
** across separate invocations (e.g. a Block Diagram preview and the
** later real anomaly calculation). A seed of 0 ("random") is a no-op --
** the RNG stays on its existing time-seeded, ever-advancing stream. */
static void freeNoiseFields (void);

void
resetGaussianNoiseRngIfSeeded (void)
{
   /* [Qt port ADDITION] todo.txt #45 -- every volume build starts with
   ** fresh correlated fields (rebuilt lazily, see noiseNormal): the same
   ** fields for a non-zero seed, new ones for seed 0. */
   freeNoiseFields ();
   if (geophysicsOptions.gaussianNoiseSeed != 0)
   {
      xrshr128p_init ((uint64_t) geophysicsOptions.gaussianNoiseSeed, &noiseRngState);
      noiseRngSeeded = TRUE;
   }
}

/* ======================================================================
** [Qt port ADDITION] todo.txt #45 -- noise modes, spatially correlated
** noise and noise that follows the geology (see GEOPHYSICS_OPTIONS in
** nodStruc.h for the definitions).
**
** The correlated field is a sum of NOISE_NUM_MODES random Fourier modes,
**    e(p) = sqrt(2/N) * sum cos(k_i . p' + phi_i),
** p' = (x/Lh, y/Lh, z/Lv). Drawing k_i from a multivariate Cauchy
** distribution (k = g/|w|, g ~ N(0,I3), w ~ N(0,1)) gives the exponential
** covariance exp(-|p'1 - p'2|): the correlation falls to 1/e at one
** correlation length. e(p) is close to N(0,1) (central limit) and can be
** evaluated at any point, so no grid is stored and the same seed gives the
** same field whatever the block size. Each stratigraphic unit (index in
** rockProps) and each property (0 density, 1 susceptibility) has its own
** modes, so the noise is independent across contacts and between
** density and susceptibility. The modes come from their own RNG stream,
** so white noise (and 8.02 histories) give exactly the 8.02 draws.
** ====================================================================== */
#define NOISE_NUM_MODES 128

typedef struct s_noise_mode { double kx, ky, kz, phase; } NOISE_MODE;

static NOISE_MODE *noiseFields = NULL;      /* [unit][property][mode] */
static int noiseFieldUnits = 0;
static unsigned long noiseFieldBuilds = 0;
                          /* the layer of voxels being assigned (set by
                          ** block.c's calcBlockLayer around its call to
                          ** assignLayerInBlockModels) */
static double ***noiseXyz = NULL;  /* coordinates when the rock formed, 1-based */
static double noiseX0, noiseY0, noiseZ0, noiseCube;
static int noiseNy;

int
noiseModeFromName (char *name)
{
   if (strncmp (name, "ABS", 3) == 0)
      return (NOISE_ABSOLUTE);
   if (strncmp (name, "LOG", 3) == 0)
      return (NOISE_LOGNORMAL);
   return (NOISE_PROPORTIONAL);
}

const char *
noiseModeName (int mode)
{
   if (mode == NOISE_ABSOLUTE)
      return ("ABSOLUTE");
   if (mode == NOISE_LOGNORMAL)
      return ("LOGNORMAL");
   return ("PROPORTIONAL");
}

void
noiseSetLayerContext (double ***xyzLoc, double xLoc, double yLoc,
                      double zLoc, double blockSize, int ny)
{
   noiseXyz = xyzLoc;
   noiseX0 = xLoc;  noiseY0 = yLoc;  noiseZ0 = zLoc;
   noiseCube = blockSize;  noiseNy = ny;
}

static void
freeNoiseFields (void)
{
   if (noiseFields)
      free (noiseFields);
   noiseFields = NULL;
   noiseFieldUnits = 0;
}

static double
normalFromState (xrshr128p_state_t *state)
{
   double U = 1.0 - xrshr128p_next_double (state);   /* (0, 1] */
   double V = xrshr128p_next_double (state);
   return sqrt (-2.0 * log (U)) * cos (2.0 * 3.14159265358979 * V);
}

static int
buildNoiseFields (int numUnits)
{
   xrshr128p_state_t state;
   uint64_t seed;
   struct timeval tv;
   size_t i, n;
   double gx, gy, gz, w;

   freeNoiseFields ();
   if (numUnits < 1)
      numUnits = 1;
   n = (size_t) numUnits * 2 * NOISE_NUM_MODES;
   if (!(noiseFields = (NOISE_MODE *) malloc (n * sizeof (NOISE_MODE))))
      return (FALSE);
   noiseFieldUnits = numUnits;

   noiseFieldBuilds++;
   if (geophysicsOptions.gaussianNoiseSeed != 0)
      seed = (uint64_t) geophysicsOptions.gaussianNoiseSeed * 0x9E3779B97F4A7C15ULL + 0x5EEDULL;
   else
   {
      gettimeofday (&tv, NULL);
      seed = (uint64_t) (tv.tv_sec * 1000000 + tv.tv_usec) ^ ((uint64_t) noiseFieldBuilds * 0x9E3779B97F4A7C15ULL);
   }
   xrshr128p_init (seed, &state);

   for (i = 0; i < n; i++)
   {
      gx = normalFromState (&state);
      gy = normalFromState (&state);
      gz = normalFromState (&state);
      w = fabs (normalFromState (&state));
      if (w < 1.0e-6)
         w = 1.0e-6;
      noiseFields[i].kx = gx / w;
      noiseFields[i].ky = gy / w;
      noiseFields[i].kz = gz / w;
      noiseFields[i].phase = 2.0 * 3.14159265358979 * xrshr128p_next_double (&state);
   }
   return (TRUE);
}

      /* one N(0,1) value for this voxel and property: white (a fresh
      ** draw, exactly as in 8.02) unless a correlation length is set */
static double
noiseNormal (int prop, LAYER_PROPERTIES *layer, int numProps,
             LAYER_PROPERTIES **rockProps, int x, int y)
{
   double lh = geophysicsOptions.noiseCorrLengthH;
   double lv = geophysicsOptions.noiseCorrLengthV;
   double px, py, pz, sum = 0.0;
   NOISE_MODE *m;
   int unit = 0, i;

   if ((lh <= 0.0 && lv <= 0.0) || !noiseXyz)
      return (gaussianNoiseDraw ());
   if (lh <= 0.0) lh = lv;      /* only one length given: isotropic */
   if (lv <= 0.0) lv = lh;

   for (i = 0; i < numProps; i++)
      if (rockProps[i] == layer)
      {
         unit = i;
         break;
      }
   if (!noiseFields || numProps > noiseFieldUnits)
      if (!buildNoiseFields (numProps))
         return (gaussianNoiseDraw ());
   if (unit >= noiseFieldUnits)
      unit = 0;

   if (geophysicsOptions.noiseFollowsGeology)
   {
      px = noiseXyz[x+1][y+1][1];
      py = noiseXyz[x+1][y+1][2];
      pz = noiseXyz[x+1][y+1][3];
   }
   else
   {
      px = (x * noiseCube) + noiseX0;
      py = ((noiseNy - y - 1) * noiseCube) + noiseY0;
      pz = noiseZ0;
   }
   px /= lh;  py /= lh;  pz /= lv;

   m = noiseFields + ((size_t) unit * 2 + prop) * NOISE_NUM_MODES;
   for (i = 0; i < NOISE_NUM_MODES; i++)
      sum += cos (m[i].kx * px + m[i].ky * py + m[i].kz * pz + m[i].phase);
   return (sum * sqrt (2.0 / NOISE_NUM_MODES));
}

      /* the noised value of one voxel (prop 0 = density in kg/m3 as
      ** stored in densityData, 1 = susceptibility) */
static float
noisedValue (float value, int prop, LAYER_PROPERTIES *layer, int numProps,
             LAYER_PROPERTIES **rockProps, int x, int y)
{
   int mode = prop ? geophysicsOptions.susNoiseMode : geophysicsOptions.densityNoiseMode;
   double sigma = prop ? geophysicsOptions.susNoiseSigma : geophysicsOptions.densityNoiseSigma;
   double e = noiseNormal (prop, layer, numProps, rockProps, x, y);
   double r, s;

   if (mode == NOISE_ABSOLUTE)
   {                    /* density sigma is in g/cc, the array in kg/m3 */
      r = (double) value + sigma * (prop ? 1.0 : 1000.0) * e;
      return ((float) ((r < 0.0) ? 0.0 : r));
   }
   if (mode == NOISE_LOGNORMAL)
   {
      s = sigma / 100.0;
      return ((float) ((double) value * exp (s * e - 0.5 * s * s)));
   }
   r = 1.0 + (sigma / 100.0) * e;   /* PROPORTIONAL: the 8.02 formula, */
   if (r < 0.0)                     /* in the same float arithmetic    */
      r = 0.0;
   return (value * (float) r);
}


                 /* ************************* */
                 /* Globals used in this file */
#if XVT_CC_PROTO
int allocateBlockModels (int, int **, int, int, int, int, int,
    short ****, float ****, float ****, float ****, float ****,
    float ****, float ****, float ****, float ****, float ****,
    float ****, float ****);
int freeBlockModels (int, int **,
    short ****, float ****, float ****, float ****, float ****,
    float ****, float ****, float ****, float ****, float ****,
    float ****, float ****);
int readInBlockModels (char *, int *, int ***, int *, int **,
    BLOCK_VIEW_OPTIONS *, GEOPHYSICS_OPTIONS *, int *, int *,
    int *, int *, int *, int *, LAYER_PROPERTIES **, 
    short ****, float ****, float ****, float ****, float ****,
    float ****, float ****, float ****, float ****, float ****,
    float ****, float ****);
#else
#endif

int
#if XVT_CC_PROTO
allocateBlockModels (int numLayers, int **layerDimensions,
    int densityCalc, int susCalc, int remCalc, int aniCalc, int indexCalc,
    short ****indexData,
    float ****densityData,    float ****magSusData,     float ****remSusDecData, 
    float ****remSusAziData,  float ****remSusStrData,  float ****aniSusDipData,
    float ****aniSusDDirData, float ****aniSusPitchData,
    float ****aniSusAxis1Data,float ****aniSusAxis2Data,float ****aniSusAxis3Data)
#else
allocateBlockModels (numLayers, layerDimensions,
                     densityCalc, susCalc, remCalc, aniCalc, indexCalc,
                     indexData,
                     densityData,     magSusData,      remSusDecData, 
                     remSusAziData,   remSusStrData,   aniSusDipData,
                     aniSusDDirData,  aniSusPitchData,
                     aniSusAxis1Data, aniSusAxis2Data, aniSusAxis3Data)
int numLayers, **layerDimensions;
int densityCalc, susCalc, remCalc, aniCalc, indexCalc;
short ****indexData;
float ****densityData,     ****magSusData,      ****remSusDecData, 
      ****remSusAziData,   ****remSusStrData,   ****aniSusDipData,
      ****aniSusDDirData,  ****aniSusPitchData, ****aniSusAxis1Data,
      ****aniSusAxis2Data, ****aniSusAxis3Data;
#endif
{
   if (indexCalc)
   {
      if (!(*indexData = (short ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(short))))
         return (FALSE);
   }
   else
   {
      if (densityCalc)
      {
         if (!(*densityData = (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
      }
      if (susCalc)
      {
          if (!(*magSusData = (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
             return (FALSE);
      }   
      if (remCalc)
      {                             /* Remanent Susceptibility declination File */
         if (!(*remSusDecData = (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
                                 /* Remanent Susceptibility Azimuth File */
         if (!(*remSusAziData = (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
                                 /* Remanent Susceptibility Strength File */
         if (!(*remSusStrData = (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
      }
      if (aniCalc)
      {                             /* Anisotropy Susceptibility Dip File */
         if (!(*aniSusDipData  = (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
                                 /* Anisotropy Susceptibility Dip Direction File */
         if (!(*aniSusDDirData = (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
                                 /* Anisotropy Susceptibility Pitch File */
         if (!(*aniSusPitchData= (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
                         /* Anisotropy Susceptibility Primary Axis Strength File */
         if (!(*aniSusAxis1Data= (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
                         /* Anisotropy Susceptibility Secondary Axis Strength File */
         if (!(*aniSusAxis2Data= (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
                         /* Anisotropy Susceptibility Tertiary Axis Strength File */
         if (!(*aniSusAxis3Data= (float ***) create3DIregArray (numLayers,
                                  layerDimensions, sizeof(float))))
            return (FALSE);
      }
   }
   return (TRUE);
}
 
int
#if XVT_CC_PROTO
freeBlockModels (int numLayers, int **layerDimensions,
    short ****indexData,
    float ****densityData,    float ****magSusData,     float ****remSusDecData, 
    float ****remSusAziData,  float ****remSusStrData,  float ****aniSusDipData,
    float ****aniSusDDirData, float ****aniSusPitchData,
    float ****aniSusAxis1Data,float ****aniSusAxis2Data,float ****aniSusAxis3Data)
#else
freeBlockModels (numLayers, layerDimensions, indexData,
                     densityData,     magSusData,      remSusDecData, 
                     remSusAziData,   remSusStrData,   aniSusDipData,
                     aniSusDDirData,  aniSusPitchData,
                     aniSusAxis1Data, aniSusAxis2Data, aniSusAxis3Data)
int numLayers, **layerDimensions;
short ****indexData;
float ****densityData,     ****magSusData,      ****remSusDecData, 
      ****remSusAziData,   ****remSusStrData,   ****aniSusDipData,
      ****aniSusDDirData,  ****aniSusPitchData, ****aniSusAxis1Data,
      ****aniSusAxis2Data, ****aniSusAxis3Data;
#endif
{
   if (indexData)
      destroy3DIregArray ((char ***) *indexData, numLayers, layerDimensions);
   *indexData = NULL;

   if (densityData)
      destroy3DIregArray ((char ***) *densityData, numLayers, layerDimensions);
   *densityData = NULL;

   if (magSusData)
      destroy3DIregArray ((char ***) *magSusData, numLayers, layerDimensions);
   *magSusData = NULL;

   if (remSusDecData)
      destroy3DIregArray ((char ***) *remSusDecData, numLayers, layerDimensions);
   *remSusDecData = NULL;

   if (remSusAziData)
      destroy3DIregArray ((char ***) *remSusAziData, numLayers, layerDimensions);
   *remSusAziData = NULL;

   if (remSusStrData)
      destroy3DIregArray ((char ***) *remSusStrData, numLayers, layerDimensions);
   *remSusStrData = NULL;

   if (aniSusDipData)            
      destroy3DIregArray ((char ***) *aniSusDipData, numLayers, layerDimensions);
   *aniSusDipData = NULL;

   if (aniSusDDirData)
      destroy3DIregArray ((char ***) *aniSusDDirData, numLayers, layerDimensions);
   *aniSusDDirData = NULL;

   if (aniSusPitchData)
      destroy3DIregArray ((char ***) *aniSusPitchData, numLayers, layerDimensions);
   *aniSusPitchData = NULL;

   if (aniSusAxis1Data)
      destroy3DIregArray ((char ***) *aniSusAxis1Data, numLayers, layerDimensions);
   *aniSusAxis1Data = NULL;

   if (aniSusAxis2Data)
      destroy3DIregArray ((char ***) *aniSusAxis2Data, numLayers, layerDimensions);
   *aniSusAxis2Data = NULL;
                          
   if (aniSusAxis3Data)
      destroy3DIregArray ((char ***) *aniSusAxis3Data, numLayers, layerDimensions);
   *aniSusAxis3Data = NULL;

   return (TRUE);
}

 
int
#if XVT_CC_PROTO
readInBlockModels (char *blockName, int *numLayers, int ***layerDimensions,
    int *numCubeSizes, int **cubeSizes,
    BLOCK_VIEW_OPTIONS *blockView, GEOPHYSICS_OPTIONS *options,
    int *densityCalc, int *susCalc, int *remCalc, int *aniCalc, int *indexCalc,
    int *numProps, LAYER_PROPERTIES **layerProps, short ****indexData,
    float ****densityData,    float ****magSusData,     float ****remSusDecData, 
    float ****remSusAziData,  float ****remSusStrData,  float ****aniSusDipData,
    float ****aniSusDDirData, float ****aniSusPitchData,
    float ****aniSusAxis1Data,float ****aniSusAxis2Data,float ****aniSusAxis3Data)
#else
readInBlockModels (blockName, numLayers, layerDimensions,
                   numCubeSizes, cubeSizes, blockView, options,
                   densityCalc, susCalc, remCalc, aniCalc, indexCalc,
                   numProps, layerProps, indexData,
                   densityData,     magSusData,      remSusDecData, 
                   remSusAziData,   remSusStrData,   aniSusDipData,
                   aniSusDDirData,  aniSusPitchData,
                   aniSusAxis1Data, aniSusAxis2Data, aniSusAxis3Data)
char *blockName;
int *numLayers, ***layerDimensions, *numCubeSizes, **cubeSizes;
BLOCK_VIEW_OPTIONS *blockView;
GEOPHYSICS_OPTIONS *options;
int *densityCalc, *susCalc, *remCalc, *aniCalc,
    *indexCalc, *numProps;
LAYER_PROPERTIES **layerProps;
short ****indexData;
float ****densityData,     ****magSusData,      ****remSusDecData, 
      ****remSusAziData,   ****remSusStrData,   ****aniSusDipData,
      ****aniSusDDirData,  ****aniSusPitchData, 
      ****aniSusAxis1Data, ****aniSusAxis2Data, ****aniSusAxis3Data;
#endif
{
   double lowerSouthWest_X, lowerSouthWest_Y, lowerSouthWest_Z;
   double upperNorthEast_X, upperNorthEast_Y, upperNorthEast_Z;
   int calcRangeInCubes;
   double minCubeSize;

   addFileExtention (blockName, ANOM_HEADER_FILE_EXT);
   readBlockHeaderFromFile (blockName, numLayers, layerDimensions,
               &lowerSouthWest_X, &lowerSouthWest_Y,
               &upperNorthEast_Z, &upperNorthEast_X,
               &upperNorthEast_Y, &lowerSouthWest_Z,
               numCubeSizes,   cubeSizes,  &calcRangeInCubes,
               &options->inclination,      &options->intensity,
               &options->declination, densityCalc, susCalc, remCalc,
               aniCalc, indexCalc, numProps, layerProps);

   minCubeSize = (double) MIN((*cubeSizes)[0],(*cubeSizes)[*numCubeSizes]);
   options->calculationRange = (int) (calcRangeInCubes*minCubeSize);
   
   blockView->lengthX = upperNorthEast_X - lowerSouthWest_X;
   blockView->lengthY = upperNorthEast_Y - lowerSouthWest_Y;
   blockView->lengthZ = upperNorthEast_Z - lowerSouthWest_Z;
   blockView->originX = lowerSouthWest_X;
   blockView->originY = lowerSouthWest_Y;
   blockView->originZ = lowerSouthWest_Z + blockView->lengthZ;
   blockView->geologyCubeSize = minCubeSize;
   blockView->geophysicsCubeSize = minCubeSize;
               
   allocateBlockModels (*numLayers, *layerDimensions,
                        *densityCalc, *susCalc, *remCalc, *aniCalc,
                        *indexCalc, indexData, 
                        densityData,    magSusData,     remSusDecData, 
                        remSusAziData,  remSusStrData,  aniSusDipData,
                        aniSusDDirData, aniSusPitchData,
                        aniSusAxis1Data,aniSusAxis2Data,aniSusAxis3Data);
   if (*indexData)
   {
      if (*indexData)
      {
         addFileExtention (blockName, ANOM_INDEX_FILE_EXT);
         read3DIregBlockFromFile (blockName, (char ***) *indexData,
                    *numLayers, *layerDimensions, sizeof(short));
      }
   }
   else
   {
      if (*densityCalc)
      {
         if (*densityData)
         {
            addFileExtention (blockName, ANOM_DENSITY_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *densityData,
                       *numLayers, *layerDimensions, sizeof(float));
         }
      }
      if (*susCalc)
      {
         if (*magSusData)
         {
            addFileExtention (blockName, ANOM_MAG_SUS_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *magSusData,
                       *numLayers, *layerDimensions, sizeof(float));
         }
      }
      if (*remCalc)
      {                             /* Remanent Susceptibility declination File */
         if (*remSusDecData)
         {
            addFileExtention (blockName, ANOM_REM_SUS_DEC_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *remSusDecData,
                       *numLayers, *layerDimensions, sizeof(float));
         }
                                 /* Remanent Susceptibility Azimuth File */
         if (*remSusAziData)
         {
            addFileExtention (blockName, ANOM_REM_SUS_AZI_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *remSusAziData,
                       *numLayers, *layerDimensions, sizeof(float));
         }
                                 /* Remanent Susceptibility Strength File */
         if (*remSusStrData)
         {
            addFileExtention (blockName, ANOM_REM_SUS_STR_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *remSusStrData,
                       *numLayers, *layerDimensions, sizeof(float));
         }
      }
      if (*aniCalc)
      {                             /* Anisotropy Susceptibility Dip File */
         if (*aniSusDipData)
         {
            addFileExtention (blockName, ANOM_ANI_SUS_DIP_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *aniSusDipData,
                       *numLayers, *layerDimensions, sizeof(float));
         }
                                 /* Anisotropy Susceptibility Dip Direction File */
         if (*aniSusDDirData)
         {
            addFileExtention (blockName, ANOM_ANI_SUS_DDIR_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *aniSusDDirData,
                       *numLayers, *layerDimensions, sizeof(float));
         }
                                 /* Anisotropy Susceptibility Pitch File */
         if (*aniSusPitchData)
         {
            addFileExtention (blockName, ANOM_ANI_SUS_PITCH_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *aniSusPitchData,
                       *numLayers, *layerDimensions, sizeof(float));
         }
                         /* Anisotropy Susceptibility Primary Axis Strength File */
         if (*aniSusAxis1Data)
         {
            addFileExtention (blockName, ANOM_ANI_SUS_AXIS1_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *aniSusAxis1Data,
                       *numLayers, *layerDimensions, sizeof(float));
         }
                         /* Anisotropy Susceptibility Secondary Axis Strength File */
         if (*aniSusAxis2Data)
         {
            addFileExtention (blockName, ANOM_ANI_SUS_AXIS2_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *aniSusAxis2Data,
                       *numLayers, *layerDimensions, sizeof(float));
         }
                         /* Anisotropy Susceptibility Tertiary Axis Strength File */
         if (*aniSusAxis3Data)
         {
            addFileExtention (blockName, ANOM_ANI_SUS_AXIS3_FILE_EXT);
            read3DIregBlockFromFile (blockName, (char ***) *aniSusAxis3Data,
                       *numLayers, *layerDimensions, sizeof(float));
         }
      }
   }
   
   return (TRUE);
} 
 
int
#if XVT_CC_PROTO
writeOutBlockModels (char *blockName, int numLayers, int **layerDimensions,
    int numCubeSizes, int *cubeSizes,
    BLOCK_VIEW_OPTIONS *blockView, GEOPHYSICS_OPTIONS *options,
    int densityCalc, int susCalc, int remCalc, int aniCalc, int indexCalc,
    int numProps, LAYER_PROPERTIES **layerProps, short ***indexData,
    float ***densityData,    float ***magSusData,     float ***remSusDecData, 
    float ***remSusAziData,  float ***remSusStrData,  float ***aniSusDipData,
    float ***aniSusDDirData, float ***aniSusPitchData,
    float ***aniSusAxis1Data,float ***aniSusAxis2Data,float ***aniSusAxis3Data)
#else
writeOutBlockModels (blockName, numLayers, layerDimensions,
                     numCubeSizes, cubeSizes, blockView, options,
                     densityCalc, susCalc, remCalc, aniCalc,
                     indexCalc, numProps, layerProps, indexData,
                     densityData,     magSusData,      remSusDecData, 
                     remSusAziData,   remSusStrData,   aniSusDipData,
                     aniSusDDirData,  aniSusPitchData,
                     aniSusAxis1Data, aniSusAxis2Data, aniSusAxis3Data)
char *blockName;
int numLayers, **layerDimensions, numCubeSizes, *cubeSizes;
BLOCK_VIEW_OPTIONS *blockView;
GEOPHYSICS_OPTIONS *options;
int densityCalc, susCalc, remCalc, aniCalc, indexCalc, numProps;
LAYER_PROPERTIES **layerProps;
short ***indexData;
float ***densityData,     ***magSusData,      ***remSusDecData, 
      ***remSusAziData,   ***remSusStrData,   ***aniSusDipData,
      ***aniSusDDirData,  ***aniSusPitchData,
      ***aniSusAxis1Data, ***aniSusAxis2Data, ***aniSusAxis3Data;
#endif
{
   double xStart, yStart, zStart, xEnd, yEnd, zEnd;
   int nx = 0, ny = 0, cubeSize;
   int i, calcRangeInCubes;

   cubeSize = cubeSizes[0];
   for (i = 0; i < numLayers; i++)
   {
      if (layerDimensions[i][0] > nx)
        nx = layerDimensions[i][0];
      if (layerDimensions[i][1] > ny)
        ny = layerDimensions[i][1];
      if (cubeSizes[i] < cubeSize)
        cubeSize = cubeSizes[i];
   }
   
   calcRangeInCubes = (int) floor (options->calculationRange/cubeSize);
   
   xStart = blockView->originX - cubeSize*calcRangeInCubes;
   yStart = blockView->originY - cubeSize*calcRangeInCubes;
   zStart = blockView->originZ;
   xEnd = xStart + nx*cubeSize;
   yEnd = yStart + ny*cubeSize;
   for (i = 0, zEnd = zStart; i < numLayers; i++)
      zEnd = zEnd - cubeSizes[i];

   addFileExtention (blockName, ANOM_HEADER_FILE_EXT);
   writeBlockHeaderToFile (blockName, numLayers, layerDimensions,
             xStart, yStart, zStart, xEnd, yEnd, zEnd,
             numCubeSizes,  cubeSizes,  calcRangeInCubes,
             options->inclination,      options->intensity,
             options->declination, densityCalc, susCalc, remCalc, aniCalc,
             indexCalc, numProps, layerProps);
             
   if (indexCalc)
   {
      addFileExtention (blockName, ANOM_INDEX_FILE_EXT);
      write3DIregBlockToFile (blockName, (char ***) indexData,
                       numLayers, layerDimensions, sizeof(short));
   }
   else
   {
      if (densityCalc)
      {
         addFileExtention (blockName, ANOM_DENSITY_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) densityData,
                       numLayers, layerDimensions, sizeof(float));
      }
      if (susCalc)
      {
         addFileExtention (blockName, ANOM_MAG_SUS_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) magSusData,
                       numLayers, layerDimensions, sizeof(float));
      }
      if (remCalc)
      {                             /* Remanent Susceptibility declination File */
         addFileExtention (blockName, ANOM_REM_SUS_DEC_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) remSusDecData,
                       numLayers, layerDimensions, sizeof(float));
                                 /* Remanent Susceptibility Azimuth File */
         addFileExtention (blockName, ANOM_REM_SUS_AZI_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) remSusAziData,
                       numLayers, layerDimensions, sizeof(float));
                                 /* Remanent Susceptibility Strength File */
         addFileExtention (blockName, ANOM_REM_SUS_STR_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) remSusStrData,
                       numLayers, layerDimensions, sizeof(float));
      }
      if (aniCalc)
      {                              /* Anisotropy Susceptibility Dip File */
         addFileExtention (blockName, ANOM_ANI_SUS_DIP_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) aniSusDipData,
                       numLayers, layerDimensions, sizeof(float));
                                 /* Anisotropy Susceptibility Dip Direction File */
         addFileExtention (blockName, ANOM_ANI_SUS_DDIR_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) aniSusDDirData,
                       numLayers, layerDimensions, sizeof(float));
                                 /* Anisotropy Susceptibility Pitch File */
         addFileExtention (blockName, ANOM_ANI_SUS_PITCH_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) aniSusPitchData,
                       numLayers, layerDimensions, sizeof(float));
                         /* Anisotropy Susceptibility Primary Axis Strength File */
         addFileExtention (blockName, ANOM_ANI_SUS_AXIS1_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) aniSusAxis1Data,
                       numLayers, layerDimensions, sizeof(float));
                         /* Anisotropy Susceptibility Secondary Axis Strength File */
         addFileExtention (blockName, ANOM_ANI_SUS_AXIS2_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) aniSusAxis2Data,
                       numLayers, layerDimensions, sizeof(float));
                         /* Anisotropy Susceptibility Tertiary Axis Strength File */
         addFileExtention (blockName, ANOM_ANI_SUS_AXIS3_FILE_EXT);
         write3DIregBlockToFile (blockName, (char ***) aniSusAxis3Data,
                       numLayers, layerDimensions, sizeof(float));
      }
   }

   return (TRUE);
}

int
#if XVT_CC_PROTO
assignLayerInBlockModels (LAYER_PROPERTIES ***blockLayer,
               int z, int nx, int ny, int numProps,
               LAYER_PROPERTIES **rockProps,
               int deformableRemanence, int deformableAnisotropy,
               short ***indexData, float ***densityData,
               float ***magSusData, float ***remSusDecData,
               float ***remSusAziData, float ***remSusStrData,
               float ***aniSusDipData, float ***aniSusDDirData,
               float ***aniSusPitchData, float ***aniSusAxis1Data,
               float ***aniSusAxis2Data, float ***aniSusAxis3Data)
#else
assignLayerInBlockModels (blockLayer, z, nx, ny, numProps, rockProps,
                  deformableRemanence, deformableAnisotropy, indexData,
                  densityData,    magSusData,     remSusDecData,
                  remSusAziData,  remSusStrData,  aniSusDipData,
                  aniSusDDirData, aniSusPitchData,aniSusAxis1Data,
                  aniSusAxis2Data,aniSusAxis3Data)
LAYER_PROPERTIES ***blockLayer;
int z, nx, ny, numProps, deformableRemanence, deformableAnisotropy;
LAYER_PROPERTIES **rockProps;
short ***indexData;
float ***densityData,     ***magSusData,      ***remSusDecData,
      ***remSusAziData,   ***remSusStrData,   ***aniSusDipData,
      ***aniSusDDirData,  ***aniSusPitchData, ***aniSusAxis1Data,
      ***aniSusAxis2Data, ***aniSusAxis3Data;
#endif
{
   register int x, y, i;
   
   if (indexData)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
               for (i = 0; i < numProps; i++)
                  if (rockProps[i] == blockLayer[x][y])
                  {
                     indexData[z][x][y] = i+1;
                     break;
                  }
   }

   if (densityData)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
            {
               densityData[z][x][y] = (float) (1000.0*blockLayer[x][y]->density);
               /* [Qt port ADDITION] todo.txt #44, #45 (modes, correlation) */
               if (geophysicsOptions.addGaussianNoise)
                  densityData[z][x][y] = noisedValue (densityData[z][x][y], 0,
                              blockLayer[x][y], numProps, rockProps, x, y);
            }
   }

   if (magSusData)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
            {
               magSusData[z][x][y] = (float) blockLayer[x][y]->sus_X;
               /* [Qt port ADDITION] todo.txt #44, #45 */
               if (geophysicsOptions.addGaussianNoise)
                  magSusData[z][x][y] = noisedValue (magSusData[z][x][y], 1,
                              blockLayer[x][y], numProps, rockProps, x, y);
            }
   }
   
   if (remSusDecData && !deformableRemanence)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y] && blockLayer[x][y]->remanentMagnetization)
               remSusDecData[z][x][y] = (float) blockLayer[x][y]->angleWithNorth;
            else
               remSusDecData[z][x][y] = (float) 0.0;
   }
   
   if (remSusAziData && !deformableRemanence)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y] && blockLayer[x][y]->remanentMagnetization)
               remSusAziData[z][x][y] = (float) blockLayer[x][y]->inclination;
            else
               remSusAziData[z][x][y] = (float) 0.0;
   }
   
   if (remSusStrData)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y] && blockLayer[x][y]->remanentMagnetization)
               remSusStrData[z][x][y] = (float) blockLayer[x][y]->strength;
            else
               remSusStrData[z][x][y] = (float) 0.0;
   }
   
   if (aniSusDipData && !deformableAnisotropy)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
            {
               if (blockLayer[x][y]->anisotropicField)
                  aniSusDipData[z][x][y] = (float) blockLayer[x][y]->sus_dip;
               else
                  aniSusDipData[z][x][y] = (float) NORMAL_MAG_FIELD_DIP;
            }
            else
               aniSusDipData[z][x][y] = (float) 0.0;
   }
   
   if (aniSusDDirData && !deformableAnisotropy)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
            {
               if (blockLayer[x][y]->anisotropicField)
                  aniSusDDirData[z][x][y] = (float) blockLayer[x][y]->sus_dipDirection;
               else
                  aniSusDDirData[z][x][y] = (float) NORMAL_MAG_FIELD_DDIR;
            }
            else
               aniSusDDirData[z][x][y] = (float) 0.0;
   }
   
   if (aniSusPitchData && !deformableAnisotropy)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
            {
               if (blockLayer[x][y]->anisotropicField)
                  aniSusPitchData[z][x][y] = (float) blockLayer[x][y]->sus_pitch;
               else
                  aniSusPitchData[z][x][y] = (float) NORMAL_MAG_FIELD_PITCH;
            }
            else
               aniSusPitchData[z][x][y] = (float) 0.0;
   }
   
   if (aniSusAxis1Data)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
            {
               aniSusAxis1Data[z][x][y] = (float) blockLayer[x][y]->sus_X;
               /* [Qt port ADDITION] todo.txt #44 -- this array (not
               ** magSusData) is what the Block Diagram's "Sus X/Y/Z"
               ** display options actually read (see block.c's
               ** calcBlockPropertiesData), so it needs the same noise
               ** treatment or it silently shows the un-noised value. */
               if (geophysicsOptions.addGaussianNoise)
                  aniSusAxis1Data[z][x][y] = noisedValue (aniSusAxis1Data[z][x][y], 1,
                              blockLayer[x][y], numProps, rockProps, x, y);
            }
            else
               aniSusAxis1Data[z][x][y] = (float) 0.0;
   }

   if (aniSusAxis2Data)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
            {
               if (blockLayer[x][y]->anisotropicField)
                  aniSusAxis2Data[z][x][y] = (float) blockLayer[x][y]->sus_Y;
               else
                  aniSusAxis2Data[z][x][y] = (float) blockLayer[x][y]->sus_X;
               /* [Qt port ADDITION] todo.txt #44 */
               if (geophysicsOptions.addGaussianNoise)
                  aniSusAxis2Data[z][x][y] = noisedValue (aniSusAxis2Data[z][x][y], 1,
                              blockLayer[x][y], numProps, rockProps, x, y);
            }
            else
               aniSusAxis2Data[z][x][y] = (float) 0.0;
   }

   if (aniSusAxis3Data)
   {
      for (x = 0; x < nx; x++)
         for (y = 0; y < ny; y++)
            if (blockLayer[x][y])
            {
               if (blockLayer[x][y]->anisotropicField)
                  aniSusAxis3Data[z][x][y] = (float) blockLayer[x][y]->sus_Z;
               else
                  aniSusAxis3Data[z][x][y] = (float) blockLayer[x][y]->sus_X;
               /* [Qt port ADDITION] todo.txt #44 */
               if (geophysicsOptions.addGaussianNoise)
                  aniSusAxis3Data[z][x][y] = noisedValue (aniSusAxis3Data[z][x][y], 1,
                              blockLayer[x][y], numProps, rockProps, x, y);
            }
            else
               aniSusAxis3Data[z][x][y] = (float) 0.0;
   }

   return (TRUE);
}
 
int
#if XVT_CC_PROTO
createMagImage (char *outputFilename, char *blockName, int numLayers,
        int **layerDimensions, int numCubeSizes, int *cubeSizes,
        BLOCK_VIEW_OPTIONS *viewOptions, GEOPHYSICS_OPTIONS *options,
        int xyzCalc, double **pointPos, int numPoints, FILE_SPEC *xyzImportFile,
        int densityCalc, int susCalc, int remCalc, int aniCalc,
        int indexCalc, int numProps, LAYER_PROPERTIES **propArray,
        short ***indexData,        float ***densityData,
        float ***magSusData,       float ***remSusDecData,
        float ***remSusAziData,    float ***remSusStrData,
        float ***aniSusDipData,    float ***aniSusDDirData,
        float ***aniSusPitchData,  float ***aniSusAxis1Data,
        float ***aniSusAxis2Data,  float ***aniSusAxis3Data,
        DOUBLE_2D_IMAGE *magImage, DOUBLE_2D_IMAGE *grvImage)
#else
createMagImage (outputFilename, blockName, numLayers,
        layerDimensions, numCubeSizes, cubeSizes, viewOptions,
        options, xyzCalc, pointPos, numPoints, xyzImportFile,
        densityCalc, susCalc, remCalc, aniCalc,
        indexCalc, numProps, propArray,   indexData,
        densityData,     magSusData,      remSusDecData,
        remSusAziData,   remSusStrData,   aniSusDipData,
        aniSusDDirData,  aniSusPitchData, aniSusAxis1Data,
        aniSusAxis2Data, aniSusAxis3Data, magImage, grvImage)
char *outputFilename, *blockName;
int numLayers, **layerDimensions, numCubeSizes, *cubeSizes;
BLOCK_VIEW_OPTIONS *viewOptions;
GEOPHYSICS_OPTIONS *options;
int xyzCalc;
double **pointPos;
int numPoints;
FILE_SPEC *xyzImportFile;
int densityCalc, susCalc, remCalc, aniCalc, indexCalc, numProps;
LAYER_PROPERTIES **propArray;
short ***indexData;
float ***densityData,    ***magSusData,      ***remSusDecData,
      ***remSusAziData,  ***remSusStrData,   ***aniSusDipData,
      ***aniSusDDirData, ***aniSusPitchData, ***aniSusAxis1Data,
      ***aniSusAxis2Data,***aniSusAxis3Data;
DOUBLE_2D_IMAGE *magImage, *grvImage;
#endif
{
	int result;

   if (options->calculationMethod == SPECTRAL)
   {
      result = magCalc (outputFilename, blockName, numLayers,
            layerDimensions, numCubeSizes, cubeSizes, viewOptions,
            options, xyzCalc, pointPos, numPoints, xyzImportFile,
            densityCalc, susCalc, remCalc, aniCalc,
            indexCalc, numProps, propArray, indexData,
            densityData, magSusData, remSusDecData, remSusAziData,
            remSusStrData, aniSusDipData, aniSusDDirData,
            aniSusPitchData, aniSusAxis1Data, aniSusAxis2Data,
            aniSusAxis3Data, magImage, grvImage);
   }
   else if (options->calculationMethod == SPATIAL) /* Spatial */
   {
      result = calcAnomalies (outputFilename, blockName, numLayers,
            layerDimensions, numCubeSizes, cubeSizes, viewOptions,
            options, densityCalc, susCalc, remCalc, aniCalc,
            indexCalc, numProps, propArray, indexData,
            densityData, magSusData, remSusDecData, remSusAziData,
            remSusStrData, aniSusDipData, aniSusDDirData,
            aniSusPitchData, aniSusAxis1Data, aniSusAxis2Data,
            aniSusAxis3Data, magImage, grvImage);
   }
	else /* Full */
	{
		result = calcCompleteAnomalies (outputFilename, blockName, numLayers,
            layerDimensions, numCubeSizes, cubeSizes, viewOptions,
            options, xyzCalc, pointPos, numPoints, xyzImportFile,
				densityCalc, susCalc, remCalc, aniCalc,
            indexCalc, numProps, propArray, indexData,
            densityData, magSusData, remSusDecData, remSusAziData,
            remSusStrData, aniSusDipData, aniSusDDirData,
            aniSusPitchData, aniSusAxis1Data, aniSusAxis2Data,
            aniSusAxis3Data, magImage, grvImage);
	}

	return (result);
}

int
#if XVT_CC_PROTO
matchImageResolutions (char *outputFilename,
                       char *fineFilename, char *coarseFilename)
#else
matchImageResolutions (outputFilename, fineFilename, coarseFilename)
char *outputFilename, *fineFilename, *coarseFilename;
#endif
{
   FILE *fi, *fo;
   double **fineImageData, **coarseImageData, **interpImageData;
   int fileId, icsize, xmax, ymax, zmax, binary;
   float dat[3], position[6], grid, airgap;
   int fineSizeX, fineSizeY, coarseSizeX, coarseSizeY;
   double coarseRatioX, coarseRatioY, output;
   int x, y, result = TRUE;
         
                   /* Load in the Two images */
                           /* second read the coarse image */
   if (fi = fopen (coarseFilename, "r"))
   {
      if (readGeophysHeader (fi, &fileId, &icsize, &xmax, &ymax, &zmax,
               dat, position, &grid, &airgap, &coarseSizeX, &coarseSizeY, &binary))
      {
         if (coarseImageData = (double **) create2DArray (coarseSizeY, coarseSizeX, sizeof(double)))
         {
            readGeophys (fi, (unsigned char **) NULL, (double **) coarseImageData,
                         coarseSizeX, coarseSizeY, NULL, NULL, FALSE, binary);
         }
         else
            result = FALSE;
      }
      else
         result = FALSE;
      fclose (fi);
   }
   else
      result = FALSE;

                           /* first read the coarse image */
   if (result && (fi = fopen (fineFilename, "r")))
   {
      if (readGeophysHeader (fi, &fileId, &icsize, &xmax, &ymax, &zmax,
               dat, position, &grid, &airgap, &fineSizeX, &fineSizeY, &binary))
      {
         if (fineImageData = (double **) create2DArray (fineSizeY, fineSizeX, sizeof(double)))
         {
            readGeophys (fi, (unsigned char **) NULL, (double **) fineImageData,
                         fineSizeX, fineSizeY, NULL, NULL, FALSE, binary);
         }
         else
            result = FALSE;
      }
      else
         result = FALSE;
      fclose (fi);
   }
   else
      result = FALSE;

   if (interpImageData = (double **) create2DArray (fineSizeY, fineSizeX, sizeof(double)))
      interpDblArray(coarseImageData, interpImageData,
                     coarseSizeY, coarseSizeX, fineSizeY, fineSizeX, 1.0, 0.0);
   else
      result = FALSE;
      
        /* Add the coarse image at the fine resolution to get the final images */
   if (result)
   {                   
      coarseRatioX = (double) ((double) coarseSizeX)/((double) fineSizeX);
      coarseRatioY = (double) ((double) coarseSizeY)/((double) fineSizeY);
      for (x = 0; x < fineSizeX; x++)
      {
/*
         cx = (int) floor(((double) x)*coarseRatioX);
         if (cx > coarseSizeX)
            cx = coarseSizeX;
         else if (cx < 0)
            cx = 0;
*/         
         for (y = 0; y < fineSizeY; y++)
         {
/*
            cy = (int) floor(((double) y)*coarseRatioY);
            if (cy > coarseSizeY)
               cy = coarseSizeY;
            else if (cy < 0)
               cy = 0;
            
            fineImageData[y+1][x+1] += coarseImageData[cy+1][cx+1];
*/
            fineImageData[y][x] += interpImageData[y][x];
         }
      }

                      /* Write out the result image */
      if (fo = fopen (outputFilename, "w"))
      {
         fprintf(fo,"%d\n", fileId);
         fprintf(fo,"%d\t%d\t%d\t%d\n", icsize, xmax, ymax, zmax);
         fprintf(fo,"%f\t%f\t%f\n", dat[0], dat[1], dat[2]);
         fprintf(fo,"%f\t%f\t%f\n", position[0], position[1], position[2]);
         fprintf(fo,"%f\t%f\t%f\n", position[3], position[4], position[5]);
         fprintf(fo,"%f\t%f\n", grid, airgap);  
      
         for (y = 0; y < fineSizeY; y++)
         {
            for (x = 0; x < fineSizeX; x++)
            {
               output = fineImageData[y][x];
               fprintf(fo, "%lf\t", output);
            }
            fprintf(fo,"\n");
         }
         fclose (fo);
      }
      else
         result = FALSE;
   }

                   /* Free the memory */
   destroy2DArray ((char **) interpImageData, fineSizeY,   fineSizeX);
   destroy2DArray ((char **) fineImageData,   fineSizeY,   fineSizeX);
   destroy2DArray ((char **) coarseImageData, coarseSizeY, coarseSizeX);

   return (result);
}


int
#if XVT_CC_PROTO
doGeophysics (int calcType, BLOCK_VIEW_OPTIONS *blockView,
              GEOPHYSICS_OPTIONS *options, char *outputFilename,
              char *blockName, double **pointPos, int numPoints,
              FILE_SPEC *xyzImportFile, DOUBLE_2D_IMAGE *magImage, DOUBLE_2D_IMAGE *grvImage)
#else
doGeophysics (calcType, blockView, options, outputFilename, blockName,
              pointPos, numPoints, xyzImportFile, magImage, grvImage)
int calcType;
BLOCK_VIEW_OPTIONS *blockView;
GEOPHYSICS_OPTIONS *options;
char *outputFilename;
char *blockName;
double **pointPos;
int numPoints;
FILE_SPEC *xyzImportFile;
DOUBLE_2D_IMAGE *magImage, *grvImage;
#endif
{
   float ***densityData = NULL,    ***magSusData = NULL,
         ***remSusDecData = NULL,  ***remSusAziData = NULL,
         ***remSusStrData = NULL,  ***aniSusDipData = NULL,
         ***aniSusDDirData = NULL, ***aniSusPitchData = NULL,
         ***aniSusAxis1Data = NULL,***aniSusAxis2Data = NULL,
         ***aniSusAxis3Data = NULL;
   float ***nullData = NULL;
   short ***nullShortData = NULL;
   short ***indexData = NULL;
   int **layerDimensions, *cubeSizes;
   char memLabel[10];
   LAYER_PROPERTIES *stratArray[STRAT_LIMIT];
   int numLayers, numCubeSizes, numStrat, numProps;
   int numFineLayers, numCoarseLayers;
   int nx, ny, nz, z, i, jobLength, totalX, totalY;
   int readBlocks, calcBlocks, writeBlocks, calcMag, calcGrav;
   int xyzCalc, densityCalc, susCalc, remCalc, aniCalc, indexCalc;
   int defRem, defAni, altZones;
   double xLoc, yLoc, zLoc;
   int calcRangeInCubes;

   resetGaussianNoiseRngIfSeeded (); /* [Qt port ADDITION] todo.txt #44 follow-up */

   strcpy (memLabel, "Anom");
   
   if (!memManagerAddLabel (memLabel))
   {
      if (batchExecution)
         fprintf (stderr, "Error, Not Enough memory for block");
      else
         xvt_dm_post_error ("Error, Not Enough memory for block");
      return (FALSE);
   }

   defRem = options->deformableRemanence;
   defAni = options->deformableAnisotropy;
   if ((options->calculationMethod == SPATIAL) || (options->calculationMethod == SPATIAL_FULL))
      calcRangeInCubes = (int) floor (options->calculationRange/blockView->geophysicsCubeSize);
   else
      calcRangeInCubes = 0;

                    /* **************************************************** */
                    /* Work out dimensions of top most layer and num Layers */
   nx = (int) (blockView->lengthX/blockView->geophysicsCubeSize)
                         + (2*calcRangeInCubes); /* !! + 1 */
   ny = (int) (blockView->lengthY/blockView->geophysicsCubeSize)
                         + (2*calcRangeInCubes); /* !! + 1 */
   nz = (int) (blockView->lengthZ/blockView->geophysicsCubeSize);
   numCubeSizes = numLayers = nz;

                  /* ********************************************************** */
                  /* Allow for larger box sizes on lower layers (Clever Boxing) */
   if (!(layerDimensions = (int **) create2DArray (numLayers, 2, sizeof (int))))
   {
      if (batchExecution)
         fprintf (stderr, "Not enough memory, try closing some windows");
      else
         xvt_dm_post_error("Not enough memory, try closing some windows");
      memManagerFreeAfterLabel (memLabel);
      return (FALSE);
   }
   if (!(cubeSizes = (int *) create1DArray (numCubeSizes, sizeof (int))))
   {
      if (batchExecution)
         fprintf (stderr, "Not enough memory, try closing some windows");
      else
         xvt_dm_post_error("Not enough memory, try closing some windows");
      memManagerFreeAfterLabel (memLabel);
      return (FALSE);
   }
   
   numFineLayers = 0; numCoarseLayers = 0;
   for (z = numCubeSizes-1, zLoc = 0.0 + blockView->geophysicsCubeSize/2.0;
                            z >= 0; z--, zLoc += blockView->geophysicsCubeSize)
   {
      if ((zLoc < options->constantBoxDepth)
                  || (fabs(options->constantBoxDepth) < TOLERANCE))
      {
         cubeSizes[z] = (int) blockView->geophysicsCubeSize;  /* same constante size */
         numFineLayers++;
      }
      else
      {
         cubeSizes[z] = (int) (blockView->geophysicsCubeSize * options->cleverBoxRatio);
         numCoarseLayers++;
      }
   }

   for (z = 0; z < numLayers; z++)
   {
      layerDimensions[z][0] = (int) (blockView->lengthX/cubeSizes[z])
                                                  + (2*calcRangeInCubes); /* !! + 1 */
      layerDimensions[z][1] = (int) (blockView->lengthY/cubeSizes[z])
                                                  + (2*calcRangeInCubes); /* !! + 1 */

   }

                                     /* ********************************* */
                                     /* Every path will need the forward  */
                                     /* modeling so add that to the gauge */
   jobLength = totalX = totalY = 0;
   for (z = 0; z < numLayers; z++)
   {
      totalX += layerDimensions[z][0];
      totalY += layerDimensions[z][1];
   }
   jobLength = totalX * (countObjects(NULL_WIN)-1);

                                     /* ****************************** */
                                     /* Decide on steps for operation */
   switch (calcType)
   {
      case (ANOM): 
         readBlocks = FALSE; calcBlocks = TRUE;  writeBlocks = FALSE;
         calcMag    = TRUE;  calcGrav   = TRUE;  xyzCalc = FALSE;

         if (options->calculationMethod == SPECTRAL)
            jobLength = jobLength + nz*ny + ny*3;
         else if (options->calculationMethod == SPATIAL_FULL)
            jobLength = jobLength + totalX + (nz * 2 * calcRangeInCubes);
         else /* SPATIAL Convolution */
            jobLength = jobLength + totalY*2 + (nz * (2 * calcRangeInCubes + 1));
         initLongJob (0, jobLength, "Calculating Anomalies...", memLabel);
         break;
      case (XYZ_ANOM):
         if (!pointPos || !numPoints)
         {
            if (batchExecution)
               fprintf (stderr, "Error, No XYZ Locations to calculate at.");
            else
               xvt_dm_post_error ("Error, No XYZ Locations to calculate at.");
            return (FALSE);
         }
         readBlocks = FALSE; calcBlocks = TRUE;  writeBlocks = FALSE;
         calcMag    = TRUE;  calcGrav   = TRUE;  xyzCalc = TRUE;

         if (options->calculationMethod == SPECTRAL)
            jobLength = jobLength + nz*ny + ny*3;
         else if (options->calculationMethod == SPATIAL_FULL)
            jobLength = jobLength + totalX + (nz * 2 * calcRangeInCubes);
         else /* SPATIAL Convolution */
            jobLength = jobLength + totalY*2 + (nz * (2 * calcRangeInCubes + 1));
         initLongJob (0, jobLength, "Calculating Anomalies at XYZ's...", memLabel);
         break;
      case (ANOM_FROM_BLOCK):
         readBlocks = TRUE;  calcBlocks = FALSE; writeBlocks = FALSE;
         calcMag    = TRUE;  calcGrav   = TRUE;  xyzCalc = FALSE;
         
         if (!blockName)
         {
            memManagerFreeAfterLabel (memLabel);
            return (FALSE);
         }

         if (options->calculationMethod == SPECTRAL)
            jobLength = jobLength + nz*ny + ny*3;
         else
            jobLength = jobLength + totalY + (nz * 2 * calcRangeInCubes);
         initLongJob (0, jobLength, "Calculating Anom. From Block...", memLabel);
         break;
      case (BLOCK_AND_ANOM):
         readBlocks = FALSE; calcBlocks = TRUE;  writeBlocks = TRUE;
         calcMag    = TRUE;  calcGrav   = TRUE;  xyzCalc = FALSE;

         if (options->calculationMethod == SPECTRAL)
            jobLength = jobLength + nz*ny + ny*3;
         else
            jobLength = jobLength + totalY + (nz * 2 * calcRangeInCubes);
         initLongJob (0, jobLength, "Calculating Anom. and Block...", memLabel);
         break;
      case (BLOCK_ONLY):
         readBlocks = FALSE; calcBlocks = TRUE;  writeBlocks = TRUE;
         calcMag    = FALSE; calcGrav   = FALSE; xyzCalc = FALSE;

         jobLength = jobLength + totalY;
         initLongJob (0, jobLength, "Calculating Block...", memLabel);
         break;
      default:
         memManagerFreeAfterLabel (memLabel);
         return (FALSE);
   }
   
                                     /* ****************** */
                                     /* Read Block File In */
   if (readBlocks)
   {
      readInBlockModels (blockName, &numLayers, &layerDimensions,
               &numCubeSizes, &cubeSizes, blockView, options,
               &densityCalc, &susCalc, &remCalc, &aniCalc,
               &indexCalc, &numProps, stratArray, &indexData,
               &densityData, &magSusData, &remSusDecData, &remSusAziData,
               &remSusStrData, &aniSusDipData, &aniSusDDirData,
               &aniSusPitchData, &aniSusAxis1Data, &aniSusAxis2Data,
               &aniSusAxis3Data);
   }
   else
   {
      numStrat = assignPropertiesForStratLayers(stratArray, STRAT_LIMIT);
      densityCalc = TRUE;  /* We always need density */
      susCalc = TRUE;   /* Assume we need sus calc */
      aniCalc = remCalc = altZones = FALSE;

          /* Only calc alteration Zones if we have an event with one */
      altZones =  checkHistoryForAlterations ();
          
          /* Only calc remanence or anisotropy if we have a strat with it used in */
      for (i = 0; i < numStrat; i++)
      {
         if (stratArray[i]->anisotropicField)
            aniCalc = TRUE;
         if (stratArray[i]->remanentMagnetization)
            remCalc = TRUE;
      }

      if ((remCalc && defRem) || (aniCalc && defAni) || altZones
                              || options->magneticVectorComponents
                              || !options->projectVectorsOntoField
                              || options->addGaussianNoise)
         indexCalc = FALSE;   /* cannot calculate by index as can vary at any loc --
                               ** [Qt port ADDITION] todo.txt #44: also true with
                               ** Gaussian noise enabled, since the "indexed" path
                               ** reads propArray[index]->density/sus_X directly
                               ** (see magCalc.c/calcanom.c/calcCompleteAnomalies),
                               ** bypassing the noised densityData/magSusData
                               ** arrays assignLayerInBlockModels writes into --
                               ** noise would otherwise silently have no effect
                               ** on the actual calculation. */
      else
         indexCalc = TRUE;  /* simplify calculation by using indexed block */

      if (options->magneticVectorComponents || !options->projectVectorsOntoField)
         aniCalc = TRUE;

      if (aniCalc)
         susCalc = FALSE;
      if (altZones) /* Need full indexing for alt zones in case */
      {             /* the values a change in the zones */
          susCalc = FALSE;
          aniCalc = TRUE;
          remCalc = TRUE;
      }
         
      defRem = defRem && remCalc;  /* true if we actually will calc def Rem */
      defAni = defAni && aniCalc;  /* true if we actually will calc def Ani */

      if (indexCalc)
         numProps = numStrat;

      allocateBlockModels (numLayers, layerDimensions,
             densityCalc, susCalc, remCalc, aniCalc, indexCalc,
             &indexData,
             &densityData,    &magSusData,     &remSusDecData, 
             &remSusAziData,  &remSusStrData,  &aniSusDipData,
             &aniSusDDirData, &aniSusPitchData,
             &aniSusAxis1Data,&aniSusAxis2Data,&aniSusAxis3Data);
   }
   
                                     /* *************** */
                                     /* Calculate Block */
   if (calcBlocks)
   {
      LAYER_PROPERTIES ***blockLayer;
      
      for (z = numLayers-1, zLoc = blockView->originZ; z >= 0; z--)
      {
                           /* Calc at cube centers in x, y directions */
         xLoc = blockView->originX - cubeSizes[z]*calcRangeInCubes + cubeSizes[z]/2.0;
         yLoc = blockView->originY - cubeSizes[z]*calcRangeInCubes + cubeSizes[z]/2.0;
         if (blockLayer = (LAYER_PROPERTIES ***)
                              create2DArray(layerDimensions[z][0],
                                            layerDimensions[z][1],
                                            sizeof(LAYER_PROPERTIES *)))
         {
            zLoc = zLoc - cubeSizes[z]/2.0;

            if (!calcBlockLayer (blockLayer,
               layerDimensions[z][0], layerDimensions[z][1],
               xLoc, yLoc, zLoc, cubeSizes[z], geologyOptions.useTopography,
               numProps, stratArray, defRem, defAni, altZones, z, indexData,
               densityData,     magSusData,      remSusDecData,
               remSusAziData,   remSusStrData,   aniSusDipData,
               aniSusDDirData,  aniSusPitchData, aniSusAxis1Data,
               aniSusAxis2Data, aniSusAxis3Data))
            {
               /* [Qt port FIX] todo.txt #83-adjacent -- one of the 5
               ** initLongJob calls in the switch above always runs before
               ** this point, but this early-return bailed out without ever
               ** reaching the single finishLongJob() at the bottom of this
               ** function. Same class of bug as the nodLib2.c fix just
               ** above this one in the session: harmless under the old
               ** popup-based implementation, but leaves the new status-bar
               ** implementation's modal stack permanently non-empty
               ** (main menu and other windows stuck disabled) if
               ** calcBlockLayer ever fails here. */
               finishLongJob ();
               memManagerFreeAfterLabel (memLabel);
               return (FALSE);
            }
                       
            zLoc = zLoc - cubeSizes[z]/2.0;

            destroy2DArray((char **) blockLayer, layerDimensions[z][0],
                                                 layerDimensions[z][1]);
         }
      }
   }
   
                                     /* ******************** */
                                     /* Write Out Block File */
   if (writeBlocks)
   {
      writeOutBlockModels (blockName, numLayers, layerDimensions,
               numCubeSizes, cubeSizes, blockView, options,
               densityCalc, susCalc, remCalc, aniCalc,
               indexCalc, numProps, stratArray, indexData,
               densityData, magSusData, remSusDecData, remSusAziData,
               remSusStrData, aniSusDipData, aniSusDDirData,
               aniSusPitchData, aniSusAxis1Data, aniSusAxis2Data,
               aniSusAxis3Data);
   }
   

                                     /* ****************************** */
                                     /* Calculate Gravity or Magnetics */
   if (calcMag || calcGrav)
   {  
      if (numCoarseLayers == 0) /* Just a straight calculation of the block */
      {
         createMagImage (outputFilename, blockName, numLayers,
               layerDimensions, numCubeSizes, cubeSizes, blockView,
               options, xyzCalc, pointPos, numPoints, xyzImportFile,
               densityCalc, susCalc, remCalc, aniCalc,
               indexCalc, numProps, stratArray, indexData,
               densityData, magSusData, remSusDecData, remSusAziData,
               remSusStrData, aniSusDipData, aniSusDDirData,
               aniSusPitchData, aniSusAxis1Data, aniSusAxis2Data,
               aniSusAxis3Data, magImage, grvImage);
      }
      else  /* Do images of the different block sizes and then add */
      {
         char fineFilename[100], coarseFilename[100];
         FILE_SPEC removeFile;
         int calculationAltitude;
         double altitude;

         xvt_fsys_get_default_dir (&(removeFile.dir));
         strcpy(fineFilename, "~fine.grv");
         strcpy(coarseFilename, "~coarse.grv");

         createMagImage (fineFilename, blockName,
               numFineLayers, &(layerDimensions[numCoarseLayers]),
               numFineLayers, &(cubeSizes[numCoarseLayers]), blockView,
               options, xyzCalc, pointPos, numPoints, xyzImportFile,
               densityCalc, susCalc, remCalc, aniCalc,
               indexCalc, numProps, stratArray,
               ((indexData)      ?(&(indexData[numCoarseLayers]))      :(nullShortData)),
               ((densityData)    ?(&(densityData[numCoarseLayers]))    :(nullData)),
               ((magSusData)     ?(&(magSusData[numCoarseLayers]))     :(nullData)),
               ((remSusDecData)  ?(&(remSusDecData[numCoarseLayers]))  :(nullData)),
               ((remSusAziData)  ?(&(remSusAziData[numCoarseLayers]))  :(nullData)),
               ((remSusStrData)  ?(&(remSusStrData[numCoarseLayers]))  :(nullData)),
               ((aniSusDipData)  ?(&(aniSusDipData[numCoarseLayers]))  :(nullData)),
               ((aniSusDDirData) ?(&(aniSusDDirData[numCoarseLayers])) :(nullData)),
               ((aniSusPitchData)?(&(aniSusPitchData[numCoarseLayers])):(nullData)),
               ((aniSusAxis1Data)?(&(aniSusAxis1Data[numCoarseLayers])):(nullData)),
               ((aniSusAxis2Data)?(&(aniSusAxis2Data[numCoarseLayers])):(nullData)),
               ((aniSusAxis3Data)?(&(aniSusAxis3Data[numCoarseLayers])):(nullData)),
               magImage, grvImage);
                           /* save them so we can put them back later */
         calculationAltitude = options->calculationAltitude;
         altitude = options->altitude;
                           /* Make sure this is the right height */
         if (options->calculationAltitude == AIRBORNE)
            options->altitude += options->constantBoxDepth;
         else
            options->altitude = options->constantBoxDepth;
         options->calculationAltitude = AIRBORNE;
         createMagImage (coarseFilename, blockName, numCoarseLayers,
               layerDimensions, numCoarseLayers, cubeSizes, blockView,
               options, xyzCalc, pointPos, numPoints, xyzImportFile,
               densityCalc, susCalc, remCalc, aniCalc,
               indexCalc, numProps, stratArray, indexData,
               densityData, magSusData, remSusDecData, remSusAziData,
               remSusStrData, aniSusDipData, aniSusDDirData,
               aniSusPitchData, aniSusAxis1Data, aniSusAxis2Data,
               aniSusAxis3Data, magImage, grvImage);
                           /* restore values */
         options->calculationAltitude = calculationAltitude;
         options->altitude = altitude;

         addFileExtention(outputFilename,".grv");
         addFileExtention(fineFilename,".grv");
         addFileExtention(coarseFilename,".grv");
         matchImageResolutions (outputFilename, fineFilename, coarseFilename);
         addFileExtention(outputFilename,".mag");
         addFileExtention(fineFilename,".mag");
         addFileExtention(coarseFilename,".mag");
         matchImageResolutions (outputFilename, fineFilename, coarseFilename);
         
                     /* Remove the tempory files we have used */
         addFileExtention(fineFilename,".grv");
         addFileExtention(coarseFilename,".grv");
         strcpy (removeFile.name, fineFilename);
         xvt_fsys_rem_file (&removeFile);
         strcpy (removeFile.name, coarseFilename);
         xvt_fsys_rem_file (&removeFile);

         addFileExtention(fineFilename,".mag");
         addFileExtention(coarseFilename,".mag");
         strcpy (removeFile.name, fineFilename);
         xvt_fsys_rem_file (&removeFile);
         strcpy (removeFile.name, coarseFilename);
         xvt_fsys_rem_file (&removeFile);
      }
   }

                               /* ***************************** */
                               /* Free Memory that we have used */
   if (readBlocks && indexCalc && stratArray[0])
   {
      memManagerRemove ((char *) stratArray[0]);
      xvt_mem_free ((char *) stratArray[0]);
   }
   freeBlockModels (numLayers, layerDimensions, &indexData,
                    &densityData,     &magSusData,      &remSusDecData,
                    &remSusAziData,   &remSusStrData,   &aniSusDipData,
                    &aniSusDDirData,  &aniSusPitchData,
                    &aniSusAxis1Data, &aniSusAxis2Data, &aniSusAxis3Data);
   destroy2DArray ((char **) layerDimensions, numLayers, 2);
   if (cubeSizes)
   {
      memManagerRemove ((char *) cubeSizes);
      xvt_mem_free ((char *) cubeSizes);
   }

   memManagerFreeAfterLabel (memLabel);

   finishLongJob ();
   
   return (TRUE);
}


