#include <u.h>
#include <libc.h>
#include <bio.h>
#include <draw.h>
#include <thread.h>

#if defined(_WIN32) && !defined(__CYGWIN__)
#define DEVNULL "NUL"
#else
#define DEVNULL "/dev/null"
#endif
#include <cursor.h>
#include <mouse.h>
#include <keyboard.h>
#include <frame.h>
#include <fcall.h>
#include <plumb.h>
#include <libsec.h>
#include <9pclient.h>
#include <signal.h>
#if defined(_WIN32) && !defined(__CYGWIN__)
/* Native-Windows coexistence (plan9 headers are already in: draw.h/
 * thread.h at top of file). thread.h #defines recv/send ->
 * chanrecv/chansend; winsock2's prototypes spelled recv/send would
 * macro-expand into bogus chanrecv(SOCKET,...) redeclarations, so we
 * disable those two mappings across the winsock inclusion and RESTORE
 * them afterward (thread.h's mapping is documented, stable behavior):
 *   - NOMINMAX keeps fns.h min/max prototypes valid;
 *   - Rectangle/Point renamed across windows.h (wingdi fn + typedef);
 *   - io.h gives _pipe/_get_osfhandle for the WSAPoll bridge below. */
#pragma push_macro("recv")
#pragma push_macro("send")
#undef recv
#undef send
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define Rectangle win_Rectangle
#define Point     win_Point
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#undef Rectangle
#undef Point
#pragma pop_macro("recv")
#pragma pop_macro("send")

#else
#include <poll.h>
#define POLLIN_POLLMASK POLLIN
#endif
#include <errno.h>
#include <fcntl.h>
#include "dat.h"
#include "fns.h"

Buffer	snarfbuf;

/*
 * These functions get called as:
 *
 *	fn(et, t, argt, flag1, flag1, flag2, s, n);
 *
 * Where the arguments are:
 *
 *	et: the Text* in which the executing event (click) occurred
 *	t: the Text* containing the current selection (Edit, Cut, Snarf, Paste)
 *	argt: the Text* containing the argument for a 2-1 click.
 *	e->flag1: from Exectab entry
 * 	e->flag2: from Exectab entry
 *	s: the command line remainder (e.g., "x" if executing "Dump x")
 *	n: length of s  (s is *not* NUL-terminated)
 */

void doabort(Text*, Text*, Text*, int, int, Rune*, int);
void	del(Text*, Text*, Text*, int, int, Rune*, int);
void	delcol(Text*, Text*, Text*, int, int, Rune*, int);
void	dump(Text*, Text*, Text*, int, int, Rune*, int);
void	edit(Text*, Text*, Text*, int, int, Rune*, int);
void	xexit(Text*, Text*, Text*, int, int, Rune*, int);
void	fontx(Text*, Text*, Text*, int, int, Rune*, int);
void	get(Text*, Text*, Text*, int, int, Rune*, int);
void	id(Text*, Text*, Text*, int, int, Rune*, int);
void	incl(Text*, Text*, Text*, int, int, Rune*, int);
void	indent(Text*, Text*, Text*, int, int, Rune*, int);
void	xkill(Text*, Text*, Text*, int, int, Rune*, int);
void	local(Text*, Text*, Text*, int, int, Rune*, int);
void	look(Text*, Text*, Text*, int, int, Rune*, int);
void	newcol(Text*, Text*, Text*, int, int, Rune*, int);
void	paste(Text*, Text*, Text*, int, int, Rune*, int);
void	put(Text*, Text*, Text*, int, int, Rune*, int);
void	putall(Text*, Text*, Text*, int, int, Rune*, int);
void	rtl(Text*, Text*, Text*, int, int, Rune*, int);
void	sendx(Text*, Text*, Text*, int, int, Rune*, int);
void	sort(Text*, Text*, Text*, int, int, Rune*, int);
void	tab(Text*, Text*, Text*, int, int, Rune*, int);
void	zeroxx(Text*, Text*, Text*, int, int, Rune*, int);

typedef struct Exectab Exectab;
struct Exectab
{
	Rune	*name;
	void	(*fn)(Text*, Text*, Text*, int, int, Rune*, int);
	int		mark;
	int		flag1;
	int		flag2;
};

static Rune LNoscroll[] = { 'N', 'o', 's', 'c', 'r', 'o', 'l', 'l', 0 };
static Rune LScroll[] = { 'S', 'c', 'r', 'o', 'l', 'l', 0 };
static Rune LAbort[] = { 'A', 'b', 'o', 'r', 't', 0 };
static Rune LCut[] = { 'C', 'u', 't', 0 };
static Rune LDel[] = { 'D', 'e', 'l', 0 };
static Rune LDelcol[] = { 'D', 'e', 'l', 'c', 'o', 'l', 0 };
static Rune LDelete[] = { 'D', 'e', 'l', 'e', 't', 'e', 0 };
static Rune LDump[] = { 'D', 'u', 'm', 'p', 0 };
static Rune LEdit[] = { 'E', 'd', 'i', 't', 0 };
static Rune LExit[] = { 'E', 'x', 'i', 't', 0 };
static Rune LFont[] = { 'F', 'o', 'n', 't', 0 };
static Rune LGet[] = { 'G', 'e', 't', 0 };
static Rune LID[] = { 'I', 'D', 0 };
static Rune LIncl[] = { 'I', 'n', 'c', 'l', 0 };
static Rune LIndent[] = { 'I', 'n', 'd', 'e', 'n', 't', 0 };
static Rune LKill[] = { 'K', 'i', 'l', 'l', 0 };
static Rune LLoad[] = { 'L', 'o', 'a', 'd', 0 };
static Rune LLocal[] = { 'L', 'o', 'c', 'a', 'l', 0 };
static Rune LLook[] = { 'L', 'o', 'o', 'k', 0 };
static Rune LLtr[] = { 'L', 't', 'r', 0 };
static Rune LNew[] = { 'N', 'e', 'w', 0 };
static Rune LNewcol[] = { 'N', 'e', 'w', 'c', 'o', 'l', 0 };
static Rune LPaste[] = { 'P', 'a', 's', 't', 'e', 0 };
static Rune LPut[] = { 'P', 'u', 't', 0 };
static Rune LPutall[] = { 'P', 'u', 't', 'a', 'l', 'l', 0 };
static Rune LRedo[] = { 'R', 'e', 'd', 'o', 0 };
static Rune LRtl[] = { 'R', 't', 'l', 0 };
static Rune LSend[] = { 'S', 'e', 'n', 'd', 0 };
static Rune LHold[] = { 'H', 'o', 'l', 'd', 0 };
static Rune LUnhold[] = { 'U', 'n', 'h', 'o', 'l', 'd', 0 };
static Rune LSnarf[] = { 'S', 'n', 'a', 'r', 'f', 0 };
static Rune LSort[] = { 'S', 'o', 'r', 't', 0 };
static Rune LTab[] = { 'T', 'a', 'b', 0 };
static Rune LUndo[] = { 'U', 'n', 'd', 'o', 0 };
static Rune LWin[] = { 'W', 'i', 'n', 0 };
static Rune LZerox[] = { 'Z', 'e', 'r', 'o', 'x', 0 };
static Rune LBook[] = { 'B', 'o', 'o', 'k', 0 };
static Rune LCh[] = { 'C', 'h', 0 };
static Rune LNext[] = { 'N', 'e', 'x', 't', 0 };
static Rune LPage[] = { 'P', 'a', 'g', 'e', 0 };
static Rune LPaged[] = { 'P', 'a', 'g', 'e', 'd', 0 };
static Rune LPrev[] = { 'P', 'r', 'e', 'v', 0 };
static Rune LToc[] = { 'T', 'o', 'c', 0 };
static Rune LWhole[] = { 'W', 'h', 'o', 'l', 'e', 0 };
static Rune LActual[] = { 'A', 'c', 't', 'u', 'a', 'l', 0 };
static Rune LFit[] = { 'F', 'i', 't', 0 };
static Rune LZoom[] = { 'Z', 'o', 'o', 'm', 0 };
static Rune LZoomplus[] = { 'Z', 'o', 'o', 'm', '+', 0 };
static Rune LZoomminus[] = { 'Z', 'o', 'o', 'm', '-', 0 };
static Rune LEmbed[] = { 'E', 'm', 'b', 'e', 'd', 0 };
static Rune LFocus[] = { 'F', 'o', 'c', 'u', 's', 0 };
static Rune LUndock[] = { 'U', 'n', 'd', 'o', 'c', 'k', 0 };
static Rune LDeldesk[] = { 'D', 'e', 'l', 'd', 'e', 's', 'k', 0 };
static Rune LDesk[] = { 'D', 'e', 's', 'k', 0 };
static Rune LMove[] = { 'M', 'o', 'v', 'e', 0 };
static Rune LNewdesk[] = { 'N', 'e', 'w', 'd', 'e', 's', 'k', 0 };

Exectab exectab[] = {
	{ LAbort,		doabort,	FALSE,	XXX,		XXX,		},
	{ LBook,	bookcmd,	FALSE,	XXX,	XXX },
	{ LActual,	graphiccmd,	FALSE,	1,		XXX		},
	{ LFit,		graphiccmd,	FALSE,	0,		XXX		},
	{ LZoom,		graphiccmd,	FALSE,	4,		XXX		},
	{ LZoomplus,	graphiccmd,	FALSE,	2,		XXX		},
	{ LZoomminus,	graphiccmd,	FALSE,	3,		XXX		},
	{ LEmbed,	embedcmd,	FALSE,	XXX,		XXX		},
	{ LFocus,	foreigncmd,	FALSE,	0,		XXX		},
	{ LUndock,	foreigncmd,	FALSE,	1,		XXX		},
	{ LCh,	booknav,	FALSE,	6,	XXX },
	{ LCut,		cut,		TRUE,	TRUE,	TRUE	},
	{ LDelcol,		delcol,	FALSE,	XXX,		XXX		},
	{ LDel,		del,		FALSE,	FALSE,	XXX		},
	{ LDelete,		del,		FALSE,	TRUE,	XXX		},
	{ LDeldesk,	deldesk,	FALSE,	XXX,		XXX		},
	{ LDesk,		deskcmd,	FALSE,	0,		XXX		},
	{ LMove,		movewin,	FALSE,	XXX,		XXX		},
	{ LNewdesk,	newdesk,	FALSE,	XXX,		XXX		},
	{ LDump,		dump,	FALSE,	TRUE,	XXX		},
	{ LEdit,		edit,		FALSE,	XXX,		XXX		},
	{ LExit,		xexit,	FALSE,	XXX,		XXX		},
	{ LFont,		fontx,	FALSE,	XXX,		XXX		},
	{ LGet,		get,		FALSE,	TRUE,	XXX		},
	{ LID,		id,		FALSE,	XXX,		XXX		},
	{ LIncl,		incl,		FALSE,	XXX,		XXX		},
	{ LIndent,		indent,	FALSE,	XXX,		XXX		},
	{ LKill,		xkill,		FALSE,	XXX,		XXX		},
	{ LLoad,		dump,	FALSE,	FALSE,	XXX		},
	{ LLocal,		local,	FALSE,	XXX,		XXX		},
	{ LLook,		look,		FALSE,	XXX,		XXX		},
	{ LLtr,		rtl,		FALSE,	0,		XXX		},
	{ LNewcol,	newcol,	FALSE,	XXX,		XXX		},
	{ LNew,		new,		FALSE,	XXX,		XXX		},
	{ LNext,	booknav,	FALSE,	0,	XXX },
	{ LNoscroll,	winscroll,	FALSE,	0,	XXX	},
	{ LPage,	booknav,	FALSE,	5,	XXX },
	{ LPaged,	booknav,	FALSE,	3,	XXX },
	{ LPaste,		paste,	TRUE,	TRUE,	XXX		},
	{ LPrev,	booknav,	FALSE,	1,	XXX },
	{ LPutall,		putall,	FALSE,	XXX,		XXX		},
	{ LPut,		put,		FALSE,	XXX,		XXX		},
	{ LRedo,		undo,	FALSE,	FALSE,	XXX		},
	{ LRtl,		rtl,	FALSE,	-1,	XXX		},
	{ LScroll,	winscroll,	FALSE,	-1,	XXX	},
	{ LHold,		winholdtoggle,	FALSE,	XXX,		XXX		},
	{ LUnhold,		winholdtoggle,	FALSE,	XXX,		XXX		},
	{ LSend,		winsend,	TRUE,	XXX,		XXX		},
	{ LSnarf,		cut,		FALSE,	TRUE,	FALSE	},
	{ LSort,		sort,		FALSE,	XXX,		XXX		},
	{ LTab,		tab,		FALSE,	XXX,		XXX		},
	{ LToc,	booknav,	FALSE,	4,	XXX },
	{ LUndo,		undo,	FALSE,	TRUE,	XXX		},
	{ LWhole,	booknav,	FALSE,	2,	XXX },
	{ LWin,		winexec,	FALSE,	XXX,		XXX		},
	{ LZerox,		zeroxx,	FALSE,	XXX,		XXX		},
	{ nil, 			0,		0,		0,		0		},
};

static Exectab edesknum = { LDesk, deskcmd, FALSE, 0, XXX };
static Exectab desklook;	/* per-call COPY: shared static raced */

Exectab*
lookup(Rune *r, int n)
{
	Exectab *e;
	int nr, i, id;

	r = skipbl(r, n, &n);
	if(n == 0)
		return nil;
	findbl(r, n, &nr);
	nr = n-nr;
	for(e=exectab; e->name; e++)
		if(runeeq(r, nr, e->name, runestrlen(e->name)) == TRUE)
			return e;
	if(nr > 4 && runeeq(r, 4, LDesk, 4) == TRUE){
		id = 0;
		for(i = 4; i < nr; i++){
			if(r[i] < '0' || r[i] > '9')
				return nil;
			id = id*10 + (r[i] - '0');
			if(id > 9999)
				return nil;
		}
		if(id > 0){
			desklook = edesknum;	/* private copy per resolution */
			desklook.flag1 = id;
			return &desklook;
		}
	}
	return nil;
}

int
isexecc(int c)
{
	if(isfilec(c))
		return 1;
	return c=='<' || c=='|' || c=='>';
}

/*
 * Brief visual "there is nothing here to run" pulse over a window's tag
 * (option D): snapshot the tag strip, tint it, restore the exact pixels.
 * Silent, textless, and self-undoes.
 */
static QLock	fl_lk;
static Image	*fl_save;	/* snapshot of the flashed strip */
static Rectangle fl_saver;	/* fl_save capacity */
static Image	*fl_tint;	/* pale-yellow mix */

static void
tagflash_restore(void *v)
{
	Rectangle r = *(Rectangle*)v;

	free(v);
	sleep(150);
	qlock(&fl_lk);
	if(fl_save != nil && fl_tint != nil
	&& display != nil && screen != nil){
		/* Trust current frame only where the restore rect still
		 * intersects it: full-blit risk of stale pixels is limited
		 * to the ticker window itself, acceptable versus the old
		 * UI freeze. */
		draw(screen, r, fl_save, nil, fl_save->r.min);
		flushimage(display, 1);
	}
	qunlock(&fl_lk);
}
static void
tagflash(Text *bt)
{
	Rectangle r;

	/* Column/row tags flash too (bt->w == nil there); only a truly
	 * absent Text is a no-op. */
	if(bt == nil || display == nil || screen == nil)
		return;
	if(bt->w == nil && bt->what != Columntag && bt->what != Tag)
		return;
	r = bt->fr.r;
	if(rectclip(&r, bt->all) == 0 || Dx(r) <= 0 || Dy(r) <= 0)
		return;
	qlock(&fl_lk);
	if(fl_tint == nil)
		fl_tint = allocimagemix(display, DPaleyellow, DWhite);
	if(fl_tint == nil){
		qunlock(&fl_lk);
		return;
	}
	if(fl_save == nil || Dx(r) > Dx(fl_saver) || Dy(r) > Dy(fl_saver)){
		if(fl_save != nil)
			freeimage(fl_save);
		fl_save = allocimage(display, Rect(0, 0, Dx(r), Dy(r)),
			screen->chan, 0, DWhite);
		if(fl_save == nil){
			qunlock(&fl_lk);
			return;
		}
		fl_saver = fl_save->r;
	}
	draw(fl_save, fl_save->r, screen, nil, r.min);
	draw(screen, r, fl_tint, nil, fl_tint->r.min);
	flushimage(display, 1);
	/* Restore ASYNCHRONOUSLY: sleeping on the UI thread froze input
	 * for 150ms, and any concurrent repaint under the tint got
	 * overwritten by our stale snapshot.  A detached proc redoes the
	 * frame-bounded blit; live pixels drawn since then survive
	 * because the clip-to-current-fr re-check shrinks stale rects. */
	{
		Rectangle *persist = emalloc(sizeof *persist);
		*persist = r;
		proccreate(tagflash_restore, persist, 16*1024);
	}
	qunlock(&fl_lk);
}


void
execute(Text *t, uint aq0, uint aq1, int external, Text *argt)
{
	uint q0, q1;
	Rune *r, *s;
	char *b, *a, *aa;
	Exectab *e;
	int c, n, f;
	Runestr dir;

	q0 = aq0;
	q1 = aq1;
	if(q1 == q0){	/* expand to find word (actually file name) */
		/* if in selection, choose selection */
		if(t->q1>t->q0 && t->q0<=q0 && q0<=t->q1){
			q0 = t->q0;
			q1 = t->q1;
			if(foreigndebug())
				fprint(2, "[xc] sel q0=%ud q1=%ud\n", q0, q1);
		}else{
			while(q1<t->file->b.nc && isexecc(c=textreadc(t, q1)) && c!=':')
				q1++;
			while(q0>0 && isexecc(c=textreadc(t, q0-1)) && c!=':')
				q0--;
			if(q1 == q0){
				tagflash(t->w != nil ? &t->w->tag : t);
				if(foreigndebug()){
					char *ctx, *cc;
					Rune rb[34], cr;
					int i, nr, lo;

					lo = (int)q0 - 16;
					if(lo < 0)
						lo = 0;
					nr = (int)(t->file->b.nc - (uint)lo);
					if(nr > 32)
						nr = 32;
					if(nr < 0)
						nr = 0;
					for(i = 0; i < nr; i++)
						rb[i] = textreadc(t, (uint)lo + i);
					ctx = runetobyte(rb, nr);
					/* Log the rune AT aq0 (bounds-clamped),
					 * not c (whatever the scans left) --
					 * and never read past the buffer. */
					if(t->file->b.nc > 0){
						cr = textreadc(t, aq0 < t->file->b.nc
							? aq0 : t->file->b.nc - 1);
						cc = runetobyte(&cr, 1);
					}else
						cc = nil;
					fprint(2, "[xc] DEAD aq0=%ud nc=%ud sel=(%ud,%ud)"
						" c@aq0='%s' ctx[%d..]='%s'\n",
						aq0, t->file->b.nc, t->q0, t->q1,
						cc != nil ? cc : "?", lo,
						ctx != nil ? ctx : "");
					free(ctx);
					free(cc);
				}
				return;
			}
		}
	}
	r = runemalloc(q1-q0);
	bufread(&t->file->b, q0, r, q1-q0);
	if(foreigndebug()){
		char *dbg = runetobyte(r, q1-q0);

		fprint(2, "[xc] word q0=%ud q1=%ud '%s'\n", q0, q1, dbg);
		free(dbg);
	}
	if(t->w != nil && t->w->kind == WBForeign && t == &t->w->tag){
		if(foreignmenucmd(t->w, r, q1-q0, q0)){
			if(foreigndebug())
				fprint(2, "[xc] menu handled\n");
			free(r);
			return;
		}
	}
	e = lookup(r, q1-q0);
	if(foreigndebug())
		fprint(2, "[xc] verdict e=%p wb=%d\n", (void*)e,
			t->w != nil ? t->w->kind : -1);
	if(!external && t->w!=nil && t->w->nopen[QWevent]>0){
		f = 0;
		if(e)
			f |= 1;
		if(q0!=aq0 || q1!=aq1){
			bufread(&t->file->b, aq0, r, aq1-aq0);
			f |= 2;
		}
		aa = getbytearg(argt, TRUE, TRUE, &a);
		if(a){
			if(strlen(a) > EVENTSIZE){	/* too big; too bad */
				free(r);
				free(aa);
				free(a);
				warning(nil, "argument string too long\n");
				return;
			}
			f |= 8;
		}
		c = 'x';
		if(t->what == Body)
			c = 'X';
		n = aq1-aq0;
		if(n <= EVENTSIZE)
			winevent(t->w, "%c%d %d %d %d %.*S\n", c, aq0, aq1, f, n, n, r);
		else
			winevent(t->w, "%c%d %d %d 0 \n", c, aq0, aq1, f);
		if(q0!=aq0 || q1!=aq1){
			n = q1-q0;
			bufread(&t->file->b, q0, r, n);
			if(n <= EVENTSIZE)
				winevent(t->w, "%c%d %d 0 %d %.*S\n", c, q0, q1, n, n, r);
			else
				winevent(t->w, "%c%d %d 0 0 \n", c, q0, q1);
		}
		if(a){
			winevent(t->w, "%c0 0 0 %d %s\n", c, utflen(a), a);
			if(aa)
				winevent(t->w, "%c0 0 0 %d %s\n", c, utflen(aa), aa);
			else
				winevent(t->w, "%c0 0 0 0 \n", c);
		}
		free(r);
		free(aa);
		free(a);
		return;
	}
	if(e){
		if(e->mark && seltext!=nil)
		if(seltext->what == Body){
			seq++;
			filemark(seltext->w->body.file);
		}
		s = skipbl(r, q1-q0, &n);
		s = findbl(s, n, &n);
		s = skipbl(s, n, &n);
		(*e->fn)(t, seltext, argt, e->flag1, e->flag2, s, n);
		free(r);
		return;
	}

	b = runetobyte(r, q1-q0);
	free(r);
	dir = dirname(t, nil, 0);
	if(dir.nr==1 && dir.r[0]=='.'){	/* sigh */
		free(dir.r);
		dir.r = nil;
		dir.nr = 0;
	}
	aa = getbytearg(argt, TRUE, TRUE, &a);
	if(t->w)
		incref(&t->w->ref);
	run(t->w, b, dir.r, dir.nr, TRUE, aa, a, FALSE);
}

char*
printarg(Text *argt, uint q0, uint q1)
{
	char *buf;

	if(argt->what!=Body || argt->file->name==nil)
		return nil;
	/* Names are RUNES; bytes can be UTFmax per rune -- size for bytes. */
	buf = emalloc(argt->file->nname*UTFmax+32);
	if(q0 == q1)
		sprint(buf, "%.*S:#%d", argt->file->nname, argt->file->name, q0);
	else
		sprint(buf, "%.*S:#%d,#%d", argt->file->nname, argt->file->name, q0, q1);
	return buf;
}

char*
getarg(Text *argt, int doaddr, int dofile, Rune **rp, int *nrp)
{
	int n;
	Expand e;
	char *a;

	memset(&e, 0, sizeof e);
	*rp = nil;
	*nrp = 0;
	if(argt == nil)
		return nil;
	a = nil;
	textcommit(argt, TRUE);
	if(expand(argt, argt->q0, argt->q1, &e, FALSE)){
		free(e.bname);
		if(e.nname && dofile){
			e.name = runerealloc(e.name, e.nname+1);
			if(doaddr)
				a = printarg(argt, e.q0, e.q1);
			*rp = e.name;
			*nrp = e.nname;
			return a;
		}
		free(e.name);
	}else{
		e.q0 = argt->q0;
		e.q1 = argt->q1;
	}
	n = e.q1 - e.q0;
	*rp = runemalloc(n+1);
	bufread(&argt->file->b, e.q0, *rp, n);
	if(doaddr)
		a = printarg(argt, e.q0, e.q1);
	*nrp = n;
	return a;
}

char*
getbytearg(Text *argt, int doaddr, int dofile, char **bp)
{
	Rune *r;
	int n;
	char *aa;

	*bp = nil;
	aa = getarg(argt, doaddr, dofile, &r, &n);
	if(r == nil)
		return nil;
	*bp = runetobyte(r, n);
	free(r);
	return aa;
}

void
doabort(Text *__0, Text *_0, Text *_1, int _2, int _3, Rune *_4, int _5)
{
	static int n;

	USED(__0);
	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);
	USED(_5);

	if(n++ == 0)
		warning(nil, "executing Abort again will call abort()\n");
	else
		abort();
}

void
newcol(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *_4, int _5)
{
	Column *c;
	Window *w;

	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);
	USED(_5);

	c = rowadd(et->row, nil, -1);
	if(c) {
		w = coladd(c, nil, nil, -1);
		winsettag(w);
		xfidlog(w, "new");
	}
}

void
delcol(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *_4, int _5)
{
	int i;
	Column *c;
	Window *w;

	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);
	USED(_5);

	c = et->col;
	if(c==nil || colclean(c)==0)
		return;
	for(i=0; i<c->nw; i++){
		w = c->w[i];
		if(w->nopen[QWevent]+w->nopen[QWaddr]+w->nopen[QWdata]+w->nopen[QWxdata] > 0){
			warning(nil, "can't delete column; %.*S is running an external command\n", w->body.file->nname, w->body.file->name);
			return;
		}
	}
	rowclose(et->col->row, et->col, TRUE);
}

void
del(Text *et, Text *_0, Text *_1, int flag1, int _2, Rune *_3, int _4)
{
	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);

	if(et->col==nil || et->w == nil)
		return;
	if(flag1 || et->w->body.file->ntext>1 || winclean(et->w, FALSE))
		colclose(et->col, et->w, TRUE);
}

void
sort(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *_4, int _5)
{
	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);
	USED(_5);

	if(et->col)
		colsort(et->col);
}

uint
seqof(Window *w, int isundo)
{
	/* if it's undo, see who changed with us */
	if(isundo)
		return w->body.file->seq;
	/* if it's redo, see who we'll be sync'ed up with */
	return fileredoseq(w->body.file);
}

typedef struct UndoArg UndoArg;
struct UndoArg {
	Window	*skip;
	int	flag1;
	uint	seq;
	int	hidden;
};

static void
undowin(Window *w, void *arg)
{
	UndoArg *ua = arg;

	if(w == ua->skip)
		return;
	if(seqof(w, ua->flag1) == ua->seq){
		winundo(w, ua->flag1);
		if(!winisvisible(w))
			ua->hidden = TRUE;
	}
}

void
undo(Text *et, Text *_0, Text *_1, int flag1, int _2, Rune *_3, int _4)
{
	UndoArg ua;
	uint seq;

	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);

	if(et==nil || et->w== nil)
		return;
	seq = seqof(et->w, flag1);
	if(seq == 0)
		return;
	winundo(et->w, flag1);
	ua.skip = et->w;
	ua.flag1 = flag1;
	ua.seq = seq;
	ua.hidden = FALSE;
	allwindows(undowin, &ua);
	if(ua.hidden)
		deskredraw(&row);
}

/*
 * Expand a leading ~ or ~/ to $HOME for file I/O. Returns s unchanged when no
 * expansion applies, or a freshly allocated string that replaces s (in which
 * case the original is freed). Callers free the returned string.
 */
char*
expandtilde(char *s)
{
	char *ns;

	if(s == nil || s[0] != '~' || (s[1] != '/' && s[1] != '\0') || home == nil)
		return s;
	ns = smprint("%s%s", home, s+1);
	free(s);
	return ns;
}

char*
getname(Text *t, Text *argt, Rune *arg, int narg, int isput)
{
	char *s;
	Rune *r;
	int i, n, promote;
	Runestr dir;

	getarg(argt, FALSE, TRUE, &r, &n);
	promote = FALSE;
	if(r == nil)
		promote = TRUE;
	else if(isput){
		/* if are doing a Put, want to synthesize name even for non-existent file */
		/* best guess is that file name doesn't contain a slash */
		promote = TRUE;
		for(i=0; i<n; i++)
			if(r[i] == '/'){
				promote = FALSE;
				break;
			}
		if(promote){
			t = argt;
			arg = r;
			narg = n;
			r = nil;	/* freed below with arg's new buffer */
		}
	}
	if(promote){
		n = narg;
		if(n <= 0){
			s = runetobyte(t->file->name, t->file->nname);
			free(r);
			return s;
		}
		/* prefix with directory name if necessary */
		dir.r = nil;
		dir.nr = 0;
		if(n>0 && !runeisabspath(arg, n)){
			dir = dirname(t, nil, 0);
			if(dir.nr==1 && dir.r[0]=='.'){	/* sigh */
				free(dir.r);
				dir.r = nil;
				dir.nr = 0;
			}
		}
		if(dir.r){
			r = runemalloc(dir.nr+n+1);
			runemove(r, dir.r, dir.nr);
			free(dir.r);
			/* r[dir.nr] is the NUL: test r[dir.nr-1] for a
			 * TRAILING slash on dir. */
			if(dir.nr>0 && r[dir.nr-1]!='/' && n>0 && !runeisabspath(arg, n))
				r[dir.nr++] = '/';
			runemove(r+dir.nr, arg, n);
			n += dir.nr;
		}else{
			r = runemalloc(n+1);
			runemove(r, arg, n);
		}
	}
	s = runetobyte(r, n);
	free(r);
	if(strlen(s) == 0){
		free(s);
		s = nil;
	}
	return s;
}

void
zeroxx(Text *et, Text *t, Text *_1, int _2, int _3, Rune *_4, int _5)
{
	Window *nw;
	int c, locked;

	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);
	USED(_5);

	locked = FALSE;
	if(t!=nil && t->w!=nil && (et==nil || t->w!=et->w)){
		locked = TRUE;
		c = 'M';
		if(et != nil && et->w != nil)
			c = et->w->owner;
		winlock(t->w, c);
	}
	if(t == nil)
		t = et;
	if(t==nil || t->w==nil){
		if(locked)
			winunlock(t->w);	/* t->w known non-nil via locked */
		return;
	}
	t = &t->w->body;
	if(t->w->isdir)
		warning(nil, "%.*S is a directory; Zerox illegal\n", t->file->nname, t->file->name);
	else if(t->w->kind != WBText)
		warning(nil, "%.*S is not a text window; Zerox illegal\n", t->file->nname, t->file->name);
	else{
		nw = coladd(t->w->col, nil, t->w, -1);
		/* ugly: fix locks so w->unlock works */
		winlock1(nw, t->w->owner);
		xfidlog(nw, "zerox");
	}
	if(locked)
		winunlock(t->w);
}

typedef struct TextAddr TextAddr;
struct TextAddr {
	long lorigin; // line+rune for origin
	long rorigin;
	long lq0; // line+rune for q0
	long rq0;
	long lq1; // line+rune for q1
	long rq1;
};

void
get(Text *et, Text *t, Text *argt, int flag1, int _0, Rune *arg, int narg)
{
	char *name;
	Rune *r;
	int i, n, dirty, samename, isdir;
	TextAddr *addr, *a;
	Window *w;
	Text *u;
	Dir *d;
	long q0, q1;

	USED(_0);

	if(et==nil || et->w==nil){
		if(flag1)
			return;	/* explicit Get with no window context */
		et = activewin != nil ? &activewin->body : nil;
		if(et == nil || et->w == nil)
			return;
	}
	if(et->w->kind == WBForeign)
		return;
	if(!et->w->isdir && et->w->kind==WBText && (et->w->body.file->b.nc>0 && !winclean(et->w, TRUE)))
		return;
	w = et->w;
	t = &w->body;
	name = getname(t, argt, arg, narg, FALSE);
	if(name == nil){
		warning(nil, "no file name\n");
		return;
	}
	r = bytetorune(name, &n);
	samename = runeeq(r, n, t->file->name, t->file->nname);
	name = expandtilde(name);
	if(isimagefile(name)){
		if(t->file->ntext > 1){
			warning(nil, "%s is an image; can't read with multiple windows on it\n", name);
			free(name);
			free(r);
			return;
		}
		if(graphicload(w, name) >= 0){
			if(!samename)
				winsetname(w, r, n);
			t->file->mod = FALSE;
			t->file->unread = FALSE;
			w->dirty = FALSE;
			winsettag(w);
			textsetselect(&w->tag, w->tag.file->b.nc, w->tag.file->b.nc);
			xfidlog(w, "get");
		}
		free(name);
		free(r);
		return;
	}
	if(w->kind == WBGraphic){
		graphicclose(w);
		w->kind = WBText;
		w->isscratch = FALSE;
		w->filemenu = TRUE;
		winresize(w, w->r, FALSE, TRUE);
	}
	if(t->file->ntext>1){
		d = dirstat(name);
		isdir = (d!=nil && (d->qid.type & QTDIR));
		free(d);
		if(isdir){
			warning(nil, "%s is a directory; can't read with multiple windows on it\n", name);
			free(name);
			free(r);
			return;
		}
	}
	addr = emalloc((t->file->ntext)*sizeof(TextAddr));
	for(i=0; i<t->file->ntext; i++) {
		a = &addr[i];
		u = t->file->text[i];
		a->lorigin = nlcount(u, 0, u->org, &a->rorigin);
		a->lq0 = nlcount(u, 0, u->q0, &a->rq0);
		a->lq1 = nlcount(u, u->q0, u->q1, &a->rq1);
	}
	for(i=0; i<t->file->ntext; i++){
		u = t->file->text[i];
		/* second and subsequent calls with zero an already empty buffer, but OK */
		textreset(u);
		windirfree(u->w);
	}
	textload(t, 0, name, samename);
	if(samename){
		t->file->mod = FALSE;
		dirty = FALSE;
	}else{
		t->file->mod = TRUE;
		dirty = TRUE;
	}
	for(i=0; i<t->file->ntext; i++)
		t->file->text[i]->w->dirty = dirty;
	free(name);
	free(r);
	winsettag(w);
	t->file->unread = FALSE;
	for(i=0; i<t->file->ntext; i++){
		u = t->file->text[i];
		textsetselect(&u->w->tag, u->w->tag.file->b.nc, u->w->tag.file->b.nc);
		if(samename) {
			a = &addr[i];
			// warning(nil, "%d %d %d %d %d %d\n", a->lorigin, a->rorigin, a->lq0, a->rq0, a->lq1, a->rq1);
			q0 = nlcounttopos(u, 0, a->lq0, a->rq0);
			q1 = nlcounttopos(u, q0, a->lq1, a->rq1);
			textsetselect(u, q0, q1);
			q0 = nlcounttopos(u, 0, a->lorigin, a->rorigin);
			textsetorigin(u, q0, FALSE);
		}
		textscrdraw(u);
	}
	free(addr);
	xfidlog(w, "get");
}

static void
checksha1(char *name, File *f, Dir *d)
{
	int fd, n;
	DigestState *h;
	uchar out[20];
	uchar *buf;

	fd = open(name, OREAD);
	if(fd < 0)
		return;
	h = sha1(nil, 0, nil, nil);
	buf = emalloc(8192);
	while((n = read(fd, buf, 8192)) > 0)
		sha1(buf, n, nil, h);
	free(buf);
	close(fd);
	sha1(nil, 0, out, h);
	if(memcmp(out, f->sha1, sizeof out) == 0) {
		f->dev = d->dev;
		f->qidpath = d->qid.path;
		f->mtime = d->mtime;
	}
}

void
putfile(File *f, int q0, int q1, Rune *namer, int nname)
{
	uint n, m;
	Rune *r;
	Biobuf *b;
	char *s, *name;
	int i, fd, q, ret, retc;
	Dir *d, *d1;
	Window *w;
	int isapp;
	DigestState *h;

	w = f->curtext->w;
	name = expandtilde(runetobyte(namer, nname));
	d = dirstat(name);
	if(d!=nil && runeeq(namer, nname, f->name, f->nname)){
		if(f->dev!=d->dev || f->qidpath!=d->qid.path || f->mtime != d->mtime)
			checksha1(name, f, d);
		if(f->dev!=d->dev || f->qidpath!=d->qid.path || f->mtime != d->mtime) {
			if(f->unread)
				warning(nil, "%s not written; file already exists\n", name);
			else
				warning(nil, "%s modified%s%s since last read\n\twas %t; now %t\n", name, d->muid[0]?" by ":"", d->muid, f->mtime, d->mtime);
			f->dev = d->dev;
			f->qidpath = d->qid.path;
			f->mtime = d->mtime;
			goto Rescue1;
		}
	}

	fd = create(name, OWRITE, 0666);
	if(fd < 0){
		warning(nil, "can't create file %s: %r\n", name);
		goto Rescue1;
	}
	// Use bio in order to force the writes to be large and
	// block-aligned (bio's default is 8K). This is not strictly
	// necessary; it works around some buggy underlying
	// file systems that mishandle unaligned writes.
	// https://codereview.appspot.com/89550043/
	b = emalloc(sizeof *b);
	Binit(b, fd, OWRITE);
	r = fbufalloc();
	s = fbufalloc();
	free(d);
	d = dirfstat(fd);
	h = sha1(nil, 0, nil, nil);
	isapp = (d!=nil && d->length>0 && (d->qid.type&QTAPPEND));
	if(isapp){
		warning(nil, "%s not written; file is append only\n", name);
		goto Rescue2;
	}

	for(q=q0; q<q1; q+=n){
		n = q1 - q;
		if(n > BUFSIZE/UTFmax)
			n = BUFSIZE/UTFmax;
		bufread(&f->b, q, r, n);
		m = snprint(s, BUFSIZE+1, "%.*S", n, r);
		sha1((uchar*)s, m, nil, h);
		if(Bwrite(b, s, m) != m){
			warning(nil, "can't write file %s: %r\n", name);
			goto Rescue2;
		}
	}
	if(Bflush(b) < 0) {
		warning(nil, "can't write file %s: %r\n", name);
		goto Rescue2;
	}
	ret = Bterm(b);
	retc = close(fd);
	free(b);
	b = nil;
	fd = -1;			/* single-owner: NFS reopen reuses it */
	if(ret < 0 || retc < 0) {
		warning(nil, "can't write file %s: %r\n", name);
		goto Rescue2; // flush or close failed
	}
	if(runeeq(namer, nname, f->name, f->nname)){
		if(q0!=0 || q1!=f->b.nc){
			f->mod = TRUE;
			w->dirty = TRUE;
			f->unread = TRUE;
		}else{
			// In case the file is on NFS, reopen the fd
			// before dirfstat to cause the attribute cache
			// to be updated (otherwise the mtime in the
			// dirfstat below will be stale and not match
			// what NFS sees).  The file is already written,
			// so this should be a no-op when not on NFS.
			// Opening for OWRITE (but no truncation)
			// in case we don't have read permission.
			// (The create above worked, so we probably
			// still have write permission.)
			fd = open(name, OWRITE);
			d1 = (fd >= 0) ? dirfstat(fd) : nil;
			if(fd >= 0)
				close(fd);
			fd = -1;
			if(d1 != nil){
				free(d);
				d = d1;
			}
			if(d != nil){
				f->qidpath = d->qid.path;
				f->dev = d->dev;
				f->mtime = d->mtime;
			}
			sha1(nil, 0, f->sha1, h);
			h = nil;
			f->mod = FALSE;
			w->dirty = FALSE;
			f->unread = FALSE;
		}
		for(i=0; i<f->ntext; i++){
			f->text[i]->w->putseq = f->seq;
			f->text[i]->w->dirty = w->dirty;
		}
	}
	fbuffree(s);
	fbuffree(r);
	free(h);
	free(d);
	free(namer);
	free(name);
	winsettag(w);
	return;

    Rescue2:
	if(b != nil) {
		Bterm(b);
		free(b);
		if(fd >= 0)
			close(fd);
	}
	free(h);
	fbuffree(s);
	fbuffree(r);
	/* fall through */

    Rescue1:
	free(d);
	free(namer);
	free(name);
}

static void
trimspaces(Text *et)
{
	File *f;
	Rune *r;
	Text *t;
	uint q0, n, delstart;
	int c, i, marked;

	t = &et->w->body;
	f = t->file;
	marked = 0;

	if(t->w!=nil && et->w!=t->w){
		/* can this happen when t == &et->w->body? */
		c = 'M';
		if(et->w)
			c = et->w->owner;
		winlock(t->w, c);
	}

	r = fbufalloc();
	q0 = f->b.nc;
	delstart = q0; /* end of current space run, or 0 if no active run; = q0 to delete spaces before EOF */
	while(q0 > 0) {
		n = RBUFSIZE;
		if(n > q0)
			n = q0;
		q0 -= n;
		bufread(&f->b, q0, r, n);
		for(i=n; ; i--) {
			if(i == 0 || (r[i-1] != ' ' && r[i-1] != '\t')) {
				// Found non-space or start of buffer. Delete active space run.
				if(q0+i < delstart) {
					if(!marked) {
						marked = 1;
						seq++;
						filemark(f);
					}
					textdelete(t, q0+i, delstart, TRUE);
				}
				if(i == 0) {
					/* keep run active into tail of next buffer */
					if(delstart > 0)
						delstart = q0;
					break;
				}
				delstart = 0;
				if(r[i-1] == '\n')
					delstart = q0+i-1; /* delete spaces before this newline */
			}
		}
	}
	fbuffree(r);

	if(t->w!=nil && et->w!=t->w)
		winunlock(t->w);
}

void
put(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	int nname;
	Rune  *namer;
	Window *w;
	File *f;
	char *name;

	USED(_0);
	USED(_1);
	USED(_2);

	if(et==nil || et->w==nil || et->w->isdir)
		return;
	w = et->w;
	f = w->body.file;
	name = getname(&w->body, argt, arg, narg, TRUE);
	if(name == nil){
		warning(nil, "no file name\n");
		return;
	}
	if(w->autoindent)
		trimspaces(et);
	namer = bytetorune(name, &nname);
	putfile(f, 0, f->b.nc, namer, nname);
	xfidlog(w, "put");
	free(name);
}

void
dump(Text *_0, Text *_1, Text *argt, int isdump, int _2, Rune *arg, int narg)
{
	char *name;

	USED(_0);
	USED(_1);
	USED(_2);

	if(narg)
		name = runetobyte(arg, narg);
	else
		getbytearg(argt, FALSE, TRUE, &name);
	if(isdump)
		rowdump(&row, name);
	else
		rowload(&row, name, FALSE);
	free(name);
}

void
cut(Text *et, Text *t, Text *_0, int dosnarf, int docut, Rune *_2, int _3)
{
	uint q0, q1, n, locked, c;
	Rune *r;

	USED(_0);
	USED(_2);
	USED(_3);

	/*
	 * if not executing a mouse chord (et != t) and snarfing (dosnarf)
	 * and executed Cut or Snarf in window tag (et->w != nil),
	 * then use the window body selection or the tag selection
	 * or do nothing at all.
	 */
	if(et!=t && dosnarf && et->w!=nil){
		if(et->w->body.q1>et->w->body.q0){
			t = &et->w->body;
			if(docut)
				filemark(t->file);	/* seq has been incremented by execute */
		}else if(et->w->tag.q1>et->w->tag.q0)
			t = &et->w->tag;
		else
			t = nil;
	}
	if(t == nil)	/* no selection */
		return;

	locked = FALSE;
	if(t->w!=nil && et->w!=t->w){
		locked = TRUE;
		c = 'M';
		if(et->w)
			c = et->w->owner;
		winlock(t->w, c);
	}
	if(t->q0 == t->q1){
		if(locked)
			winunlock(t->w);
		return;
	}
	if(dosnarf){
		q0 = t->q0;
		q1 = t->q1;
		bufdelete(&snarfbuf, 0, snarfbuf.nc);
		r = fbufalloc();
		while(q0 < q1){
			n = q1 - q0;
			if(n > RBUFSIZE)
				n = RBUFSIZE;
			bufread(&t->file->b, q0, r, n);
			bufinsert(&snarfbuf, snarfbuf.nc, r, n);
			q0 += n;
		}
		fbuffree(r);
		acmeputsnarf();
	}
	if(docut){
		textdelete(t, t->q0, t->q1, TRUE);
		textsetselect(t, t->q0, t->q0);
		if(t->w){
			textscrdraw(t);
			winsettag(t->w);
		}
	}else if(dosnarf)	/* Snarf command */
		argtext = t;
	if(locked)
		winunlock(t->w);
}

void
paste(Text *et, Text *t, Text *_0, int selectall, int tobody, Rune *_1, int _2)
{
	int c;
	uint q, q0, q1, n;
	Rune *r;

	USED(_0);
	USED(_1);
	USED(_2);

	/* if(tobody), use body of executing window  (Paste or Send command) */
	if(tobody && et!=nil && et->w!=nil){
		t = &et->w->body;
		filemark(t->file);	/* seq has been incremented by execute */
	}
	if(t == nil)
		return;

	acmegetsnarf();
	if(t->w != nil && t->w->kind == WBForeign){
		acmesyncsnarftowl();
		activewin = t->w;
		if(t->col != nil)
			activecol = t->col;
		foreignpaste(t->w);
		return;
	}
	if(t==nil || snarfbuf.nc==0)
		return;
	if(t->w!=nil && (et==nil || et->w!=t->w)){
		c = 'M';
		if(et != nil && et->w != nil)
			c = et->w->owner;
		winlock(t->w, c);
	}
	cut(t, t, nil, FALSE, TRUE, nil, 0);
	q = 0;
	q0 = t->q0;
	q1 = t->q0+snarfbuf.nc;
	r = fbufalloc();
	while(q0 < q1){
		n = q1 - q0;
		if(n > RBUFSIZE)
			n = RBUFSIZE;
		if(r == nil)
			r = runemalloc(n);
		bufread(&snarfbuf, q, r, n);
		textinsert(t, q0, r, n, TRUE);
		q += n;
		q0 += n;
	}
	fbuffree(r);
	if(selectall)
		textsetselect(t, t->q0, q1);
	else
		textsetselect(t, q1, q1);
	if(t->w){
		textscrdraw(t);
		winsettag(t->w);
	}
	if(t->w!=nil && (et==nil || et->w!=t->w))
		winunlock(t->w);
}

void
look(Text *et, Text *t, Text *argt, int _0, int _1, Rune *arg, int narg)
{
	Rune *r;
	int n;

	USED(_0);
	USED(_1);

	if(et && et->w){
		t = &et->w->body;
		if(narg > 0){
			search(t, arg, narg, FALSE);
			return;
		}
		getarg(argt, FALSE, FALSE, &r, &n);
		if(r == nil){
			n = t->q1-t->q0;
			r = runemalloc(n);
			bufread(&t->file->b, t->q0, r, n);
		}
		search(t, r, n, FALSE);
		free(r);
	}
}

static Rune Lnl[] = { '\n', 0 };

void
sendx(Text *et, Text *t, Text *_0, int _1, int _2, Rune *_3, int _4)
{
	uint q0, q1, n;
	char *s;
	Rune *r;

	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);

	if(et->w==nil)
		return;
	t = &et->w->body;
	if(et->w->ptyfd >= 0){
		/* Win window: send text from iq1 to end of body to PTY */
		if(t->q0 != t->q1)
			cut(t, t, nil, TRUE, FALSE, nil, 0);
		textsetselect(t, t->file->b.nc, t->file->b.nc);
		paste(t, t, nil, TRUE, TRUE, nil, 0);
		if(t->file->b.nc > 0 && textreadc(t, t->file->b.nc-1) != '\n'){
			textinsert(t, t->file->b.nc, Lnl, 1, TRUE);
			textsetselect(t, t->file->b.nc, t->file->b.nc);
		}
		q0 = et->w->ptyboundary;
		q1 = t->file->b.nc;
		if(q1 > q0){
			n = q1 - q0;
			r = runemalloc(n);
			bufread(&t->file->b, q0, r, n);
			s = runetobyte(r, n);
			/* Best-effort: a wedged PTY shouldn't stall the UI,
			 * but log short writes instead of dropping silently. */
			if(write(et->w->ptyfd, s, strlen(s)) < 0)
				warning(nil, "win write: %r\n");
			free(s);
			free(r);
		}
		et->w->ptyboundary = t->file->b.nc;
		textshow(t, t->file->b.nc, t->file->b.nc, 1);
		return;
	}
	if(t->q0 != t->q1)
		cut(t, t, nil, TRUE, FALSE, nil, 0);
	textsetselect(t, t->file->b.nc, t->file->b.nc);
	paste(t, t, nil, TRUE, TRUE, nil, 0);
	/* Empty body: readc(nc-1) with nc==0 underflows uint.  Insert the
	 * newline unconditionally -- an empty send is simply "\n". */
	if(t->file->b.nc > 0 && textreadc(t, t->file->b.nc-1) != '\n'){
		textinsert(t, t->file->b.nc, Lnl, 1, TRUE);
		textsetselect(t, t->file->b.nc, t->file->b.nc);
	}
	t->iq1 = t->q1;
	textshow(t, t->q1, t->q1, 1);
}

void
edit(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	Rune *r;
	int len;

	USED(_0);
	USED(_1);
	USED(_2);

	if(et == nil)
		return;
	getarg(argt, FALSE, TRUE, &r, &len);
	seq++;
	if(r != nil){
		editcmd(et, r, len);
		free(r);
	}else
		editcmd(et, arg, narg);
}

void
xexit(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *_4, int _5)
{
	USED(et);
	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);
	USED(_5);

	if(rowclean(&row)){
		sendul(cexit, 0);
		threadexits(nil);
	}
}

static void
putallwin(Window *w, void *arg)
{
	int e, *hidden;
	char *a;

	hidden = arg;
	if(w->isscratch || w->isdir || w->body.file->nname==0)
		return;
	if(w->nopen[QWevent] > 0)
		return;
	a = runetobyte(w->body.file->name, w->body.file->nname);
	a = expandtilde(a);	/* Get/Put accept ~/, Putall must too */
	e = access(a, 0);
	if(w->body.file->mod || w->body.ncache){
		if(e < 0)
			warning(nil, "no auto-Put of %s: %r\n", a);
		else{
			wincommit(w, &w->body);
			put(&w->body, nil, nil, XXX, XXX, nil, 0);
			if(!winisvisible(w))
				*hidden = TRUE;
		}
	}
	free(a);
}

void
putall(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *_4, int _5)
{
	int hidden;

	USED(et);
	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);
	USED(_5);

	hidden = FALSE;
	allwindows(putallwin, &hidden);
	if(hidden)
		deskredraw(&row);
}


void
id(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *_4, int _5)
{
	USED(_0);
	USED(_1);
	USED(_2);
	USED(_3);
	USED(_4);
	USED(_5);

	if(et && et->w)
		warning(nil, "/mnt/acme/%d/\n", et->w->id);
}

void
local(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	char *a, *aa;
	Runestr dir;

	USED(_0);
	USED(_1);
	USED(_2);

	aa = getbytearg(argt, TRUE, TRUE, &a);

	dir = dirname(et, nil, 0);
	if(dir.nr==1 && dir.r[0]=='.'){	/* sigh */
		free(dir.r);
		dir.r = nil;
		dir.nr = 0;
	}
	run(nil, runetobyte(arg, narg), dir.r, dir.nr, FALSE, aa, a, FALSE);
}

void
xkill(Text *et, Text *_1, Text *argt, int _2, int _3, Rune *arg, int narg)
{
	Rune *a, *cmd, *r;
	int na;
	char intr;

	USED(_1);
	USED(_2);
	USED(_3);

	if(et != nil && et->w != nil && et->w->kind == WBForeign){
		/* "Kill <cmd>" FROM a foreign tag targets the COMMAND LIST
		 * (sendp(ckill) below), not the hosting window -- bare Kill
		 * still closes the embed. */
		if(narg == 0 && (argt == nil || argt->file->b.nc == 0)){
			if(et->w->col != nil)
				colclose(et->w->col, et->w, TRUE);
			return;
		}
	}
	getarg(argt, FALSE, FALSE, &r, &na);
	if(r){
		xkill(nil, nil, nil, 0, 0, r, na);
		free(r);
	}
	if(narg == 0 && et != nil && et->w != nil && et->w->ptyfd >= 0){
		intr = 0x03;	/* Ctrl-C (VINTR) */
		write(et->w->ptyfd, &intr, 1);
		return;
	}
	/* loop condition: *arg is not a blank */
	for(;;){
		a = findbl(arg, narg, &na);
		if(a == arg)
			break;
		cmd = runemalloc(narg-na+1);
		runemove(cmd, arg, narg-na);
		sendp(ckill, cmd);
		arg = skipbl(a, na, &narg);
	}
}

extern char	*fontpipe_patchfont(const char*, const char*);
extern char	*fontpipe_describefont(const char*);

static Rune Lfix[] = { 'f', 'i', 'x', 0 };
static Rune Lvar[] = { 'v', 'a', 'r', 0 };

static void
collectfonttoks(Rune *arg, int narg, Rune **flagp, char **toks, int *ntoksp, int maxtoks)
{
	Rune *a, *r;
	int na, len;

	arg = skipbl(arg, narg, &narg);
	for(;;){
		a = findbl(arg, narg, &na);
		if(a == arg)
			break;
		len = narg - na;
		r = runemalloc(len + 1);
		runemove(r, arg, len);
		if(runeeq(r, len, Lfix, 3) || runeeq(r, len, Lvar, 3)){
			free(*flagp);
			*flagp = r;
		}else{
			if(*ntoksp < maxtoks)
				toks[(*ntoksp)++] = runetobyte(r, len);
			free(r);
		}
		arg = skipbl(a, na, &narg);
	}
}

void
fontx(Text *et, Text *t, Text *argt, int _0, int _1, Rune *arg, int narg)
{
	Rune *r, *flag;
	char *toks[32], *aa, *desc;
	int ntoks, na, i, fix, isfullpath;
	Reffont *newfont;
	Dirlist *dp;

	USED(_0);
	USED(_1);

	if(et==nil || et->w==nil)
		return;
	t = &et->w->body;
	flag = nil;
	ntoks = 0;

	collectfonttoks(arg, narg, &flag, toks, &ntoks, nelem(toks));
	getarg(argt, FALSE, TRUE, &r, &na);
	if(r != nil){
		collectfonttoks(r, na, &flag, toks, &ntoks, nelem(toks));
		free(r);
	}

	/* Font ? [Name]: inspect active window font or named font in +Errors */
	if(ntoks > 0 && strcmp(toks[0], "?") == 0){
		desc = fontpipe_describefont(ntoks > 1 ? toks[1] : t->fr.font->name);
		if(desc != nil){
			warning(nil, "%s", desc);
			free(desc);
		}
		goto Cleanup;
	}

	fix = 1;
	if(flag != nil)
		fix = runeeq(flag, runestrlen(flag), Lfix, 3);
	else if(ntoks == 0){
		char *curname;

		newfont = rfget(FALSE, FALSE, FALSE, nil);
		if(newfont != nil){
			fix = strcmp(newfont->f->name, t->fr.font->name) == 0;
			curname = estrdup(newfont->f->name);
			rfclose(newfont);	/* probe only: don't leak the ref */
			newfont = nil;
			USED(curname);
		}
	}

	if(ntoks > 0){
		isfullpath = (ntoks == 1 && (strchr(toks[0], '/') != nil || access(toks[0], AEXIST) == 0));
		if(isfullpath){
			newfont = rfget(fix, flag != nil, FALSE, toks[0]);
		}else{
			Fmt fmt;
			char *patchargs;

			fmtstrinit(&fmt);
			for(i = 0; i < ntoks; i++)
				fmtprint(&fmt, "%s%s", i > 0 ? " " : "", toks[i]);
			patchargs = fmtstrflush(&fmt);

			aa = fontpipe_patchfont(t->fr.font->name, patchargs);
			free(patchargs);
			if(aa == nil){
				warning(nil, "Font: %r\n");
				goto Cleanup;
			}
			newfont = rfget(fix, flag != nil, FALSE, aa);
			free(aa);
		}
	}else{
		newfont = rfget(fix, FALSE, FALSE, nil);
	}

	if(newfont != nil){
		draw(screen, t->w->r, textcols[BACK], nil, ZP);
		rfclose(t->reffont);
		t->reffont = newfont;
		t->fr.font = newfont->f;
		frinittick(&t->fr);
		if(t->w->isdir){
			t->all.min.x++;	/* force recolumnation; disgusting! */
			for(i=0; i<t->w->ndl; i++){
				dp = t->w->dlp[i];
				aa = runetobyte(dp->r, dp->nr);
				dp->wid = stringwidth(newfont->f, aa);
				free(aa);
			}
		}
		/* avoid shrinking of window due to quantization */
		colgrow(t->w->col, t->w, -1);
	}

Cleanup:
	for(i = 0; i < ntoks; i++)
		free(toks[i]);
	free(flag);
}

void
incl(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	Rune *a, *r;
	Window *w;
	int na, n, len;

	USED(_0);
	USED(_1);
	USED(_2);

	if(et==nil || et->w==nil)
		return;
	w = et->w;
	n = 0;
	getarg(argt, FALSE, TRUE, &r, &len);
	if(r){
		n++;
		winaddincl(w, r, len);
	}
	/* loop condition: *arg is not a blank */
	for(;;){
		a = findbl(arg, narg, &na);
		if(a == arg)
			break;
		r = runemalloc(narg-na+1);
		runemove(r, arg, narg-na);
		n++;
		winaddincl(w, r, narg-na);
		arg = skipbl(a, na, &narg);
	}
	if(n==0 && w->nincl){
		for(n=w->nincl; --n>=0; )
			warning(nil, "%S ", w->incl[n]);
		warning(nil, "\n");
	}
}

static Rune LON[] = { 'O', 'N', 0 };
static Rune LOFF[] = { 'O', 'F', 'F', 0 };
static Rune Lon[] = { 'o', 'n', 0 };

enum {
	IGlobal = -2,
	IError = -1,
	Ion = 1,	/* 'on'  -> TRUE  (window flip uses value directly) */
	Ioff = 0	/* 'off' -> FALSE */
};

static int
indentval(Rune *s, int n)
{
	/* Exact-length comparisons: 'OF' used to match the OFF prefix,
	 * and unrecognized values fell through a prefix test returning 0
	 * -- silently DISABLING autoindent on 'Indent bogus'. */
	if(n == 2 && runestrncmp(s, LON, 2) == 0){
		globalautoindent = TRUE;
		warning(nil, "Indent ON\n");
		return IGlobal;
	}
	if(n == 2 && runestrncmp(s, Lon, 2) == 0){
		globalautoindent = TRUE;
		warning(nil, "Indent ON\n");
		return IGlobal;
	}
	if(n == 3 && runestrncmp(s, LOFF, 3) == 0){
		globalautoindent = FALSE;
		warning(nil, "Indent OFF\n");
		return IGlobal;
	}
	return IError;
}

static void
fixindent(Window *w, void *arg)
{
	USED(arg);
	w->autoindent = globalautoindent;
}

static void
applywinrtl(Window *w, int val)
{
	if(w == nil || w->rtl == val)
		return;
	/* RTL is a TEXT-rendering property: clearing the frame of a
	 * foreign/graphic window clobbered its composited image. */
	if(w->kind != WBText)
		return;
	w->rtl = val;
	w->body.fr.rtl = val;
	if(winisvisible(w)){
		frclear(&w->body.fr, 0);
		textredraw(&w->body, w->body.fr.r, w->body.fr.font, w->body.fr.b, -1);
		winsettag(w);
	}
}

static void
fixrtl(Window *w, void *arg)
{
	USED(arg);
	applywinrtl(w, globalrtl);
}

static int
rtlval(Rune *s, int n, int *global)
{
	if(n < 2)
		return IError;
	if(n == 2 && runestrncmp(s, LON, 2) == 0){
		*global = TRUE;
		return TRUE;
	}
	if(n == 3 && runestrncmp(s, LOFF, 3) == 0){
		*global = TRUE;
		return FALSE;
	}
	if(n == 2 && runestrncmp(s, Lon, 2) == 0)
		return TRUE;
	if(n == 3 && (s[0]=='o'||s[0]=='O') && (s[1]=='f'||s[1]=='F') && (s[2]=='f'||s[2]=='F'))
		return FALSE;
	return IError;
}

void
rtl(Text *et, Text *_0, Text *argt, int flag1, int _2, Rune *arg, int narg)
{
	Rune *a, *r;
	Window *w;
	int na, len, val, global;

	USED(_0);
	USED(_2);

	w = nil;
	if(et != nil && et->w != nil)
		w = et->w;

	val = IError;
	global = FALSE;
	getarg(argt, FALSE, TRUE, &r, &len);
	if(r != nil && len > 0)
		val = rtlval(r, len, &global);
	else{
		a = findbl(arg, narg, &na);
		if(a != arg)
			val = rtlval(arg, narg - na, &global);
	}
	if(r != nil)
		free(r);

	if(val == IError){
		if(flag1 >= 0)
			val = flag1;
		else if(w != nil)
			val = !w->rtl;
		else
			val = !globalrtl;
	}

	if(global || w == nil){
		globalrtl = val;
		warning(nil, "Rtl %s\n", globalrtl ? "ON" : "OFF");
		if(global)
			allwindows(fixrtl, nil);
		return;
	}

	applywinrtl(w, val);
}

void
indent(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	Rune *a, *r;
	Window *w;
	int na, len, autoindent;

	USED(_0);
	USED(_1);
	USED(_2);

	w = nil;
	if(et!=nil && et->w!=nil)
		w = et->w;
	autoindent = IError;
	getarg(argt, FALSE, TRUE, &r, &len);
	if(r!=nil && len>0)
		autoindent = indentval(r, len);
	else{
		a = findbl(arg, narg, &na);
		if(a != arg)
			autoindent = indentval(arg, narg-na);
	}
	free(r);
	if(autoindent == IGlobal)
		allwindows(fixindent, nil);
	else if(w != nil && autoindent >= 0)
		w->autoindent = autoindent;
}

void
tab(Text *et, Text *_0, Text *argt, int _1, int _2, Rune *arg, int narg)
{
	Rune *a, *r;
	Window *w;
	int na, len, tab;
	char *p;

	USED(_0);
	USED(_1);
	USED(_2);

	if(et==nil || et->w==nil)
		return;
	w = et->w;
	getarg(argt, FALSE, TRUE, &r, &len);
	tab = 0;
	if(r!=nil && len>0){
		p = runetobyte(r, len);
		if('0'<=p[0] && p[0]<='9')
			tab = atoi(p);
		free(p);
		free(r);
		r = nil;
	}else{
		a = findbl(arg, narg, &na);
		if(a != arg){
			p = runetobyte(arg, narg-na);
			if('0'<=p[0] && p[0]<='9')
				tab = atoi(p);
			free(p);
		}
	}
	if(tab > 0){
		if(w->body.tabstop != tab){
			w->body.tabstop = tab;
			winresize(w, w->r, FALSE, TRUE);
		}
	}else
		warning(nil, "%.*S: Tab %d\n", w->body.file->nname, w->body.file->name, w->body.tabstop);
}

#if defined(_WIN32) && !defined(__CYGWIN__)
/* is the shell cmd.exe, which wants /c rather than -c? */
static int
iscmdshell(char *shell)
{
	char *p;

	for(p=shell; *p; p++)
		if(*p=='/' || *p=='\\')
			shell = p+1;
	return cistrcmp(shell, "cmd")==0 || cistrcmp(shell, "cmd.exe")==0;
}
#endif

/* Non-blocking selection pipe for embedded Wayland windows ('>', '|', '<') */
typedef struct ForeignPipeArg ForeignPipeArg;
struct ForeignPipeArg
{
	Window	*win;
	int	op;		/* '>', '|', or '<' */
	char	*cmd;
	char	*dir;
	Mntdir	*md;
};

static void
foreignpipeproc(void *v)
{
	ForeignPipeArg *fp = (ForeignPipeArg*)v;
	char *sel = NULL;
	long sellen = 0;
	int inpipe[2] = {-1, -1}, outpipe[2] = {-1, -1}, errpipe[2] = {-1, -1};
	pid_t pid;
	char *outbuf = NULL;
	size_t outlen = 0, outcap = 0;
	size_t inoff = 0;
	Waitmsg *wm;
	int md_wailed = 0;

#if defined(_WIN32) && !defined(__CYGWIN__)
	/*
	 * Native Windows has no fork(); >|< on foreign windows ride the
	 * pipecmd.c path instead.  The old body was bare 'return;',
	 * leaking fp/cmd/dir/md.  Free what we own and drop runproc's
	 * window reference; winclose() (GUI teardown) is dispatched on
	 * the main thread via cptyout's existing drain path -- the same
	 * thing flushforeign() does -- by queuing a wake that flushforeign
	 * will pair with winid lookups.  Simplest correct handshake here:
	 * use the fsys id for the error channel and close it.
	 */
	{
		if(fp->md != nil)
			warning(fp->md, ">|< on foreign windows uses the pipecmd path\n");
	}
	free(sel);
	free(outbuf);
	free(fp->cmd);
	free(fp->dir);
	if(fp->md != nil)
		fsysdelid(fp->md);
	free(fp);
	return;
#else
	signal(SIGPIPE, SIG_IGN);

	if(fp->op == '>' || fp->op == '|')
		foreigngetsel(fp->win, &sel, &sellen);

	if(pipe(inpipe) < 0 || pipe(outpipe) < 0 || (fp->op != '>' && pipe(errpipe) < 0)){
		warning(fp->md, "pipe failed: %r\n");
		md_wailed = 1;
		goto cleanup;
	}

	/*
	 * Pre-build argv/environ strings; the child only execve()s.  The
	 * old getenv/execlp in a forked multithreaded child could
	 * deadlock on glibc locks held elsewhere at fork time.
	 */
	{
		char *sh = getenv("acmeshell");
		char *shellcopy;

		if(sh == NULL || sh[0] == '\0')
			sh = "/bin/sh";
		shellcopy = estrdup(sh);
		pid = fork();
		if(pid < 0){
			warning(fp->md, "fork failed: %r\n");
			free(shellcopy);
			md_wailed = 1;
			goto cleanup;
		}
		if(pid == 0){
			int fd;

			setsid();
			/* Cloexec spray: never leak Acme's X11/Wayland/PTY
			 * fds into a grandchild of the shell. */
			for(fd = 3; fd < 128; fd++)
				fcntl(fd, F_SETFD, FD_CLOEXEC);
			dup2(inpipe[0], 0);
			dup2(outpipe[1], 1);
			dup2(fp->op == '>' ? outpipe[1] : errpipe[1], 2);
			execl("/bin/sh", "sh", "-c", fp->cmd, (char*)NULL);
			/* fallback exec if /bin/sh vanished */
			execl(shellcopy, shellcopy, "-c", fp->cmd, (char*)NULL);
			_exit(127);
		}
		free(shellcopy);
	}

	close(inpipe[0]);  inpipe[0] = -1;
	close(outpipe[1]); outpipe[1] = -1;
	if(errpipe[1] >= 0){ close(errpipe[1]); errpipe[1] = -1; }

	if(sellen == 0){
		close(inpipe[1]);
		inpipe[1] = -1;
	}else{
		fcntl(inpipe[1], F_SETFL, O_NONBLOCK);
	}

	/* Simultaneously feed stdin and drain stdout/stderr to prevent pipe deadlock */
	while(inpipe[1] >= 0 || outpipe[0] >= 0 || errpipe[0] >= 0){
		struct pollfd pfds[3];
		int nfds = 0, i_in = -1, i_out = -1, i_err = -1;

		if(inpipe[1] >= 0){
			i_in = nfds;
			pfds[nfds].fd = inpipe[1];
			pfds[nfds++].events = POLLOUT;
		}
		if(outpipe[0] >= 0){
			i_out = nfds;
			pfds[nfds].fd = outpipe[0];
			pfds[nfds++].events = POLLIN;
		}
		if(errpipe[0] >= 0){
			i_err = nfds;
			pfds[nfds].fd = errpipe[0];
			pfds[nfds++].events = POLLIN;
		}
		if(poll(pfds, nfds, -1) < 0){
			if(errno == EINTR)
				continue;
			break;
		}
		/* Invalid fd: tearing the loop down beats a 100% spin. */
		if((i_in >= 0 && (pfds[i_in].revents & POLLNVAL))
		|| (i_out >= 0 && (pfds[i_out].revents & POLLNVAL))
		|| (i_err >= 0 && (pfds[i_err].revents & POLLNVAL)))
			break;
		if(i_in >= 0 && (pfds[i_in].revents & (POLLOUT | POLLERR | POLLHUP))){
			ssize_t w = write(inpipe[1], sel + inoff, (size_t)sellen - inoff);
			if(w > 0){
				inoff += (size_t)w;
				if(inoff >= (size_t)sellen){
					close(inpipe[1]);
					inpipe[1] = -1;
				}
			}else if(w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR){
				/* Child closed stdin early (e.g. >head -n 1) */
				close(inpipe[1]);
				inpipe[1] = -1;
			}
		}
		if(i_out >= 0 && (pfds[i_out].revents & (POLLIN | POLLHUP | POLLERR))){
			char buf[8192];
			ssize_t r = read(outpipe[0], buf, sizeof buf);
			if(r > 0){
				if(fp->op == '>'){
					warning(fp->md, "%.*s", (int)r, buf);
				}else{
					if(outlen + (size_t)r + 1 > outcap){
						size_t ncap = outcap ? outcap * 2 : 16384;
						char *nb;

						while(ncap < outlen + (size_t)r + 1)
							ncap *= 2;
						nb = (char*)realloc(outbuf, ncap);
						if(nb == NULL){
							/* old outbuf still valid;
							 * skip growth, keep what
							 * fits rather than crash */
						}else{
							outbuf = nb;
							outcap = ncap;
						}
					}
					if(outbuf != NULL && outlen + (size_t)r + 1 <= outcap){
						memcpy(outbuf + outlen, buf, (size_t)r);
						outlen += (size_t)r;
						outbuf[outlen] = '\0';
					}
				}
			}else if(r == 0 || (r < 0 && errno != EINTR)){
				close(outpipe[0]);
				outpipe[0] = -1;
			}
		}
		if(i_err >= 0 && (pfds[i_err].revents & (POLLIN | POLLHUP | POLLERR))){
			char buf[4096];
			ssize_t r = read(errpipe[0], buf, sizeof buf);
			if(r > 0)
				warning(fp->md, "%.*s", (int)r, buf);
			else if(r == 0 || (r < 0 && errno != EINTR)){
				close(errpipe[0]);
				errpipe[0] = -1;
			}
		}
	}

	/* Reap via libthread's OWN channel (waitfor races its reaper --
	 * can steal statuses or block forever behind it). */
	wm = waitfor(pid);

	if(fp->op == '|' || fp->op == '<'){
		/* Guard against wiping the user's selection if the command failed with no output */
		if((wm != nil && wm->msg[0] == '\0') || outlen > 0)
			foreignpastetext(fp->win, outbuf ? outbuf : "", (long)outlen);
	}
	if(wm != nil)
		free(wm);

cleanup:
	if(md_wailed && fp->md != nil)
		warning(fp->md, "pipe setup failed\n");
	if(inpipe[0] >= 0) close(inpipe[0]);
	if(inpipe[1] >= 0) close(inpipe[1]);
	if(outpipe[0] >= 0) close(outpipe[0]);
	if(outpipe[1] >= 0) close(outpipe[1]);
	if(errpipe[0] >= 0) close(errpipe[0]);
	if(errpipe[1] >= 0) close(errpipe[1]);
	free(sel);
	free(outbuf);
	free(fp->cmd);
	free(fp->dir);
	if(fp->md != nil)
		fsysdelid(fp->md);
	winclose(fp->win);	/* drops runproc's incref (& GUI unwind) */
	free(fp);
#endif /* !_WIN32 (foreignpipeproc body) */
}


void
runproc(void *argvp)
{
	/* args: */
		Window *win;
		char *s;
		Rune *rdir;
		int ndir;
		int newns;
		char *argaddr;
		char *arg;
		Command *c;
		Channel *cpid;
		int iseditcmd;
	/* end of args */
	char *e, *t, *name, *filename, *dir, **av, *news;
	Rune r, **incl;
	int ac, w, inarg, i, n, fd, nincl, winid;
	int sfd[3];
	int pipechar;
	char buf[512];
	int ret;
	/*static void *parg[2]; */
	char *rcarg[5];
	void **argv;
	char *shell;
#if defined(_WIN32) && !defined(__CYGWIN__)
	static char *comspec;
	int iscmd;
#endif

	threadsetname("runproc");

	argv = argvp;
	win = argv[0];
	s = argv[1];
	rdir = argv[2];
	ndir = (uintptr)argv[3];
	newns = (uintptr)argv[4];
	argaddr = argv[5];
	arg = argv[6];
	c = argv[7];
	cpid = argv[8];
	iseditcmd = (uintptr)argv[9];
	free(argv);

/*
	 * NOTE: putenv/unsetenv mutate the PROCESS-GLOBAL environ; libthread
	 * schedules runproc on a shared-address-space thread, so concurrent
	 * runprocs (or any getenv elsewhere) technically race.  plan9port
	 * carries the same wart; in practice runprocs are rare and short.
	 * Newns runs rfork(RFENVG) before setting, so children inherit from the
	 * chatter; the common case stays benign.
	 */
#if defined(_WIN32) && !defined(__CYGWIN__)
	putenv("acmeaddr", "");
	putenv("winid", "");
	putenv("%", "");
	putenv("samfile", "");
#else
	unsetenv("acmeaddr");
	unsetenv("winid");
	unsetenv("%");
	unsetenv("samfile");
#endif

	t = s;
	while(*t==' ' || *t=='\n' || *t=='\t')
		t++;
	for(e=t; *e; e++)
		if(*e==' ' || *e=='\n' || *e=='\t' )
			break;
	name = emalloc((e-t)+2);
	memmove(name, t, e-t);
	name[e-t] = 0;
	e = utfrrune(name, '/');
	if(e)
		memmove(name, e+1, strlen(e+1)+1);	/* strcpy but overlaps */
	strcat(name, " ");	/* add blank here for ease in waittask */
	c->name = bytetorune(name, &c->nname);
	free(name);
	pipechar = 0;
	if(*t=='<' || *t=='|' || *t=='>')
		pipechar = *t++;

	/* Embedded Wayland windows: non-blocking selection pipe */
	if(win != nil && win->kind == WBForeign
	&& (pipechar=='>' || pipechar=='|' || pipechar=='<')){
		ForeignPipeArg *fp = emalloc(sizeof *fp);

		fp->win = win;
		incref(&win->ref);
		fp->op = pipechar;
		fp->cmd = estrdup(t);
		fp->dir = (rdir != nil && ndir > 0) ? runetobyte(rdir, ndir) : estrdup("");
		fp->md = fsysmount(rdir, ndir, nil, 0);
		free(rdir);		/* ownership moves on (either copy or nil) */
		free(s);		/* NOT stored in c->text on this path */
		free(arg);
		free(argaddr);
		proccreate(foreignpipeproc, fp, STACK);
		winclose(win);	/* release runproc's reference */
		sendul(cpid, 0);	/* nothing for runwaittask to wait on */
		threadexits(nil);
	}

	c->iseditcmd = iseditcmd;
	c->text = s;
	if(newns){
		nincl = 0;
		incl = nil;
		if(win){
			filename = smprint("%.*S", win->body.file->nname, win->body.file->name);
			nincl = win->nincl;
			if(nincl > 0){
				incl = emalloc(nincl*sizeof(Rune*));
				for(i=0; i<nincl; i++){
					n = runestrlen(win->incl[i]);
					incl[i] = runemalloc(n+1);
					runemove(incl[i], win->incl[i], n);
				}
			}
			winid = win->id;
		}else{
			filename = nil;
			winid = 0;
			if(activewin)
				winid = activewin->id;
		}
		rfork(RFNAMEG|RFENVG|RFFDG|RFNOTEG);
		sprint(buf, "%d", winid);
		putenv("winid", buf);

		if(filename){
			putenv("%", filename);
			putenv("samfile", filename);
			free(filename);
		}
		c->md = fsysmount(rdir, ndir, incl, nincl);
		if(c->md == nil){
			warning(nil, "can't run command: %s\n", t);
			threadexits("fsysmount");
		}
		/* Direct pipe setup (no 9P service needed) */
		if(winid>0 && (pipechar=='|' || pipechar=='>')){
			sfd[0] = pipesel(winid, pipechar=='|');
			if(sfd[0] < 0)
				sfd[0] = open(DEVNULL, OREAD);
		}else
			sfd[0] = open(DEVNULL, OREAD);
		if((winid>0 || iseditcmd) && (pipechar=='|' || pipechar=='<')){
			if(!iseditcmd)
				sfd[1] = pipewrsel(winid);
			else
				sfd[1] = dup(erroutfd, -1);
			sfd[2] = dup(erroutfd, -1);
		}else{
			sfd[1] = dup(erroutfd, -1);
			sfd[2] = sfd[1];
		}
	}else{
		rfork(RFFDG|RFNOTEG);
		fsysclose();
		sfd[0] = open(DEVNULL, OREAD);
		sfd[1] = open(DEVNULL, OWRITE);
		sfd[2] = dup(erroutfd, -1);
	}
	if(win)
		winclose(win);

	if(argaddr)
		putenv("acmeaddr", argaddr);
	if(acmeshell != nil)
		goto Hard;
#if defined(_WIN32) && !defined(__CYGWIN__)
	goto Hard;	/* cmd.exe built-ins (dir, type, ...) need the shell */
#endif
	if(strlen(t) > sizeof buf-10)	/* may need to print into stack */
		goto Hard;
	inarg = FALSE;
	for(e=t; *e; e+=w){
		w = chartorune(&r, e);
		if(r==' ' || r=='\t')
			continue;
		if(r < ' ')
			goto Hard;
		if(utfrune("#;&|^$=`'{}()<>[]*?^~`", r))
			goto Hard;
		inarg = TRUE;
	}
	if(!inarg)
		goto Fail;

	ac = 0;
	av = nil;
	inarg = FALSE;
	for(e=t; *e; e+=w){
		w = chartorune(&r, e);
		if(r==' ' || r=='\t'){
			inarg = FALSE;
			*e = 0;
			continue;
		}
		if(!inarg){
			inarg = TRUE;
			av = realloc(av, (ac+1)*sizeof(char**));
			av[ac++] = e;
		}
	}
	av = realloc(av, (ac+2)*sizeof(char**));
	av[ac++] = arg;
	av[ac] = nil;
	c->av = av;

	dir = nil;
	if(rdir != nil){
		dir = runetobyte(rdir, ndir);
		free(rdir);		/* consumed */
		rdir = nil;
	}
	ret = threadspawnd(sfd, av[0], av, dir);
	free(dir);
	if(ret >= 0){
		if(cpid)
			sendul(cpid, ret);
		free(arg);
		free(argaddr);
		/* s lives in c->text (Freecmd frees it) */
		threadexits("");
	}
/* libthread uses execvp so no need to do this */
#if 0
	e = av[0];
	if(e[0]=='/' || (e[0]=='.' && e[1]=='/'))
		goto Fail;
	if(cputype){
		sprint(buf, "%s/%s", cputype, av[0]);
		procexec(cpid, sfd, buf, av);
	}
	sprint(buf, "/bin/%s", av[0]);
	procexec(cpid, sfd, buf, av);
#endif
	goto Fail;

Hard:
	/*
	 * ugly: set path = (. $cputype /bin)
	 * should honor $path if unusual.
	 */
	if(cputype){
		n = 0;
		memmove(buf+n, ".", 2);
		n += 2;
		i = strlen(cputype)+1;
		memmove(buf+n, cputype, i);
		n += i;
		memmove(buf+n, "/bin", 5);
		n += 5;
		fd = create("/env/path", OWRITE, 0666);
		write(fd, buf, n);
		close(fd);
	}

#if defined(_WIN32) && !defined(__CYGWIN__)
	shell = acmeshell;
	if(shell == nil){
		if(comspec == nil)
			comspec = getenv("COMSPEC");
		shell = comspec ? comspec : "cmd.exe";
	}
	iscmd = iscmdshell(shell);
#endif
	if(arg){
		/* Escape quoting metacharacters in arg: "It's 5 o'clock"
		 * ruptured the single-quoted POSIX form (and the existing
		 * BUG-comment knew it).  '!' escaped too -- interactive
		 * shells history-expand it.  Windows cmd keeps the old
		 * behavior for quotes but at least emits balanced pairs
		 * (doubling, the documented cmd.exe convention). */
		size_t need = strlen(t) + 2 + strlen(arg)*2 + 2 + 1;

		news = emalloc(need);
		{
			char *wp = news;
			char *rp;

			for(rp = t; *rp; rp++)
				*wp++ = *rp;
			*wp++ = ' ';
#if defined(_WIN32) && !defined(__CYGWIN__)
			*wp++ = '"';
			for(rp = arg; *rp; rp++){
				if(*rp == '"')
					*wp++ = '"';
				*wp++ = *rp;
			}
			*wp++ = '"';
#else
			*wp++ = '\'';
			for(rp = arg; *rp; rp++){
				if(*rp == '\'' || *rp == '\\' || *rp == '!')
					*wp++ = '\\';
				*wp++ = *rp;
			}
			*wp++ = '\'';
#endif
			*wp = '\0';
			free(s);
			t = news;
			c->text = news;
		}
	}
	dir = nil;
	if(rdir != nil){
		dir = runetobyte(rdir, ndir);
		free(rdir);		/* consumed */
		rdir = nil;
	}
#if defined(_WIN32) && !defined(__CYGWIN__)
	rcarg[0] = shell;
	if(iscmd){
		/* /s: strip only the outer quotes buildcmdline adds */
		rcarg[1] = "/s";
		rcarg[2] = "/c";
		rcarg[3] = t;
		rcarg[4] = nil;
	}else{
		rcarg[1] = "-c";
		rcarg[2] = t;
		rcarg[3] = nil;
	}
#else
	shell = acmeshell;
	if(shell == nil)
		shell = "sh";
	rcarg[0] = shell;
	rcarg[1] = "-c";
	rcarg[2] = t;
	rcarg[3] = nil;
#endif
	ret = threadspawnd(sfd, rcarg[0], rcarg, dir);
/*
	 * NOTE: putenv/unsetenv mutate the PROCESS-GLOBAL environ; libthread
	 * schedules runproc on a shared-address-space thread, so concurrent
	 * runprocs (or any getenv elsewhere) technically race.  plan9port
	 * carries the same wart; in practice runprocs are rare and short.
	 * Newns runs rfork(RFENVG) before setting, so children inherit from the
	 * chatter; the common case stays benign.
	 */
#if defined(_WIN32) && !defined(__CYGWIN__)
	putenv("acmeaddr", "");
	putenv("winid", "");
	putenv("%", "");
	putenv("samfile", "");
#else
	unsetenv("acmeaddr");
	unsetenv("winid");
	unsetenv("%");
	unsetenv("samfile");
#endif
	free(dir);
	if(ret >= 0){
		if(cpid)
			sendul(cpid, ret);
		free(arg);
		free(argaddr);
		/* s rides in c->text (freed by Freecmd/runwaittask) */
		threadexits(nil);
	}
	warning(nil, "exec %s: %r\n", shell);

   Fail:
	/* threadexec hasn't happened, so send a zero */
	close(sfd[0]);
	close(sfd[1]);
	if(sfd[2] != sfd[1])
		close(sfd[2]);
	sendul(cpid, 0);
	free(s);			/* never reached c->text */
	free(arg);
	free(argaddr);
	threadexits(nil);
}

void
runwaittask(void *v)
{
	Command *c;
	Channel *cpid;
	void **a;

	threadsetname("runwaittask");
	a = v;
	c = a[0];
	cpid = a[1];
	free(a);
	do
		c->pid = recvul(cpid);
	while(c->pid == ~0);
	free(c->av);
	if(c->pid != 0)	/* successful exec */
		sendp(ccommand, c);
	else{
		if(c->iseditcmd)
			sendul(cedit, 0);
		free(c->name);
		free(c->text);
		free(c);
	}
	chanfree(cpid);
}

void
run(Window *win, char *s, Rune *rdir, int ndir, int newns, char *argaddr, char *xarg, int iseditcmd)
{
	void **arg;
	Command *c;
	Channel *cpid;

	if(s == nil)
		return;

	arg = emalloc(10*sizeof(void*));
	c = emalloc(sizeof *c);
	cpid = chancreate(sizeof(ulong), 0);
	chansetname(cpid, "cpid %s", s);
	arg[0] = win;
	arg[1] = s;
	arg[2] = rdir;
	arg[3] = (void*)(uintptr)ndir;
	arg[4] = (void*)(uintptr)newns;
	arg[5] = argaddr;
	arg[6] = xarg;
	arg[7] = c;
	arg[8] = cpid;
	arg[9] = (void*)(uintptr)iseditcmd;
	threadcreate(runproc, arg, STACK);
	/* mustn't block here because must be ready to answer mount() call in run() */
	arg = emalloc(2*sizeof(void*));
	arg[0] = c;
	arg[1] = cpid;
	threadcreate(runwaittask, arg, STACK);
}
