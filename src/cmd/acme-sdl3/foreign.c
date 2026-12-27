#include <u.h>
#include <libc.h>
#include <errno.h>
#ifdef _WIN32
/* UCRT64 headers ship no <poll.h>: use the Winsock poll twin.
 * Coexistence discipline (three classic collisions, three counter-
 * measures, applied in the only order that works):
 *   1. NOMINMAX: kill windows.h's min/max macros so acme's fns.h
 *      `uint min(uint,uint)/max' prototypes survive.
 *   2. Rename wingdi's Rectangle() FUNCTION *before* <windows.h>:
 *      wingdi then declares Rectangle_gdi_fn, leaving the name
 *      `Rectangle' free for draw.h's typedef in this TU (foreign.c
 *      never calls the GDI function).  Undef after windows.h.
 *   3. plan9 headers (draw.h etc.) come after, in the common block.
 * usleep: u.h's _WIN32 branch has no <unistd.h>; park via plan9
 * sleep(ms) -- call sites only need millisecond naps.
 * WSAPoll needs NT 6.0+; floor _WIN32_WINNT BEFORE windows headers
 * (older gcc defaults don't expose it at all). */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define Rectangle Rectangle_gdi_fn
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <signal.h>
#include <pthread.h>
#include <stdlib.h>
#undef Rectangle
#define usleep(ms) sleep(ms)
#define POLLIN_POLLMASK POLLRDNORM
#else
#include <poll.h>
#define POLLIN_POLLMASK POLLIN
#include <stdio.h>
#include <signal.h>
#include <pthread.h>
#endif
#include <stdlib.h>
#include <draw.h>
#include <thread.h>
#include <cursor.h>
#include <mouse.h>
#include <keyboard.h>
#include <frame.h>
#include <fcall.h>
#include <plumb.h>
#include <libsec.h>
#include "dat.h"
#include "fns.h"
#include "foreign-backend.h"
#include "foreign-menu.h"

static void *sd_exit_guard(void*);

/*
 * Supervised exits: threadexitsall can wedge in libthread teardown with
 * raw pthreads around (observed: acme frames freeze in place, embed
 * keeps scrolling, only pkill frees it).  Arm a guardian that force
 * finishes the job if graceful unwind stalls. */
void
foreign_supervised_exits(char *msg)
{
	pthread_t gt;
	int rc;

	rc = pthread_create(&gt, NULL, sd_exit_guard, NULL);
	if(rc == 0)
		pthread_detach(gt);
	else if(foreigndebug())
		fprint(2, "[sd] exit-guard not armed (rc=%d)\n", rc);
	if(foreigndebug())
		fprint(2, "[sd] fast-exit path (short grace, then _exit)\n");
	/* Brief courtesy window so a concurrent note-handler on another
	 * thread can reach its breadcrumbs/backends; children are already
	 * terminated with boungraded TERM/KILL ladders in the backends. */
	usleep(400000);
	if(foreigndebug())
		fprint(2, "[sd] forcing _exit now\n");
	fflush(stdout);
	fflush(stderr);
	/* Deterministic: the kernel tears down every thread, fd and lock.
	 * libthread's cooperative unwind is bypassed -- it is precisely
	 * the stage that wedged (hereditary: libdraw ships a commented-out
	 * atexit for the same disease). */
	_exit(0);
	if(foreigndebug())
		fprint(2, "[sd] UNREACHABLE\n");
	(void)msg;
}

static void *
sd_exit_guard(void *arg)
{
	vlong t0, dt;

	(void)arg;
	t0 = nsec();
	/* Plain sleep() is sliced short by signal delivery -- and exit
	 * time is a signal storm (mass child reaping delivers "sys:
	 * child" notes for every process in the dying groups), which
	 * made the guard fire at ~750ms believing 3s had passed.  Enforce
	 * the deadline against the monotonic clock instead. */
	for(;;){
		usleep(50000);
		dt = nsec() - t0;
		if(dt >= 3000000000LL)
			break;
	}
	fprintf(stderr, "[sd] graceful exit stalled >3s;"
		" forcing process exit\n");
	fflush(stderr);
	_exit(0);
	return NULL;
}

struct Foreign
{
	ForeignBackend	*be;
	void		*handle;
	int		pid;
	int		adopted;
	/* Software-composited frame cache (Wayland) */
	Image		*frame;
	int		framew;
	int		frameh;
	uchar		*pixbuf;
	int		pixcap;
	/* Inline dbus menu slice currently spliced into w->tag */
	unsigned int	menuver;
	Rune		*menutag;
	int		nmenutag;
	/* Client(device px) -> SDL logical conversion, refreshed with
	 * the body rectangle; backends position native children in
	 * logical units. */
	double		csx;
	double		csy;
};

static ForeignBackend	*active_be;
static int		notify_started;
static Window		*hovered_win;
static Window		*grabbed_win;

static void
frgnsyncscale(Foreign *f)
{
	double sx, sy;

	sx = sy = 1.0;
	if(f->be == active_be)
		sdl3_clientscale(&sx, &sy);
	f->csx = sx;
	f->csy = sy;
}

/* Body rectangles arrive in client (device) pixels; the native
 * embedding backends speak logical window units. */
static Rectangle
frgnlogrect(Foreign *f, Rectangle r)
{
	if(f->csx > 0 && f->csy > 0){
		r.min.x = (int)(r.min.x * f->csx + 0.5);
		r.min.y = (int)(r.min.y * f->csy + 0.5);
		r.max.x = (int)(r.max.x * f->csx + 0.5);
		r.max.y = (int)(r.max.y * f->csy + 0.5);
	}
	return r;
}

static void
frgnlogdelta(Foreign *f, int dx, int dy, int *odx, int *ody)
{
	if(f->csx > 0 && f->csy > 0){
		dx = (int)(dx * f->csx + 0.5);
		dy = (int)(dy * f->csy + 0.5);
	}
	*odx = dx;
	*ody = dy;
}

static void
foreignnotifyproc(void *arg)
{
	int fd = (int)(uintptr)arg;
	char buf[64], err[128];
	long n;

	threadsetname("foreignnotifyproc");
	for(;;){
		n = read(fd, buf, sizeof buf);
		if(n > 0){
			nbsendp(cptyout, nil);
			continue;
		}
		if(n == 0)
			break;
		if(errno == EINTR)
			continue;
		rerrstr(err, sizeof err);
		if(strstr(err, "interrupt") != nil)
			continue;
		/*
		 * The notify pipes are O_NONBLOCK (foreign-x11.c,
		 * foreign-wayland.c).  An empty pipe merely means no
		 * notifications are pending: park until readable.
		 * Exiting here would permanently blind acme to Embed
		 * window exits, leaving auto-close to be discovered
		 * only by unrelated events such as mouse motion.
		 */
		if(errno == EAGAIN){
#ifdef _WIN32
			WSAPOLLFD pf;
#else
			struct pollfd pf;
#endif

			pf.fd = fd;
			pf.events = POLLIN_POLLMASK;
			pf.revents = 0;
#ifdef _WIN32
			WSAPoll(&pf, 1, -1);
#else
			poll(&pf, 1, -1);
#endif
			continue;
		}
		break;
	}
}

static ForeignBackend*
ensure_backend(void)
{
	char drv[32], err[256];
	unsigned long long x11win = 0;
	void *wldpy = nil, *wlsurf = nil;
	double sx = 1.0, sy = 1.0;
	ForeignBackend *cand = nil;

	if(active_be != nil)
		return active_be;
	drv[0] = '\0';
	if(sdl3_get_native_window(drv, sizeof drv, &x11win, &wldpy, &wlsurf, &sx, &sy) < 0){
		warning(nil, "Embed: could not query native SDL window\n");
		return nil;
	}
	if(strcmp(drv, "x11") == 0)
		cand = &foreign_x11_backend;
	else if(strcmp(drv, "wayland") == 0)
		cand = &foreign_wayland_backend;
	else if(strcmp(drv, "windows") == 0)
		cand = &foreign_win32_backend;
	else{
		warning(nil, "Embed: unsupported video driver '%s'\n", drv);
		return nil;
	}

	err[0] = '\0';
	if(cand->init(x11win, wldpy, wlsurf, sx, sy, err, sizeof err) < 0){
		warning(nil, "Embed: %s\n", err[0] ? err : "backend init failed");
		return nil;
	}
	active_be = cand;

	if(!notify_started && active_be->notifyfd != nil){
		int fd = active_be->notifyfd();
		if(fd >= 0){
			notify_started = 1;
			proccreate(foreignnotifyproc, (void*)(uintptr)fd, STACK);
		}
	}
	return active_be;
}

void
foreigndraw(Window *w)
{
	Foreign *f;
	Rectangle vr, dst, strip;

	if(w == nil || w->kind != WBForeign || !winisvisible(w))
		return;
	vr = w->body.fr.r;
	if(Dx(vr) <= 0 || Dy(vr) <= 0)
		return;
	f = w->frgn;
	if(f == nil || f->frame == nil){
		draw(screen, vr, display->black, nil, ZP);
		return;
	}

	dst = vr;
	if(Dx(dst) > f->framew)
		dst.max.x = dst.min.x + f->framew;
	if(Dy(dst) > f->frameh)
		dst.max.y = dst.min.y + f->frameh;
	draw(screen, dst, f->frame, nil, ZP);

	/* Fill uncovered right/bottom margins without clearing over the frame */
	if(dst.max.x < vr.max.x){
		strip = Rect(dst.max.x, vr.min.y, vr.max.x, vr.max.y);
		draw(screen, strip, display->black, nil, ZP);
	}
	if(dst.max.y < vr.max.y){
		strip = Rect(vr.min.x, dst.max.y, dst.max.x, vr.max.y);
		draw(screen, strip, display->black, nil, ZP);
	}
}

static void
foreignrefresh(Window *w)
{
	Foreign *f;
	int fw, fh, dx, dy, dw, dh, resized;
	Rectangle dr, vr, dst;
	Point sp;

	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	f = w->frgn;
	if(f->be->copyframe == nil)
		return;
	fw = fh = dx = dy = dw = dh = 0;
	if(!f->be->copyframe(f->handle, &f->pixbuf, &f->pixcap,
		&fw, &fh, &dx, &dy, &dw, &dh, f->frame == nil))
		return;
	if(fw <= 0 || fh <= 0 || dw <= 0 || dh <= 0)
		return;

	resized = (f->frame == nil || f->framew != fw || f->frameh != fh);
	if(resized){
		freeimage(f->frame);
		f->frame = allocimage(display, Rect(0, 0, fw, fh), XRGB32, 0, DNofill);
		if(f->frame == nil)
			return;
		f->framew = fw;
		f->frameh = fh;
		if(dx != 0 || dy != 0 || dw != fw || dh != fh){
			if(!f->be->copyframe(f->handle, &f->pixbuf, &f->pixcap,
				&fw, &fh, &dx, &dy, &dw, &dh, 1))
				return;
			if(fw != f->framew || fh != f->frameh)
				return;
		}
	}
	dr = Rect(dx, dy, dx + dw, dy + dh);
	loadimage(f->frame, dr, f->pixbuf, dw * dh * 4);
	if(!winisvisible(w))
		return;
	if(resized){
		foreigndraw(w);
		return;
	}
	vr = w->body.fr.r;
	dst = rectaddpt(dr, vr.min);
	if(rectclip(&dst, vr)){
		sp = subpt(dst.min, vr.min);
		draw(screen, dst, f->frame, nil, sp);
	}
}

static int
tagbarpos(Text *tag)
{
	Rune r;
	uint i, nc = tag->file->b.nc;

	for(i = 0; i < nc; i++){
		bufread(&tag->file->b, i, &r, 1);
		if(r == '|')
			return (int)i;
	}
	return -1;
}

static void
foreignsynctag(Window *w)
{
	Foreign *f;
	ForeignMenu *m;
	char utf[4096];
	Rune *nr, *cur, space = ' ';
	int nlen, bar, ins, oldlines, match;
	uint nc;

	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	f = w->frgn;
	if(f->be->getmenu == nil)
		return;
	m = (ForeignMenu*)f->be->getmenu(f->handle);
	if(m == nil)
		return;
	if(!foreign_menu_get_tag(m, &f->menuver, utf, sizeof utf))
		return;

	bar = tagbarpos(&w->tag);
	if(bar < 0)
		return;
	ins = bar + 1;
	nc = w->tag.file->b.nc;
	if((uint)ins < nc){
		Rune c;
		bufread(&w->tag.file->b, (uint)ins, &c, 1);
		if(c == ' ')
			ins++;
	}else{
		textinsert(&w->tag, (uint)ins, &space, 1, TRUE);
		ins++;
		nc++;
	}

	oldlines = w->tag.fr.nlines;

	/* Remove previous menu slice only if user hasn't manually edited it */
	if(f->nmenutag > 0 && (uint)(ins + f->nmenutag) <= nc){
		cur = runemalloc(f->nmenutag);
		bufread(&w->tag.file->b, (uint)ins, cur, f->nmenutag);
		match = (memcmp(cur, f->menutag, f->nmenutag * sizeof(Rune)) == 0);
		free(cur);
		if(match){
			int delend = ins + f->nmenutag;
			if((uint)delend < nc){
				Rune c;
				bufread(&w->tag.file->b, (uint)delend, &c, 1);
				if(c == ' ')
					delend++;
			}
			textdelete(&w->tag, (uint)ins, (uint)delend, TRUE);
			nc = w->tag.file->b.nc;
		}
	}

	free(f->menutag);
	f->menutag = nil;
	f->nmenutag = 0;

	if(utf[0] != '\0'){
		nr = bytetorune(utf, &nlen);
		if(nlen > 0){
			textinsert(&w->tag, (uint)ins, nr, nlen, TRUE);
			if((uint)(ins + nlen) < w->tag.file->b.nc){
				Rune c;
				bufread(&w->tag.file->b, (uint)(ins + nlen), &c, 1);
				if(c != ' ')
					textinsert(&w->tag, (uint)(ins + nlen), &space, 1, TRUE);
			}
			f->menutag = nr;
			f->nmenutag = nlen;
		}else{
			free(nr);
		}
	}

	if(w->tag.fr.nlines != oldlines || w->tag.fr.lastlinefull || oldlines > 1)
		winresize(w, w->r, FALSE, TRUE);
}

int
foreignmenucmd(Window *w, Rune *r, int nr, uint q0)
{
	Foreign *f;
	ForeignMenu *m;
	char *cmd;
	int bar, ok;

	if(w == nil || w->kind != WBForeign || w->frgn == nil || nr <= 0)
		return FALSE;
	f = w->frgn;
	if(f->be->getmenu == nil)
		return FALSE;
	m = (ForeignMenu*)f->be->getmenu(f->handle);
	if(m == nil)
		return FALSE;

	/* Never shadow built-ins on the left of '|' unless explicit "Menu ..." */
	bar = tagbarpos(&w->tag);
	if(bar >= 0 && (int)q0 <= bar){
		if(!(nr >= 4 && r[0]=='M' && r[1]=='e' && r[2]=='n' && r[3]=='u'
		&& (nr == 4 || r[4]==' ' || r[4]=='\t')))
			return FALSE;
	}

	if(foreigndebug()){
		char *dbgc = runetobyte(r, nr);

		fprint(2, "[fmc] q0=%d bar=%d cmd='%s'\n", (int)q0, bar,
			dbgc != nil ? dbgc : "");
		free(dbgc);
	}
	cmd = runetobyte(r, nr);
	ok = foreign_menu_exec(m, cmd);
	free(cmd);
	return ok;
}

static void
foreign_open_adopted(ForeignBackend *be, void *handle, const char *name, int pid)
{
	Window *w;
	Foreign *f;
	Rune *rname;
	Text *et;

	et = (activewin != nil) ? &activewin->body : nil;
	w = makenewwindow(et);
	w->kind = WBForeign;
	w->isdir = FALSE;
	w->isscratch = TRUE;
	w->filemenu = FALSE;
	w->dirty = FALSE;
	textreset(&w->body);
	winresize(w, w->r, FALSE, TRUE);

	f = emalloc(sizeof(Foreign));
	f->be = be;
	f->handle = handle;
	f->pid = pid;
	f->adopted = TRUE;
	w->frgn = f;

	rname = runesmprint("embed:%s", (name != nil && name[0] != '\0') ? name : "window");
	winsetname(w, rname, runestrlen(rname));
	free(rname);

	winsettag(w);
	textsetselect(&w->tag, w->tag.file->b.nc, w->tag.file->b.nc);
	foreignresize(w, w->body.fr.r);
	foreigndraw(w);
	xfidlog(w, "new");
}

void
flushforeign(void)
{
	int i, j;
	Column *c;
	Window *w;
	char err[512];

	if(active_be == nil)
		return;
	if(active_be->pollnew != nil){
		char title[128];
		int pid = 0;
		void *h;

		while((h = active_be->pollnew(title, sizeof title, &pid)) != nil)
			foreign_open_adopted(active_be, h, title, pid);
	}
	for(i = 0; i < row.ncol; i++){
		c = row.col[i];
		for(j = 0; j < c->nw; ){
			w = c->w[j];
			if(w->kind == WBForeign && w->frgn != nil){
				if(active_be->pollstatus != nil){
					int st;
					err[0] = '\0';
					st = active_be->pollstatus(w->frgn->handle, err, sizeof err);
					if(st != 0){
						if(st < 0 || err[0] != '\0')
							warning(nil, "Embed: %s\n", err[0] ? err : "command failed");
						colclose(c, w, TRUE);
						continue;
					}
				}
				foreignrefresh(w);
				winlock(w, 'M');
				foreignsynctag(w);
				winunlock(w);
			}
			j++;
		}
	}
}

int
foreignlaunch(char *cmd, char *dir)
{
	ForeignBackend *be;
	char err[256];

	be = ensure_backend();
	if(be == nil || be->launch == nil)
		return -1;
	err[0] = '\0';
	if(be->launch(cmd, dir, err, sizeof err) < 0){
		warning(nil, "Embed: %s\n", err[0] ? err : "launch failed");
		return -1;
	}
	return 0;
}

void
foreignresize(Window *w, Rectangle r)
{
	Foreign *f;
	int vis;

	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	f = w->frgn;
	frgnsyncscale(f);
	r = frgnlogrect(f, r);
	vis = winisvisible(w) && Dx(r) > 0 && Dy(r) > 0;
	if(f->be->resize != nil)
		f->be->resize(f->handle, r.min.x, r.min.y, Dx(r), Dy(r), vis);
}

void
foreignhide(Window *w)
{
	Foreign *f;

	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	f = w->frgn;
	if(hovered_win == w)
		hovered_win = nil;
	if(grabbed_win == w){
		grabbed_win = nil;
		if(f->be->pointer != nil)
			f->be->pointer(f->handle, 0, 0, 0, 0, 1);
	}
	if(f->be->setvisible != nil)
		f->be->setvisible(f->handle, 0);
}

void
foreignfocus(Window *w)
{
	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	if(w->frgn->be->focus != nil)
		w->frgn->be->focus(w->frgn->handle);
}

void
foreignpaste(Window *w)
{
	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	if(w->frgn->be != nil && w->frgn->be->paste != nil)
		w->frgn->be->paste(w->frgn->handle);
}

int
foreigngetsel(Window *w, char **out, long *outlen)
{
	size_t n = 0;
	int r;

	*out = nil;
	if(outlen != nil)
		*outlen = 0;
	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return -1;
	if(w->frgn->be == nil || w->frgn->be->getselection == nil)
		return -1;
	r = w->frgn->be->getselection(w->frgn->handle, out, &n);
	if(outlen != nil)
		*outlen = (long)n;
	return r;
}

void
foreignpastetext(Window *w, char *text, long len)
{
	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	if(w->frgn->be != nil && w->frgn->be->pastetext != nil)
		w->frgn->be->pastetext(w->frgn->handle, text, (size_t)(len > 0 ? len : 0));
}

void
foreignshutdown(void)
{
	if(foreigndebug())
		fprint(2, "[sd] begin be=%p\n", (void*)active_be);
	x11_shutdown();
	if(foreigndebug())
		fprint(2, "[sd] x11 done\n");
	wl_shutdown();
	if(foreigndebug())
		fprint(2, "[sd] wl done\n");
	win32_shutdown();
	if(foreigndebug())
		fprint(2, "[sd] all done\n");
}

void
foreignunfocus(void)
{
	if(active_be != nil && active_be->unfocus != nil)
		active_be->unfocus();
}

int
foreigncanundock(Window *w)
{
	if(w == nil || w->kind != WBForeign || w->frgn == nil || w->frgn->be == nil)
		return FALSE;
	return w->frgn->be->undock != nil;
}

void
foreignhover(Text *t, Mouse m)
{
	Window *w;
	Rectangle vr;

	if(active_be == nil)
		return;

	/*
	 * ALL backends: hovering any Acme-owned text outside a foreign body
	 * (foreign window's tag, column/row tag, or another Acme window)
	 * hands keyboard focus back to Acme so typing always lands under
	 * the pointer.  For X11/Win32 (pointer == nil), SDL does not see
	 * pointer motion inside the native child window, so last_tag_hover
	 * would stay stale across Tag -> Child -> Tag; those backends guard
	 * unfocus themselves against redundant work.  For Wayland, edge-
	 * trigger on entering Acme text.
	 */
	static Text *last_tag_hover;

	if(t != nil && !(t->w != nil && t->w->kind == WBForeign && t->what == Body)){
		if(active_be->pointer == nil){
			foreignunfocus();
			return;
		}
		if(last_tag_hover != t){
			last_tag_hover = t;
			foreignunfocus();
		}
	}else{
		last_tag_hover = nil;
	}
	if(active_be->pointer == nil)
		return;
	w = (t != nil && t->w != nil && t->w->kind == WBForeign && t->what == Body)
		? t->w : nil;
	if(w == nil){
		if(hovered_win != nil){
			hovered_win = nil;
			active_be->pointer(nil, 0, 0, 0, 0, 1);
		}
		return;
	}
	if(w->frgn == nil)
		return;
	hovered_win = w;
	if(m.buttons == 0){
		int dx, dy;

		vr = w->body.fr.r;
		frgnlogdelta(w->frgn, m.xy.x - vr.min.x, m.xy.y - vr.min.y, &dx, &dy);
		active_be->pointer(w->frgn->handle, dx, dy, 0, 0, 0);
	}
}

static int
unmaskbuttons(int b)
{
	return (b | (b >> 5)) & 7;
}

static int
unmaskwheel(int b)
{
	int m = b | (b >> 5);
	if(m & 8)
		return 1;
	if(m & 16)
		return -1;
	return 0;
}

int
foreigndebug(void)
{
	static int d = -1;

	if(d < 0)
		d = getenv("ACME_DEBUG_FOREIGN") != nil;
	return d;
}

int
foreigngrabbed(Mouse m)
{
	Window *w = grabbed_win;
	Foreign *f;
	Rectangle vr;
	int btns, wheel;

	if(w == nil)
		return FALSE;
	if(w->kind != WBForeign || w->frgn == nil || !winisvisible(w)
	|| w->frgn->be->pointer == nil){
		grabbed_win = nil;
		return FALSE;
	}
	f = w->frgn;
	vr = w->body.fr.r;
	btns = unmaskbuttons(m.buttons);
	wheel = unmaskwheel(m.buttons);
	{
		int dx, dy;

		frgnlogdelta(f, m.xy.x - vr.min.x, m.xy.y - vr.min.y, &dx, &dy);
		f->be->pointer(f->handle, dx, dy, btns, wheel, 0);
	}
	if(btns == 0){
		if(foreigndebug() && grabbed_win != nil)
			fprint(2, "[mt] ungrab w=%p\n", (void*)w);
		grabbed_win = nil;
	}
	return TRUE;
}

void
foreignmouse(Window *w, Mouse m)
{
	Foreign *f;
	Rectangle vr;
	int btns, wheel;

	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	f = w->frgn;
	if(f->be->pointer == nil)
		return;

	vr = w->body.fr.r;
	btns = unmaskbuttons(m.buttons);
	wheel = unmaskwheel(m.buttons);
	if(btns != 0){
		if(grabbed_win != w && foreigndebug())
			fprint(2, "[mt] grab w=%p btns=%d\n", (void*)w, btns);
		grabbed_win = w;
	}
	{
		int dx, dy;

		frgnlogdelta(f, m.xy.x - vr.min.x, m.xy.y - vr.min.y, &dx, &dy);
		f->be->pointer(f->handle, dx, dy, btns, wheel, 0);
	}
}

void
foreignclose(Window *w)
{
	Foreign *f;

	if(w == nil || w->frgn == nil)
		return;
	f = w->frgn;
	if(hovered_win == w)
		hovered_win = nil;
	if(grabbed_win == w){
		grabbed_win = nil;
		if(f->be->pointer != nil)
			f->be->pointer(f->handle, 0, 0, 0, 0, 1);
	}
	w->frgn = nil;
	freeimage(f->frame);
	free(f->pixbuf);
	free(f->menutag);
	if(w == activewin)
		foreignunfocus();
	if(f->be->destroy != nil)
		f->be->destroy(f->handle, 0);
	free(f);
}

void
foreignkill(Window *w)
{
	Foreign *f;

	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	f = w->frgn;
	if(hovered_win == w)
		hovered_win = nil;
	if(grabbed_win == w){
		grabbed_win = nil;
		if(f->be->pointer != nil)
			f->be->pointer(f->handle, 0, 0, 0, 0, 1);
	}
	w->frgn = nil;
	freeimage(f->frame);
	free(f->pixbuf);
	free(f->menutag);
	if(w == activewin)
		foreignunfocus();
	if(f->be->destroy != nil)
		f->be->destroy(f->handle, 1);
	free(f);
}

void
embedcmd(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	ForeignBackend *be;
	Window *w;
	Foreign *f;
	Rune *r, *rname;
	char *cmd, *p, *dir, err[256];
	int n, pid, adopt;
	unsigned long winid;
	Runestr rs;
	Rectangle br;

	USED(_0); USED(_1); USED(_2);

	be = ensure_backend();
	if(be == nil)
		return;

	cmd = nil;
	if(narg > 0)
		cmd = runetobyte(arg, narg);
	else{
		getarg(argt, FALSE, TRUE, &r, &n);
		if(r != nil && n > 0)
			cmd = runetobyte(r, n);
		free(r);
	}
	if(cmd == nil){
		warning(nil, "Embed: usage: Embed <cmd [args...]> | Embed -id <xid>\n");
		return;
	}
	p = cmd;
	while(*p == ' ' || *p == '\t' || *p == '\n')
		p++;
	n = strlen(p);
	while(n > 0 && (p[n-1] == ' ' || p[n-1] == '\t' || p[n-1] == '\n'))
		p[--n] = '\0';
	if(n == 0){
		free(cmd);
		warning(nil, "Embed: empty command\n");
		return;
	}

	adopt = FALSE;
	winid = 0;
	if(strncmp(p, "-id", 3) == 0 && (p[3] == ' ' || p[3] == '\t')){
		char *q = p + 3;
		while(*q == ' ' || *q == '\t')
			q++;
		winid = strtoul(q, nil, 0);
		if(winid == 0){
			free(cmd);
			warning(nil, "Embed: invalid window ID\n");
			return;
		}
		adopt = TRUE;
	}

	rs = dirname(et, nil, 0);
	if(rs.nr == 1 && rs.r[0] == '.'){
		free(rs.r);
		rs.r = nil;
		rs.nr = 0;
	}
	if(rs.r != nil){
		dir = runetobyte(rs.r, rs.nr);
		free(rs.r);
	}else
		dir = estrdup(wdir);

	w = makenewwindow(et);
	w->kind = WBForeign;
	w->isdir = FALSE;
	w->isscratch = TRUE;
	w->filemenu = FALSE;
	w->dirty = FALSE;
	textreset(&w->body);
	winresize(w, w->r, FALSE, TRUE);
	br = w->body.fr.r;

	f = emalloc(sizeof(Foreign));
	f->be = be;
	f->adopted = adopt;
	pid = 0;
	err[0] = '\0';

	frgnsyncscale(f);
	br = frgnlogrect(f, br);
	if(adopt)
		f->handle = be->adopt(winid, br.min.x, br.min.y, Dx(br), Dy(br), err, sizeof err);
	else
		f->handle = be->spawn(p, dir, br.min.x, br.min.y, Dx(br), Dy(br), &pid, err, sizeof err);
	free(dir);

	if(f->handle == nil){
		warning(nil, "Embed: %s\n", err[0] ? err : "failed");
		free(f);
		free(cmd);
		w->kind = WBText;
		colclose(w->col, w, TRUE);
		return;
	}
	f->pid = pid;
	w->frgn = f;

	if(adopt)
		rname = runesmprint("embed:0x%lx", winid);
	else{
		char *np = p;
		char *sp;
		int clen;
		if(strncmp(np, "-x11", 4) == 0 && (np[4] == ' ' || np[4] == '\t')){
			np += 4;
			while(*np == ' ' || *np == '\t')
				np++;
		}
		sp = strpbrk(np, " \t");
		clen = sp ? (int)(sp - np) : (int)strlen(np);
		rname = runesmprint("embed:%.*s", clen, np);
	}
	winsetname(w, rname, runestrlen(rname));
	free(rname);
	free(cmd);

	winsettag(w);
	textsetselect(&w->tag, w->tag.file->b.nc, w->tag.file->b.nc);
	foreignresize(w, w->body.fr.r);
	foreigndraw(w);
	xfidlog(w, "new");
}

void
foreigncmd(Text *et, Text *_0, Text *_1, int flag1, int _2, Rune *_3, int _4)
{
	Window *w;

	USED(_0); USED(_1); USED(_2); USED(_3); USED(_4);

	w = (et != nil && et->w != nil) ? et->w : activewin;
	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	switch(flag1){
	case 0: /* Focus */
		foreignfocus(w);
		break;
	case 1: /* Undock */
		if(!foreigncanundock(w)){
			warning(nil, "Undock: not supported on %s\n", w->frgn->be->name);
			return;
		}
		w->frgn->be->undock(w->frgn->handle);
		colclose(w->col, w, TRUE);
		break;
	}
}
