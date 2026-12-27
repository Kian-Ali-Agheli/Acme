/* winptystate.h -- shared Win hostpt/Hold state (see win.c).
 * Included once per platform branch from win.c; this file is a
 * single translation unit, so statics here are file-scope. */
#ifndef ACME_WIN_PTYSTATE_H
#define ACME_WIN_PTYSTATE_H

/*
 * ==================== Win hostpt discipline ====================
 *
 * w->ptyboundary is our hostpt: [0, ptyboundary) is committed
 * transcript, [ptyboundary, body-nc) is the USER'S UNSENT DRAFT.
 * Two invariants define the design:
 *
 *   1. Pty output is inserted at #ptyboundary (never at EOF), so
 *      incoming chat lines land ABOVE the draft and can never merge
 *      with, shift into, or trigger sending of it.
 *   2. A lone \r (TUI status-line redraw) rewrites only
 *      [line_start, ptyboundary) -- the transcript's current line --
 *      never the draft.
 *
 * Send is restricted to [ptyboundary, nc) and scans to the last \n
 * inside that slice (an unterminated final line sends whole, because
 * prompts lack a trailing newline).  Holding freezes sends so drafts
 * become multi-line compositions; "Send" (middle-click) flushes them.
 *
 * No Window-struct changes: per-window state rides a side table.
 */
typedef struct WinState WinState;
struct WinState
{
	int	winid;
	int	holding;	/* Hold mode: Enter composes, Send flushes */
	Rune	*pen;		/* carried fragment: trailing bare \r or open redraw */
	int	npen, pencap;
	WinState *next;
};

static WinState *winstates;
static QLock winstatelk;

static WinState*
winstate(int winid, int create)
{
	WinState *st;

	qlock(&winstatelk);
	for(st = winstates; st; st = st->next)
		if(st->winid == winid){
			qunlock(&winstatelk);
			return st;
		}
	if(!create){
		qunlock(&winstatelk);
		return nil;
	}
	st = emalloc(sizeof *st);
	st->winid = winid;
	st->holding = 0;
	st->pen = nil;
	st->npen = st->pencap = 0;
	st->next = winstates;
	winstates = st;
	qunlock(&winstatelk);
	return st;
}

static void
winstate_drop(int winid)
{
	WinState **pp, *st;

	qlock(&winstatelk);
	for(pp = &winstates; (st = *pp) != nil; pp = &st->next)
		if(st->winid == winid){
			*pp = st->next;
			free(st->pen);
			free(st);
			break;
		}
	qunlock(&winstatelk);
}

static Rune*
winstate_pen(WinState *st, int *np)
{
	if(np != nil)
		*np = st->npen;
	return st->pen;
}

static void
winstate_setpen(WinState *st, Rune *r, int nr)
{
	free(st->pen);
	st->pen = r;
	st->npen = nr;
}

static void
winstate_penadd(WinState *st, Rune *r, int nr)
{
	if(st->npen + nr > st->pencap){
		st->pencap = st->npen + nr + 64;
		st->pen = realloc(st->pen, st->pencap * sizeof(Rune));
		if(st->pen == nil){
			st->npen = st->pencap = 0;
			return;
		}
	}
	memmove(st->pen + st->npen, r, nr * sizeof(Rune));
	st->npen += nr;
}

static int
win_holding(Window *w)
{
	WinState *st = winstate(w->id, 0);

	return st != nil && st->holding;
}

/* Locate the character offset just after the last \n strictly before
 * pos (line start of the transcript's current line). */
static uint
win_line_start(Text *t, uint pos)
{
	uint i;
	Rune r;

	for(i = pos; i > 0;){
		i--;
		bufread(&t->file->b, i, &r, 1);
		if(r == '\n')
			return i + 1;
	}
	return 0;
}

/* Append [r,nr) at #ptyboundary: the ONLY place pty output lands. */
static void
win_append_transcript(Window *w, Rune *r, int nr)
{
	Text *t;

	if(nr <= 0)
		return;
	t = &w->body;
	if(w->ptyboundary > t->file->b.nc)
		w->ptyboundary = t->file->b.nc;	/* external edits shrank the body */
	textinsert(t, w->ptyboundary, r, nr, TRUE);
	w->ptyboundary += nr;
}

/* Redraw the transcript's current line: overwrite [line_start,
 * ptyboundary) with [r,nr), clamping to that window.  The DRAFT
 * strictly below ptyboundary is untouched. */
static void
win_redraw_transcript_line(Window *w, Rune *r, int nr)
{
	Text *t;
	uint ls, oldb;

	if(nr <= 0)
		return;
	t = &w->body;
	if(w->ptyboundary > t->file->b.nc)
		w->ptyboundary = t->file->b.nc;
	ls = win_line_start(t, w->ptyboundary);
	oldb = w->ptyboundary;
	if(w->ptyboundary > ls)
		textdelete(t, ls, w->ptyboundary, TRUE);
	if(nr > 0)
		textinsert(t, ls, r, nr, TRUE);
	w->ptyboundary = ls + nr;
	USED(oldb);
}

/*
 * Consume one pty chunk (plus any carried fragment), implementing
 * insert-before-hostpt and \r redraws.  Returns segments flushed
 * count; carried state rides st.
 */
static void
win_apply_pty_chunk(Window *w, WinState *st, Rune *r, int nr)
{
	int i, seg0, nwork;
	Rune *work;
	Rune *carry;

	/* Merge carried fragment ahead of the new runes: lookahead for
	 * \r\n pairs and redraw starts must see across chunk seams. */
	if(st->npen > 0){
		winstate_penadd(st, r, nr);
		work = winstate_pen(st, &nwork);
		carry = nil;		/* work IS the pen buffer */
		st->pen = nil;		/* take ownership */
		st->npen = st->pencap = 0;
	}else{
		work = r;
		nwork = nr;
		carry = r;
	}

	i = 0;
	seg0 = 0;
	while(i < nwork){
		if(work[i] == '\r'){
			/* flush the plain segment first */
			if(i > seg0)
				win_append_transcript(w, work + seg0, i - seg0);
			if(i + 1 < nwork && work[i+1] == '\n'){
				/* folded CRLF already emitted as text?  No:
				 * emit both now, one line end. */
				win_append_transcript(w, work + i, 2);
				i += 2;
			}else{
				/* lone CR: begin/continue a line redraw */
				int j = i + 1;

				while(j < nwork
				&& !(work[j] == '\r'
				     && (j + 1 >= nwork || work[j+1] != '\n'))
				&& work[j] != '\n')
					j++;
				win_redraw_transcript_line(w, work + i + 1, j - (i + 1));
				if(j < nwork && work[j] == '\n'){
					/* redraw cycle closed by a newline */
					Rune nl = '\n';

					win_append_transcript(w, &nl, 1);
					j++;
				}
				i = j;
			}
			seg0 = i;
			continue;
		}
		i++;
	}
	/* plain tail */
	if(nwork > seg0){
		win_append_transcript(w, work + seg0, nwork - seg0);
	}
	/* carry a trailing bare \r: it may become CRLF or a redraw
	 * starter depending on the next chunk */
	if(nwork > 0 && work[nwork-1] == '\r'){
		carry = emalloc(sizeof(Rune));
		carry[0] = '\r';
		winstate_setpen(st, carry, 1);
	}else if(carry != work && carry != nil){
		/* pen buffer partially consumed?  we fully consumed work:
		 * nothing to carry */
	}
	if(carry == nil || carry == r)
		free(work == r ? nil : work);	/* owned merge buffer */
	else if(carry != work)
		free(work);
	USED(carry);
}

#endif /* ACME_WIN_PTYSTATE_H */
