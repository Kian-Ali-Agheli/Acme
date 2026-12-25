/*
 * X11 app-icon promotion for the SDL3 devdraw window.
 *
 * Lives in its own translation unit because Xlib's basic types (Font,
 * Cursor, Screen, Display, Window) collide with the Plan 9 draw.h
 * typedefs of the same names, and sdl3-screen.c cannot avoid those.
 *
 * Sets, on the window the WM sees:
 *   - _NET_WM_ICON  (EWMH: what WMs/docks/taskbars actually request)
 *   - WM_CLASS      ("acme"/"acme", for icon-theme/desktop matching)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>	/* XClassHint */

#include "appicon.h"

/* Exported without a plan9-style header on purpose: sdl3-screen.c
 * declares it as a prototype; only pointers and ulongs cross the
 * boundary. */
void
devdraw_x11_set_app_icon(void *vxdpy, unsigned long xwin)
{
	Display *dpy = (Display*)vxdpy;
	ulong *blob, *op;
	Atom prop;
	int i, j, nw;

	if(dpy == NULL || xwin == 0)
		return;

	nw = 0;
	for(i = 0; i < NAPPICON; i++)
		nw += 2 + appicons[i].w * appicons[i].h;
	blob = (ulong*)malloc((size_t)nw * sizeof *blob);
	if(blob == NULL)
		return;
	op = blob;
	for(i = 0; i < NAPPICON; i++){
		const AppIcon *ic = &appicons[i];

		*op++ = (ulong)ic->w;
		*op++ = (ulong)ic->h;
		for(j = 0; j < ic->w * ic->h; j++)
			*op++ = (ulong)ic->px[j];
	}
	prop = XInternAtom(dpy, "_NET_WM_ICON", False);
	XChangeProperty(dpy, (Window)xwin, prop, XA_CARDINAL, 32,
		PropModeReplace, (unsigned char*)blob, nw);
	free(blob);

	{
		XClassHint ch;

		ch.res_name = (char*)"acme";
		ch.res_class = (char*)"acme";
		XSetClassHint(dpy, (Window)xwin, &ch);
	}
	XFlush(dpy);
}
