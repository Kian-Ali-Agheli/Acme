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

int	winid;

void
wininit(Window *w, Window *clone, Rectangle r)
{
	Rectangle r1, br;
	File *f;
	Reffont *rf;
	Rune *rp;
	int nc;

	w->tag.w = w;
	w->taglines = 1;
	w->tagexpand = TRUE;
	w->body.w = w;
	w->id = __atomic_add_fetch(&winid, 1, __ATOMIC_RELAXED);
	incref(&w->ref);
	if(globalincref)
		incref(&w->ref);
	w->ctlfid = ~0;
	w->utflastqid = -1;
	w->ptyfd = -1;
	w->ptypid = 0;
	w->ptyboundary = 0;
	r1 = r;

	w->tagtop = r;
	w->tagtop.max.y = r.min.y + font->height;
	r1.max.y = r1.min.y + w->taglines*font->height;

	incref(&reffont.ref);
	f = fileaddtext(nil, &w->tag);
	textinit(&w->tag, f, r1, &reffont, tagcols);
	w->tag.what = Tag;
	/* tag is a copy of the contents, not a tracked image */
	if(clone){
		textdelete(&w->tag, 0, w->tag.file->b.nc, TRUE);
		nc = clone->tag.file->b.nc;
		rp = runemalloc(nc);
		bufread(&clone->tag.file->b, 0, rp, nc);
		textinsert(&w->tag, 0, rp, nc, TRUE);
		free(rp);
		filereset(w->tag.file);
		textsetselect(&w->tag, nc, nc);
	}
	r1 = r;
	r1.min.y += w->taglines*font->height + 1;
	if(r1.max.y < r1.min.y)
		r1.max.y = r1.min.y;
	f = nil;
	if(clone){
		f = clone->body.file;
		w->body.org = clone->body.org;
		w->isscratch = clone->isscratch;
		rf = rfget(FALSE, FALSE, FALSE, clone->body.reffont->f->name);
		if(rf == nil)
			rf = rfget(FALSE, FALSE, FALSE, nil);	/* clone's font unloadable: default */
	}else
		rf = rfget(FALSE, FALSE, FALSE, nil);
	if(rf == nil){
		/* Boot font path too: pin the ambient reffont (guaranteed
		 * loaded) so textinit never stores a NULL. */
		rf = &reffont;
		incref(&reffont.ref);
	}
	f = fileaddtext(f, &w->body);
	w->body.what = Body;
	textinit(&w->body, f, r1, rf, textcols);
	r1.min.y -= 1;
	r1.max.y = r1.min.y+1;
	draw(screen, r1, tagcols[BORD], nil, ZP);
	textscrdraw(&w->body);
	w->r = r;
	br.min = w->tag.scrollr.min;
	br.max.x = br.min.x + Dx(button->r);
	br.max.y = br.min.y + Dy(button->r);
	draw(screen, br, button, nil, button->r.min);
	w->filemenu = TRUE;
	w->maxlines = w->body.fr.maxlines;
	w->autoindent = globalautoindent;
	if(clone){
		w->dirty = clone->dirty;
		w->autoindent = clone->autoindent;
		w->rtl = clone->rtl;
	}else
		w->rtl = globalrtl;
	/* RTL must be set BEFORE any textsettling/drawing: the old order
	 * rendered LTR first, then redrew WITHOUT frclear (stale glyph
	 * ghosts in the frame).  Clone selection lands after the flag so
	 * textsetselect inherits the right geometry too. */
	w->body.fr.rtl = w->rtl;
	if(w->rtl && winisvisible(w)){
		frclear(&w->body.fr, 0);
		textredraw(&w->body, w->body.fr.r, w->body.fr.font, w->body.fr.b, -1);
	}
	if(clone){
		textsetselect(&w->body, clone->body.q0, clone->body.q1);
		winsettag(w);
	}
	if(w->rtl && winisvisible(w))
		textredraw(&w->body, w->body.fr.r, w->body.fr.font, w->body.fr.b, -1);
}

/*
 * Draw the appropriate button.
 */
void
windrawbutton(Window *w)
{
	Image *b;
	Rectangle br;

	if(!winisvisible(w))
		return;
	b = button;
	if(!w->isdir && !w->isscratch && (w->body.file->mod || w->body.ncache))
		b = modbutton;
	br.min = w->tag.scrollr.min;
	br.max.x = br.min.x + Dx(b->r);
	br.max.y = br.min.y + Dy(b->r);
	draw(screen, br, b, nil, b->r.min);
}

int
delrunepos(Window *w)
{
	Rune *r;
	int i;

	r = parsetag(w, 0, &i);
	free(r);
	i += 2;
	if(i >= w->tag.file->b.nc)
		return -1;
	return i;
}

void
movetodel(Window *w)
{
	int n;

	n = delrunepos(w);
	if(n < 0)
		return;
	moveto(mousectl, addpt(frptofchar(&w->tag.fr, n), Pt(4, w->tag.fr.font->height-4)));
}

/*
 * Compute number of tag lines required
 * to display entire tag text.
 */
int
wintaglines(Window *w, Rectangle r)
{
	int n;
	Rune rune;
	Point p;

	if(!w->tagexpand && !w->showdel)
		return 1;
	w->showdel = FALSE;
	w->tag.fr.noredraw = 1;
	textresize(&w->tag, r, TRUE);
	w->tag.fr.noredraw = 0;
	w->tagsafe = FALSE;

	if(!w->tagexpand) {
		/* use just as many lines as needed to show the Del */
		n = delrunepos(w);
		if(n < 0)
			return 1;
		p = subpt(frptofchar(&w->tag.fr, n), w->tag.fr.r.min);
		return 1 + p.y / w->tag.fr.font->height;
	}

	/* can't use more than we have; a degenerate pane (Dy < 1 line)
	 * resolves maxlines==0 -- report ONE line requirement so
	 * winresize's callers don't divide-and-collapse to 0. */
	if(w->tag.fr.nlines >= w->tag.fr.maxlines)
		return w->tag.fr.maxlines > 0 ? w->tag.fr.maxlines : 1;

	/* if tag ends with \n, include empty line at end for typing */
	n = w->tag.fr.nlines;
	if(w->tag.file->b.nc > 0){
		bufread(&w->tag.file->b, w->tag.file->b.nc-1, &rune, 1);
		if(rune == '\n')
			n++;
	}
	if(n == 0)
		n = 1;
	return n;
}

int
winresize(Window *w, Rectangle r, int safe, int keepextra)
{
	int oy, y, mouseintag, mouseinbody;
	Point p;
	Rectangle r1;

	if(!winisvisible(w)){
		w->r = r;
		w->tagsafe = FALSE;
		return w->r.max.y;
	}
	mouseintag = ptinrect(mouse->xy, w->tag.all);
	mouseinbody = ptinrect(mouse->xy, w->body.all);

	/* tagtop is first line of tag */
	w->tagtop = r;
	w->tagtop.max.y = r.min.y+font->height;

	r1 = r;
	r1.max.y = min(r.max.y, r1.min.y + w->taglines*font->height);

	/* If needed, recompute number of lines in tag. */
	if(!safe || !w->tagsafe || !eqrect(w->tag.all, r1)){
		w->taglines = wintaglines(w, r);
		r1.max.y = min(r.max.y, r1.min.y + w->taglines*font->height);
	}

	/* If needed, resize & redraw tag. */
	y = r1.max.y;
	if(!safe || !w->tagsafe || !eqrect(w->tag.all, r1)){
		textresize(&w->tag, r1, TRUE);
		y = w->tag.fr.r.max.y;
		windrawbutton(w);
		w->tagsafe = TRUE;

		/* If mouse is in tag, pull up as tag closes. */
		if(mouseintag && !ptinrect(mouse->xy, w->tag.all)){
			p = mouse->xy;
			p.y = w->tag.all.max.y-3;
			moveto(mousectl, p);
		}

		/* If mouse is in body, push down as tag expands. */
		if(mouseinbody && ptinrect(mouse->xy, w->tag.all)){
			p = mouse->xy;
			p.y = w->tag.all.max.y+3;
			moveto(mousectl, p);
		}
	}

	/* If needed, resize & redraw body. */
	r1 = r;
	r1.min.y = y;
	if(!safe || !eqrect(w->body.all, r1)){
		oy = y;
		if(w->kind == WBGraphic || w->kind == WBForeign){
			/* Border row only when a FULL tag strip exists:
			 * y+1 on a shorter-than-font pane previously drew
			 * OVER the partial tag line. */
			if(y+font->height <= r.max.y){
				r1.min.y = y;
				r1.max.y = y+1;
				draw(screen, r1, tagcols[BORD], nil, ZP);
				y++;
				r1.min.y = min(y, r.max.y);
				r1.max.y = r.max.y;
			}else{
				r1.min.y = y;
				r1.max.y = y;
			}
			w->body.all = r1;
			w->body.scrollr = ZR;
			w->body.fr.r = r1;
			w->body.fr.maxlines = max(0, Dy(r1)/font->height);
			w->body.fr.nlines = w->body.fr.maxlines;
			w->r = r;
			w->r.max.y = r.max.y;
			if(w->kind == WBGraphic)
				graphicdraw(w);
			else{
				foreignresize(w, r1);
				foreigndraw(w);
			}
			w->body.all.min.y = oy;
		}else{
			if(y+1+w->body.fr.font->height <= r.max.y){	/* room for one line */
				r1.min.y = y;
				r1.max.y = y+1;
				draw(screen, r1, tagcols[BORD], nil, ZP);
				y++;
				r1.min.y = min(y, r.max.y);
				r1.max.y = r.max.y;
			}else{
				draw(screen, r1, textcols[BACK], nil, ZP);
				r1.min.y = y;
				r1.max.y = y;
			}
			y = textresize(&w->body, r1, keepextra);
			w->r = r;
			w->r.max.y = y;
			textscrdraw(&w->body);
			w->body.all.min.y = oy;
		}
	}else{
		/* Body extents unchanged BUT the window still MOVED (pure
		 * translation): publish w->r so hit-tests and visibility
		 * use today's geometry. */
		w->r = r;
	}
	w->maxlines = min(w->body.fr.nlines, max(w->maxlines, w->body.fr.maxlines));
	return w->r.max.y;
}

void
winlock1(Window *w, int owner)
{
	incref(&w->ref);
	qlock(&w->lk);
	w->owner = owner;
}

void
winlock(Window *w, int owner)
{
	int i, n;
	File *f;
	Text *snap[16], **dyn = nil, **txt;

	f = w->body.file;
	/* Snapshot f->text BEFORE locking: Zerox/Del mutate the array
	 * while we hold individual window locks (old code walked it
	 * live).  fileaddtext/textclose mutate under file's own
	 * bookkeeping; there is no dedicated lock, so the w->lk chain of
	 * windows is the mutual exclusion -- snapshot first, lock after. */
	n = f->ntext;
	if(n <= 16)
		txt = snap;
	else{
		dyn = emalloc(n*sizeof(Text*));
		txt = dyn;
	}
	memmove(txt, f->text, n*sizeof(Text*));
	for(i=0; i<n; i++)
		winlock1(txt[i]->w, owner);
	free(dyn);
}

void
winunlock(Window *w)
{
	int i, n;
	File *f;
	Text *snap[16], **dyn = nil, **txt;

	/*
	 * subtle: loop runs BACKWARDS (reverse of winlock) to release in
	 * opposite acquisition order; winclose on the last item may edit
	 * f->text and free f.  Snapshot first for the same race reason
	 * as winlock.
	 */
	f = w->body.file;
	n = f->ntext;
	if(n <= 16)
		txt = snap;
	else{
		dyn = emalloc(n*sizeof(Text*));
		txt = dyn;
	}
	memmove(txt, f->text, n*sizeof(Text*));
	for(i=n-1; i>=0; i--){
		w = txt[i]->w;
		w->owner = 0;
		qunlock(&w->lk);
		winclose(w);
	}
	free(dyn);
}

void
winmousebut(Window *w)
{
	moveto(mousectl, addpt(w->tag.scrollr.min,
		divpt(Pt(Dx(w->tag.scrollr), font->height), 2)));
}

void
windirfree(Window *w)
{
	int i;
	Dirlist *dl;

	if(w->isdir){
		for(i=0; i<w->ndl; i++){
			dl = w->dlp[i];
			free(dl->r);
			free(dl);
		}
		free(w->dlp);
	}
	w->dlp = nil;
	w->ndl = 0;
}

void
winclose(Window *w)
{
	int i;

	if(decref(&w->ref) == 0){
		winptyclose(w);
		xfidlog(w, "del");
		windirfree(w);
		bookclose(w);
		graphicclose(w);
		foreignclose(w);
		textclose(&w->tag);
		textclose(&w->body);
		if(activewin == w)
			activewin = nil;
		for(i=0; i<w->nincl; i++)
			free(w->incl[i]);
		free(w->incl);
		free(w->events);
		free(w);
	}
}

void
windelete(Window *w)
{
	Xfid *x;

	x = w->eventx;
	if(x){
		w->nevents = 0;
		free(w->events);
		w->events = nil;
		w->eventx = nil;
		sendp(x->c, nil);	/* wake him up */
	}
}

void
winundo(Window *w, int isundo)
{
	Text *body;
	int i;
	File *f;
	Window *v;

	w->utflastqid = -1;
	body = &w->body;
	fileundo(body->file, isundo, &body->q0, &body->q1);
	if(winisvisible(w))
		textshow(body, body->q0, body->q1, 1);
	f = body->file;
	for(i=0; i<f->ntext; i++){
		v = f->text[i]->w;
		v->dirty = (f->seq != v->putseq);
		if(v != w){
			if(winisvisible(v)){
				v->body.q0 = v->body.fr.p0+v->body.org;
				v->body.q1 = v->body.fr.p1+v->body.org;
			}else if(v->body.q0 > body->file->b.nc
			     || v->body.q1 > body->file->b.nc){
				/* Hidden clones keep selections past the
				 * (shrunk) EOF; clamp so a later unhide
				 * doesn't paint OOB ranges. */
				v->body.q0 = min(v->body.q0, body->file->b.nc);
				v->body.q1 = min(v->body.q1, body->file->b.nc);
			}
		}
	}
	winsettag(w);
}

void
winsetname(Window *w, Rune *name, int n)
{
	Text *t;
	Window *v;
	int i;
	static Rune Lslashguide[] = { '/', 'g', 'u', 'i', 'd', 'e', 0 };
	static Rune Lpluserrors[] = { '+', 'E', 'r', 'r', 'o', 'r', 's', 0 };

	t = &w->body;
	if(runeeq(t->file->name, t->file->nname, name, n) == TRUE)
		return;
	/* Scratch policy: /guide and +Errors ARE scratch; everything else
	 * defaults by WINDOW KIND.  Foreign/graphic panes adopt non-file
	 * names (embed:*, image paths) and winsetname runs AFTER their
	 * caller set isscratch=TRUE -- clobbering it made Del nag, the
	 * dirty button flare, and Putall sweep them.  Text windows keep
	 * the classic rule. */
	if(n>=6 && runeeq(Lslashguide, 6, name+(n-6), 6))
		w->isscratch = TRUE;
	else if(n>=7 && runeeq(Lpluserrors, 7, name+(n-7), 7))
		w->isscratch = TRUE;
	else if(w->kind == WBText)
		w->isscratch = FALSE;
	filesetname(t->file, name, n);
	for(i=0; i<t->file->ntext; i++){
		v = t->file->text[i]->w;
		/* set the flag BEFORE drawing the tag: windrawbutton
		 * rendered clones with the stale isscratch. */
		v->isscratch = w->isscratch;
		winsettag(v);	/* winsettag already loops f->ntext: O(N) */
	}
}

void
wintype(Window *w, Text *t, Rune r)
{
	int i;

	if(w->kind == WBGraphic && t->what == Body){
		graphictype(w, r);
		return;
	}
	if(w->kind == WBForeign && t->what == Body)
		return;
	if(w->ptyfd >= 0 && t->what == Body){
		winptytype(w, t, r);
		return;
	}
	texttype(t, r);
	if(t->what == Body)
		for(i=0; i<t->file->ntext; i++)
			textscrdraw(t->file->text[i]);
	winsettag(w);
}

void
wincleartag(Window *w)
{
	int i, n;
	Rune *r;

	/* w must be committed */
	n = w->tag.file->b.nc;
	r = parsetag(w, 0, &i);
	for(; i<n; i++)
		if(r[i] == '|')
			break;
	if(i == n){
		free(r);	/* no '|': parsetag's buffer leaked here */
		return;
	}
	i++;
	textdelete(&w->tag, i, n, TRUE);
	free(r);
	w->tag.file->mod = FALSE;
	if(w->tag.q0 > i)
		w->tag.q0 = i;
	if(w->tag.q1 > i)
		w->tag.q1 = i;
	textsetselect(&w->tag, w->tag.q0, w->tag.q1);
}

Rune*
parsetag(Window *w, int extra, int *len)
{
	static Rune Ldelsnarf[] = { ' ', 'D', 'e', 'l', ' ', 'S', 'n', 'a', 'r', 'f', 0 };
	static Rune Lspacepipe[] = { ' ', '|', 0 };
	static Rune Ltabpipe[] = { '\t', '|', 0 };
	int i;
	Rune *r, *p, *pipe;

	r = runemalloc(w->tag.file->b.nc+extra+1);
	bufread(&w->tag.file->b, 0, r, w->tag.file->b.nc);
	r[w->tag.file->b.nc] = '\0';

	/*
	 * " |" or "\t|" ends left half of tag
	 * If we find " Del Snarf" in the left half of the tag
	 * (before the pipe), that ends the file name.
	 */
	pipe = runestrstr(r, Lspacepipe);
	if((p = runestrstr(r, Ltabpipe)) != nil && (pipe == nil || p < pipe))
		pipe = p;
	if((p = runestrstr(r, Ldelsnarf)) != nil && (pipe == nil || p < pipe))
		i = p - r;
	else {
		for(i=0; i<w->tag.file->b.nc; i++)
			if(r[i]==' ' || r[i]=='\t')
				break;
	}
	*len = i;
	return r;
}

void
winsettag1(Window *w)
{
	int i, j, k, n, bar, dirty, resize;
	Rune *new, *old, *r;
	uint q0, q1;
	static Rune Ldelsnarf[] = { ' ', 'D', 'e', 'l', ' ',
		'S', 'n', 'a', 'r', 'f', 0 };
	static Rune Lundo[] = { ' ', 'U', 'n', 'd', 'o', 0 };
	static Rune Lredo[] = { ' ', 'R', 'e', 'd', 'o', 0 };
	static Rune Lget[] = { ' ', 'G', 'e', 't', 0 };
	static Rune Lput[] = { ' ', 'P', 'u', 't', 0 };
	static Rune Llook[] = { ' ', 'L', 'o', 'o', 'k', ' ', 0 };
	static Rune Lpipe[] = { ' ', '|', 0 };
	static Rune Lnoscroll[] = { ' ', 'N', 'o',
		's', 'c', 'r', 'o', 'l', 'l', 0 };
	static Rune Lscroll[]   = { ' ', 'S', 'c', 'r', 'o', 'l', 'l', 0 };
	static Rune Lkill[]     = { ' ', 'K', 'i', 'l', 'l', 0 };
	static Rune Lgfxtag[]   = { ' ', 'F', 'i', 't', ' ',
		'A', 'c', 't', 'u', 'a', 'l', ' ',
		'Z', 'o', 'o', 'm', '+', ' ',
		'Z', 'o', 'o', 'm', '-', ' ',
		'G', 'e', 't', 0 };
	static Rune Lfrgntag[]  = { ' ', 'F', 'o', 'c', 'u', 's', ' ',
		'U', 'n', 'd', 'o', 'c', 'k', ' ',
		'K', 'i', 'l', 'l', 0 };

	/* there are races that get us here with stuff in the tag cache, so we take extra care to sync it */
	if(w->tag.ncache!=0 || w->tag.file->mod)
		wincommit(w, &w->tag);	/* check file name; also guarantees we can modify tag contents */
	old = parsetag(w, 0, &i);
	if(runeeq(old, i, w->body.file->name, w->body.file->nname) == FALSE){
		textdelete(&w->tag, 0, i, TRUE);
		textinsert(&w->tag, 0, w->body.file->name, w->body.file->nname, TRUE);
		free(old);
		old = runemalloc(w->tag.file->b.nc+1);
		bufread(&w->tag.file->b, 0, old, w->tag.file->b.nc);
		old[w->tag.file->b.nc] = '\0';
	}

	/* compute the text for the whole tag, replacing current only if it differs */
	new = runemalloc(w->body.file->nname+100);
	i = 0;
	if(w->body.file->nname != 0)
		runemove(new, w->body.file->name, w->body.file->nname);
	i += w->body.file->nname;
	runemove(new+i, Ldelsnarf, 10);
	i += 10;
	if(w->kind == WBGraphic){
		runemove(new+i, Lgfxtag, runestrlen(Lgfxtag));
		i += runestrlen(Lgfxtag);
	}else if(w->kind == WBForeign){
		if(foreigncanundock(w)){
			runemove(new+i, Lfrgntag, runestrlen(Lfrgntag));
			i += runestrlen(Lfrgntag);
		}else{
			/* without Undock: " Focus Kill" */
			static Rune Lfrgntagnou[] = { ' ', 'F', 'o', 'c', 'u', 's', ' ',
				'K', 'i', 'l', 'l', 0 };
			runemove(new+i, Lfrgntagnou, runestrlen(Lfrgntagnou));
			i += runestrlen(Lfrgntagnou);
		}
	}else{
		if(w->filemenu){
			if(w->body.needundo || w->body.file->delta.nc>0 || w->body.ncache){
				runemove(new+i, Lundo, 5);
				i += 5;
			}
			if(w->body.file->epsilon.nc > 0){
				runemove(new+i, Lredo, 5);
				i += 5;
			}
			dirty = w->body.file->nname && (w->body.ncache || w->body.file->seq!=w->putseq);
			if(!w->isdir && dirty){
				runemove(new+i, Lput, 4);
				i += 4;
			}
		}
		if(w->isdir){
			runemove(new+i, Lget, 4);
			i += 4;
		}
		if(w->ptyfd >= 0){
			if(w->ptyscroll){
				runemove(new+i, Lnoscroll, 9);
				i += 9;
			}else{
				runemove(new+i, Lscroll, 7);
				i += 7;
			}
			runemove(new+i, Lkill, 5);
			i += 5;
		}
		{
			static Rune Lrtl[] = { ' ', 'R', 't', 'l', 0 };
			static Rune Lltr[] = { ' ', 'L', 't', 'r', 0 };
			runemove(new+i, w->rtl ? Lltr : Lrtl, 4);
			i += 4;
		}
	}
	runemove(new+i, Lpipe, 2);
	i += 2;
	/* Bar search MUST start AFTER the name region: filenames and
	 * adopted titles routinely contain '|' ("embed:Page | Site"),
	 * and runestrchr(old,'|') from 0 shredded the user half there,
	 * duplicating the tag on every winsettag.  Recover the name
	 * boundary exactly like parsetag does: " Del Snarf" marker
	 * first, else the first space/tab. */
	{
		int ibeg = 0;
		Rune *pb;
		static Rune Ldsn[] = { ' ', 'D', 'e', 'l', ' ', 'S', 'n', 'a', 'r', 'f', 0 };

		pb = runestrstr(old, Ldsn);
		if(pb != nil)
			ibeg = pb - old;
		else
			for(ibeg=0; ibeg<w->tag.file->b.nc; ibeg++)
				if(old[ibeg]==' ' || old[ibeg]=='\t')
					break;
		pb = runestrchr(old+ibeg, '|');
		if(pb)
			k = (pb-old)+1;
		else{
			k = w->tag.file->b.nc;
			/* " Look " is a TEXT-window affordance: appending it
			 * to graphic/foreign tags mis-invoked the lexer. */
			if(w->body.file->seq == 0 && w->kind == WBText){
				runemove(new+i, Llook, 6);
				i += 6;
			}
		}
	}
	new[i] = 0;

	/* replace tag if the new one is different */
	resize = 0;
	if(runeeq(new, i, old, k) == FALSE){
		resize = 1;
		n = k;
		if(n > i)
			n = i;
		for(j=0; j<n; j++)
			if(old[j] != new[j])
				break;
		q0 = w->tag.q0;
		q1 = w->tag.q1;
		textdelete(&w->tag, j, k, TRUE);
		textinsert(&w->tag, j, new+j, i-j, TRUE);
		/* preserve user selection relative to the USER bar (found
		 * after the name region -- same rationale as above) */
		{
			int ibeg2 = 0;
			Rune *pb2;
			static Rune Ldsn2[] = { ' ', 'D', 'e', 'l', ' ', 'S', 'n', 'a', 'r', 'f', 0 };

			pb2 = runestrstr(old, Ldsn2);
			if(pb2 != nil)
				ibeg2 = pb2 - old;
			else
				for(ibeg2=0; ibeg2<w->tag.file->b.nc; ibeg2++)
					if(old[ibeg2]==' ' || old[ibeg2]=='\t')
						break;
			r = runestrchr(old+ibeg2, '|');
			if(r){
				bar = r-old;
				if(q0 > bar){
					Rune *pn = runestrchr(new+ibeg2, '|');

					if(pn != nil){
						bar = (pn-new)-bar;
						w->tag.q0 = q0+bar;
						w->tag.q1 = q1+bar;
					}
				}
			}
		}
	}
	free(old);
	free(new);
	w->tag.file->mod = FALSE;
	n = w->tag.file->b.nc+w->tag.ncache;
	if(w->tag.q0 > n)
		w->tag.q0 = n;
	if(w->tag.q1 > n)
		w->tag.q1 = n;
	textsetselect(&w->tag, w->tag.q0, w->tag.q1);
	windrawbutton(w);
	if(resize){
		w->tagsafe = 0;
		winresize(w, w->r, TRUE, TRUE);
	}
}

void
winsettag(Window *w)
{
	int i;
	File *f;
	Window *v;

	f = w->body.file;
	for(i=0; i<f->ntext; i++){
		v = f->text[i]->w;
		if(v->col->safe || v->body.fr.maxlines>0)
			winsettag1(v);
	}
}

void
wincommit(Window *w, Text *t)
{
	Rune *r;
	int i;
	File *f;

	textcommit(t, TRUE);
	f = t->file;
	if(f->ntext > 1)
		for(i=0; i<f->ntext; i++)
			textcommit(f->text[i], FALSE);	/* no-op for t */
	if(t->what == Body)
		return;
	r = parsetag(w, 0, &i);
	if(runeeq(r, i, w->body.file->name, w->body.file->nname) == FALSE){
		seq++;
		filemark(w->body.file);
		w->body.file->mod = TRUE;
		w->dirty = TRUE;
		winsetname(w, r, i);
		winsettag(w);
	}
	free(r);
}

void
winaddincl(Window *w, Rune *r, int n)
{
	char *a;
	Dir *d;
	Runestr rs;

	a = runetobyte(r, n);
	d = dirstat(a);
	if(d == nil){
		if(isabspath(a))
			goto Rescue;
		rs = dirname(&w->body, r, n);
		r = rs.r;
		n = rs.nr;
		free(a);
		a = runetobyte(r, n);
		d = dirstat(a);
		if(d == nil)
			goto Rescue;
		r = runerealloc(r, n+1);
		r[n] = 0;
	}
	if((d->qid.type&QTDIR) == 0){
		/* diagnose BEFORE freeing: the freed 'a' was read right
		 * after free() (use-after-free on every non-dir Incl). */
		free(d);
		warning(nil, "%s: not a directory\n", a);
		free(a);
		free(r);
		return;
	}
	free(d);
	free(a);
	w->nincl++;
	{
		Rune **ni = realloc(w->incl, w->nincl*sizeof(Rune*));

		if(ni == NULL){
			w->nincl--;
			free(r);	/* previous array still valid: keep it */
			warning(nil, "Incl: out of memory\n");
			return;
		}
		w->incl = ni;
	}
	memmove(w->incl+1, w->incl, (w->nincl-1)*sizeof(Rune*));
	w->incl[0] = runemalloc(n+1);
	runemove(w->incl[0], r, n);
	free(r);
	return;

Rescue:
	warning(nil, "%s: %r\n", a);
	free(r);
	free(a);
	return;
}

int
winclean(Window *w, int conservative)
{
	if(w->isscratch || w->isdir)	/* don't whine if it's a guide file, error window, etc. */
		return TRUE;
	if(!conservative && w->nopen[QWevent]>0)
		return TRUE;
	if(w->dirty){
		if(w->body.file->nname)
			warning(nil, "%.*S modified\n", w->body.file->nname, w->body.file->name);
		else{
			if(w->body.file->b.nc < 100)	/* don't whine if it's too small */
				return TRUE;
			warning(nil, "unnamed file modified\n");
		}
		w->dirty = FALSE;
		return FALSE;
	}
	return TRUE;
}

char*
winctlprint(Window *w, char *buf, int fonts)
{
	/* Counts are unsigned; %11d displayed huge buffers negatively.
	 * Callers pass a Caller-sized buffer (xfid allocates ctl line
	 * sized for this shape); snprint keeps the bound explicit. */
	enum { WCTL_MIN = 128 };	/* fixed shape: 5*12 + margin */
	snprint(buf, 128, "%11d %11ud %11ud %11d %11d ", w->id,
		(unsigned)w->tag.file->b.nc, (unsigned)w->body.file->b.nc,
		w->isdir, w->dirty);
	if(fonts)
		return smprint("%s%11d %q %11d %11d %11d ", buf, Dx(w->body.fr.r),
			w->body.reffont->f->name, w->body.fr.maxtab, seqof(w, 1) != 0, seqof(w, 0) != 0);
	return buf;
}

void
winevent(Window *w, char *fmt, ...)
{
	int n;
	char *b;
	Xfid *x;
	va_list arg;

	if(w->nopen[QWevent] == 0)
		return;
	if(w->owner == 0)
		error("no window owner");
	va_start(arg, fmt);
	b = vsmprint(fmt, arg);
	va_end(arg);
	if(b == nil)
		error("vsmprint failed");
	n = strlen(b);
	/* Bound the unread queue: a stalled/holding event client used to
	 * grow events without limit (and the size math could overflow).
	 * Cap at 1 MiB; beyond that drop the OLDEST bytes (clients only
	 * parse trailing events). */
	if(w->nevents + 1 + n > (1<<20)){	/* 1 MiB unread-event ceiling */
		int drop = w->nevents + 1 + n - (1<<20);

		if(drop > w->nevents)
			drop = w->nevents;
		memmove(w->events, w->events+drop, w->nevents-drop);
		w->nevents -= drop;
	}
	w->events = erealloc(w->events, w->nevents+1+n);
	w->events[w->nevents++] = w->owner;
	memmove(w->events+w->nevents, b, n);
	free(b);
	w->nevents += n;
	x = w->eventx;
	if(x){
		w->eventx = nil;
		sendp(x->c, nil);
	}
}