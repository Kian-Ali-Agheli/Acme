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
#ifdef HAVE_XI2
#include <X11/extensions/XInput2.h>
#endif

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
static Window	x11_grab_win;
static Cursor	x11_cur_xcur;	/* None = default arrow fallback */
static Cursor	x11_arrow_cur;	/* cached XC_left_ptr fallback */
static int	x11_grab_active;
#ifdef HAVE_XI2
static Window	x11_xi_win;
static int	x11_xi_probed;
static int	x11_xi_avail;	/* 1 if SDL3 selected XI2 pointer events on x11_xi_win */
static int	x11_xi_dev;	/* client master pointer deviceid */
static int	x11_grab_is_xi2;
static int	x11_xi_opcode = -1;
#endif

static void
x11_sync_dpy(Display *dpy)
{
	if(x11_cur_dpy != dpy){
		x11_cur_dpy = dpy;
		x11_grab_win = None;
		x11_cur_xcur = None;
		x11_arrow_cur = None;
		x11_grab_active = 0;
#ifdef HAVE_XI2
		x11_xi_win = None;
		x11_xi_probed = 0;
		x11_xi_avail = 0;
		x11_xi_dev = 0;
		x11_grab_is_xi2 = 0;
		x11_xi_opcode = -1;
#endif
	}
}

#ifdef HAVE_XI2
static int
x11_mask_has_ptr(const XIEventMask *m)
{
	static const int evs[] = { XI_ButtonPress, XI_ButtonRelease, XI_Motion };
	int i;

	if(m->mask == NULL || m->mask_len <= 0)
		return 0;
	for(i = 0; i < (int)(sizeof evs / sizeof evs[0]); i++){
		if(m->mask_len * 8 > evs[i] && XIMaskIsSet(m->mask, evs[i]))
			return 1;
	}
	return 0;
}

static void
x11_probe_xi2(Display *dpy, Window xwin)
{
	int ev = 0, err = 0, n = 0, i, found = 0, dev = 0;
	XIEventMask *ms;

	if(x11_xi_probed && x11_xi_win == xwin)
		return;
	x11_xi_win = xwin;
	x11_xi_probed = 1;
	x11_xi_avail = 0;
	x11_xi_dev = 0;
	x11_xi_opcode = -1;
	if(!XQueryExtension(dpy, "XInputExtension", &x11_xi_opcode, &ev, &err))
		return;
	/* Do not call XIQueryVersion here: SDL3 already negotiated the XI2
	 * version on this Display* if enabled, and requesting a lower minor
	 * version triggers BadValue.  Checking XIGetSelectedEvents detects
	 * directly whether SDL3 selected XI2 pointer events on xwin. */
	ms = XIGetSelectedEvents(dpy, xwin, &n);
	if(ms != NULL){
		for(i = 0; i < n; i++){
			if(x11_mask_has_ptr(&ms[i])){
				found = 1;
				break;
			}
		}
		XFree(ms);
	}
	if(!found)
		return;
	if(!XIGetClientPointer(dpy, xwin, &dev) || dev <= 0)
		return;
	x11_xi_dev = dev;
	x11_xi_avail = 1;
	if(getenv("ACME_DEBUG_MOUSE") != NULL)
		fprintf(stderr, "devdraw-x11: XI2 active op=%d dev=%d xwin=0x%lx\n",
			x11_xi_opcode, x11_xi_dev, (unsigned long)xwin);
}

static int
x11_xi_grab(Display *dpy, Window win, Cursor cur)
{
	unsigned char mbytes[XIMaskLen(XI_LASTEVENT)];
	XIEventMask em;

	memset(mbytes, 0, sizeof mbytes);
	XISetMask(mbytes, XI_ButtonPress);
	XISetMask(mbytes, XI_ButtonRelease);
	XISetMask(mbytes, XI_Motion);
	em.deviceid = x11_xi_dev;
	em.mask_len = (int)sizeof mbytes;
	em.mask = mbytes;
	return XIGrabDevice(dpy, x11_xi_dev, win, CurrentTime, cur,
		GrabModeAsync, GrabModeAsync, True, &em);
}
#endif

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

static void
x11_update_grab_cursor(Display *dpy, Cursor cur, const char *label)
{
	if(!x11_grab_active)
		return;
#ifdef HAVE_XI2
	if(x11_grab_is_xi2){
		int rc;

		/* Re-grabbing with XIGrabDevice swaps the cursor while keeping
		 * the active XI2 event mask intact. */
		rc = x11_xi_grab(dpy, x11_grab_win, cur);
		if(rc == GrabSuccess){
			XFlush(dpy);
			if(getenv("ACME_DEBUG_MOUSE") != NULL)
				fprintf(stderr, "devdraw-x11: XIGrabDevice cursor(%s) ok req=%lu\n",
					label, NextRequest(dpy));
		}else{
			x11_grab_active = 0;
			x11_grab_is_xi2 = 0;
			x11_grab_win = None;
			if(getenv("ACME_DEBUG_MOUSE") != NULL)
				fprintf(stderr, "devdraw-x11: XIGrabDevice cursor(%s) failed rc=%d req=%lu\n",
					label, rc, NextRequest(dpy));
		}
		return;
	}
#endif
	XChangeActivePointerGrab(dpy, x11_grab_mask, cur, CurrentTime);
	XFlush(dpy);
	if(getenv("ACME_DEBUG_MOUSE") != NULL)
		fprintf(stderr, "devdraw-x11: XChangeActivePointerGrab(%s) req=%lu\n",
			label, NextRequest(dpy));
}

int
devdraw_x11_filter_event(void *vxdpy, void *vxevent)
{
	Display *dpy = (Display*)vxdpy;
	XEvent *xev = (XEvent*)vxevent;

	if(xev == NULL)
		return 1;
	if(dpy == NULL)
		dpy = xev->xany.display;
	if(dpy == NULL || dpy != x11_cur_dpy)
		return 1;
#ifdef HAVE_XI2
	if(xev->type == EnterNotify
	&& (x11_grab_is_xi2 || x11_xi_avail)
	&& (xev->xcrossing.mode == NotifyGrab || x11_grab_active)){
		/* SDL3 can issue a core XUngrabPointer in response to EnterNotify
		 * while our XIGrabDevice grab is active, which drops the XI2 grab
		 * mid-drag.  Filter NotifyGrab and any EnterNotify during a grab. */
		if(getenv("ACME_DEBUG_MOUSE") != NULL)
			fprintf(stderr, "devdraw-x11: drop EnterNotify win=0x%lx sub=0x%lx mode=%d detail=%d state=0x%x send=%d grab=%d\n",
				(unsigned long)xev->xcrossing.window,
				(unsigned long)xev->xcrossing.subwindow,
				xev->xcrossing.mode,
				xev->xcrossing.detail,
				xev->xcrossing.state,
				xev->xcrossing.send_event,
				x11_grab_active);
		return 0;
	}
#endif
	return 1;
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
		x11_update_grab_cursor(dpy, x11_active_cursor(dpy), "default");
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
	x11_update_grab_cursor(dpy, nc, "custom");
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
			fprintf(stderr, "devdraw-x11: grab skipped (already active xi2=%d)\n",
#ifdef HAVE_XI2
				x11_grab_is_xi2
#else
				0
#endif
			);
		return;
	}
	c = x11_active_cursor(dpy);
#ifdef HAVE_XI2
	x11_probe_xi2(dpy, (Window)xwin);
	if(x11_xi_avail){
		rc = x11_xi_grab(dpy, (Window)xwin, c);
		if(rc == GrabSuccess){
			x11_grab_active = 1;
			x11_grab_is_xi2 = 1;
			x11_grab_win = (Window)xwin;
			XFlush(dpy);
			if(getenv("ACME_DEBUG_MOUSE") != NULL)
				fprintf(stderr, "devdraw-x11: XIGrabDevice ok rc=%d dev=%d xwin=0x%lx req=%lu\n",
					rc, x11_xi_dev, xwin, NextRequest(dpy));
		}else{
			/* Re-probe on next click in case device hierarchy changed. */
			x11_xi_probed = 0;
			if(getenv("ACME_DEBUG_MOUSE") != NULL)
				fprintf(stderr, "devdraw-x11: XIGrabDevice failed rc=%d dev=%d xwin=0x%lx req=%lu\n",
					rc, x11_xi_dev, xwin, NextRequest(dpy));
		}
		return;
	}
#endif
	rc = XGrabPointer(dpy, (Window)xwin, True, x11_grab_mask,
		GrabModeAsync, GrabModeAsync, None, c, CurrentTime);
	if(rc == GrabSuccess){
		x11_grab_active = 1;
		x11_grab_win = (Window)xwin;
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
#ifdef HAVE_XI2
	if(x11_grab_is_xi2){
		XIUngrabDevice(dpy, x11_xi_dev, CurrentTime);
		XFlush(dpy);
		x11_grab_active = 0;
		x11_grab_is_xi2 = 0;
		x11_grab_win = None;
		if(getenv("ACME_DEBUG_MOUSE") != NULL)
			fprintf(stderr, "devdraw-x11: XIUngrabDevice req=%lu\n", NextRequest(dpy));
		return;
	}
#endif
	XUngrabPointer(dpy, CurrentTime);
	XFlush(dpy);
	x11_grab_active = 0;
	x11_grab_win = None;
	if(getenv("ACME_DEBUG_MOUSE") != NULL)
		fprintf(stderr, "devdraw-x11: XUngrabPointer req=%lu\n", NextRequest(dpy));
}

#else /* !HAVE_X11 */

/* Non-X11 builds (notably native Windows) compile this TU empty. */

#endif /* HAVE_X11 */
