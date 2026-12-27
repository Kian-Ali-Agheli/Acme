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
 * sdl3-screen.c does not call malloc/free directly anyway — Plan 9
 * code uses smprint/emalloc/free from libc.h, which are not affected
 * by the plain libc names being undefined within this translation
 * unit (libc.h has already been preprocessed).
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

void
sdl3_reset_input_state(void)
{
	__atomic_store_n(&resetinputpending, 1, __ATOMIC_RELEASE);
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
static Uint32 resizeevent;	/* custom SDL event for cross-thread resize */
static Uint32 attachevent;	/* custom SDL event for cross-thread attach */
static Uint32 callevent;	/* custom SDL event for gfxcall */
static QLock flushlk;
static Rectangle flushr;	/* pending flush rectangle */
static Client *flushclient;	/* client for pending flush */
static Client *resizeclient;	/* client for pending resize */
static QLock resizelk;
static Rendez resizewait;	/* signaled when resize completes */
static int resizedone;
static Client *attachclient;	/* client for pending attach */
static char *attachlabel;
static char *attachwinsize;
static Memimage *attachresult;
static QLock attachlk;
static Rendez attachwait;	/* signaled when attach completes */
static int attachdone;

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
static void	_sdlflush(Sdlwin*, Rectangle);
static void	rpc_resizeimg(Client*);
static void	rpc_resizewindow(Client*, Rectangle);
static void	rpc_setcursor(Client*, Cursor*, Cursor2*);
static void	rpc_setlabel(Client*, char*);
static void	rpc_setmouse(Client*, Point);
static void	rpc_topwin(Client*);
static void	rpc_bouncemouse(Client*, Mouse);
static void	rpc_flush(Client*, Rectangle);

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
	if(lw > 0 && pw > 0)
		*ox = (int)(fx * pw / lw + 0.5f);
	else
		*ox = (int)fx;
	if(lh > 0 && ph > 0)
		*oy = (int)(fy * ph / lh + 0.5f);
	else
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
		SDL_WINDOW_RESIZABLE);
	if(w->win == nil)
		sysfatal("SDL_CreateWindow: %s", SDL_GetError());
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
		if(ww > 0 && wh > 0 && pw > 0 && ph > 0
		&& (pw*100 > ww*105 || ph*100 > wh*105)
		&& (pw*100 < ww*195 && ph*100 < wh*195)){
			int nlw = (int)((double)Dx(r) * ww / pw + 0.5);
			int nlh = (int)((double)Dy(r) * wh / ph + 0.5);
			if(nlw > 0 && nlh > 0){
				SDL_SetWindowSize(w->win, nlw, nlh);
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
			client->displaydpi = 100;
	}

	w->screenimage = allocmemimage(w->screenr, XRGB32);
	if(w->screenimage == nil)
		sysfatal("allocmemimage: %r");
	client->mouserect = w->screenr;

	recreate_texture(w);
	SDL_StartTextInput(w->win);

	return w->screenimage;
}

/*
 * rpc_attach is called on the RPC thread, but SDL requires
 * window and renderer creation on the graphics thread (the
 * thread that called SDL_Init owns the GPU context).
 * Dispatch to the graphics thread and wait, like rpc_resizeimg.
 */
Memimage*
rpc_attach(Client *client, char *label, char *winsize)
{
	SDL_Event ev;
	Memimage *m;

	qlock(&attachlk);
	attachclient = client;
	attachlabel = label;
	attachwinsize = winsize;
	attachresult = nil;
	attachdone = 0;

	memset(&ev, 0, sizeof ev);
	ev.type = attachevent;
	SDL_PushEvent(&ev);

	while(!attachdone)
		rsleep(&attachwait);
	m = attachresult;
	qunlock(&attachlk);
	return m;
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
		/* Ctrl+A: select all. Sent as Kcmd+'a' so it stays distinct
		 * from Ctrl+Left, which still produces 0x01 (beginning of line). */
		if(k == SDLK_A && (mod & SDL_KMOD_CTRL))
			return Kcmd+'a';
		if(mod & SDL_KMOD_SHIFT)
			c = c - 'a' + 'A';
		if(mod & SDL_KMOD_CTRL)
			c &= 0x9f;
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

	case SDLK_KP_0:	return '0';
	case SDLK_KP_1:	return '1';
	case SDLK_KP_2:	return '2';
	case SDLK_KP_3:	return '3';
	case SDLK_KP_4:	return '4';
	case SDLK_KP_5:	return '5';
	case SDLK_KP_6:	return '6';
	case SDLK_KP_7:	return '7';
	case SDLK_KP_8:	return '8';
	case SDLK_KP_9:	return '9';
	case SDLK_KP_DIVIDE:	return '/';
	case SDLK_KP_MULTIPLY:	return '*';
	case SDLK_KP_MINUS:	return '-';
	case SDLK_KP_PLUS:	return '+';
	case SDLK_KP_PERIOD:	return '.';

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

	/* Printable ASCII (space, numbers, punctuation) */
	if(k >= 0x20 && k < 0x7f) {
		int c = (int)k;
		if(mod & SDL_KMOD_CTRL)
			c &= 0x9f;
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
		kbuttons = 0;
		if(windows != nil)
			gfx_mousetrack(windows->client, mousex, mousey, 0, mousems);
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
			continue;
		}
		sdllock();
		drainresetinput();

		w = nil;
		if(ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED
		|| ev.type == SDL_EVENT_WINDOW_RESIZED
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
			threadexitsall(nil);
		}
		if(w == nil)
			w = windows;
		if(w == nil && ev.type != flushevent
		&& ev.type != resizeevent && ev.type != attachevent
		&& ev.type != callevent)
			continue;

		switch(ev.type) {
		case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
			threadexitsall(nil);
			break;

		case SDL_EVENT_WINDOW_EXPOSED:
			qlock(&drawlk);
			_sdlflush(w, w->screenr);
			qunlock(&drawlk);
			break;

		case SDL_EVENT_WINDOW_RESIZED: {
			Rectangle lr, pr;

			lr = sdllogrect(w);
			pr = sdlpixrect(w);
			if(!w->fullscreen)
				w->windowrect = lr;	/* logical */
			if(Dx(pr) != Dx(w->screenr) || Dy(pr) != Dy(w->screenr)) {
				w->screenr = pr;
				sdl_replacescreenimage(w->client);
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
			/* End chord emulation as soon as all real buttons are released */
			if(buttons == 0)
				kbuttons = 0;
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
			if((buttons || kbuttons) && ev.motion.state == 0
			&& ev.motion.timestamp >= lastbutdown + Debouncedownns) {
				memset(sdlbutmap, 0, sizeof sdlbutmap);
				buttons = 0;
				kbuttons = 0;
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
			 */
			if(ev.wheel.y != 0) {
				int b = ev.wheel.y > 0 ? 8 : 16;
				int base = buttons ? (buttons|kbuttons) : 0;
				shift = 0;
				if(kstate & KShift)
					shift = 5;
				sdlmousexlate(w, ev.wheel.mouse_x, ev.wheel.mouse_y,
					&mousex, &mousey);
				mousems = (uint)(ev.wheel.timestamp / 1000000);
				if(debugmouse)
					fprint(2, "acme: wheel y=%.0f at %.0f,%.0f -> (%d,%d)"
						" b=%d base=%d\n",
						ev.wheel.y, ev.wheel.mouse_x,
						ev.wheel.mouse_y, mousex, mousey,
						b, base);
				gfx_mousetrack(w->client, mousex, mousey, (base|b)<<shift, mousems);
				gfx_mousetrack(w->client, mousex, mousey, base<<shift, mousems);
			}
			break;

		case SDL_EVENT_KEY_DOWN: {
			if(debugkbd)
			    fprint(2, "kbd: ALT_DOWN t=%llud repeat=%d fg=%llud altdown=%d\n",
			        (uvlong)ev.key.timestamp, ev.key.repeat, (uvlong)focusgainedns, altdown);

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

			/* F11 = fullscreen toggle */
			if(ev.key.key == SDLK_F11) {
				w->fullscreen = !w->fullscreen;
				SDL_SetWindowFullscreen(w->win, w->fullscreen);
				break;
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
					gfx_mousetrack(w->client, mousex, mousey, buttons, mousems);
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
			 * For regular text, SDL_EVENT_TEXT_INPUT handles it. */
			if((mod & SDL_KMOD_CTRL) || ev.key.key > 127
			|| ev.key.key == SDLK_RETURN || ev.key.key == SDLK_KP_ENTER
			|| ev.key.key == SDLK_BACKSPACE || ev.key.key == SDLK_TAB
			|| ev.key.key == SDLK_ESCAPE || ev.key.key == SDLK_DELETE) {
				c = sdltoplan9kbd(ev.key.key, mod);
				if(c >= 0)
					gfx_keystroke(w->client, c);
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

			if(ki != nil && ki((int)ev.key.scancode, 0, 0)) {
				altdown = 0;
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

			/* Skip if ctrl is held — our key handler deals with that */
			if(kstate & KCtrl)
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
			kbuttons = 0;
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
				gfx_mousetrack(w->client, mousex, mousey, 0, mousems);
			}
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
			} else if(ev.type == resizeevent) {
				qlock(&resizelk);
				if(resizeclient != nil)
					sdl_replacescreenimage(resizeclient);
				resizedone = 1;
				rwakeup(&resizewait);
				qunlock(&resizelk);
			} else if(ev.type == attachevent) {
				qlock(&attachlk);
				if(attachclient != nil)
					attachresult = sdlattach(attachclient, attachlabel, attachwinsize);
				attachdone = 1;
				rwakeup(&attachwait);
				qunlock(&attachlk);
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
	return 0;
}

static void
install_x_error_handler(void)
{
	void *handle;
	void *(*setHandler)(int (*)(void *, void *));

	handle = dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
	if(handle == nil)
		return;
	setHandler = (void *(*)(int (*)(void *, void *)))dlsym(handle, "XSetErrorHandler");
	if(setHandler != nil)
		setHandler(ignore_x_error);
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
	if(!SDL_Init(SDL_INIT_VIDEO))		sysfatal("SDL_Init: %s", SDL_GetError());
#if !defined(_WIN32) || defined(__CYGWIN__)
	if(nullf != nil){
		stderr = realstderr;
		fclose(nullf);
	}
#endif

	install_x_error_handler();

	flushevent = SDL_RegisterEvents(4);
	if(flushevent == 0)
		sysfatal("SDL_RegisterEvents failed");
	resizeevent = flushevent + 1;
	attachevent = flushevent + 2;
	callevent = flushevent + 3;
	resizewait.l = &resizelk;
	attachwait.l = &attachlk;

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
	if(flushr.min.x >= flushr.max.x)
		flushr = r;
	else
		combinerect(&flushr, r);
	flushclient = client;
	qunlock(&flushlk);

	memset(&ev, 0, sizeof ev);
	ev.type = flushevent;
	SDL_PushEvent(&ev);
}

/*
 * rpc_resizeimg is called from the RPC thread but must create
 * textures on the graphics thread. Dispatch and wait.
 */
void
rpc_resizeimg(Client *client)
{
	SDL_Event ev;

	qlock(&resizelk);
	resizeclient = client;
	resizedone = 0;

	memset(&ev, 0, sizeof ev);
	ev.type = resizeevent;
	SDL_PushEvent(&ev);

	while(!resizedone)
		rsleep(&resizewait);
	qunlock(&resizelk);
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
	u32int *pixels;

	if(c == nil) {
		SDL_SetCursor(SDL_GetDefaultCursor());
		if(lastcur != nil){
			SDL_DestroyCursor(lastcur);
			lastcur = nil;
		}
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
	pixels = (u32int*)surface->pixels;

	for(y = 0; y < 16; y++) {
		for(x = 0; x < 16; x++) {
			int byteoff = y*2 + x/8;
			int bit = 0x80 >> (x % 8);
			if(src[byteoff] & bit)
				pixels[y*16+x] = 0xFF000000;	/* black */
			else if(mask[byteoff] & bit)
				pixels[y*16+x] = 0xFFFFFFFF;	/* white */
			else
				pixels[y*16+x] = 0x00000000;	/* transparent */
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

static void
hostcursorcall(void *v)
{
	HosCur *hc = v;
	static SDL_Cursor *shapes[64];
	SDL_SystemCursor sys;
	SDL_Cursor *sc;

	/* shape ids from cursor-shape-v1.xml (default=1, text=9, ...) */
	switch(hc->shape){
	case 9:		sys = SDL_SYSTEM_CURSOR_TEXT; break;
	case 10:	sys = SDL_SYSTEM_CURSOR_CROSSHAIR; break;
	case 3:		sys = SDL_SYSTEM_CURSOR_WAIT; break;
	case 13:	sys = SDL_SYSTEM_CURSOR_PROGRESS; break;
	case 8:		sys = SDL_SYSTEM_CURSOR_POINTER; break;
	case 24:	sys = SDL_SYSTEM_CURSOR_NWSE_RESIZE; break;
	case 25:	sys = SDL_SYSTEM_CURSOR_NESW_RESIZE; break;
	case 15:	sys = SDL_SYSTEM_CURSOR_NS_RESIZE; break;
	case 16:	sys = SDL_SYSTEM_CURSOR_EW_RESIZE; break;
	case 44:	sys = SDL_SYSTEM_CURSOR_MOVE; break;
	case 21:	sys = SDL_SYSTEM_CURSOR_NOT_ALLOWED; break;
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

void
sdl3_host_cursor_shape(int shape)
{
	HosCur hc;
	float bx, by;
	uint buttons;

	/* Buttons guard lives on the CALLER thread: SDL's button state is
	 * queryable anywhere, and the pointer-events thread observes the
	 * press before the client's roundtrip can arrive. */
	buttons = SDL_GetMouseState(&bx, &by);
	if(buttons != 0)
		return;		/* Acme drag active: keep the drag cursor */
	hc.shape = shape;
	gfxcall(hostcursorcall, &hc);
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
	if(*ret == nil && clipbuf != nil)
		*ret = strdup(clipbuf);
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
	clipbuf = strdup(data);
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
void
sdl3_clientscale(double *sx, double *sy)
{
	NativeWinInfo info;

	if(sx != nil)
		*sx = 1.0;
	if(sy != nil)
		*sy = 1.0;
	gfxcall(getnativeinfocall, &info);
	if(!info.ok)
		return;
	if(info.scalex > 0 && sx != nil)
		*sx = 1.0 / info.scalex;
	if(info.scaley > 0 && sy != nil)
		*sy = 1.0 / info.scaley;
}
