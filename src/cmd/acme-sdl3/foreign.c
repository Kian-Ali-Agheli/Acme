#include <u.h>
#include <libc.h>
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

struct Foreign
{
	ForeignBackend	*be;
	void		*handle;
	int		pid;
	int		adopted;
};

static ForeignBackend *active_be;

static ForeignBackend*
ensure_backend(void)
{
	char drv[32], err[256];
	unsigned long long x11win = 0;
	void *wldpy = nil, *wlsurf = nil;
	double sx = 1.0, sy = 1.0;

	if(active_be != nil)
		return active_be;
	drv[0] = '\0';
	if(sdl3_get_native_window(drv, sizeof drv, &x11win, &wldpy, &wlsurf, &sx, &sy) < 0){
		warning(nil, "Embed: could not query native SDL window\n");
		return nil;
	}
	if(strcmp(drv, "x11") == 0){
		err[0] = '\0';
		if(foreign_x11_backend.init(x11win, wldpy, wlsurf, sx, sy, err, sizeof err) < 0){
			warning(nil, "Embed: %s\n", err[0] ? err : "X11 init failed");
			return nil;
		}
		active_be = &foreign_x11_backend;
		return active_be;
	}
	if(strcmp(drv, "wayland") == 0){
		warning(nil, "Embed: native Wayland backend not yet implemented (use SDL_VIDEO_DRIVER=x11 for XWayland)\n");
		return nil;
	}
	warning(nil, "Embed: unsupported video driver '%s'\n", drv);
	return nil;
}

void
foreignresize(Window *w, Rectangle r)
{
	Foreign *f;
	int vis;

	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	f = w->frgn;
	vis = winisvisible(w) && Dx(r) > 0 && Dy(r) > 0;
	if(f->be->resize != nil)
		f->be->resize(f->handle, r.min.x, r.min.y, Dx(r), Dy(r), vis);
}

void
foreignhide(Window *w)
{
	if(w == nil || w->kind != WBForeign || w->frgn == nil)
		return;
	if(w->frgn->be->setvisible != nil)
		w->frgn->be->setvisible(w->frgn->handle, 0);
}

void
foreignfocus(Window *w)
{
	if(w == nil || w->kind == 0 || w->frgn == nil)
		return;
	if(w->frgn->be->focus != nil)
		w->frgn->be->focus(w->frgn->handle);
}

void
foreignunfocus(void)
{
	if(active_be != nil && active_be->unfocus != nil)
		active_be->unfocus();
}

void
foreignclose(Window *w)
{
	Foreign *f;

	if(w == nil || w->frgn == nil)
		return;
	f = w->frgn;
	w->frgn = nil;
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
	w->frgn = nil;
	if(f->be->destroy != nil)
		f->be->destroy(f->handle, 1);
	free(f);
}

/*
 * Embed <cmd [args...]>
 * Embed -id <hex-or-dec-xid>
 */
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

	USED(_0);
	USED(_1);
	USED(_2);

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
		char *sp = strpbrk(p, " \t");
		int clen = sp ? (int)(sp - p) : (int)strlen(p);
		rname = runesmprint("embed:%.*s", clen, p);
	}
	winsetname(w, rname, runestrlen(rname));
	free(rname);
	free(cmd);

	winsettag(w);
	textsetselect(&w->tag, w->tag.file->b.nc, w->tag.file->b.nc);
	foreignresize(w, w->body.fr.r);
	xfidlog(w, "new");
}

/*
 * Tag commands on WBForeign windows:
 *   flag1 == 0: Focus
 *   flag1 == 1: Undock (return embedded window to desktop and close pane)
 */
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
		if(w->frgn->be->undock != nil)
			w->frgn->be->undock(w->frgn->handle);
		colclose(w->col, w, TRUE);
		break;
	}
}
