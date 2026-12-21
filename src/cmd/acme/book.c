#include <stdio.h>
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

#ifdef _WIN32
#define book_popen(cmd) _popen((cmd), "rb")
#define book_pclose(fp) _pclose(fp)
#else
#define book_popen(cmd) popen((cmd), "r")
#define book_pclose(fp) pclose(fp)
#endif

typedef struct BookWin BookWin;
struct BookWin {
	Window *w;
	char *epub;
	BookWin *next;
};

static BookWin *bookwins;

static BookWin*
bookfind(Window *w)
{
	BookWin *bk;

	if(w == nil)
		return nil;
	for(bk = bookwins; bk != nil; bk = bk->next)
		if(bk->w == w)
			return bk;
	return nil;
}

int
isbookwin(Window *w)
{
	return bookfind(w) != nil;
}

void
bookclose(Window *w)
{
	BookWin **pp, *bk;

	for(pp = &bookwins; *pp != nil; pp = &(*pp)->next){
		if((*pp)->w == w){
			bk = *pp;
			*pp = bk->next;
			free(bk->epub);
			free(bk);
			return;
		}
	}
}

/* Shell-quote a UTF-8 string for popen() on POSIX or Windows. */
static char*
shellquote(const char *s)
{
	const char *p;
	char *out, *q;
	int len;

#ifdef _WIN32
	len = 2;
	for(p = s; *p; p++)
		len += (*p == '"') ? 2 : 1;
	out = emalloc(len + 1);
	q = out;
	*q++ = '"';
	for(p = s; *p; p++){
		if(*p == '"')
			*q++ = '\\';
		*q++ = *p;
	}
	*q++ = '"';
	*q = '\0';
#else
	len = 2;
	for(p = s; *p; p++)
		len += (*p == '\'') ? 4 : 1;
	out = emalloc(len + 1);
	q = out;
	*q++ = '\'';
	for(p = s; *p; p++){
		if(*p == '\''){
			*q++ = '\'';
			*q++ = '\\';
			*q++ = '\'';
			*q++ = '\'';
		}else{
			*q++ = *p;
		}
	}
	*q++ = '\'';
	*q = '\0';
#endif
	return out;
}

/* Trim whitespace and convert a Rune slice (or 2-1 chord selection) to UTF-8. */
/*
 * Unquote a single- or double-quoted Rune slice in place into `out`.
 * Supports '...' (with Plan 9 '' and POSIX '\'' escapes) and "..."
 * (with \" and, on POSIX, \\ escapes). Returns the unquoted length, or
 * -1 if the slice is not a single quoted string.
 */
static int
unquoterunes(const Rune *rp, int nr, Rune *out)
{
	int k, n;

	if(nr < 2)
		return -1;

	if(rp[0] == '\'' && rp[nr-1] == '\''){
		n = 0;
		for(k = 1; k < nr; ){
			if(rp[k] != '\''){
				out[n++] = rp[k++];
				continue;
			}
			if(k == nr - 1)
				return n;
			/* Plan 9 / rc-style escaped apostrophe: '' */
			if(k + 1 < nr - 1 && rp[k+1] == '\''){
				out[n++] = '\'';
				k += 2;
				continue;
			}
			/* POSIX sh-style escaped apostrophe: '\'' */
			if(k + 3 < nr && rp[k+1] == '\\' && rp[k+2] == '\'' && rp[k+3] == '\''){
				out[n++] = '\'';
				k += 4;
				continue;
			}
			return -1;
		}
		return -1;
	}

	if(rp[0] == '"' && rp[nr-1] == '"'){
		n = 0;
		for(k = 1; k < nr; ){
			if(rp[k] == '\\' && k + 1 < nr - 1){
#ifdef _WIN32
				if(rp[k+1] == '"'){
					out[n++] = '"';
					k += 2;
					continue;
				}
#else
				if(rp[k+1] == '"' || rp[k+1] == '\\'){
					out[n++] = rp[k+1];
					k += 2;
					continue;
				}
#endif
			}
			if(rp[k] == '"'){
				if(k == nr - 1)
					return n;
				return -1;
			}
			out[n++] = rp[k++];
		}
		return -1;
	}

	return -1;
}

/* Trim whitespace, strip matching outer quotes, and convert to UTF-8. */
static char*
extractarg(Text *argt, Rune *arg, int narg)
{
	Rune *r, *rp, *uq;
	int nr, un, i;
	char *s;

	r = nil;
	nr = 0;
	if(arg != nil && narg > 0){
		r = emalloc((narg + 1) * sizeof(Rune));
		memmove(r, arg, narg * sizeof(Rune));
		nr = narg;
	}else if(argt != nil && argt->q1 > argt->q0){
		nr = argt->q1 - argt->q0;
		r = emalloc((nr + 1) * sizeof(Rune));
		bufread(&argt->file->b, argt->q0, r, nr);
	}
	if(r == nil)
		return nil;

	rp = r;
	while(nr > 0 && (*rp == ' ' || *rp == '\t' || *rp == '\n' || *rp == '\r')){
		rp++;
		nr--;
	}
	while(nr > 0 && (rp[nr-1] == ' ' || rp[nr-1] == '\t' || rp[nr-1] == '\n' || rp[nr-1] == '\r'))
		nr--;
	if(nr == 0){
		free(r);
		return nil;
	}

	uq = emalloc((nr + 1) * sizeof(Rune));
	un = unquoterunes(rp, nr, uq);
	if(un >= 0){
		rp = uq;
		nr = un;
		if(nr == 0){
			free(uq);
			free(r);
			return nil;
		}
	}

	s = emalloc(nr * UTFmax + 1);
	i = 0;
	for(int k = 0; k < nr; k++)
		i += runetochar(s + i, &rp[k]);
	s[i] = '\0';
	free(uq);
	free(r);
	return s;
}

/* Resolve a path relative to the window's directory (and expand ~/...). */
static char*
resolvebookpath(Text *t, const char *raw)
{
	char *home, *dir, *out;
	Runestr rs;

	if(raw[0] == '~' && (raw[1] == '/' || raw[1] == '\0')){
		home = getenv("HOME");
		if(home != nil){
			out = smprint("%s%s", home, raw + 1);
			free(home);
			return out;
		}
	}
	if(raw[0] == '/')
		return estrdup((char*)raw);
#ifdef _WIN32
	if(((raw[0] >= 'A' && raw[0] <= 'Z') || (raw[0] >= 'a' && raw[0] <= 'z')) && raw[1] == ':')
		return estrdup((char*)raw);
#endif
	rs = dirname(t, nil, 0);
	if(rs.r != nil){
		if(rs.nr > 0){
			dir = runetobyte(rs.r, rs.nr);
			free(rs.r);
			if(dir != nil && dir[0] != '\0'){
				out = smprint("%s/%s", dir, raw);
				free(dir);
				return out;
			}
			free(dir);
		}else{
			free(rs.r);
		}
	}
	return estrdup((char*)raw);
}

static Rune*
utf8torunes(const char *s, long nbytes, int *nrp)
{
	Rune *r;
	int nr;
	const char *p, *end;

	r = emalloc((nbytes + 1) * sizeof(Rune));
	nr = 0;
	p = s;
	end = s + nbytes;
	while(p < end){
		if(*p == '\r'){
			p++;
			continue;
		}
		if((uchar)*p < Runeself){
			r[nr++] = (uchar)*p++;
		}else{
			p += chartorune(&r[nr], (char*)p);
			nr++;
		}
	}
	r[nr] = 0;
	*nrp = nr;
	return r;
}

/* Run `book <subcmd> ... -o --embedded` and capture stdout. */
static char*
runbook(const char *epub, const char *subcmd, const char *extra, long *lenp)
{
	char *qepub, *qextra, *cmd;
	FILE *fp;
	char *buf;
	long cap, len;
	size_t n;
	int rc;

	qepub = shellquote(epub);
	if(strcmp(subcmd, "open") == 0){
		cmd = smprint("book open --dump --embedded %s", qepub);
	}else if(extra != nil && extra[0] != '\0'){
		qextra = shellquote(extra);
		cmd = smprint("book %s %s -o --embedded --book %s", subcmd, qextra, qepub);
		free(qextra);
	}else{
		cmd = smprint("book %s -o --embedded --book %s", subcmd, qepub);
	}
	free(qepub);

	fp = book_popen(cmd);
	free(cmd);
	if(fp == nil){
		warning(nil, "Book: failed to launch book helper\n");
		return nil;
	}

	cap = 8192;
	len = 0;
	buf = emalloc(cap + 1);
	while((n = fread(buf + len, 1, cap - len, fp)) > 0){
		len += (long)n;
		if(len == cap){
			cap *= 2;
			buf = erealloc(buf, cap + 1);
		}
	}
	buf[len] = '\0';
	rc = book_pclose(fp);
	if(rc != 0){
		if(len > 0)
			warning(nil, "%s\n", buf);
		else
			warning(nil, "Book: command '%s' failed\n", subcmd);
		free(buf);
		return nil;
	}
	*lenp = len;
	return buf;
}

/* Replace the entire window body in place and scroll to the top. */
static void
bookreplace(Window *w, const char *utf8, long nbytes)
{
	Text *t;
	Rune *r;
	int nr;

	t = &w->body;
	r = utf8torunes(utf8, nbytes, &nr);

	if(t->file->b.nc > 0)
		textdelete(t, 0, t->file->b.nc, TRUE);
	if(nr > 0)
		textinsert(t, 0, r, nr, TRUE);
	free(r);

	textsetselect(t, 0, 0);
	textshow(t, 0, 0, TRUE);
	textscrdraw(t);
	t->file->mod = FALSE;
	w->dirty = FALSE;
	winsettag(w);
}

/* Built-in `Book <file.epub>` — opens a dedicated EPUB reader window like `Win`. */
void
bookcmd(Text *et, Text *t, Text *argt, int flag1, int flag2, Rune *arg, int narg)
{
	char *raw, *path, *wname, *content;
	long len;
	Column *c;
	Window *w;
	BookWin *bk;
	Rune *rname, *rtag;
	static const char *tagcmds = " Next Prev Whole Paged Toc Page Ch";

	USED(et);
	USED(flag1);
	USED(flag2);

	raw = extractarg(argt, arg, narg);
	if(raw == nil){
		warning(nil, "usage: Book file.epub\n");
		return;
	}
	path = resolvebookpath(t, raw);
	free(raw);

	content = runbook(path, "open", nil, &len);
	if(content == nil){
		free(path);
		return;
	}

	c = (t != nil && t->col != nil) ? t->col : (row.ncol > 0 ? row.col[0] : nil);
	if(c == nil){
		free(content);
		free(path);
		return;
	}

	w = coladd(c, nil, nil, -1);
	wname = smprint("%s-book", path);
	rname = utf8torunes(wname, strlen(wname), &(int){0});
	winsetname(w, rname, runestrlen(rname));
	free(rname);
	free(wname);

	bk = emalloc(sizeof(BookWin));
	bk->w = w;
	bk->epub = path;
	bk->next = bookwins;
	bookwins = bk;

	bookreplace(w, content, len);
	free(content);

	rtag = utf8torunes(tagcmds, strlen(tagcmds), &(int){0});
	textinsert(&w->tag, w->tag.file->b.nc, rtag, runestrlen(rtag), TRUE);
	free(rtag);
}

/* Built-in navigation commands: Next, Prev, Whole, Paged, Toc, Page, Ch. */
void
booknav(Text *et, Text *t, Text *argt, int flag1, int flag2, Rune *arg, int narg)
{
	Window *w;
	BookWin *bk;
	const char *subcmd;
	char *extra, *content;
	long len;

	USED(flag2);

	w = (et != nil && et->w != nil) ? et->w : (t != nil ? t->w : nil);
	bk = bookfind(w);
	if(bk == nil){
		warning(nil, "not a Book window\n");
		return;
	}

	switch(flag1){
	case 0: subcmd = "next";  break;
	case 1: subcmd = "prev";  break;
	case 2: subcmd = "whole"; break;
	case 3: subcmd = "paged"; break;
	case 4: subcmd = "toc";   break;
	case 5: subcmd = "page";  break;
	case 6: subcmd = "ch";    break;
	default: return;
	}

	extra = extractarg(argt, arg, narg);
	content = runbook(bk->epub, subcmd, extra, &len);
	free(extra);
	if(content == nil)
		return;

	bookreplace(w, content, len);
	free(content);
}
