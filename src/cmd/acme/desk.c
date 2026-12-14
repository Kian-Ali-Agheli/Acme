#include <u.h>
#include <libc.h>
#include <draw.h>
#include <thread.h>
#include <cursor.h>
#include <mouse.h>
#include <keyboard.h>
#include <frame.h>
#include <fcall.h>
#include <bio.h>
#include <plumb.h>
#include <libsec.h>
#include "dat.h"
#include "fns.h"

Desk	**desks;
int	ndesk;
Desk	*curdesk;

static Rune LNewdeskTag[] = { 'N', 'e', 'w', 'd', 'e', 's', 'k', 0 };
static Rune LDeldeskTag[] = { 'D', 'e', 'l', 'd', 'e', 's', 'k', 0 };

static Desk*
deskbyid(int id)
{
	int i;

	for(i = 0; i < ndesk; i++)
		if(desks[i]->id == id)
			return desks[i];
	return nil;
}

static int
deskindex(Desk *d)
{
	int i;

	for(i = 0; i < ndesk; i++)
		if(desks[i] == d)
			return i;
	return -1;
}

static int
nextdeskid(void)
{
	int id;

	for(id = 1; ; id++)
		if(deskbyid(id) == nil)
			return id;
}

static Desk*
deskcreate(Row *r, int id)
{
	Desk *d;
	int i;

	d = emalloc(sizeof(Desk));
	d->id = id;
	d->col = nil;
	d->ncol = 0;
	d->r = r->r;
	d->activecol = nil;
	d->activewin = nil;
	d->barttext = nil;

	/* Keep desks sorted by ascending id */
	for(i = 0; i < ndesk; i++)
		if(desks[i]->id > id)
			break;
	desks = erealloc(desks, (ndesk + 1) * sizeof(Desk*));
	memmove(desks + i + 1, desks + i, (ndesk - i) * sizeof(Desk*));
	desks[i] = d;
	ndesk++;
	return d;
}

void
desksync(Row *r)
{
	int i;

	if(curdesk == nil)
		return;
	curdesk->col = r->col;
	curdesk->ncol = r->ncol;
	curdesk->r = r->r;
	for(i = 0; i < r->ncol; i++)
		r->col[i]->desk = curdesk;
}

void
deskinit(Row *r)
{
	Desk *d;

	if(ndesk > 0){
		desksync(r);
		desksettag(r);
		return;
	}
	d = deskcreate(r, 1);
	d->col = r->col;
	d->ncol = r->ncol;
	d->r = r->r;
	curdesk = d;
	desksettag(r);
}

int
winisvisible(Window *w)
{
	if(w == nil || w->col == nil || w->col->desk == nil || curdesk == nil)
		return TRUE;
	return w->col->desk == curdesk;
}

int
textisvisible(Text *t)
{
	if(t == nil || curdesk == nil)
		return TRUE;
	if(t->w != nil){
		if(t->what == Body && t->w->kind != WBText)
			return FALSE;
		return winisvisible(t->w);
	}
	if(t->col != nil && t->col->desk != nil)
		return t->col->desk == curdesk;
	return TRUE;
}

Window*
desklookid(int id, int dump)
{
	int d, i, j;
	Desk *dk;
	Column *c;
	Window *w;

	desksync(&row);
	for(d = 0; d < ndesk; d++){
		dk = desks[d];
		for(i = 0; i < dk->ncol; i++){
			c = dk->col[i];
			for(j = 0; j < c->nw; j++){
				w = c->w[j];
				if(dump){
					if(w->dumpid == id)
						return w;
				}else{
					if(w->id == id)
						return w;
				}
			}
		}
	}
	return nil;
}

static int
findrunestr(Rune *hay, int nhay, Rune *needle, int nneedle)
{
	int i;

	if(nneedle <= 0 || nhay < nneedle)
		return -1;
	for(i = 0; i <= nhay - nneedle; i++)
		if(runeeq(hay + i, nneedle, needle, nneedle))
			return i;
	return -1;
}

void
desksettag(Row *r)
{
	Text *t;
	Rune *buf, *newr;
	uint nc, q0, q1;
	int pos, nnew, i;
	Fmt f;
	char *s;

	if(r == nil || ndesk == 0)
		return;
	t = &r->tag;
	textcommit(t, TRUE);
	nc = t->file->b.nc;
	buf = runemalloc(nc + 1);
	bufread(&t->file->b, 0, buf, nc);

	pos = findrunestr(buf, nc, LDeldeskTag, runestrlen(LDeldeskTag));
	if(pos < 0){
		free(buf);
		return;
	}
	q0 = pos + runestrlen(LDeldeskTag);
	q1 = q0;
	while(q1 < nc && buf[q1] != '|' && buf[q1] != '\n')
		q1++;
	free(buf);

	fmtstrinit(&f);
	for(i = 0; i < ndesk; i++){
		if(desks[i] == curdesk)
			fmtprint(&f, " [Desk%d]", desks[i]->id);
		else
			fmtprint(&f, " Desk%d", desks[i]->id);
	}
	fmtprint(&f, " ");
	s = fmtstrflush(&f);
	if(s == nil)
		return;
	newr = bytetorune(s, &nnew);
	free(s);

	textdelete(t, q0, q1, TRUE);
	textinsert(t, q0, newr, nnew, TRUE);
	free(newr);
}

void
deskensuretag(Row *r)
{
	Text *t;
	Rune *buf, *ins;
	uint nc, q;
	int nins;
	char *s;

	t = &r->tag;
	textcommit(t, TRUE);
	nc = t->file->b.nc;
	buf = runemalloc(nc + 1);
	bufread(&t->file->b, 0, buf, nc);
	if(findrunestr(buf, nc, LDeldeskTag, runestrlen(LDeldeskTag)) >= 0){
		free(buf);
		desksettag(r);
		return;
	}
	q = nc;
	while(q > 0 && (buf[q-1] == '\n' || buf[q-1] == ' '))
		q--;
	free(buf);

	if(findrunestr(LNewdeskTag, 7, LNewdeskTag, 7) >= 0){
		s = (q > 0) ? " Newdesk Deldesk | " : "Newdesk Deldesk | ";
		ins = bytetorune(s, &nins);
		textinsert(t, q, ins, nins, TRUE);
		free(ins);
	}
	desksettag(r);
}

void
deskredraw(Row *r)
{
	int i;
	Rectangle bodyr, or, r1, r2;
	Column *c;

	bodyr = r->r;
	bodyr.min.y = r->tag.fr.r.max.y + Border;
	draw(screen, bodyr, display->white, nil, ZP);

	or = curdesk->r;
	if(Dx(or) <= 0 || Dy(or) <= 0)
		or = r->r;

	r1 = bodyr;
	r1.max.x = r1.min.x;
	for(i = 0; i < r->ncol; i++){
		c = r->col[i];
		r1.min.x = r1.max.x;
		if(i == r->ncol - 1)
			r1.max.x = bodyr.max.x;
		else
			r1.max.x = (c->r.max.x - or.min.x) * Dx(bodyr) / Dx(or) + bodyr.min.x;
		if(r1.max.x < r1.min.x + Border + 1)
			r1.max.x = r1.min.x + Border + 1;
		if(i > 0){
			r2 = r1;
			r2.max.x = r2.min.x + Border;
			draw(screen, r2, display->black, nil, ZP);
			r1.min.x = r2.max.x;
		}
		colresize(c, r1);
	}
	curdesk->r = r->r;
}

static void
restorefocus(Desk *d, Row *r)
{
	int i, j;
	Column *c;
	Window *w;

	activecol = nil;
	activewin = nil;
	barttext = nil;

	for(i = 0; i < d->ncol; i++){
		c = d->col[i];
		if(c == d->activecol)
			activecol = c;
		if(&c->tag == d->barttext)
			barttext = d->barttext;
		for(j = 0; j < c->nw; j++){
			w = c->w[j];
			if(w == d->activewin)
				activewin = w;
			if(&w->tag == d->barttext || &w->body == d->barttext)
				barttext = d->barttext;
		}
	}
	if(d->barttext == &r->tag)
		barttext = &r->tag;
}

static void
cleartransients(Row *r)
{
	if(mousetext != nil && mousetext != &r->tag)
		mousetext = nil;
	if(typetext != nil && typetext != &r->tag)
		typetext = nil;
	if(seltext != nil && seltext != &r->tag)
		seltext = nil;
	if(argtext != nil && argtext != &r->tag)
		argtext = nil;
	clearmouse();
}

static void
deskhideforeign(Desk *d)
{
	int i, j;
	Column *c;
	Window *w;

	if(d == nil)
		return;
	for(i = 0; i < d->ncol; i++){
		c = d->col[i];
		for(j = 0; j < c->nw; j++){
			w = c->w[j];
			if(w->kind == WBForeign)
				foreignhide(w);
		}
	}
}

void
deskswitch(Row *r, Desk *dst)
{
	if(dst == nil || dst == curdesk)
		return;
	desksync(r);
	curdesk->activecol = activecol;
	curdesk->activewin = activewin;
	curdesk->barttext = barttext;

	cleartransients(r);
	deskhideforeign(curdesk);

	curdesk = dst;
	r->col = curdesk->col;
	r->ncol = curdesk->ncol;
	restorefocus(curdesk, r);

	deskredraw(r);
	desksettag(r);
}

void
deskswitchid(Row *r, int id)
{
	Desk *d;

	d = deskbyid(id);
	if(d != nil)
		deskswitch(r, d);
}

void
deskloadswitch(Row *r, int id)
{
	Desk *d;

	desksync(r);
	d = deskbyid(id);
	if(d == nil)
		d = deskcreate(r, id);
	deskswitch(r, d);
}

int
deskcleanall(Row *r)
{
	int d, i, clean;
	Desk *dk;

	desksync(r);
	clean = TRUE;
	for(d = 0; d < ndesk; d++){
		dk = desks[d];
		for(i = 0; i < dk->ncol; i++)
			clean &= colclean(dk->col[i]);
	}
	return clean;
}

void
deskallwindows(void (*f)(Window*, void*), void *arg)
{
	int d, i, j;
	Desk *dk;
	Column *c;

	desksync(&row);
	for(d = 0; d < ndesk; d++){
		dk = desks[d];
		for(i = 0; i < dk->ncol; i++){
			c = dk->col[i];
			for(j = 0; j < c->nw; j++)
				(*f)(c->w[j], arg);
		}
	}
}

/* Parse "2", "Desk2", "[Desk2]", "desk2" -> 2; returns 0 if invalid. */
static int
parsedeskid(Rune *r, int n)
{
	int i, id;

	while(n > 0 && (*r == ' ' || *r == '\t' || *r == '[')){
		r++;
		n--;
	}
	while(n > 0 && (r[n-1] == ' ' || r[n-1] == '\t' || r[n-1] == ']'))
		n--;
	if(n >= 4 &&
	   (r[0] == 'D' || r[0] == 'd') &&
	   (r[1] == 'e' || r[1] == 'E') &&
	   (r[2] == 's' || r[2] == 'S') &&
	   (r[3] == 'k' || r[3] == 'K')){
		r += 4;
		n -= 4;
	}
	if(n <= 0)
		return 0;
	id = 0;
	for(i = 0; i < n; i++){
		if(r[i] < '0' || r[i] > '9')
			return 0;
		id = id * 10 + (r[i] - '0');
		if(id > 9999)
			return 0;
	}
	return id;
}

static int
getdeskarg(Text *argt, Rune *arg, int narg)
{
	Rune *r, *a;
	int n, na, id;

	id = 0;
	getarg(argt, FALSE, FALSE, &r, &n);
	if(r != nil){
		if(n > 0)
			id = parsedeskid(r, n);
		free(r);
		if(id > 0)
			return id;
	}
	if(narg > 0){
		a = findbl(arg, narg, &na);
		if(a != arg)
			id = parsedeskid(arg, narg - na);
	}
	return id;
}

void
newdesk(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	Desk *d;
	int i, ncol;

	USED(et);
	USED(_0);
	USED(_1);
	USED(_2);

	ncol = getdeskarg(argt, arg, narg);
	if(ncol <= 0)
		ncol = 2;
	if(ncol > 10)
		ncol = 10;

	desksync(&row);
	d = deskcreate(&row, nextdeskid());
	deskswitch(&row, d);
	for(i = 0; i < ncol; i++)
		if(rowadd(&row, nil, -1) == nil)
			break;
	desksync(&row);
	desksettag(&row);
}

void
deldesk(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	Desk *dk, *next;
	Column *c;
	Window *w;
	int id, idx, i, j, wasactive;

	USED(et);
	USED(_0);
	USED(_1);
	USED(_2);

	desksync(&row);
	if(ndesk <= 1){
		warning(nil, "can't delete last desktop\n");
		return;
	}

	id = getdeskarg(argt, arg, narg);
	if(id > 0){
		dk = deskbyid(id);
		if(dk == nil){
			warning(nil, "Deldesk: no Desk%d\n", id);
			return;
		}
	}else
		dk = curdesk;

	for(i = 0; i < dk->ncol; i++)
		if(colclean(dk->col[i]) == 0)
			return;
	for(i = 0; i < dk->ncol; i++){
		c = dk->col[i];
		for(j = 0; j < c->nw; j++){
			w = c->w[j];
			if(w->nopen[QWevent]+w->nopen[QWaddr]+w->nopen[QWdata]+w->nopen[QWxdata] > 0){
				warning(nil, "can't delete Desk%d; %.*S is running an external command\n",
					dk->id, w->body.file->nname, w->body.file->name);
				return;
			}
		}
	}

	idx = deskindex(dk);
	wasactive = (dk == curdesk);

	for(i = 0; i < dk->ncol; i++)
		colcloseall(dk->col[i]);
	free(dk->col);
	free(dk);

	ndesk--;
	memmove(desks + idx, desks + idx + 1, (ndesk - idx) * sizeof(Desk*));

	if(wasactive){
		cleartransients(&row);
		next = desks[idx > 0 ? idx - 1 : 0];
		curdesk = next;
		row.col = curdesk->col;
		row.ncol = curdesk->ncol;
		restorefocus(curdesk, &row);
		deskredraw(&row);
	}else
		deskredraw(&row);

	desksettag(&row);
}

void
deskcmd(Text *et, Text *_0, Text *argt, int flag1, int _2, Rune *arg, int narg)
{
	Desk *d;
	int id, idx;

	USED(et);
	USED(_0);
	USED(_2);

	desksync(&row);
	id = (flag1 > 0) ? flag1 : getdeskarg(argt, arg, narg);
	if(id > 0){
		d = deskbyid(id);
		if(d == nil){
			warning(nil, "Desk: no Desk%d\n", id);
			return;
		}
		deskswitch(&row, d);
		return;
	}
	if(ndesk > 1){
		idx = (deskindex(curdesk) + 1) % ndesk;
		deskswitch(&row, desks[idx]);
	}
}

void
movewin(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	Window *w;
	Column *srccol;
	Desk *src, *dst;
	int id;

	USED(_0);
	USED(_1);
	USED(_2);

	desksync(&row);
	w = (et != nil && et->w != nil) ? et->w : activewin;
	if(w == nil || w->col == nil){
		warning(nil, "Move: no window\n");
		return;
	}
	id = getdeskarg(argt, arg, narg);
	if(id <= 0){
		warning(nil, "Move: specify desktop number (e.g. Move 2)\n");
		return;
	}
	dst = deskbyid(id);
	if(dst == nil){
		warning(nil, "Move: no Desk%d\n", id);
		return;
	}
	src = curdesk;
	if(dst == src)
		return;

	srccol = w->col;
	if(w == activewin)
		activewin = nil;
	if(barttext != nil && barttext->w == w)
		barttext = nil;
	if(seltext != nil && seltext->w == w)
		seltext = nil;
	if(mousetext != nil && mousetext->w == w)
		mousetext = nil;
	if(typetext != nil && typetext->w == w)
		typetext = nil;

	/* Detach window from current desktop without freeing it */
	colclose(srccol, w, FALSE);
	desksync(&row);
	src->activecol = activecol;
	src->activewin = activewin;
	src->barttext = barttext;

	/* Briefly swap to destination desktop to lay out w via coladd (before flushimage) */
	curdesk = dst;
	row.col = dst->col;
	row.ncol = dst->ncol;
	if(row.ncol == 0)
		rowadd(&row, nil, -1);
	else if(!eqrect(dst->r, row.r))
		deskredraw(&row);
	coladd(row.col[row.ncol - 1], w, nil, -1);
	dst->activecol = row.col[row.ncol - 1];
	dst->activewin = w;
	desksync(&row);

	/* Return to source desktop and repaint before display flush */
	curdesk = src;
	row.col = src->col;
	row.ncol = src->ncol;
	restorefocus(src, &row);
	deskredraw(&row);
	if(w->kind == WBForeign)
		foreignhide(w);
}
