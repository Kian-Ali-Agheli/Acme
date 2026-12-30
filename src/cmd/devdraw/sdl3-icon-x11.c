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
#ifdef HAVE_X11

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>	/* XClassHint */
#include <X11/cursorfont.h>	/* XC_left_ptr */

#include "appicon.h"

/* Exported without a plan9-style header on purpose: sdl3-screen.c
 * declares it as a prototype; only pointers and ulongs cross the
 * boundary. */
void
devdraw_x11_set_app_icon(void *vxdpy, unsigned long xwin)
{
	Display *dpy = (Display*)vxdpy;
	unsigned long *blob, *op;
	Atom prop;
	int i, j, nw;

	if(dpy == NULL || xwin == 0)
		return;

	nw = 0;
	for(i = 0; i < NAPPICON; i++)
		nw += 2 + appicons[i].w * appicons[i].h;
	blob = (unsigned long*)malloc((size_t)nw * sizeof *blob);
	if(blob == NULL)
		return;
	op = blob;
	for(i = 0; i < NAPPICON; i++){
		const AppIcon *ic = &appicons[i];

		*op++ = (unsigned long)ic->w;
		*op++ = (unsigned long)ic->h;
		for(j = 0; j < ic->w * ic->h; j++)
			*op++ = (unsigned long)ic->px[j];
	}
	prop = XInternAtom(dpy, "_NET_WM_ICON", False);
	XChangeProperty(dpy, (Window)xwin, prop, XA_CARDINAL, 32,
		PropModeReplace, (unsigned char*)blob, nw);
	free(blob);

	/* Legacy WM_HINTS icon (pixmap+mask) for pre-EWMH window managers:
	 * render the 32px icon into a 24-bit pixmap; opaque-where-alpha
	 * clip mask.  Silence on any failure is fine -- EWMH above is the
	 * real mechanism; this is insurance. */
	{
		const AppIcon *ic = NULL;
		int i;

		for(i = 0; i < NAPPICON; i++)
			if(appicons[i].w == 32)
				ic = &appicons[i];
		if(ic != NULL){
			Display *d = dpy;
			Window win = (Window)xwin;
			int w = 32, h = 32, x, y;
			Pixmap pix, mask;
			XImage *xim = NULL;
			GC pgc, mc;
			XWMHints hints;

			pix = XCreatePixmap(d, win, w, h, 24);
			mask = XCreatePixmap(d, win, w, h, 1);
			if(pix != None && mask != None)
				xim = XCreateImage(d,
					DefaultVisual(d, DefaultScreen(d)),
					24, ZPixmap, 0, NULL, w, h, 32, 0);
			if(xim != NULL){
				xim->data = (char*)malloc(
					(size_t)xim->bytes_per_line * h);
			}
			if(xim != NULL && xim->data != NULL){
				unsigned long *px32;
				int np = w * h;

				px32 = (unsigned long*)malloc(np * sizeof *px32);
				if(px32 != NULL){
					XColor col;

					for(i = 0; i < np; i++){
						unsigned int p = ic->px[i];

						col.red = (unsigned short)
							(((p >> 16) & 0xFF) * 257);
						col.green = (unsigned short)
							(((p >> 8) & 0xFF) * 257);
						col.blue = (unsigned short)
							((p & 0xFF) * 257);
						col.flags = DoRed | DoGreen | DoBlue;
						XAllocColor(d,
							DefaultColormap(d, DefaultScreen(d)),
							&col);
						px32[i] = col.pixel;
					}
					for(y = 0; y < h; y++)
						for(x = 0; x < w; x++)
							XPutPixel(xim, x, y,
								px32[y * w + x]);
					free(px32);

					pgc = XCreateGC(d, pix, 0, NULL);
					XPutImage(d, pix, pgc, xim, 0, 0, 0, 0,
						w, h);
					XFreeGC(d, pgc);

					mc = XCreateGC(d, mask, 0, NULL);
					XSetForeground(d, mc, 0);
					XFillRectangle(d, mask, mc, 0, 0, w, h);
					XSetForeground(d, mc, 1);
					for(y = 0; y < h; y++)
						for(x = 0; x < w; x++)
							if(((ic->px[y * w + x] >> 24) & 0xFF) > 127)
								XDrawPoint(d, mask, mc, x, y);
					XFreeGC(d, mc);

					memset(&hints, 0, sizeof hints);
					hints.flags = IconPixmapHint | IconMaskHint;
					hints.icon_pixmap = pix;
					hints.icon_mask = mask;
					XSetWMHints(d, win, &hints);
				}
				XDestroyImage(xim);
			}
			/* pix/mask intentionally leak: WM owns them once set */
		}
	}

	{
		XClassHint ch;

		ch.res_name = (char*)"acme";
		ch.res_class = (char*)"acme";
		XSetClassHint(dpy, (Window)xwin, &ch);
	}
	XFlush(dpy);
}

/*
 * Active drag-pointer grab on SDL's own Display*.
 *
 * Runs exclusively on the SDL graphics thread (same thread that owns
 * xdpy).  Because SDL already selects ButtonPressMask on the host X11
 * window (and X11 allows only one client to select it per window), the
 * drag grab must live here rather than on foreign-x11's Display*.
 * Using Acme's actual 16x16 Plan 9 cursor prevents embedded child
 * windows from flashing their own cursor shape mid-drag.
 */
static const unsigned int x11_grab_mask =
	ButtonPressMask | ButtonReleaseMask |
	PointerMotionMask | ButtonMotionMask;
static Display	*x11_cur_dpy;
static Cursor	x11_cur_xcur;	/* None = default arrow fallback */
static Cursor	x11_arrow_cur;	/* cached XC_left_ptr fallback */
static int	x11_grab_active;

static void
x11_sync_dpy(Display *dpy)
{
	if(x11_cur_dpy != dpy){
		x11_cur_dpy = dpy;
		x11_cur_xcur = None;
		x11_arrow_cur = None;
		x11_grab_active = 0;
	}
}

static unsigned char
x11_bitrev(unsigned char b)
{
	b = (unsigned char)(((b & 0xF0) >> 4) | ((b & 0x0F) << 4));
	b = (unsigned char)(((b & 0xCC) >> 2) | ((b & 0x33) << 2));
	b = (unsigned char)(((b & 0xAA) >> 1) | ((b & 0x55) << 1));
	return b;
}

static Cursor
x11_active_cursor(Display *dpy)
{
	if(x11_cur_xcur != None)
		return x11_cur_xcur;
	if(x11_arrow_cur == None)
		x11_arrow_cur = XCreateFontCursor(dpy, XC_left_ptr);
	return x11_arrow_cur;
}

void
devdraw_x11_set_cursor(void *vxdpy, unsigned long xwin,
	const unsigned char *set, const unsigned char *clr,
	int hotx, int hoty)
{
	Display *dpy = (Display*)vxdpy;
	unsigned char sbits[32], mbits[32];
	Pixmap spix, mpix;
	XColor fg, bg;
	Cursor nc, old;
	int i;

	if(dpy == NULL || xwin == 0)
		return;
	x11_sync_dpy(dpy);
	if(set == NULL || clr == NULL){
		old = x11_cur_xcur;
		x11_cur_xcur = None;
		if(x11_grab_active){
			XChangeActivePointerGrab(dpy, x11_grab_mask,
				x11_active_cursor(dpy), CurrentTime);
			XFlush(dpy);
			if(getenv("ACME_DEBUG_MOUSE") != NULL)
				fprintf(stderr, "devdraw-x11: XChangeActivePointerGrab(default) req=%lu\n", NextRequest(dpy));
		}
		if(old != None)
			XFreeCursor(dpy, old);
		return;
	}
	for(i = 0; i < 32; i++){
		sbits[i] = x11_bitrev(set[i]);
		mbits[i] = x11_bitrev((unsigned char)(set[i] | clr[i]));
	}
	if(hotx < 0) hotx = 0; else if(hotx > 15) hotx = 15;
	if(hoty < 0) hoty = 0; else if(hoty > 15) hoty = 15;
	spix = XCreateBitmapFromData(dpy, (Window)xwin, (char*)sbits, 16, 16);
	mpix = XCreateBitmapFromData(dpy, (Window)xwin, (char*)mbits, 16, 16);
	if(spix == None || mpix == None){
		if(spix != None) XFreePixmap(dpy, spix);
		if(mpix != None) XFreePixmap(dpy, mpix);
		return;
	}
	memset(&fg, 0, sizeof fg);
	memset(&bg, 0, sizeof bg);
	fg.flags = DoRed | DoGreen | DoBlue;
	bg.red = bg.green = bg.blue = 65535;
	bg.flags = DoRed | DoGreen | DoBlue;
	nc = XCreatePixmapCursor(dpy, spix, mpix, &fg, &bg,
		(unsigned int)hotx, (unsigned int)hoty);
	XFreePixmap(dpy, spix);
	XFreePixmap(dpy, mpix);
	if(nc == None)
		return;
	old = x11_cur_xcur;
	x11_cur_xcur = nc;
	if(x11_grab_active){
		XChangeActivePointerGrab(dpy, x11_grab_mask, nc, CurrentTime);
		XFlush(dpy);
		if(getenv("ACME_DEBUG_MOUSE") != NULL)
			fprintf(stderr, "devdraw-x11: XChangeActivePointerGrab(custom) req=%lu\n", NextRequest(dpy));
	}
	if(old != None)
		XFreeCursor(dpy, old);
}

void
devdraw_x11_grab_pointer(void *vxdpy, unsigned long xwin)
{
	Display *dpy = (Display*)vxdpy;
	Cursor c;
	int rc;

	if(dpy == NULL || xwin == 0)
		return;
	x11_sync_dpy(dpy);
	if(x11_grab_active){
		if(getenv("ACME_DEBUG_MOUSE") != NULL)
			fprintf(stderr, "devdraw-x11: XGrabPointer skipped (already active)\n");
		return;
	}
	c = x11_active_cursor(dpy);
	rc = XGrabPointer(dpy, (Window)xwin, True, x11_grab_mask,
		GrabModeAsync, GrabModeAsync, None, c, CurrentTime);
	if(rc == GrabSuccess){
		x11_grab_active = 1;
		XFlush(dpy);
		if(getenv("ACME_DEBUG_MOUSE") != NULL)
			fprintf(stderr, "devdraw-x11: XGrabPointer ok rc=%d xwin=0x%lx req=%lu\n",
				rc, xwin, NextRequest(dpy));
	}else if(getenv("ACME_DEBUG_MOUSE") != NULL){
		fprintf(stderr, "devdraw-x11: XGrabPointer failed rc=%d xwin=0x%lx req=%lu\n",
			rc, xwin, NextRequest(dpy));
	}
}

void
devdraw_x11_ungrab_pointer(void *vxdpy)
{
	Display *dpy = (Display*)vxdpy;

	if(dpy == NULL || !x11_grab_active || x11_cur_dpy != dpy)
		return;
	XUngrabPointer(dpy, CurrentTime);
	XFlush(dpy);
	x11_grab_active = 0;
	if(getenv("ACME_DEBUG_MOUSE") != NULL)
		fprintf(stderr, "devdraw-x11: XUngrabPointer req=%lu\n", NextRequest(dpy));
}

#else /* !HAVE_X11 */

/* Non-X11 builds (notably native Windows) compile this TU empty. */

#endif /* HAVE_X11 */
