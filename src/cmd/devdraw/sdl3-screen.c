/*
 * SDL3 backend for devdraw.
 *
 * Replaces the X11 backend (x11-screen.c and friends) with SDL3,
 * providing native Wayland support alongside X11, plus portability
 * to any platform SDL3 supports.
 *
 * Follows the macOS backend pattern: all drawing happens in software
 * via memdraw; the screen image is uploaded to an SDL texture at flush time.
 * No server-side pixmaps or GPU-accelerated drawing.
 */

#include <u.h>
#include <stdio.h>	/* stderr stream swap in gfx_main */
#include <libc.h>
#include <draw.h>
#include <memdraw.h>
#include <memlayer.h>
#include <keyboard.h>
#include <mouse.h>
#include <cursor.h>
#include <thread.h>
#include "devdraw.h"
#include "appicon.h"

void	devdraw_x11_set_app_icon(void*, unsigned long);
void	devdraw_x11_set_cursor(void*, unsigned long, const unsigned char*, const unsigned char*, int, int);
void	devdraw_x11_grab_pointer(void*, unsigned long);
void	devdraw_x11_ungrab_pointer(void*);
int	devdraw_x11_filter_event(void*, void*);
void	devdraw_wl_set_app_icon(void*, void*, void*);
#if !defined(_WIN32) || defined(__CYGWIN__)
#include <dlfcn.h>
#endif

/*
 * SDL3 headers conflict with Plan 9 macros from libc.h. The collision
 * with `nil` causes a real syntax error; the collisions with
 * `malloc`/`calloc`/`realloc`/`strdup` mangle GCC's __attribute__((malloc))
 * into __attribute__((p9malloc)) and produce a flood of "unknown
 * attribute" warnings. Undefine all of them around the include.
 *
 * sdl3-screen.c barely calls allocators directly (clipboard strdup /
 * free in getsnarfcall/putsnarfcall route through the p9* aliases
 * defined below the include).
 */
#undef nil
#undef malloc
#undef calloc
#undef realloc
#undef free
#undef strdup
#include <SDL3/SDL.h>
#define nil ((void*)0)
#define malloc  p9malloc
#define calloc  p9calloc
#define realloc p9realloc
#define free    p9free
#define strdup  p9strdup

typedef struct Sdlwin Sdlwin;

struct Sdlwin
{
	SDL_Window	*win;
	SDL_Renderer	*renderer;
	SDL_Texture	*texture;
	Client		*client;

	Memimage	*screenimage;
	Rectangle	screenr;
	Rectangle	windowrect;
	Rectangle	screenrect;	/* full display bounds */
	int		fullscreen;

	Sdlwin		*next;
};

static Sdlwin *windows;
static QLock sdllk;
static int kbuttons;

typedef int (*SdlKeyIntercept)(int scancode, int pressed, int repeat);
static SdlKeyIntercept keyintercept;

static int resetinputpending;
static int buttonsheld;
static Uint64 lastrelease_ns;
static const Uint64 Postreleasegrace = 80000000ULL;	/* 80ms */

void
sdl3_reset_input_state(void)
{
	__atomic_store_n(&resetinputpending, 1, __ATOMIC_RELEASE);
}

int
sdl3_buttons_held(void)
{
	return __atomic_load_n(&buttonsheld, __ATOMIC_ACQUIRE);
}

int
sdl3_post_release_active(void)
{
	Uint64 rel, now;

	rel = __atomic_load_n(&lastrelease_ns, __ATOMIC_ACQUIRE);
	if(rel == 0)
		return 0;
	now = SDL_GetTicksNS();
	return now >= rel && now - rel < Postreleasegrace;
}

void
sdl3_set_key_intercept(SdlKeyIntercept fn)
{
	SdlKeyIntercept prev = __atomic_exchange_n(&keyintercept, fn, __ATOMIC_ACQ_REL);
	if(prev != fn)
		sdl3_reset_input_state();
}
/*
 * Modifier state we track ourselves from KEY_DOWN/KEY_UP events:
 * separate bits for left/right shift, ctrl, and alt.  Must not consult
 * SDL_GetModState() or ev.key.mod for mouse mapping: on Alt-Tab the
 * key-up is delivered to whichever window took the focus, never to us,
 * so SDL's state stays stale and the next click here would look like
 * Alt-click (button 3).  Cleared on focus loss, like the X11 backend's
 * kstate.
 */
enum {
	KLShift = 1, KRShift = 2,
	KLCtrl  = 4, KRCtrl  = 8,
	KLAlt   = 16, KRAlt  = 32,
	KShift  = KLShift | KRShift,
	KCtrl   = KLCtrl  | KRCtrl,
	KAlt    = KLAlt   | KRAlt,
};
static int kstate;
static int altdown;
static Uint64 focusgainedns;
enum { Focusaltns = 100*1000*1000 }; /* ignore Alt synthesized on focus gain */

static SDL_Keymod
kstatetomod(void)
{
	SDL_Keymod mod = 0;

	if(kstate & KShift)
		mod |= SDL_KMOD_SHIFT;
	if(kstate & KCtrl)
		mod |= SDL_KMOD_CTRL;
	if(kstate & KAlt)
		mod |= SDL_KMOD_ALT;
	return mod;
}
static Uint32 flushevent;	/* custom SDL event type for cross-thread flush */
static Uint32 callevent;	/* custom SDL event for gfxcall */
static QLock flushlk;
static Rectangle flushr;	/* pending flush rectangle */
static Client *flushclient;	/* client for pending flush */
/* rpc_attach / rpc_resizeimg now pass per-call structs through
 * gfxcall (like rpc_setlabel): the shared globals + rsleep scheme
 * raced when a second caller overwrote fields between the event push
 * and the graphics thread's consume. */

/*
 * A function to run on the graphics thread; see gfxcall.
 */
typedef struct Gfxcall Gfxcall;
struct Gfxcall
{
	void (*fn)(void*);
	void *arg;
	int done;
	Rendez r;
};
static QLock calllk;

static void	sdlloop(void);
static void	gfxcall(void (*fn)(void*), void *arg);
static void	cache_scales(void);
static void	_sdlflush(Sdlwin*, Rectangle);
static void	rpc_resizeimg(Client*);
static void	rpc_resizewindow(Client*, Rectangle);
static void	rpc_setcursor(Client*, Cursor*, Cursor2*);
static void	rpc_setlabel(Client*, char*);
static void	rpc_setmouse(Client*, Point);
static void	rpc_topwin(Client*);
static void	rpc_bouncemouse(Client*, Mouse);
static void	rpc_flush(Client*, Rectangle);

void (*_devdraw_close_requested)(void) = nil;	/* set by acme's threadmain */

static ClientImpl sdl3impl = {
	rpc_resizeimg,
	rpc_resizewindow,
	rpc_setcursor,
	rpc_setlabel,
	rpc_setmouse,
	rpc_topwin,
	rpc_bouncemouse,
	rpc_flush
};

static void
sdllock(void)
{
	qlock(&sdllk);
}

static void
sdlunlock(void)
{
	qunlock(&sdllk);
}

/*
 * App icon (anvil, Lucide, ISC): advertise to window managers and
 * desktop environments that ask for an icon.  The X11 property work
 * lives in sdl3-icon-x11.c (Xlib types clash with draw.h here); on
 * other backends SDL_SetWindowIcon is used directly -- wayland has
 * no protocol-level icon and SDL treats the call accordingly.
 */
static void
sdlwin_set_app_icon(SDL_Window *win)
{
	int didx11 = 0;

#ifdef HAVE_X11
	{
		SDL_PropertiesID props;
		void *xdpy;
		Uint64 xwin;

		props = SDL_GetWindowProperties(win);
		if(props != 0){
			xdpy = SDL_GetPointerProperty(props,
				SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nil);
			xwin = (Uint64)SDL_GetNumberProperty(props,
				SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
			if(xdpy != nil && xwin != 0){
				devdraw_x11_set_app_icon(xdpy, (unsigned long)xwin);
				didx11 = 1;
			}
		}
	}
#endif
#ifdef HAVE_WAYLAND
	{
		SDL_PropertiesID props;
		void *wdpy, *wtl, *wsurf;

		props = SDL_GetWindowProperties(win);
		if(props != 0){
			wdpy = SDL_GetPointerProperty(props,
				SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nil);
			wtl = SDL_GetPointerProperty(props,
				SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_POINTER, nil);
			wsurf = SDL_GetPointerProperty(props,
				SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nil);
			/* graphics thread owns the wl display; harmless no-op
			 * when the compositor lacks the icon-manager global */
			if(wdpy != nil && wtl != nil && wsurf != nil)
				devdraw_wl_set_app_icon(wdpy, wtl, wsurf);
		}
	}
#endif
	if(!didx11){
		const AppIcon *ic = &appicons[2];	/* 32x32 */
		SDL_Surface *s = SDL_CreateSurfaceFrom(
			ic->w, ic->h, SDL_PIXELFORMAT_ARGB8888,
			(void*)ic->px, ic->w * sizeof(unsigned int));

		if(s != nil){
			SDL_SetWindowIcon(win, s);
			SDL_DestroySurface(s);
		}
	}
}

static int
sdlwin_x11_ids(Sdlwin *w, void **xdpy, unsigned long *xwin)
{
#ifdef HAVE_X11
	SDL_PropertiesID props;
	Uint64 xid;

	if(w == nil || w->win == nil)
		return 0;
	props = SDL_GetWindowProperties(w->win);
	if(props == 0)
		return 0;
	*xdpy = SDL_GetPointerProperty(props,
		SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nil);
	xid = (Uint64)SDL_GetNumberProperty(props,
		SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
	if(*xdpy != nil && xid != 0){
		*xwin = (unsigned long)xid;
		return 1;
	}
#else
	USED(w);
	USED(xdpy);
	USED(xwin);
#endif
	return 0;
}

static void
sdlwin_x11_set_cursor(Sdlwin *w, const uchar *set, const uchar *clr, int hotx, int hoty)
{
#ifdef HAVE_X11
	void *xdpy;
	unsigned long xwin;

	if(sdlwin_x11_ids(w, &xdpy, &xwin))
		devdraw_x11_set_cursor(xdpy, xwin, set, clr, hotx, hoty);
#else
	USED(w);
	USED(set);
	USED(clr);
	USED(hotx);
	USED(hoty);
#endif
}

static void
sdlwin_x11_grab(Sdlwin *w)
{
#ifdef HAVE_X11
	void *xdpy;
	unsigned long xwin;

	if(sdlwin_x11_ids(w, &xdpy, &xwin))
		devdraw_x11_grab_pointer(xdpy, xwin);
#else
	USED(w);
#endif
}

#ifdef HAVE_X11
static bool SDLCALL
sdl3_x11_event_hook(void *userdata, XEvent *xevent)
{
	USED(userdata);
	return devdraw_x11_filter_event(nil, xevent) != 0;
}
#endif

static void
sdlwin_x11_ungrab(Sdlwin *w)
{
#ifdef HAVE_X11
	void *xdpy;
	unsigned long xwin;

	if(sdlwin_x11_ids(w, &xdpy, &xwin))
		devdraw_x11_ungrab_pointer(xdpy);
#else
	USED(w);
#endif
}

static Sdlwin*
newsdlwin(Client *c)
{
	Sdlwin *w;

	w = mallocz(sizeof *w, 1);
	if(w == nil)
		sysfatal("out of memory");
	w->client = c;
	w->next = windows;
	windows = w;
	c->impl = &sdl3impl;
	c->view = w;
	return w;
}

static Sdlwin*
findsdlwin(SDL_WindowID id)
{
	Sdlwin *w, **l;

	for(l = &windows; (w = *l) != nil; l = &w->next) {
		if(SDL_GetWindowID(w->win) == id) {
			/* move to front */
			*l = w->next;
			w->next = windows;
			windows = w;
			return w;
		}
	}
	return nil;
}

/*
 * Pixel-density helpers.
 *
 * The screen image handed to the draw client is allocated in device
 * pixels, so glyphs and UI rasterize at the display's native
 * resolution instead of being rendered at logical size and stretched
 * by the renderer.  The SDL window itself remains in logical units,
 * which is what all SDL event coordinates, warp targets and window
 * management calls speak.
 */
static Rectangle
sdlpixrect(Sdlwin *w)
{
	int pw, ph;

	pw = ph = 0;
	SDL_GetWindowSizeInPixels(w->win, &pw, &ph);
	if(pw <= 0 || ph <= 0){
		int lw, lh;

		SDL_GetWindowSize(w->win, &lw, &lh);
		pw = lw;
		ph = lh;
	}
	return Rect(0, 0, pw, ph);
}

static Rectangle
sdllogrect(Sdlwin *w)
{
	int lw, lh;

	lw = lh = 0;
	SDL_GetWindowSize(w->win, &lw, &lh);
	return Rect(0, 0, lw, lh);
}

/* Map SDL logical event coordinates to client (device-pixel) space. */
static void
sdlmousexlate(Sdlwin *w, float fx, float fy, int *ox, int *oy)
{
	int lw, lh, pw, ph;

	lw = lh = pw = ph = 0;
	SDL_GetWindowSize(w->win, &lw, &lh);
	SDL_GetWindowSizeInPixels(w->win, &pw, &ph);
	/* Round half AWAY from zero: '+0.5 then truncate' biased every
	 * negative coordinate +1 (dragging left/up of the window mapped
	 * -0.6 to 0 instead of -1). */
	if(lw > 0 && pw > 0){
		double v = (double)fx * pw / lw;

		*ox = (int)(v >= 0 ? v + 0.5 : v - 0.5);
	}else
		*ox = (int)fx;
	if(lh > 0 && ph > 0){
		double v = (double)fy * ph / lh;

		*oy = (int)(v >= 0 ? v + 0.5 : v - 0.5);
	}else
		*oy = (int)fy;
}

/*
 * Recreate the SDL texture to match the current screen image size.
 */
static void
recreate_texture(Sdlwin *w)
{
	if(w->texture)
		SDL_DestroyTexture(w->texture);
	w->texture = SDL_CreateTexture(w->renderer,
		SDL_PIXELFORMAT_XRGB8888,
		SDL_TEXTUREACCESS_STREAMING,
		Dx(w->screenr), Dy(w->screenr));
	if(w->texture == nil)
		fprint(2, "sdl3: SDL_CreateTexture failed: %s\n", SDL_GetError());
}

/*
 * Replace the screen image after a resize.
 * Caller must hold sdllk (runs on the graphics thread from sdlloop or
 * via gfxcall).  Releases sdllk only across gfx_replacescreenimage so
 * drawlk/eventlk never nest inside sdllk.
 */
static int
sdl_replacescreenimage(Client *client)
{
	Memimage *m;
	Sdlwin *w;

	w = (Sdlwin*)client->view;
	m = allocmemimage(w->screenr, XRGB32);
	if(m == nil)
		return 0;
	w->screenimage = m;
	recreate_texture(w);
	client->mouserect = w->screenr;
	sdlunlock();
	gfx_replacescreenimage(client, m);
	sdllock();
	return 1;
}

static Memimage*
sdlattach(Client *client, char *label, char *winsize)
{
	int width, height, havemin;
	Rectangle r;
	SDL_DisplayID display;
	const SDL_DisplayMode *dm;
	Sdlwin *w;

	/*
	 * Determine initial window size.
	 */
	display = SDL_GetPrimaryDisplay();
	dm = SDL_GetCurrentDisplayMode(display);
	if(dm == nil) {
		width = 1024;
		height = 768;
	} else {
		width = dm->w;
		height = dm->h;
	}

	if(winsize && winsize[0]) {
		if(parsewinsize(winsize, &r, &havemin) < 0)
			sysfatal("%r");
	} else {
		r = Rect(0, 0, width*3/4, height*3/4);
		if(Dx(r) > Dy(r)*3/2)
			r.max.x = r.min.x + Dy(r)*3/2;
		if(Dy(r) > Dx(r)*3/2)
			r.max.y = r.min.y + Dx(r)*3/2;
		havemin = 0;
	}

	w = newsdlwin(client);

	w->win = SDL_CreateWindow(
		label ? label : "devdraw",
		Dx(r), Dy(r),
		SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
	if(w->win == nil)
		sysfatal("SDL_CreateWindow: %s", SDL_GetError());
	if(havemin)
		SDL_SetWindowPosition(w->win, r.min.x, r.min.y);
	sdlwin_set_app_icon(w->win);

	/*
	 * Try the default renderer first (typically OpenGL/Vulkan). If
	 * it fails — common on systems with broken hardware GL — fall
	 * back to the software renderer. Software is sufficient: all
	 * drawing happens in memdraw, and the renderer only uploads the
	 * finished image to a texture and presents it.
	 */
#ifdef _WIN32
	/*
	 * On Windows 10/11, SDL3's default D3D11/D3D12 renderer uses a DXGI
	 * flip-model swapchain that draws over WS_CHILD windows used by Embed,
	 * bypassing WS_CLIPCHILDREN.  The software renderer blits via GDI,
	 * which honors WS_CLIPCHILDREN cleanly.  Respect SDL_RENDER_DRIVER
	 * if explicitly overridden.
	 */
	if(SDL_GetHint(SDL_HINT_RENDER_DRIVER) == nil)
		w->renderer = SDL_CreateRenderer(w->win, "software");
	if(w->renderer == nil)
		w->renderer = SDL_CreateRenderer(w->win, nil);
#else
	w->renderer = SDL_CreateRenderer(w->win, nil);
#endif
	if(w->renderer == nil) {
		fprint(2, "sdl3: default renderer failed (%s); using software\n",
			SDL_GetError());
		w->renderer = SDL_CreateRenderer(w->win, "software");
	}
	if(w->renderer == nil)
		sysfatal("SDL_CreateRenderer: %s", SDL_GetError());

	/* Get actual window size (WM may have adjusted), and realize a
	 * winsize given in client pixels: on a scaled display the SDL
	 * window is logical, so the logical size is the request divided
	 * by the pixel density. */
	{
		int ww, wh, pw, ph;

		SDL_GetWindowSize(w->win, &ww, &wh);
		SDL_GetWindowSizeInPixels(w->win, &pw, &ph);
		/* Density conversion: -W winsize is PHYSICAL pixels; SDL
		 * windows are logical.  Treat as HiDPI when pixel/logical
		 * ratio is ~1.05x or MORE (2x/1.5x/1.25x all included; the
		 * old <1.95x cap barred 200% displays). */
		if(ww > 0 && wh > 0 && pw > 0 && ph > 0
		&& (pw*100 > ww*105 || ph*100 > wh*105)){
			int nlw = (int)((double)Dx(r) * ww / pw + 0.5);
			int nlh = (int)((double)Dy(r) * wh / ph + 0.5);
			if(nlw > 0 && nlh > 0){
				SDL_SetWindowSize(w->win, nlw, nlh);
				/* Wayland/X11 resize is asynchronous: let the
				 * compositor acknowledge before reading back
				 * (two polling chances, ~40ms total). */
				for(int try = 0; try < 2; try++){
					SDL_Delay(20);
					SDL_PumpEvents();
					int tw, th;

					SDL_GetWindowSize(w->win, &tw, &th);
					if(tw == nlw && th == nlh)
						break;
				}
				SDL_GetWindowSize(w->win, &ww, &wh);
			}
		}
		if(ww > 0 && wh > 0){
			w->windowrect = Rect(0, 0, ww, wh);	/* logical */
			r = sdlpixrect(w);			/* client */
		}
	}

	w->screenr = r;

	/* Get full display rect for fullscreen toggle */
	{
		SDL_Rect dr;
		if(SDL_GetDisplayBounds(display, &dr))
			w->screenrect = Rect(dr.x, dr.y, dr.x + dr.w, dr.y + dr.h);
		else
			w->screenrect = Rect(0, 0, width, height);
	}

	/* Report real pixel density (falls back to SDL's scale hint) */
	{
		Rectangle lr;

		client->displaydpi = 0;
		lr = sdllogrect(w);
		if(Dx(lr) > 0 && Dy(lr) > 0){
			double sx = (double)Dx(w->screenr) / Dx(lr);
			double sy = (double)Dy(w->screenr) / Dy(lr);
			double s = (sx > sy) ? sx : sy;
			if(s > 0)
				client->displaydpi = (int)(96.0 * s + 0.5);
		}
		if(client->displaydpi <= 0){
			float dpi = SDL_GetWindowDisplayScale(w->win);
			if(dpi > 0)
				client->displaydpi = (int)(96.0f * dpi);
		}
		if(client->displaydpi <= 0)
			client->displaydpi = 96;	/* SD standard, not 100 */
	}

	w->screenimage = allocmemimage(w->screenr, XRGB32);
	if(w->screenimage == nil)
		sysfatal("allocmemimage: %r");
	client->mouserect = w->screenr;

	recreate_texture(w);
	SDL_StartTextInput(w->win);
	cache_scales();		/* publish density for libthread-side readers */

	return w->screenimage;
}

typedef struct AttachCall AttachCall;
struct AttachCall
{
	Client	*client;
	char	*label;
	char	*winsize;
	Memimage *result;
};

static void
attachcall(void *v)
{
	AttachCall *a = v;

	a->result = sdlattach(a->client, a->label, a->winsize);
}

/*
 * rpc_attach is called on the RPC thread, but SDL requires
 * window and renderer creation on the graphics thread (the
 * thread that called SDL_Init owns the GPU context).
 * gfxcall owns the dispatch/serialize/wait; per-call state, no
 * shared globals to clobber, and a failed SDL_PushEvent returns
 * instead of hanging.
 */
Memimage*
rpc_attach(Client *client, char *label, char *winsize)
{
	AttachCall a;

	a.client = client;
	a.label = label;
	a.winsize = winsize;
	a.result = nil;
	gfxcall(attachcall, &a);
	return a.result;
}

/*
 * Convert SDL keycode to Plan 9 key.
 * Returns -1 if the key should be ignored.
 */
static int
sdltoplan9kbd(SDL_Keycode k, SDL_Keymod mod)
{
	/* Letters: SDL3 keycodes are lowercase ASCII */
	if(k >= SDLK_A && k <= SDLK_Z) {
		int c = (int)k;

		if(mod & SDL_KMOD_CTRL){
			/* Ctrl+A: select all.  Sent as Kcmd+'a' so it stays
			 * distinct from Ctrl+Left (0x01).  Ctrl+Z likewise
			 * keeps shift distinction (^Z vs ^Z-shift both
			 * collapsed before). */
			if(k == SDLK_A)
				return Kcmd+'a';
			if(k == SDLK_Z)
				return Kcmd+(mod & SDL_KMOD_SHIFT ? 'Z' : 'z');
			if(mod & SDL_KMOD_SHIFT)
				c = c - 'a' + 'A';
			c &= 0x9f;		/* letters -> 0x01..0x1a */
		}else if(mod & SDL_KMOD_SHIFT)
			c = c - 'a' + 'A';
		return c;
	}

	switch(k) {
	case SDLK_RETURN:	return '\n';
	case SDLK_KP_ENTER:	return '\n';
	case SDLK_BACKSPACE:	return '\b';
	case SDLK_TAB:		return '\t';
	case SDLK_ESCAPE:	return 0x1b;
	case SDLK_DELETE:	return Kfwddel;

	case SDLK_HOME:		return (mod & SDL_KMOD_CTRL) ? Kchome : Khome;
	case SDLK_END:		return (mod & SDL_KMOD_CTRL) ? Kcend : Kend;
	case SDLK_LEFT:		return (mod & SDL_KMOD_CTRL) ? 0x01 : Kleft;
	case SDLK_RIGHT:	return (mod & SDL_KMOD_CTRL) ? 0x05 : Kright;
	case SDLK_UP:		return (mod & SDL_KMOD_CTRL) ? Kpgup : Kup;
	case SDLK_DOWN:		return (mod & SDL_KMOD_CTRL) ? Kpgdown : Kdown;
	case SDLK_PAGEUP:	return (mod & SDL_KMOD_CTRL) ? Kchome : Kpgup;
	case SDLK_PAGEDOWN:	return (mod & SDL_KMOD_CTRL) ? Kcend : Kpgdown;
	case SDLK_INSERT:	return Kins;

	/*
	 * Keypad keys: RETURN -1 so SDL_EVENT_KEY_DOWN ignores them.
	 * SDL_StartTextInput emits SDL_EVENT_TEXT_INPUT for KP digits and
	 * operators (NumLock on), and the old path typed each KP key
	 * TWICE (once here, once via TEXT_INPUT); KP_0..9 with NumLock
	 * OFF also duplicated through this table.
	 */
	case SDLK_KP_0:
	case SDLK_KP_1:
	case SDLK_KP_2:
	case SDLK_KP_3:
	case SDLK_KP_4:
	case SDLK_KP_5:
	case SDLK_KP_6:
	case SDLK_KP_7:
	case SDLK_KP_8:
	case SDLK_KP_9:
	case SDLK_KP_DIVIDE:
	case SDLK_KP_MULTIPLY:
	case SDLK_KP_MINUS:
	case SDLK_KP_PLUS:
	case SDLK_KP_PERIOD:
		return -1;

	/* Modifier keys by themselves produce no character */
	case SDLK_LSHIFT:
	case SDLK_RSHIFT:
	case SDLK_LCTRL:
	case SDLK_RCTRL:
	case SDLK_LALT:
	case SDLK_RALT:
	case SDLK_LGUI:
	case SDLK_RGUI:
		return -1;
	}

	/* Printable ASCII (space, numbers, punctuation).
	 * Ctrl-masking ONLY for the ICU set: letters (->[0x01..0x1a]) and
	 * [@ \ ] ^ _ ? ].  Blind &0x9f over 0x20..0x7e corrupted
	 * Ctrl+Space and Ctrl+` into NUL, Ctrl+- into \r, and Ctrl+digits
	 * into 0x0e..0x1f. */
	if(k >= 0x20 && k < 0x7f) {
		int c = (int)k;

		if(mod & SDL_KMOD_CTRL){
			if(c >= 'a' && c <= 'z')
				c &= 0x9f;
			else if(c >= 'A' && c <= 'Z')
				c |= 0x20, c &= 0x9f;
			else if(c == '@')
				c = 0x00;
			else if(c >= '[' && c <= '_')
				c &= 0x9f;	/* esc/fs..us */
			else if(c == '`')
				c = 0x00;
			else if(c == ' ')
				c = 0x00;
			else
				return -1;	/* Ctrl+punct: leave to TEXT_INPUT */
		}
		return c;
	}

	return -1;
}

/*
 * Convert SDL mouse button to Plan 9 button mask.
 */
static int
sdltoplan9buttons(int sdlbutton)
{
	switch(sdlbutton) {
	case SDL_BUTTON_LEFT:	return 1;
	case SDL_BUTTON_MIDDLE:	return 2;
	case SDL_BUTTON_RIGHT:	return 4;
	case SDL_BUTTON_X1:	return 8;
	case SDL_BUTTON_X2:	return 16;
	}
	return 0;
}

static int buttons;	/* currently held mouse buttons in Plan 9 encoding */
static int mousex, mousey;
static uint mousems;

/*
 * Per SDL button: the Plan 9 bit it was mapped to when pressed (0 if
 * not held; Ctrl/Alt-click change the mapping, so the release must
 * clear what the press set) and the time of its last release.
 */
enum { Nsdlbut = 8, Debouncedownns = 40*1000*1000, Debounceupns = 8*1000*1000 };
static int sdlbutmap[Nsdlbut];
static Uint64 sdlbutdown[Nsdlbut];
static Uint64 sdlbutup[Nsdlbut];
static Uint64 lastbutdown;
static int debugmouse;
static int debugkbd;

static int
recalcbuttons(void)
{
	int i, mask = 0;

	for(i = 0; i < Nsdlbut; i++)
		mask |= sdlbutmap[i];
	return mask;
}

/*
 * Apply a pending input-state reset (requested via
 * sdl3_reset_input_state when an embedded child took the focus).
 * Phantom modifier/button state cannot survive the focus change.
 */
static void
drainresetinput(void)
{
	if(!__atomic_exchange_n(&resetinputpending, 0, __ATOMIC_ACQ_REL))
		return;
	kstate = 0;
	altdown = 0;
	if(buttons || kbuttons) {
		memset(sdlbutmap, 0, sizeof sdlbutmap);
		buttons = 0;
		__atomic_store_n(&buttonsheld, 0, __ATOMIC_RELEASE);
		kbuttons = 0;
		if(windows != nil)
			gfx_mousetrack(windows->client, mousex, mousey, 0, mousems);
	}
	sdlwin_x11_ungrab(windows);
}



/*
 * Host-side half of wp_cursor_shape_v1 (foreign-wayland.c forwards
 * embedded clients' shape requests here): paint the matching SYSTEM
 * cursor over the window.  Runs on the CALLER's thread, so route the
 * actual SDL cursor swap through gfxcall like every other SDL touch.
 *
 * Buttons guard: while any mouse button is down, Acme owns a drag and
 * the host cursor stays whatever setcursor chose -- an embed's late
 * set_shape never wrestles the drag cursor mid-gesture.
 */
typedef struct HosCur HosCur;
struct HosCur { int shape; };

static int pendinghostcursor;	/* 0=none, 1..63 = cursor-shape-v1 id */
static Uint32 hostcursorevent;	/* posted when a new shape is pending */

/*
 * Drain a pending cursor-shape request.  Runs on the GRAPHICS thread
 * (buttons is ours here); raising the shapes needs no libthread
 * primitives at all.
 */
static void hostcursorcall(void *v);

static void
drainhostcursor(void)
{
	int shape;
	HosCur hc;

	shape = __atomic_exchange_n(&pendinghostcursor, 0, __ATOMIC_ACQ_REL);
	if(shape == 0)
		return;
	/* Acme drag active (buttons held): keep the drag cursor -- the
	 * embed's late set_shape must not wrestle it mid-gesture. */
	if(buttons != 0)
		return;
	hc.shape = shape;
	hostcursorcall(&hc);
}

static void
hostcursorcall(void *v)
{
	HosCur *hc = v;
	static SDL_Cursor *shapes[64];
	SDL_SystemCursor sys;
	SDL_Cursor *sc;

	/* wp_cursor_shape_device_v1::shape -- IDs per cursor-shape-v1.xml:
	 * 1 default, 3 help, 4 pointer, 5 progress, 6 wait, 8 crosshair,
	 * 9 text, 13 move, 15 not_allowed, 21 nw_resize, 24 sw_resize,
	 * 25 w_resize, 26 ew_resize, 27 ns_resize, 28 nesw_resize,
	 * 29 nwse_resize. */
	switch(hc->shape){
	case 9:		sys = SDL_SYSTEM_CURSOR_TEXT; break;
	case 8:		sys = SDL_SYSTEM_CURSOR_CROSSHAIR; break;
	case 6:		sys = SDL_SYSTEM_CURSOR_WAIT; break;
	case 5:		sys = SDL_SYSTEM_CURSOR_PROGRESS; break;
	case 4:		sys = SDL_SYSTEM_CURSOR_POINTER; break;
	case 29:	sys = SDL_SYSTEM_CURSOR_NWSE_RESIZE; break;
	case 28:	sys = SDL_SYSTEM_CURSOR_NESW_RESIZE; break;
	case 27:	sys = SDL_SYSTEM_CURSOR_NS_RESIZE; break;
	case 26:	sys = SDL_SYSTEM_CURSOR_EW_RESIZE; break;
	case 13:	sys = SDL_SYSTEM_CURSOR_MOVE; break;
	case 15:	sys = SDL_SYSTEM_CURSOR_NOT_ALLOWED; break;
	case 3:		sys = SDL_SYSTEM_CURSOR_DEFAULT; break;	/* help: no SDL system cursor */
	case 21:	sys = SDL_SYSTEM_CURSOR_N_RESIZE; break;
	case 24:	sys = SDL_SYSTEM_CURSOR_S_RESIZE; break;
	case 25:	sys = SDL_SYSTEM_CURSOR_W_RESIZE; break;
	case 1:		/* default */
	default:	sys = SDL_SYSTEM_CURSOR_DEFAULT; break;
	}
	if(hc->shape < 1 || hc->shape >= 64)
		return;
	sc = shapes[hc->shape];
	if(sc == nil){
		sc = SDL_CreateSystemCursor(sys);
		if(sc == nil)
			return;
		shapes[hc->shape] = sc;
	}
	SDL_SetCursor(sc);
}

/*
 * Libthread-FREE: callable from wlloop or any raw pthread.  Stashes
 * the requested shape atomically and wakes sdlloop with a custom SDL
 * event (same pattern as sdl3_reset_input_state/resetinputpending).
 * The actual cursor swap happens on the graphics thread in
 * drainhostcursor(), where `buttons` is owned and no qlock/rsleep is
 * ever taken (a gfxcall from wlloop deadlocked acme: libthread locks
 * are not pthread-safe).
 */
void
sdl3_host_cursor_shape(int shape)
{
	SDL_Event ev;

	if(shape < 1 || shape >= 64)
		return;
	__atomic_store_n(&pendinghostcursor, shape, __ATOMIC_RELEASE);
	if(hostcursorevent != 0){
		memset(&ev, 0, sizeof ev);
		ev.type = hostcursorevent;
		SDL_PushEvent(&ev);
	}
}

/*
 * Main SDL event loop. Runs on the graphics thread.
 */
static void
sdlloop(void)
{
	SDL_Event ev;
	Sdlwin *w;
	int c, shift;

	debugmouse = getenv("ACME_DEBUG_MOUSE") != nil;
	debugkbd = getenv("ACME_DEBUG_KBD") != nil;


	sdllock();
	for(;;) {
		sdlunlock();
		/*
		 * Use a timed wait, not SDL_WaitEvent, because the custom
		 * cross-thread events posted by the RPC thread (flushevent,
		 * resizeevent, attachevent via SDL_PushEvent) do not reliably
		 * wake a blocked SDL_WaitEvent. Most of the time a real OS
		 * input event follows immediately and rescues the pending
		 * flush (key-up after a keystroke, motion during a drag,
		 * resize events during a resize), so the stale render goes
		 * unnoticed. But a button-2 "Paste" completes on button-up,
		 * the last event of the gesture, so without a poll its render
		 * would not appear until the next mouse movement. Waking every
		 * few ms guarantees queued flushes are presented promptly.
		 */
		if(!SDL_WaitEventTimeout(&ev, 10)) {
			sdllock();
			drainresetinput();
			drainhostcursor();
			continue;
		}
		sdllock();
		drainresetinput();
		drainhostcursor();

		w = nil;
		if(ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED
		|| ev.type == SDL_EVENT_WINDOW_RESIZED
		|| ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED
		|| ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED
		|| ev.type == SDL_EVENT_WINDOW_EXPOSED
		|| ev.type == SDL_EVENT_WINDOW_FOCUS_LOST
		|| ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
			w = findsdlwin(ev.window.windowID);
		} else if(ev.type == SDL_EVENT_KEY_DOWN || ev.type == SDL_EVENT_KEY_UP) {
			w = findsdlwin(ev.key.windowID);
		} else if(ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN
		|| ev.type == SDL_EVENT_MOUSE_BUTTON_UP) {
			w = findsdlwin(ev.button.windowID);
		} else if(ev.type == SDL_EVENT_MOUSE_MOTION) {
			w = findsdlwin(ev.motion.windowID);
		} else if(ev.type == SDL_EVENT_MOUSE_WHEEL) {
			w = findsdlwin(ev.wheel.windowID);
		} else if(ev.type == SDL_EVENT_TEXT_INPUT) {
			w = findsdlwin(ev.text.windowID);
		} else if(ev.type == SDL_EVENT_QUIT) {
			/* same close policy as CLOSE_REQUESTED (see below) */
			;
		}
		if(w == nil)
			w = windows;
		if(w == nil && ev.type != flushevent
		&& ev.type != callevent)
			continue;

		switch(ev.type) {
		case SDL_EVENT_QUIT:
		case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
			/*
			 * Devdraw is a libthread co-tenant of acme, not an
			 * independent process: tearing down from the graphics
			 * thread (threadexitsall) bypassed acme's rowclean()
			 * unsaved-file prompt and foreignshutdown/killprocs.
			 * Ask acme (via its registered hook) to run the
			 * orderly path instead -- acme sends itself a quit
			 * note that walks shutdown()/killprocs().  Falls
			 * back to threadexitsall when acme never registered
			 * (devdraw standalone) -- the supervised-exit
			 * guardian still bounds the teardown.
			 */
			if(_devdraw_close_requested != nil)
				_devdraw_close_requested();
			else
				threadexitsall(nil);
			break;

		case SDL_EVENT_WINDOW_EXPOSED:
			qlock(&drawlk);
			_sdlflush(w, w->screenr);
			qunlock(&drawlk);
			break;

		case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
			cache_scales();
			/* fall through in case pixel size also changed */
		case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
		case SDL_EVENT_WINDOW_RESIZED: {
			Rectangle lr, pr, oldr;

			lr = sdllogrect(w);
			pr = sdlpixrect(w);
			if(!w->fullscreen)
				w->windowrect = lr;	/* logical */
			/* Minimize gives 0x0: keep the last real size so
			 * recreate_texture never sees a 0x0 rect and the
			 * restore path short-circuits on equality. */
			if(Dx(pr) <= 0 || Dy(pr) <= 0)
				break;
			if(debugmouse)
				fprint(2, "acme: RESIZED win=%p logical=(%d,%d)"
					" display=(%d,%d)-(%d,%d) pix=(%d,%d)\n",
					(void*)w, Dx(lr), Dy(lr),
					w->screenrect.min.x, w->screenrect.min.y,
					w->screenrect.max.x, w->screenrect.max.y,
					Dx(pr), Dy(pr));
			if(Dx(pr) != Dx(w->screenr) || Dy(pr) != Dy(w->screenr)) {
				oldr = w->screenr;
				w->screenr = pr;
				if(!sdl_replacescreenimage(w->client))
					w->screenr = oldr;
				else
					cache_scales();
			} else {
				cache_scales();
			}
			break;
		}

		case SDL_EVENT_MOUSE_BUTTON_DOWN: {
			int sb = ev.button.button;
			int b = sdltoplan9buttons(sb);
			if(debugmouse)
				fprint(2, "acme: mouse down which=%ud button=%d x=%d y=%d t=%llud\n",
					(uint)ev.button.which, sb, (int)ev.button.x, (int)ev.button.y,
					(uvlong)ev.button.timestamp);
			if(b == 0 || sb >= Nsdlbut)
				break;
			/*
			 * Drop duplicate presses within Debouncedownns (e.g. ThinkPad
			 * X230 double-delivered middle click: electrical ghosts ride
			 * the same USB frame, well under 10ms).  If sdlbutmap[sb] is
			 * still set long after the prior press, its release was lost:
			 * clear the stale entry instead of wedging the button.
			 */
			if(sdlbutmap[sb] != 0) {
				if(ev.button.timestamp < sdlbutdown[sb] + Debouncedownns) {
					if(debugmouse)
						fprint(2, "acme: mouse down dropped as duplicate"
							" (dt-down=%.2fms)\n",
							(double)(ev.button.timestamp -
								sdlbutdown[sb])/1e6);
					break;
				}
				sdlbutmap[sb] = 0;
				buttons = recalcbuttons();
				__atomic_store_n(&buttonsheld, buttons != 0, __ATOMIC_RELEASE);
				if(buttons == 0)
					kbuttons = 0;
			}
			/*
			 * Bounce window after a release is SHORT: 40ms here silently
			 * swallowed legitimate fast re-taps of the same button (the
			 * press died AND its release then hit sdlbutmap==0, erasing
			 * the entire click).  8ms still covers contact chatter.
			 */
			if(sdlbutup[sb] != 0 && ev.button.timestamp < sdlbutup[sb] + Debounceupns) {
				if(debugmouse)
					fprint(2, "acme: mouse down dropped as bounce"
						" (dt-up=%.2fms)\n",
						(double)(ev.button.timestamp -
							sdlbutup[sb])/1e6);
				break;
			}
			/* Clear any stale modifier bit that SDL already knows is up */
			{
				SDL_Keymod sm = SDL_GetModState();
				if(!(sm & SDL_KMOD_CTRL))
					kstate &= ~KCtrl;
				if(!(sm & SDL_KMOD_ALT))
					kstate &= ~KAlt;
				if(!(sm & SDL_KMOD_SHIFT))
					kstate &= ~KShift;
			}
			/* Ctrl-click = button 2, Alt-click = button 3 (only when Acme owns input) */
			if(b == 1 && __atomic_load_n(&keyintercept, __ATOMIC_ACQUIRE) == nil) {
				if(kstate & KCtrl)
					b = 2;
				else if(kstate & KAlt)
					b = 4;
			}
			altdown = 0;
			gfx_abortcompose(w->client);
			sdlbutmap[sb] = b;
			sdlbutdown[sb] = ev.button.timestamp;
			lastbutdown = ev.button.timestamp;
			buttons = recalcbuttons();
			__atomic_store_n(&buttonsheld, buttons != 0, __ATOMIC_RELEASE);
			if(buttons != 0)
				sdlwin_x11_grab(w);
			sdlmousexlate(w, ev.button.x, ev.button.y, &mousex, &mousey);
			mousems = (uint)(ev.button.timestamp / 1000000);
			shift = 0;
			if(kstate & KShift)
				shift = 5;
			gfx_mousetrack(w->client, mousex, mousey, (buttons|kbuttons)<<shift, mousems);
			break;
		}

		case SDL_EVENT_MOUSE_BUTTON_UP: {
			int sb = ev.button.button;
			if(debugmouse)
				fprint(2, "acme: mouse up   which=%ud button=%d x=%d y=%d t=%llud\n",
					(uint)ev.button.which, sb, (int)ev.button.x, (int)ev.button.y,
					(uvlong)ev.button.timestamp);
			if(sb >= Nsdlbut || sdlbutmap[sb] == 0)
				break;	/* release of a dropped duplicate press */
			sdlbutmap[sb] = 0;
			sdlbutup[sb] = ev.button.timestamp;
			altdown = 0;
			buttons = recalcbuttons();
			if(buttons == 0)
				__atomic_store_n(&lastrelease_ns, SDL_GetTicksNS(), __ATOMIC_RELEASE);
			__atomic_store_n(&buttonsheld, buttons != 0, __ATOMIC_RELEASE);
			/* End chord emulation as soon as all real buttons are released */
			if(buttons == 0){
				kbuttons = 0;
				sdlwin_x11_ungrab(w);
			}
			sdlmousexlate(w, ev.button.x, ev.button.y, &mousex, &mousey);
			mousems = (uint)(ev.button.timestamp / 1000000);
			shift = 0;
			if(kstate & KShift)
				shift = 5;
			gfx_mousetrack(w->client, mousex, mousey, (buttons|kbuttons)<<shift, mousems);
			break;
		}

		case SDL_EVENT_MOUSE_MOTION:
			sdlmousexlate(w, ev.motion.x, ev.motion.y, &mousex, &mousey);
			mousems = (uint)(ev.motion.timestamp / 1000000);
			/* Self-heal if a button-up was lost while the OS reports no buttons held */
			if((buttons || kbuttons) && ev.motion.state == 0){
				if(ev.motion.timestamp >= lastbutdown + Debouncedownns) {
					if(debugmouse)
						fprint(2, "acme: motion self-heal buttons=%d kbuttons=%d x=%d y=%d t=%llud\n",
							buttons, kbuttons, (int)ev.motion.x, (int)ev.motion.y, (uvlong)ev.motion.timestamp);
					memset(sdlbutmap, 0, sizeof sdlbutmap);
					buttons = 0;
					__atomic_store_n(&buttonsheld, 0, __ATOMIC_RELEASE);
					kbuttons = 0;
					sdlwin_x11_ungrab(w);
				}else if(debugmouse){
					fprint(2, "acme: motion state=0 (debounce) buttons=%d kbuttons=%d x=%d y=%d t=%llud\n",
						buttons, kbuttons, (int)ev.motion.x, (int)ev.motion.y, (uvlong)ev.motion.timestamp);
				}
			}
			shift = 0;
			if(kstate & KShift)
				shift = 5;
			gfx_mousetrack(w->client, mousex, mousey, (buttons ? (buttons|kbuttons) : 0)<<shift, mousems);
			break;

		case SDL_EVENT_MOUSE_WHEEL:
			/*
			 * Scroll wheel: button 4 (up) or 5 (down).
			 * Route by the event's own cursor position, not the
			 * cached mousex/mousey: during a move-and-scroll
			 * gesture the last processed motion can still lie in
			 * the window the pointer has just left, and routing
			 * by that stale position scrolled the abandoned
			 * window instead of the one under the cursor.
			 *
			 * FLIPPED direction (natural scrolling) inverts the
			 * sign; fractional touchpad deltas ACCUMULATE into
			 * whole ticks instead of firing one per grain.
			 */
			if(ev.wheel.y != 0 || ev.wheel.x != 0) {
				static float wheelacc;
				float dy = ev.wheel.y;

				if(ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED)
					dy = -dy;
				wheelacc += dy;
				if(wheelacc > 0 && wheelacc < 1.0f)
					break;		/* sub-tick: hold */
				if(wheelacc < 0 && wheelacc > -1.0f)
					break;
				while(wheelacc >= 1.0f || wheelacc <= -1.0f){
					int b = wheelacc > 0 ? 8 : 16;
					int base = buttons ? (buttons|kbuttons) : 0;

					wheelacc -= wheelacc > 0 ? 1.0f : -1.0f;
					shift = 0;
					if(kstate & KShift)
						shift = 5;
					sdlmousexlate(w, ev.wheel.mouse_x, ev.wheel.mouse_y,
						&mousex, &mousey);
					mousems = (uint)(ev.wheel.timestamp / 1000000);
					if(debugmouse)
						fprint(2, "acme: wheel y=%.2f at %.0f,%.0f -> (%d,%d)"
							" b=%d base=%d\n",
							ev.wheel.y, ev.wheel.mouse_x,
							ev.wheel.mouse_y, mousex, mousey,
							b, base);
					gfx_mousetrack(w->client, mousex, mousey, (base|b)<<shift, mousems);
					gfx_mousetrack(w->client, mousex, mousey, base<<shift, mousems);
				}
			}
			break;

		case SDL_EVENT_KEY_DOWN: {
			if(debugkbd)
			    fprint(2, "kbd: DOWN key=%d t=%llud repeat=%d fg=%llud altdown=%d\n",
			        (int)ev.key.key, (uvlong)ev.key.timestamp, ev.key.repeat,
			        (uvlong)focusgainedns, altdown);

			SDL_Keymod mod;
			SdlKeyIntercept ki = __atomic_load_n(&keyintercept, __ATOMIC_ACQUIRE);

			/* Track modifiers ourselves; see the comment on kstate. */
			switch(ev.key.key) {
			case SDLK_LALT:
				kstate |= KLAlt;
				if(ki == nil && !ev.key.repeat
				&& (focusgainedns == 0 || ev.key.timestamp >= focusgainedns + Focusaltns))
					altdown = 1;
				break;
			case SDLK_RALT:
				kstate |= KRAlt;
				if(ki == nil && !ev.key.repeat
				&& (focusgainedns == 0 || ev.key.timestamp >= focusgainedns + Focusaltns))
					altdown = 1;
				break;
			case SDLK_LCTRL:
				kstate |= KLCtrl;
				altdown = 0;
				break;
			case SDLK_RCTRL:
				kstate |= KRCtrl;
				altdown = 0;
				break;
			case SDLK_LSHIFT:
				kstate |= KLShift;
				altdown = 0;
				break;
			case SDLK_RSHIFT:
				kstate |= KRShift;
				altdown = 0;
				break;
			default:
				altdown = 0;
				break;
			}
			mod = kstatetomod();

			/* F11 = fullscreen toggle.  Repeat events are
			 * IGNORED (holding F11 flipped per-repeat), and the
			 * keyintercept takes priority so embedded windows
			 * receive F11 too; the intercept fall-through path
			 * delivers the key-up below. */
			if(ev.key.key == SDLK_F11 && !ev.key.repeat) {
				if(ki == nil){
					int want = !w->fullscreen;

					if(SDL_SetWindowFullscreen(w->win, want))
						w->fullscreen = want;	/* sync on success */
					else
						w->fullscreen =
							(SDL_GetWindowFlags(w->win)
							 & SDL_WINDOW_FULLSCREEN) != 0;
					break;
				}
				/* intercepted: fall through to ki() below */
			}

			if(ki != nil && ki((int)ev.key.scancode, 1, ev.key.repeat ? 1 : 0)) {
				altdown = 0;
				break;
			}

			/* Update modifier-based mouse buttons (skip for navigation keys,
			 * and clear any fake button state from prior Ctrl/Alt press) */
			if(ev.key.key == SDLK_UP || ev.key.key == SDLK_DOWN
			|| ev.key.key == SDLK_LEFT || ev.key.key == SDLK_RIGHT
			|| ev.key.key == SDLK_HOME || ev.key.key == SDLK_END
			|| ev.key.key == SDLK_PAGEUP || ev.key.key == SDLK_PAGEDOWN) {
				if(kbuttons) {
					kbuttons = 0;
					shift = 0;
					if(kstate & KShift)
						shift = 5;
					/* keep << shift consistent with
					 * every other mousetrack site */
					gfx_mousetrack(w->client, mousex, mousey,
						buttons<<shift, mousems);
				}
			} else {
				int oldkb = kbuttons;
				kbuttons = 0;
				if(buttons) {
					if(mod & SDL_KMOD_CTRL)
						kbuttons |= 2;
					if(mod & SDL_KMOD_ALT)
						kbuttons |= 4;
				}
				if(oldkb != kbuttons) {
					altdown = 0;
					shift = 0;
					if(mod & SDL_KMOD_SHIFT)
						shift = 5;
					gfx_mousetrack(w->client, mousex, mousey, (buttons ? (buttons|kbuttons) : 0)<<shift, mousems);
				}
			}

			/* Don't generate characters for pure modifier presses
			 * or when text input will handle it */
			if(ev.key.key == SDLK_LSHIFT || ev.key.key == SDLK_RSHIFT
			|| ev.key.key == SDLK_LCTRL || ev.key.key == SDLK_RCTRL
			|| ev.key.key == SDLK_LALT || ev.key.key == SDLK_RALT
			|| ev.key.key == SDLK_LGUI || ev.key.key == SDLK_RGUI)
				break;

			/* For control sequences and special keys, use our mapping.
			 * For regular text, SDL_EVENT_TEXT_INPUT handles it.
			 * AltGr (LCtrl+RAlt) is NOT a control chord: send its
			 * glyph through TEXT_INPUT by suppressing the ctrl
			 * interpretation when RAlt is in the chord. */
			{
				int altgr = (mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT))
					== (SDL_KMOD_CTRL | SDL_KMOD_ALT);

				if(((mod & SDL_KMOD_CTRL) && !altgr)
				|| ev.key.key > 127
				|| ev.key.key == SDLK_RETURN || ev.key.key == SDLK_KP_ENTER
				|| ev.key.key == SDLK_BACKSPACE || ev.key.key == SDLK_TAB
				|| ev.key.key == SDLK_ESCAPE || ev.key.key == SDLK_DELETE) {
					c = sdltoplan9kbd(ev.key.key, altgr
						? (mod & ~(SDL_KMOD_CTRL|SDL_KMOD_ALT)) : mod);
					if(c >= 0)
						gfx_keystroke(w->client, c);
				}
			}
			break;
		}

		case SDL_EVENT_KEY_UP: {
			SDL_Keymod mod;
			SdlKeyIntercept ki = __atomic_load_n(&keyintercept, __ATOMIC_ACQUIRE);

			switch(ev.key.key) {
			case SDLK_LALT:
				kstate &= ~KLAlt;
				/* Alt release = Kalt if no other key was pressed */
				if(ki == nil && altdown) {
					altdown = 0;
					SDL_PumpEvents();
					if(!SDL_HasEvent(SDL_EVENT_WINDOW_FOCUS_LOST))
						gfx_keystroke(w->client, Kalt);
				}
				break;
			case SDLK_RALT:
				kstate &= ~KRAlt;
				/* Alt release = Kalt if no other key was pressed */
				if(ki == nil && altdown) {
					altdown = 0;
					SDL_PumpEvents();
					if(!SDL_HasEvent(SDL_EVENT_WINDOW_FOCUS_LOST))
						gfx_keystroke(w->client, Kalt);
				}
				break;
			case SDLK_LCTRL:
				kstate &= ~KLCtrl;
				break;
			case SDLK_RCTRL:
				kstate &= ~KRCtrl;
				break;
			case SDLK_LSHIFT:
				kstate &= ~KLShift;
				break;
			case SDLK_RSHIFT:
				kstate &= ~KRShift;
				break;
			}

			/* F11 UP mirrors DOWN: if not intercepted we
			 * already handled the toggle; still honor intercept
			 * first. */
			if(ev.key.key == SDLK_F11 && ki == nil)
				break;
			if(ki != nil && ki((int)ev.key.scancode, 0, 0)) {
				altdown = 0;
				/* Intercept consumed the release (embedded
				 * window's key); chord emulation for THIS
				 * window's modifiers no longer applies --
				 * clear to match DOWN-side behavior. */
				kbuttons = 0;
				break;
			}
			mod = kstatetomod();

			/* Update modifier-based mouse buttons (skip for navigation keys) */
			if(ev.key.key != SDLK_UP && ev.key.key != SDLK_DOWN
			&& ev.key.key != SDLK_LEFT && ev.key.key != SDLK_RIGHT
			&& ev.key.key != SDLK_HOME && ev.key.key != SDLK_END
			&& ev.key.key != SDLK_PAGEUP && ev.key.key != SDLK_PAGEDOWN) {
				int oldkb = kbuttons;
				kbuttons = 0;
				if(buttons) {
					if(mod & SDL_KMOD_CTRL)
						kbuttons |= 2;
					if(mod & SDL_KMOD_ALT)
						kbuttons |= 4;
				}
				if(oldkb != kbuttons) {
					shift = 0;
					if(mod & SDL_KMOD_SHIFT)
						shift = 5;
					gfx_mousetrack(w->client, mousex, mousey, (buttons ? (buttons|kbuttons) : 0)<<shift, mousems);
				}
			}
			break;
		}

		case SDL_EVENT_TEXT_INPUT: {
			/*
			 * SDL_EVENT_TEXT_INPUT provides proper Unicode text
			 * including dead key composition, IME, etc.
			 * We use this for regular text and our key handler
			 * above for control sequences and special keys.
			 */
			char *p;
			Rune r;

			if(__atomic_load_n(&keyintercept, __ATOMIC_ACQUIRE) != nil)
				break;

			/* Skip if ctrl is held — our key handler deals with
			 * that.  EXCEPTION: AltGr synthesizes LCtrl+RAlt;
			  * the incoming character IS the AltGr glyph
			 * (@, €, \, {, } …), not a control sequence, so
			 * ctrl from AltGr must not discard it. */
			if((kstate & KCtrl) && !(kstate & KRAlt))
				break;

			altdown = 0;
			for(p = (char*)ev.text.text; *p; ) {
				p += chartorune(&r, p);
				if(r != Runeerror && r != 0)
					gfx_keystroke(w->client, r);
			}
			break;
		}

		case SDL_EVENT_WINDOW_FOCUS_GAINED:
			if(debugkbd)
				fprint(2, "kbd: FOCUS_GAINED t=%llud\n", (uvlong)ev.window.timestamp);
			focusgainedns = ev.window.timestamp;
			kstate = 0;
			/* If a FOCUS_LOST was swallowed (Alt-tab storm), any
			 * chord-emulation button state and real buttons from
			 * the old session must DROP now -- acme thinks they
			 * are still held otherwise. */
			kbuttons = 0;
			if(buttons){
				memset(sdlbutmap, 0, sizeof sdlbutmap);
				buttons = 0;
				__atomic_store_n(&buttonsheld, 0, __ATOMIC_RELEASE);
				gfx_mousetrack(w->client, mousex, mousey, 0, mousems);
			}
			sdlwin_x11_ungrab(w);
			altdown = 0;
			gfx_abortcompose(w->client);
			break;

		case SDL_EVENT_WINDOW_FOCUS_LOST:
			/*
			 * Clear modifier state on focus loss so we don't
			 * get stuck keys (e.g. Alt-Tab).  Key-ups for keys
			 * held when the focus left are delivered elsewhere.
			 */
			if(debugkbd)
				fprint(2, "kbd: FOCUS_LOST t=%llud\n", (uvlong)ev.window.timestamp);
			kstate = 0;
			{
				SdlKeyIntercept ki = __atomic_load_n(&keyintercept, __ATOMIC_ACQUIRE);
				if(ki != nil)
					ki(0, -1, 0);
			}
			kbuttons = 0;
			altdown = 0;
			gfx_abortcompose(w->client);
			/*
			 * A button held when the focus left may never see
			 * its release; drop it so acme does not think a
			 * drag is still in progress and the next click is
			 * not discarded as a duplicate press.
			 */
			if(buttons){
				memset(sdlbutmap, 0, sizeof sdlbutmap);
				buttons = 0;
				__atomic_store_n(&buttonsheld, 0, __ATOMIC_RELEASE);
				gfx_mousetrack(w->client, mousex, mousey, 0, mousems);
			}
			sdlwin_x11_ungrab(w);
			break;

		default:
			/*
			 * Handle custom events from RPC thread.
			 */
			if(ev.type == flushevent) {
				Rectangle fr;
				Client *fc;
				Sdlwin *fw;

				qlock(&flushlk);
				fr = flushr;
				fc = flushclient;
				flushr = Rect(0, 0, 0, 0);
				qunlock(&flushlk);

				if(fc != nil) {
					fw = (Sdlwin*)fc->view;
					/*
					 * _sdlflush reads the screen memimage,
					 * which drawlk protects: the RPC thread
					 * may be mid-way through a batch of draw
					 * ops into it.  Serialize the upload
					 * against op execution, like the macOS
					 * backend does for its display refresh;
					 * otherwise the present can capture a
					 * frame between a window's background
					 * clear and its text redraw, and the
					 * line being edited blinks out while
					 * typing.
					 */
					qlock(&drawlk);
					_sdlflush(fw, fr);
					qunlock(&drawlk);
				}
			} else if(ev.type == hostcursorevent) {
				drainhostcursor();
			} else if(ev.type == callevent) {
				Gfxcall *gc;

				gc = ev.user.data1;
				gc->fn(gc->arg);
				qlock(&calllk);
				gc->done = 1;
				rwakeup(&gc->r);
				qunlock(&calllk);
			}
			break;
		}
	}
}

/*
 * Install a no-op X11 error handler so GLX/X protocol failures don't
 * terminate the program. Xlib's default handler calls exit() on
 * unhandled protocol errors, which on systems with broken hardware
 * OpenGL kills acme before SDL's renderer fallback can take over.
 *
 * Done via dlsym so we don't pull in a compile-time X11 dependency:
 * if libX11 isn't loaded (Wayland-only, macOS, Windows), there's no
 * Xlib error path to worry about and we silently skip.
 */
#if !defined(_WIN32) || defined(__CYGWIN__)
static int
ignore_x_error(void *display, void *event)
{
	USED(display);
	USED(event);
	/* foreign-x11 races reparent/focus against dying embeds and
	 * EXPECTS BadWindow/BadMatch to vanish; a proper XEvent-code
	 * filter needs the true XErrorEvent layout, which we cannot
	 * include without pulling Xlib headers here.  Keeping the
	 * swallow-all handler documented as-is (the louder alternative
	 * died on raced reparent at every embed close). */
	return 0;
}

static void
install_x_error_handler(void)
{
	void *handle;
	int (*setHandler)(int (*)(void *, void *));

	handle = dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
	if(handle == nil)
		return;
	setHandler = (int (*)(int (*)(void *, void *)))dlsym(handle, "XSetErrorHandler");
	if(setHandler != nil)
		setHandler(ignore_x_error);
	/* NOLOAD does not increment the refcount when the library is
	 * already loaded; balance nothing.  (Calling dlclose would drop
	 * the process's only other reference if SDL hadn't linked it.) */
}
#else
static void
install_x_error_handler(void)
{
}
#endif

void
gfx_main(void)
{
	/*
	 * Silence libdecor "failed to load plugin" warnings during
	 * SDL_Init.  libdecor and GTK print through the stdio stderr
	 * stream, so swap the stream rather than redirect fd 2:
	 * threadmain runs concurrently on another thread and its
	 * fprint(2, ...) messages must keep reaching the real stderr.
	 * (Not on Windows: no /dev/null, and stderr is not assignable.)
	 */
#if !defined(_WIN32) || defined(__CYGWIN__)
	FILE *realstderr, *nullf;

	realstderr = stderr;
	nullf = fopen("/dev/null", "w");
	if(nullf != nil)
		stderr = nullf;
#endif
	/* xdg_toplevel.app_id: icon themes/desktop files match "acme" */
	SDL_SetHint(SDL_HINT_APP_ID, "acme");
	if(!SDL_Init(SDL_INIT_VIDEO)){
#if !defined(_WIN32) || defined(__CYGWIN__)
		if(nullf != nil){
			stderr = realstderr;	/* make sysfatal visible */
			fclose(nullf);
		}
#endif
		sysfatal("SDL_Init: %s", SDL_GetError());
	}
#if !defined(_WIN32) || defined(__CYGWIN__)
	if(nullf != nil){
		stderr = realstderr;
		fclose(nullf);
	}
#endif

	install_x_error_handler();
#ifdef HAVE_X11
	{
		const char *drv = SDL_GetCurrentVideoDriver();

		if(drv != nil && strcmp(drv, "x11") == 0){
			/* Drive pointer drag grabs explicitly via XIGrabDevice /
			 * XGrabPointer instead of SDL3's automatic button capture. */
			if(SDL_GetHint(SDL_HINT_MOUSE_AUTO_CAPTURE) == nil)
				SDL_SetHint(SDL_HINT_MOUSE_AUTO_CAPTURE, "0");
			SDL_SetX11EventHook(sdl3_x11_event_hook, nil);
		}
	}
#endif

	flushevent = SDL_RegisterEvents(3);
	if(flushevent == 0)
		sysfatal("SDL_RegisterEvents failed");
	callevent = flushevent + 1;
	hostcursorevent = flushevent + 2;

	gfx_started();
	sdlloop();

	SDL_Quit();
	sysfatal("sdl event loop exited");
}

/*
 * Install the platform-main-loop hook so libthread runs gfx_main on
 * the OS main thread. macOS Cocoa requires this; on Linux/Windows it
 * matches SDL's recommendation and avoids subtle bugs.
 *
 * The constructor runs before main(), so the hook is in place by the
 * time libthread's main() consults it.
 */
extern void (*_threadmainloop)(void *);

static void
gfx_main_threadfn(void *v)
{
	USED(v);
	gfx_main();
}

__attribute__((constructor))
static void
install_gfx_mainloop_hook(void)
{
	_threadmainloop = gfx_main_threadfn;
}

/*
 * Internal flush — must be called with sdllk held, and with drawlk
 * held: it reads the screen memimage, which drawlk protects.
 */
static void
_sdlflush(Sdlwin *w, Rectangle r)
{
	Memimage *img;
	SDL_Rect sr;

	if(r.min.x >= r.max.x || r.min.y >= r.max.y)
		return;

	img = w->screenimage;
	if(img == nil || w->texture == nil)
		return;

	/*
	 * r may have been computed against a larger screen image before
	 * a shrink-resize replaced it; clip so the texture update below
	 * can't read past the (now smaller) memimage allocation.
	 */
	if(!rectclip(&r, img->r))
		return;

	/*
	 * Upload the dirty region of the memimage to the SDL texture.
	 * The memimage data is in XRGB32 format which matches SDL_PIXELFORMAT_XRGB8888.
	 */
	sr.x = r.min.x;
	sr.y = r.min.y;
	sr.w = Dx(r);
	sr.h = Dy(r);

	{
		uchar *base;
		int stride;

		stride = img->width * sizeof(u32int);
		base = img->data->bdata + r.min.y * stride + r.min.x * 4;
		SDL_UpdateTexture(w->texture, &sr, base, stride);
	}

	SDL_RenderTexture(w->renderer, w->texture, nil, nil);
	SDL_RenderPresent(w->renderer);
}

/*
 * rpc_flush is called from the RPC thread but SDL rendering
 * must happen on the graphics thread. Post a custom event
 * to wake the graphics thread, which does the actual rendering.
 */
void
rpc_flush(Client *client, Rectangle r)
{
	SDL_Event ev;

	qlock(&flushlk);
	if(flushclient == client && Dx(flushr) > 0 && Dy(flushr) > 0)
		combinerect(&flushr, r);
	else {
		flushr = r;
		flushclient = client;
	}
	qunlock(&flushlk);

	memset(&ev, 0, sizeof ev);
	ev.type = flushevent;
	SDL_PushEvent(&ev);
}

/*
 * rpc_resizeimg is called from the RPC thread but must create
 * textures on the graphics thread. Dispatch and wait.
 */
static void
resizeimgcall(void *v)
{
	Client **pc = v;

	sdl_replacescreenimage(*pc);
}

void
rpc_resizeimg(Client *client)
{
	Client *pc = client;

	gfxcall(resizeimgcall, &pc);
}

/*
 * Run fn(arg) on the graphics thread and wait for it to finish.
 * The RPCs below touch windows, the cursor, or the clipboard, which
 * must happen there: on macOS, AppKit traps (SIGTRAP) on some of
 * these calls from any other thread.  fn runs with sdllk held, so it
 * must not call sdllock.  The caller must not be the graphics thread
 * and must not hold a lock the graphics thread takes (eventlk, drawlk).
 */
static void
gfxcall(void (*fn)(void*), void *arg)
{
	Gfxcall gc;
	SDL_Event ev;

	memset(&gc, 0, sizeof gc);
	gc.fn = fn;
	gc.arg = arg;
	gc.r.l = &calllk;

	memset(&ev, 0, sizeof ev);
	ev.type = callevent;
	ev.user.data1 = &gc;

	/* hold calllk across the push so the wakeup can't precede the sleep */
	qlock(&calllk);
	if(!SDL_PushEvent(&ev))
		fprint(2, "sdl3: SDL_PushEvent failed: %s\n", SDL_GetError());
	else
		while(!gc.done)
			rsleep(&gc.r);
	qunlock(&calllk);
}

typedef struct Wincall Wincall;
struct Wincall
{
	Sdlwin *w;
	char *label;
	Rectangle r;
	Point p;
};

static void
setlabelcall(void *v)
{
	Wincall *a = v;

	SDL_SetWindowTitle(a->w->win, a->label ? a->label : "devdraw");
}

void
rpc_setlabel(Client *client, char *label)
{
	Wincall a;

	a.w = (Sdlwin*)client->view;
	a.label = label;
	gfxcall(setlabelcall, &a);
}

static void
topwincall(void *v)
{
	Wincall *a = v;

	SDL_RaiseWindow(a->w->win);
}

void
rpc_topwin(Client *client)
{
	Wincall a;

	a.w = (Sdlwin*)client->view;
	gfxcall(topwincall, &a);
}

static void
resizewindowcall(void *v)
{
	Wincall *a = v;
	int lw, lh, pw, ph;

	/* a->r is in client (device) pixels; the SDL window is logical. */
	lw = lh = pw = ph = 0;
	SDL_GetWindowSize(a->w->win, &lw, &lh);
	SDL_GetWindowSizeInPixels(a->w->win, &pw, &ph);
	if(lw > 0 && pw > 0 && lh > 0 && ph > 0){
		int nlw = (int)((double)Dx(a->r) * lw / pw + 0.5);
		int nlh = (int)((double)Dy(a->r) * lh / ph + 0.5);
		if(nlw < 1)
			nlw = 1;
		if(nlh < 1)
			nlh = 1;
		SDL_SetWindowSize(a->w->win, nlw, nlh);
	}else
		SDL_SetWindowSize(a->w->win, Dx(a->r), Dy(a->r));
}

void
rpc_resizewindow(Client *client, Rectangle r)
{
	Wincall a;

	a.w = (Sdlwin*)client->view;
	a.r = r;
	gfxcall(resizewindowcall, &a);
}

static void
setmousecall(void *v)
{
	Wincall *a = v;
	int lw, lh, pw, ph;
	float fx, fy;

	/* a->p is in client (device) pixels; warp in logical units. */
	fx = (float)a->p.x;
	fy = (float)a->p.y;
	lw = lh = pw = ph = 0;
	SDL_GetWindowSize(a->w->win, &lw, &lh);
	SDL_GetWindowSizeInPixels(a->w->win, &pw, &ph);
	if(pw > 0)
		fx = (float)((double)a->p.x * lw / pw);
	if(ph > 0)
		fy = (float)((double)a->p.y * lh / ph);
	SDL_WarpMouseInWindow(a->w->win, fx, fy);
}

void
rpc_setmouse(Client *client, Point p)
{
	Wincall a;

	a.w = (Sdlwin*)client->view;
	a.p = p;
	gfxcall(setmousecall, &a);
}

static void
setcursorcall(void *v)
{
	Cursor *c = v;
	static SDL_Cursor *lastcur;
	SDL_Cursor *sc;
	SDL_Surface *surface;
	uchar src[2*16], mask[2*16];
	int i, x, y;

	if(c == nil) {
		SDL_SetCursor(SDL_GetDefaultCursor());
		if(lastcur != nil){
			SDL_DestroyCursor(lastcur);
			lastcur = nil;
		}
		sdlwin_x11_set_cursor(windows, nil, nil, 0, 0);
		return;
	}

	/*
	 * Convert Plan 9 cursor format to ARGB surface.
	 * Plan 9 cursor: 16x16, two bit planes (set and clr).
	 * set=1: black pixel
	 * clr=1: white pixel
	 * both 0: transparent
	 */
	for(i = 0; i < 2*16; i++) {
		src[i] = c->set[i];
		mask[i] = c->set[i] | c->clr[i];
	}

	surface = SDL_CreateSurface(16, 16, SDL_PIXELFORMAT_ARGB8888);
	if(surface == nil)
		return;

	for(y = 0; y < 16; y++) {
		u32int *row = (u32int*)((uchar*)surface->pixels + (size_t)y*surface->pitch);

		for(x = 0; x < 16; x++) {
			int byteoff = y*2 + x/8;
			int bit = 0x80 >> (x % 8);
			if(src[byteoff] & bit)
				row[x] = 0xFF000000;	/* black */
			else if(mask[byteoff] & bit)
				row[x] = 0xFFFFFFFF;	/* white */
			else
				row[x] = 0x00000000;	/* transparent */
		}
	}

	sc = SDL_CreateColorCursor(surface, -c->offset.x, -c->offset.y);
	SDL_DestroySurface(surface);
	if(sc != nil){
		SDL_SetCursor(sc);
		if(lastcur != nil)
			SDL_DestroyCursor(lastcur);
		lastcur = sc;
	}
	sdlwin_x11_set_cursor(windows, c->set, c->clr, -c->offset.x, -c->offset.y);
}

void
rpc_setcursor(Client *client, Cursor *c, Cursor2 *c2)
{
	USED(client);
	USED(c2);
	gfxcall(setcursorcall, c);
}

void
rpc_bouncemouse(Client *client, Mouse m)
{
	USED(client);
	USED(m);
	/* No equivalent in SDL — this is for rio/9wm integration only. */
}

/*
 * Clipboard support.
 * SDL3 provides simple text clipboard which covers the CLIPBOARD selection.
 * PRIMARY selection (middle-click paste) is not supported by SDL3.
 */
static char *clipbuf;	/* graphics thread only */

static void
getsnarfcall(void *v)
{
	char **ret = v;
	char *s;

	*ret = nil;
	s = SDL_GetClipboardText();
	if(s != nil) {
		if(s[0])
			*ret = strdup(s);
		SDL_free(s);
	}
	/* Stale fallback REMOVED: another app clearing the clipboard must
	 * yield an empty snarf, not resurrect our last copy. */
}

char*
rpc_getsnarf(void)
{
	char *ret;

	ret = nil;
	gfxcall(getsnarfcall, &ret);
	return ret;
}

static void
putsnarfcall(void *v)
{
	char *data = v;

	free(clipbuf);
	clipbuf = strdup(data ? data : "");	/* nil guard */
	if(data != nil)
		SDL_SetClipboardText(data);
}

void
rpc_putsnarf(char *data)
{
	gfxcall(putsnarfcall, data);
}

void
rpc_shutdown(void)
{
}

/*
 * No draw lock needed for the RPC thread's drawing — all drawing is
 * in software memdraw.  The reverse direction matters: reads of the
 * memimage for display (_sdlflush) take drawlk, as the macOS backend
 * does in its display refresh.
 */
void
rpc_gfxdrawlock(void)
{
}

void
rpc_gfxdrawunlock(void)
{
}

typedef struct NativeWinInfo NativeWinInfo;
struct NativeWinInfo
{
	char	driver[32];
	uvlong	x11_window;
	void	*wl_display;
	void	*wl_surface;
	double	scalex;
	double	scaley;
	int	ok;
};

static void
getnativeinfocall(void *v)
{
	NativeWinInfo *info = v;
	Sdlwin *w;
	const char *drv;
	SDL_PropertiesID props;
	int lw, lh, pw, ph;

	memset(info, 0, sizeof *info);
	info->scalex = 1.0;
	info->scaley = 1.0;
	w = windows;
	if(w == nil || w->win == nil)
		return;
	drv = SDL_GetCurrentVideoDriver();
	if(drv != nil)
		strecpy(info->driver, info->driver + sizeof info->driver, (char*)drv);
	props = SDL_GetWindowProperties(w->win);
	if(props != 0){
		info->x11_window = (uvlong)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
		info->wl_display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nil);
		info->wl_surface = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nil);
#ifdef _WIN32
		/* Expose the Win32 HWND through the x11win out-parameter so
		 * the foreign backend can reparent into it.  scalex/scaley
		 * are filled below from the same pixel-density calculation
		 * the X11 branch uses. */
		if(drv != nil && strcmp(drv, "windows") == 0){
			void *hwnd = SDL_GetPointerProperty(props,
				SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
			if(hwnd == NULL)
				return;
			info->x11_window = (uvlong)(uintptr_t)hwnd;
		}
#endif
	}
	lw = lh = pw = ph = 0;
	SDL_GetWindowSize(w->win, &lw, &lh);
	SDL_GetWindowSizeInPixels(w->win, &pw, &ph);
	if(lw > 0 && pw > 0)
		info->scalex = (double)pw / (double)lw;
	if(lh > 0 && ph > 0)
		info->scaley = (double)ph / (double)lh;
	info->ok = 1;
}

int
sdl3_get_native_window(char *driver, int drvsz, unsigned long long *x11win,
	void **wldpy, void **wlsurf, double *scalex, double *scaley)
{
	NativeWinInfo info;

	gfxcall(getnativeinfocall, &info);
	if(!info.ok)
		return -1;
	if(driver != nil && drvsz > 0)
		strecpy(driver, driver + drvsz, info.driver);
	if(x11win != nil)
		*x11win = (unsigned long long)info.x11_window;
	if(wldpy != nil)
		*wldpy = info.wl_display;
	if(wlsurf != nil)
		*wlsurf = info.wl_surface;
	if(scalex != nil)
		*scalex = info.scalex;
	if(scaley != nil)
		*scaley = info.scaley;
	return 0;
}

/*
 * Factors converting client-space lengths (device pixels — what the
 * draw client sees as the screen) to SDL logical window units.  The
 * screen image lives in device pixels, but embedder backends position
 * native overlays in logical units, so rectangle boundaries taken
 * from window body frames must be scaled by these factors before
 * use.
 */
/*
 * Cached logical->pixel scales, MAINTAINED ON THE GRAPHICS THREAD
 * (sdlattach and WINDOW_RESIZED / PIXEL_SIZE_CHANGED / DISPLAY_SCALE_CHANGED)
 * so this accessor needs no gfxcall: it is called from Acme's libthread
 * contexts today and from wlloop in principle -- both would deadlock or
 * hazard inside gfxcall's qlock/rsleep.  Each double's raw 64-bit IEEE-754
 * bit pattern is stored/loaded atomically via memcpy.
 */
typedef char _sdl3_scale_bits_size_check[sizeof(uvlong) == sizeof(double) ? 1 : -1];
static uvlong cached_scalex_bits;
static uvlong cached_scaley_bits;

static void
cache_scales(void)
{
	NativeWinInfo info;
	double px, py;
	uvlong bx, by;

	memset(&info, 0, sizeof info);
	info.scalex = info.scaley = 1.0;
	getnativeinfocall(&info);
	px = info.scalex > 0 ? info.scalex : 1.0;
	py = info.scaley > 0 ? info.scaley : 1.0;
	memcpy(&bx, &px, sizeof bx);
	memcpy(&by, &py, sizeof by);
	__atomic_store_n(&cached_scalex_bits, bx, __ATOMIC_RELEASE);
	__atomic_store_n(&cached_scaley_bits, by, __ATOMIC_RELEASE);
}

void
sdl3_clientscale(double *sx, double *sy)
{
	uvlong bx, by;
	double d;

	if(sx != nil)
		*sx = 1.0;
	if(sy != nil)
		*sy = 1.0;
	bx = __atomic_load_n(&cached_scalex_bits, __ATOMIC_ACQUIRE);
	by = __atomic_load_n(&cached_scaley_bits, __ATOMIC_ACQUIRE);
	if(bx != 0 && sx != nil){
		memcpy(&d, &bx, sizeof d);
		if(d > 0)
			*sx = 1.0 / d;
	}
	if(by != 0 && sy != nil){
		memcpy(&d, &by, sizeof d);
		if(d > 0)
			*sy = 1.0 / d;
	}
}
