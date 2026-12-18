/* ============================================================================
 * [Qt port ADDITION] todo.txt #44 -- new sub-panel on the Geophysics
 * Calculation options tab (a checkbox + editable sigma that, when
 * checked, adds Gaussian noise to each voxel's density/susceptibility
 * -- see geophy.c's assignLayerInBlockModels). Modeled directly on
 * genwin.c (GENERATE_WINDOW), the simplest existing sibling panel in
 * this same tab's stack (optnlib.c's createOptions).
 * ============================================================================
 */

#include "xvt.h"
#include "xvtcm.h"
#include "noddy.h"   /* [Qt port ADDITION] todo.txt #45: options structs, NOISE_* modes */
#include "nodInc.h"

/*
	Information about the window
*/
#define WIN_RES_ID NOISE_WINDOW
#define WIN_FLAGS 0x810L
#define WIN_CLASS ""
#define WIN_BORDER W_DOC

extern PROJECT_OPTIONS projectOptions;

/* [Qt port ADDITION] todo.txt #45 -- helpers shared with optnlib.c
** (updateOptions/saveOptions) for the noise-model controls */
static const char *noiseModeLabels[] = { "Proportional", "Absolute", "Lognormal" };

void
noiseWindowSetUnits (WINDOW win)
{
   int mode;

   mode = xvt_list_get_sel_index (xvt_win_get_ctl (win, NOISE_DENSITY_MODE));
   xvt_vobj_set_title (xvt_win_get_ctl (win, NOISE_DENSITY_UNITS),
                       (mode == NOISE_ABSOLUTE) ? "g/cc" : "%");
   mode = xvt_list_get_sel_index (xvt_win_get_ctl (win, NOISE_SUS_MODE));
   xvt_vobj_set_title (xvt_win_get_ctl (win, NOISE_SUS_UNITS),
                       (mode == NOISE_ABSOLUTE)
                          ? ((projectOptions.susceptibilityUnits == CGS) ? "cgs" : "SI") : "%");
}

void
noiseWindowEnable (WINDOW win, BOOLEAN on)
{
   static const int ids[] = { NOISE_SIGMA, NOISE_DENSITY_MODE, NOISE_SUS_MODE,
                              NOISE_SUS_SIGMA, NOISE_CORR_H, NOISE_CORR_V,
                              NOISE_FOLLOW, NOISE_SEED };
   int i;

   for (i = 0; i < (int) (sizeof (ids) / sizeof (ids[0])); i++)
      xvt_vobj_set_enabled (xvt_win_get_ctl (win, ids[i]), on);
}

static void
noiseWindowFillModes (WINDOW win, int ctlId)
{
   WINDOW list = xvt_win_get_ctl (win, ctlId);
   int i;

   xvt_list_suspend (list);
   for (i = 0; i < 3; i++)
      xvt_list_add (list, i, (char *) noiseModeLabels[i]);
   xvt_list_resume (list);
   xvt_list_set_sel (list, NOISE_PROPORTIONAL, TRUE);
}

/*
	Handler for window NOISE_WINDOW ("Gaussian Noise")
*/
long XVT_CALLCONV1
#if XVT_CC_PROTO
NOISE_WINDOW_eh XVT_CALLCONV2 (WINDOW xdWindow, EVENT *xdEvent)
#else
NOISE_WINDOW_eh XVT_CALLCONV2 (xdWindow, xdEvent)
WINDOW xdWindow;
EVENT *xdEvent;
#endif
{
	short xdControlId = xdEvent->v.ctl.id;

	switch (xdEvent->type) {
	case E_CREATE:
		{
		/* [Qt port ADDITION] todo.txt #45 */
		noiseWindowFillModes (xdWindow, NOISE_DENSITY_MODE);
		noiseWindowFillModes (xdWindow, NOISE_SUS_MODE);
		}
		break;
	case E_UPDATE:
		{
		xvt_dwin_clear(xdWindow, (COLOR)xvt_vobj_get_attr(xdWindow, ATTR_BACK_COLOR));
		}
		break;
	case E_CLOSE:
		{
		xvt_vobj_destroy(xdWindow);
		}
		break;
	case E_CONTROL:
		/*
			User operated control in window.
		*/
		{
		switch(xdControlId) {
		case NOISE_ADD: /* "Add Gaussian Noise" */
			{
			WINDOW ctl_win = xvt_win_get_ctl(xdWindow, NOISE_ADD);
			BOOLEAN checked = (BOOLEAN) (!xvt_ctl_is_checked(ctl_win));
			xvt_ctl_set_checked(ctl_win, checked);
			noiseWindowEnable (xdWindow, checked); /* [Qt port change] todo.txt #45 */
			}
			break;
		case NOISE_DENSITY_MODE: /* [Qt port ADDITION] todo.txt #45 */
		case NOISE_SUS_MODE:
			noiseWindowSetUnits (xdWindow);
			break;
		case NOISE_FOLLOW:
			{
			WINDOW ctl_win = xvt_win_get_ctl(xdWindow, NOISE_FOLLOW);
			xvt_ctl_set_checked(ctl_win, (BOOLEAN) (!xvt_ctl_is_checked(ctl_win)));
			}
			break;
		case NOISE_SIGMA: /* "Sigma" */
			{
			/*
				Edit control was operated -- no per-keystroke action
				needed, value is read back in saveOptions (optnlib.c).
			*/
			}
			break;
		case NOISE_SEED: /* "Seed" */
			{
			/*
				Edit control was operated -- no per-keystroke action
				needed, value is read back in saveOptions (optnlib.c).
			*/
			}
			break;
		default:
			break;
		}
		}
		break;
	default:
		break;
	}
	/* TAG BEGIN SPCL:Bottom */
#ifdef XVT_R40_TXEDIT_BEHAVIOR
	xvt_tx_process_event(xdWindow, xdEvent);
#endif
	/* TAG END SPCL:Bottom */
	return 0L;
}
