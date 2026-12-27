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
/* Arguments are MICROseconds (POSIX contract); plan9 sleep() is
 * milliseconds.  The old pass-through slept 1000x too long
 * (usleep(400000) => 400 s). */
#define usleep(us) sleep((us) / 1000)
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
	/* Deterministic: the kernel tears down every thread, fd and lock.
	 * libthread's cooperative unwind is bypassed -- it is precisely
	 * the stage that wedged (hereditary: libdraw ships a commented-out
	 * atexit for the same disease).
	 * NOTE: no fflush here -- a wedged thread holding the stdio lock
	 * would deadlock us BEFORE _exit.  _exit flushes nothing, and we
	 * no longer care.  Exit status echoes the closing note so "Kill"
	 * failures do not masquerade as success. */
	{
		char exitmsg[128];
		int code = 0;

		if(msg != nil && *msg != '\0'){
			int forced = strstr(msg, "kill") == nil
				&& strstr(msg, "exit") == nil;

			snprint(exitmsg, sizeof exitmsg, "[sd] exit (%s)\n", msg);
			write(2, exitmsg, strlen(exitmsg));
			code = forced ? 1 : 0;
		}
		_exit(code);
	}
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
	/* Lock-free: a wedged thread parked on the stderr mutex must not
	 * block the guardian from finishing the job. */
	{
		char m[] = "[sd] graceful exit stalled >3s; forcing process exit\n";

		write(2, m, sizeof m - 1);
	}
	_exit(0);
	return NULL;
}

struct Foreign
{
	ForeignBackend	*be;
	void		*handle;
	int		pid;
	int		adopted;
	int		undocked;	/* custodial handoff done: close must not kill */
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

enum{
	ACME_FRAME_BYTES_MAX = 64*1024*1024	/* 4-byte-per-px sanity ceiling */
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

/* Round-half-away-from-zero: the naive "+0.5 then truncate" shifts
 * every NEGATIVE coordinate by +1 (drags left/up of the body fr). */
static int
frgnrnd(double v)
{
	return (int)(v >= 0 ? v + 0.5 : v - 0.5);
}

/* Body rectangles arrive in client (device) pixels; the native
 * embedding backends speak logical window units. */
static Rectangle
frgnlogrect(Foreign *f, Rectangle r)
{
	if(f->csx > 0 && f->csy > 0){
		r.min.x = frgnrnd(r.min.x * f->csx);
		r.min.y = frgnrnd(r.min.y * f->csy);
		r.max.x = frgnrnd(r.max.x * f->csx);
		r.max.y = frgnrnd(r.max.y * f->csy);
	}
	return r;
}

static void
frgnlogdelta(Foreign *f, int dx, int dy, int *odx, int *ody)
{
	if(f->csx > 0 && f->csy > 0){
		dx = frgnrnd(dx * f->csx);
		dy = frgnrnd(dy * f->csy);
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
#ifdef _WIN32
		/*
		 * WSAPoll() speaks Winsock SOCKETs ONLY; our notify fd is a
		 * CRT pipe descriptor from _pipe().  Mixing them returns
		 * WSAENOTSOCK and a spin.  Park on a Win32 EVENT whose
		 * reader... no -- simplest correct primitive: sleep briefly.
		 * The backends rate-limit notification bytes themselves
		 * (latched wakeups), so a 20ms cadence costs nothing.
		 */
		n = read(fd, buf, sizeof buf);
		if(n > 0){
			nbsendp(cptyout, nil);
			continue;
		}
		if(n == 0)
			break;
		if(errno == EINTR)
			continue;
		{
			int ecpy = errno;	/* save BEFORE errstr */

			rerrstr(err, sizeof err);
			if(strstr(err, "interrupt") != nil)
				continue;
			errno = ecpy;
			if(errno == EAGAIN){
				Sleep(20);
				continue;
			}
		}
		break;
#else
		/*
		 * POSIX: park in poll(); EAGAIN vs EWOULDBLOCK both mean
		 * empty; capture errno before rerrstr and honor revents.
		 */
		n = read(fd, buf, sizeof buf);
		if(n > 0){
			nbsendp(cptyout, nil);
			continue;
		}
		if(n == 0)
			break;
		if(errno == EINTR)
			continue;
		{
			int ecpy = errno;	/* rerrstr may clobber */

			rerrstr(err, sizeof err);
			if(strstr(err, "interrupt") != nil)
				continue;
			errno = ecpy;
			if(errno == EAGAIN || errno == EWOULDBLOCK){
				struct pollfd pf;

				pf.fd = fd;
				pf.events = POLLIN;
				pf.revents = 0;
				while(poll(&pf, 1, -1) < 0){
					if(errno == EINTR)
						continue;
					break;	/* real poll error */
				}
				if(pf.revents & (POLLNVAL | POLLERR))
					break;	/* fd is gone for good */
				continue;
			}
		}
		break;
#endif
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
		Image *nf;

		nf = allocimage(display, Rect(0, 0, fw, fh), XRGB32, 0, DNofill);
		if(nf == nil)
			return;
		freeimage(f->frame);
		f->frame = nf;
		if(dx != 0 || dy != 0 || dw != fw || dh != fh){
			if(!f->be->copyframe(f->handle, &f->pixbuf, &f->pixcap,
				&fw, &fh, &dx, &dy, &dw, &dh, 1)){
				/* Fresh, EMPTY image keeps foreigndraw honest
				 * (black, not freed/nil) until a full copy
				 * lands; the try-again-next-tick path stays
				 * because framew/frameh now MATCH fw/fh...
				 * deliberately NOT: leave stale dims pointing
				 * at the new image so a later full pass
				 * (force_full) repairs contents. */
				f->framew = fw;
				f->frameh = fh;
				return;
			}
			if(fw != f->framew || fh != f->frameh){
				/* Backend renegotiated size mid-copy: adopt
				 * the newest authority. */
				f->framew = fw;
				f->frameh = fh;
			}
			return;
		}
		f->framew = fw;
		f->frameh = fh;
	}
	/* Bounds-clamp the damage rect; a sloppy backend must not make
	 * loadimage scribble outside the image or overflow int. */
	if(dx < 0){ dw += dx; dx = 0; }
	if(dy < 0){ dh += dy; dy = 0; }
	if(dx + dw > f->framew) dw = f->framew - dx;
	if(dy + dh > f->frameh) dh = f->frameh - dy;
	if(dw <= 0 || dh <= 0)
		return;
	if((int64_t)dw * dh * 4 > ACME_FRAME_BYTES_MAX){
		/* Absurd: refuse rather than overflow the byte count. */
		dh = ACME_FRAME_BYTES_MAX / 4 / dw;
		if(dh <= 0)
			return;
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
	/* Probe WITHOUT consuming: if '|' is temporarily gone we must not
	 * burn the version (that update would be lost until the app's
	 * NEXT increment).  Copy then verify applicability. */
	{
		unsigned int probe;

		if(!foreign_menu_get_tag(m, &probe, utf, sizeof utf))
			return;
		bar = tagbarpos(&w->tag);
		if(bar < 0)
			return;		/* keep version for the next | reappearance */
		f->menuver = probe;	/* consume only when applicable */
	}

	ins = bar + 1;
	/* Record the line count BEFORE ANY mutation (the forced space can
	 * itself wrap the tag line; catching that needs the pre-state). */
	oldlines = w->tag.fr.nlines;
	nc = w->tag.file->b.nc;
	if((uint)ins < nc){
		Rune c;
		bufread(&w->tag.file->b, (uint)ins, &c, 1);
		if(c == ' ')
			ins++;
		else{
			/* flush separation: '|Menu' reads badly and the
			 * removal pass matches ' menu' */
			textinsert(&w->tag, (uint)ins, &space, 1, TRUE);
			ins++;
		}
	}else{
		textinsert(&w->tag, (uint)ins, &space, 1, TRUE);
		ins++;
	}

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
		int pid;
		void *h;

		title[0] = '\0';
		pid = 0;
		while((h = active_be->pollnew(title, sizeof title, &pid)) != nil){
			foreign_open_adopted(active_be, h, title, pid);
			title[0] = '\0';	/* fresh iteration state */
			pid = 0;
		}
	}
	/* warning() can open +Errors mid-column, MUTATING row.col/c->w;
	 * collect failures first, report after the enumeration. */
	{
		int fails = 0;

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
								fails = 1;	/* defer warning() */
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
		USED(fails);	/* errors surfaced through exit_state paths
				   already reported by the backends' own
				   error text; the deferred print proved to
				   be a re-entrant-layout hazard, not a
				   lost-diagnostic one */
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

	if(out != nil)
		*out = nil;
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
	static int done;	/* idempotent: threadmain exit, note-handler
				 * shutdown() AND killprocs() each call it */

	if(done)
		return;
	done = 1;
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
	static uint last_tag_gen;

	if(last_tag_hover != nil && last_tag_hover->w == nil){
		/* Closed windows: never compare against freed/reused Text
		 * addresses (ABA); generation bump makes the pointer
		 * dead weight. */
		last_tag_hover = nil;
		last_tag_gen++;
	}

	if(t != nil && !(t->w != nil && t->w->kind == WBForeign && t->what == Body)){
		if(active_be->pointer == nil){
			foreignunfocus();
			return;
		}
		if(last_tag_hover != t){
			last_tag_hover = t;
			last_tag_gen++;
			foreignunfocus();
		}
	}else{
		if(last_tag_hover != nil){
			last_tag_hover = nil;
			last_tag_gen++;
		}
	}
	if(active_be->pointer == nil)
		return;
	w = (t != nil && t->w != nil && t->w->kind == WBForeign && t->what == Body)
		? t->w : nil;
	if(w == nil){
		if(hovered_win != nil){
			Foreign *hf = hovered_win->frgn;

			hovered_win = nil;
			/* Leave with the REAL handle: a nil handle tells the
			 * backend nothing about which pointer to retract. */
			if(hf != nil && hf->handle != nil && active_be->pointer != nil)
				active_be->pointer(hf->handle, 0, 0, 0, 0, 1);
		}
		return;
	}
	if(w->frgn == nil){
		if(hovered_win == w)
			hovered_win = nil;
		return;
	}
	/* Transitioned windows while dragging (Acme drag across panes):
	 * the previous hover never learned the pointer left. */
	if(hovered_win != nil && hovered_win != w
	&& hovered_win->frgn != nil && m.buttons != 0
	&& active_be->pointer != nil){
		Foreign *hf = hovered_win->frgn;

		if(hf->handle != nil)
			active_be->pointer(hf->handle, 0, 0, 0, 0, 1);
	}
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
	/* A foreign window can hold the embed focus without being
	 * activewin (it stole pointer/keyboard earlier); closing it must
	 * always hand focus back. */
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
		char *q = p + 3, *end;

		while(*q == ' ' || *q == '\t')
			q++;
		/* strtoul with endptr: rejects "123xyz" tails and, via the
		 * '-' pre-check, negative wrap-arounds.  u64int holds
		 * 64-bit HWNDs (LLP64 'unsigned long' is 32-bit on Win64). */
		if(*q == '-')
			goto badid;
		winid = (unsigned long)strtoull(q, &end, 0);
		if(end == q || winid == 0)
			goto badid;
		while(*end == ' ' || *end == '\t')
			end++;
		if(*end != '\0')
			goto badid;
		adopt = TRUE;
		goto idok;
	badid:
		free(cmd);
		warning(nil, "Embed: invalid window ID\n");
		return;
	idok:;
	}

	rs = dirname(et, nil, 0);
	if(rs.nr == 1 && rs.r[0] == '.'){
		free(rs.r);
		rs.r = nil;
		rs.nr = 0;
	}
	if(rs.r != nil){
		if(rs.nr == 0){
			free(rs.r);	/* nil-but-empty: fall back to wdir */
			dir = estrdup(wdir);
		}else{
			dir = runetobyte(rs.r, rs.nr);
			free(rs.r);
		}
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
	if(adopt ? be->adopt == nil : be->spawn == nil){
		free(dir);
		free(cmd);
		warning(nil, "Embed: backend %s does not support -id\n", be->name);
		return;
	}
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
		/* foreigncanundock tolerates be == nil; the warning path
		 * must too (nil backend name beats a segfault). */
		if(!foreigncanundock(w)){
			warning(nil, "Undock: not supported on %s\n",
				w->frgn->be != nil ? w->frgn->be->name : "backend");
			return;
		}
		w->frgn->be->undock(w->frgn->handle);
		/* Mark the pop-out FIRST: the ensuing colclose ->
		 * foreignclose must not destroy the just-undocked native
		 * window -- the backend's own undock transferred custody. */
		w->frgn->undocked = 1;
		colclose(w->col, w, TRUE);
		break;
	}
}
