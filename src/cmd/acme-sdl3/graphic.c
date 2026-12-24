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

extern unsigned char *sdlimg_load_rgba(const char*, int*, int*, char*, int);

struct Graphic
{
	uchar	*rgba;		/* source RGBA32 pixels (R, G, B, A) */
	int	w;
	int	h;
	int	fit;		/* TRUE = auto-fit to viewport */
	double	zoom;		/* scale factor (1.0 = 100%) */
	double	panx;		/* pan offset in viewport pixels from center */
	double	pany;
	Image	*cache;		/* cached rendered viewport (XRGB32) */
	int	cachew;
	int	cacheh;
	double	cachezoom;
	double	cachepanx;
	double	cachepany;
	int	dirty;
};

static char *imgexts[] = {
	".png", ".jpg", ".jpeg", ".gif", ".bmp", ".webp",
	".tif", ".tiff", ".tga", ".pnm", ".ppm", ".pgm", ".pbm",
	".qoi", ".avif", ".svg", ".ico",
	nil
};

int
isimagefile(char *path)
{
	char *dot;
	int i;

	if(path == nil || path[0] == '\0')
		return FALSE;
	dot = strrchr(path, '.');
	if(dot == nil)
		return FALSE;
	for(i = 0; imgexts[i] != nil; i++)
		if(cistrcmp(dot, imgexts[i]) == 0)
			return TRUE;
	return FALSE;
}

static double
clampzoom(double z)
{
	if(z < 0.05)
		return 0.05;
	if(z > 16.0)
		return 16.0;
	return z;
}

static void
clamppan(Graphic *g, int vw, int vh)
{
	double sw, sh, maxx, maxy;

	sw = g->w * g->zoom;
	sh = g->h * g->zoom;
	maxx = (sw + vw) * 0.5 - 32.0;
	maxy = (sh + vh) * 0.5 - 32.0;
	if(maxx < 0.0)
		maxx = 0.0;
	if(maxy < 0.0)
		maxy = 0.0;
	if(sw <= vw)
		g->panx = 0.0;
	else{
		if(g->panx > maxx) g->panx = maxx;
		if(g->panx < -maxx) g->panx = -maxx;
	}
	if(sh <= vh)
		g->pany = 0.0;
	else{
		if(g->pany > maxy) g->pany = maxy;
		if(g->pany < -maxy) g->pany = -maxy;
	}
}

static void
graphicrender(Graphic *g, int vw, int vh)
{
	uchar *buf, *rowp;
	int *x0tab, *x1tab, *fxtab;
	int sw, sh, ox, oy;
	int xstart, xend, ystart, yend;
	int vx, vy, y0, y1, fy, ify;
	double invz, sx, sy;
	uchar bgb, bgg, bgr;

	if(g->cache == nil || g->cachew != vw || g->cacheh != vh){
		freeimage(g->cache);
		g->cache = allocimage(display, Rect(0, 0, vw, vh), XRGB32, 0, DNofill);
		if(g->cache == nil)
			return;
		g->cachew = vw;
		g->cacheh = vh;
	}

	buf = emalloc((size_t)vw * (size_t)vh * 4);
	/* Neutral light-gray matte behind the image */
	bgb = 0xE8;
	bgg = 0xEC;
	bgr = 0xEC;
	for(vy = 0; vy < vh; vy++){
		rowp = buf + (size_t)vy * vw * 4;
		for(vx = 0; vx < vw; vx++){
			rowp[0] = bgb;
			rowp[1] = bgg;
			rowp[2] = bgr;
			rowp[3] = 0xFF;
			rowp += 4;
		}
	}

	sw = (int)(g->w * g->zoom + 0.5);
	sh = (int)(g->h * g->zoom + 0.5);
	if(sw < 1) sw = 1;
	if(sh < 1) sh = 1;

	ox = (vw - sw) / 2 + (int)(g->panx + (g->panx >= 0 ? 0.5 : -0.5));
	oy = (vh - sh) / 2 + (int)(g->pany + (g->pany >= 0 ? 0.5 : -0.5));

	xstart = ox < 0 ? 0 : ox;
	xend = ox + sw > vw ? vw : ox + sw;
	ystart = oy < 0 ? 0 : oy;
	yend = oy + sh > vh ? vh : oy + sh;

	if(xstart < xend && ystart < yend){
		int span = xend - xstart;
		invz = 1.0 / g->zoom;
		x0tab = emalloc(span * sizeof(int));
		x1tab = emalloc(span * sizeof(int));
		fxtab = emalloc(span * sizeof(int));

		for(vx = xstart; vx < xend; vx++){
			int ix0, ix1, ifx;
			sx = (vx - ox + 0.5) * invz - 0.5;
			if(sx < 0.0) sx = 0.0;
			if(sx > g->w - 1) sx = g->w - 1;
			ix0 = (int)sx;
			ix1 = ix0 + 1 < g->w ? ix0 + 1 : ix0;
			ifx = (g->zoom >= 4.0) ? 0 : (int)((sx - ix0) * 256.0 + 0.5);
			x0tab[vx - xstart] = ix0 * 4;
			x1tab[vx - xstart] = ix1 * 4;
			fxtab[vx - xstart] = ifx;
		}

		for(vy = ystart; vy < yend; vy++){
			uchar *srow0, *srow1;
			sy = (vy - oy + 0.5) * invz - 0.5;
			if(sy < 0.0) sy = 0.0;
			if(sy > g->h - 1) sy = g->h - 1;
			y0 = (int)sy;
			y1 = y0 + 1 < g->h ? y0 + 1 : y0;
			fy = (g->zoom >= 4.0) ? 0 : (int)((sy - y0) * 256.0 + 0.5);
			ify = 256 - fy;

			srow0 = g->rgba + (size_t)y0 * g->w * 4;
			srow1 = g->rgba + (size_t)y1 * g->w * 4;
			rowp = buf + ((size_t)vy * vw + xstart) * 4;

			for(vx = xstart; vx < xend; vx++){
				int idx = vx - xstart;
				uchar *p00 = srow0 + x0tab[idx];
				uchar *p10 = srow0 + x1tab[idx];
				uchar *p01 = srow1 + x0tab[idx];
				uchar *p11 = srow1 + x1tab[idx];
				int fx = fxtab[idx];
				int ifx = 256 - fx;
				int w00 = ifx * ify;
				int w10 = fx * ify;
				int w01 = ifx * fy;
				int w11 = fx * fy;
				int r = (p00[0]*w00 + p10[0]*w10 + p01[0]*w01 + p11[0]*w11 + 32768) >> 16;
				int gg = (p00[1]*w00 + p10[1]*w10 + p01[1]*w01 + p11[1]*w11 + 32768) >> 16;
				int b = (p00[2]*w00 + p10[2]*w10 + p01[2]*w01 + p11[2]*w11 + 32768) >> 16;
				int a = (p00[3]*w00 + p10[3]*w10 + p01[3]*w01 + p11[3]*w11 + 32768) >> 16;

				if(a < 255){
					int chk = (((vx - ox) >> 3) ^ ((vy - oy) >> 3)) & 1 ? 0xD8 : 0xF0;
					int ia = 255 - a;
					r = (r * a + chk * ia + 127) / 255;
					gg = (gg * a + chk * ia + 127) / 255;
					b = (b * a + chk * ia + 127) / 255;
				}
				/* Plan 9 XRGB32 in memory: byte0=B, byte1=G, byte2=R, byte3=X */
				rowp[0] = (uchar)b;
				rowp[1] = (uchar)gg;
				rowp[2] = (uchar)r;
				rowp[3] = 0xFF;
				rowp += 4;
			}
		}
		free(x0tab);
		free(x1tab);
		free(fxtab);
	}

	loadimage(g->cache, g->cache->r, buf, vw * vh * 4);
	free(buf);

	g->cachezoom = g->zoom;
	g->cachepanx = g->panx;
	g->cachepany = g->pany;
	g->dirty = FALSE;
}

void
graphicdraw(Window *w)
{
	Graphic *g;
	Rectangle vr;
	int vw, vh;
	double fz;

	if(w == nil || w->kind != WBGraphic || w->gfx == nil || !winisvisible(w))
		return;
	g = w->gfx;
	vr = w->body.fr.r;
	vw = Dx(vr);
	vh = Dy(vr);
	if(vw <= 0 || vh <= 0)
		return;

	if(g->fit){
		fz = (double)vw / g->w;
		if((double)vh / g->h < fz)
			fz = (double)vh / g->h;
		/* True fit must be allowed below the manual-zoom floor,
		 * or oversized images silently crop at the edges with
		 * pan locked at zero.  Keep only the upper bound. */
		if(fz > 16.0)
			fz = 16.0;
		g->zoom = fz;
		g->panx = 0.0;
		g->pany = 0.0;
	}else{
		g->zoom = clampzoom(g->zoom);
		clamppan(g, vw, vh);
	}

	if(g->dirty || g->cache == nil || g->cachew != vw || g->cacheh != vh
	|| g->cachezoom != g->zoom || g->cachepanx != g->panx || g->cachepany != g->pany)
		graphicrender(g, vw, vh);

	if(g->cache != nil)
		draw(screen, vr, g->cache, nil, ZP);
}

int
graphicload(Window *w, char *path)
{
	uchar *rgba;
	int iw, ih;
	char err[256];
	Graphic *g;

	err[0] = '\0';
	rgba = sdlimg_load_rgba(path, &iw, &ih, err, sizeof err);
	if(rgba == nil){
		warning(nil, "can't load image %s: %s\n", path, err[0] ? err : "unknown error");
		return -1;
	}

	if(w->gfx != nil){
		free(w->gfx->rgba);
		freeimage(w->gfx->cache);
		g = w->gfx;
		memset(g, 0, sizeof *g);
	}else
		g = emalloc(sizeof(Graphic));

	g->rgba = rgba;
	g->w = iw;
	g->h = ih;
	g->fit = TRUE;
	g->zoom = 1.0;
	g->dirty = TRUE;

	textreset(&w->body);
	w->gfx = g;
	w->kind = WBGraphic;
	w->isdir = FALSE;
	w->isscratch = TRUE;
	w->filemenu = FALSE;
	w->dirty = FALSE;

	if(winisvisible(w))
		winresize(w, w->r, FALSE, TRUE);
	return 0;
}

void
graphicclose(Window *w)
{
	if(w == nil || w->gfx == nil)
		return;
	free(w->gfx->rgba);
	freeimage(w->gfx->cache);
	free(w->gfx);
	w->gfx = nil;
}

static void
graphiczoomat(Window *w, double newzoom, Point pt)
{
	Graphic *g;
	Rectangle vr;
	double oldzoom, dx, dy;

	g = w->gfx;
	if(g == nil)
		return;
	vr = w->body.fr.r;
	oldzoom = g->zoom;
	newzoom = clampzoom(newzoom);
	if(newzoom == oldzoom && !g->fit)
		return;
	dx = pt.x - (vr.min.x + Dx(vr) * 0.5);
	dy = pt.y - (vr.min.y + Dy(vr) * 0.5);
	g->fit = FALSE;
	if(oldzoom > 0.0){
		g->panx = dx - (dx - g->panx) * (newzoom / oldzoom);
		g->pany = dy - (dy - g->pany) * (newzoom / oldzoom);
	}
	g->zoom = newzoom;
	graphicdraw(w);
}

void
graphicmouse(Window *w, Mouse m)
{
	Graphic *g;
	Point last, start;
	int moved;

	if(w == nil || w->gfx == nil)
		return;
	g = w->gfx;

	if(m.buttons & 8){
		graphiczoomat(w, g->zoom * 1.25, m.xy);
		return;
	}
	if(m.buttons & 16){
		graphiczoomat(w, g->zoom / 1.25, m.xy);
		return;
	}
	if(m.buttons == 1){
		start = last = m.xy;
		moved = FALSE;
		while(mouse->buttons == 1){
			readmouse(mousectl);
			if(mouse->buttons != 1)
				break;
			if(!moved && (abs(mouse->xy.x - start.x) > 2 || abs(mouse->xy.y - start.y) > 2)){
				moved = TRUE;
				g->fit = FALSE;
			}
			if(moved && !eqpt(mouse->xy, last)){
				g->panx += mouse->xy.x - last.x;
				g->pany += mouse->xy.y - last.y;
				last = mouse->xy;
				graphicdraw(w);
				flushimage(display, 1);
			}
		}
		return;
	}
	if(m.buttons == 2){
		while(mouse->buttons)
			readmouse(mousectl);
		if(g->fit){
			g->fit = FALSE;
			g->zoom = 1.0;
			g->panx = 0.0;
			g->pany = 0.0;
		}else
			g->fit = TRUE;
		graphicdraw(w);
		return;
	}
}

void
graphictype(Window *w, Rune r)
{
	Graphic *g;
	Rectangle vr;
	Point mid;
	int step;

	if(w == nil || w->gfx == nil)
		return;
	g = w->gfx;
	vr = w->body.fr.r;
	mid = Pt((vr.min.x + vr.max.x) / 2, (vr.min.y + vr.max.y) / 2);
	step = 64;

	switch(r){
	case '+':
	case '=':
		graphiczoomat(w, g->zoom * 1.25, mid);
		break;
	case '-':
	case '_':
		graphiczoomat(w, g->zoom / 1.25, mid);
		break;
	case '0':
	case 'f':
	case 'F':
		g->fit = TRUE;
		graphicdraw(w);
		break;
	case '1':
		g->fit = FALSE;
		g->zoom = 1.0;
		g->panx = 0.0;
		g->pany = 0.0;
		graphicdraw(w);
		break;
	case Kleft:
	case 'h':
		g->fit = FALSE;
		g->panx += step;
		graphicdraw(w);
		break;
	case Kright:
	case 'l':
		g->fit = FALSE;
		g->panx -= step;
		graphicdraw(w);
		break;
	case Kup:
	case 'k':
		g->fit = FALSE;
		g->pany += step;
		graphicdraw(w);
		break;
	case Kdown:
	case 'j':
		g->fit = FALSE;
		g->pany -= step;
		graphicdraw(w);
		break;
	case Kpgup:
		g->fit = FALSE;
		g->pany += max(step, 3 * Dy(vr) / 4);
		graphicdraw(w);
		break;
	case Kpgdown:
		g->fit = FALSE;
		g->pany -= max(step, 3 * Dy(vr) / 4);
		graphicdraw(w);
		break;
	}
}

/*
 * Tag commands:
 *   flag1 == 0: Fit
 *   flag1 == 1: Actual
 *   flag1 == 2: Zoom+
 *   flag1 == 3: Zoom-
 *   flag1 == 4: Zoom [percent | + | -]
 */
void
graphiccmd(Text *et, Text *_0, Text *argt, int flag1, int _2, Rune *arg, int narg)
{
	Window *w;
	Graphic *g;
	Rectangle vr;
	Point mid;
	Rune *r, *a;
	int n, na;
	char *s;
	double pct;

	USED(_0);
	USED(_2);

	w = (et != nil && et->w != nil) ? et->w : activewin;
	if(w == nil || w->kind != WBGraphic || w->gfx == nil)
		return;
	g = w->gfx;
	vr = w->body.fr.r;
	mid = Pt((vr.min.x + vr.max.x) / 2, (vr.min.y + vr.max.y) / 2);

	switch(flag1){
	case 0: /* Fit */
		g->fit = TRUE;
		graphicdraw(w);
		break;
	case 1: /* Actual */
		g->fit = FALSE;
		g->zoom = 1.0;
		g->panx = 0.0;
		g->pany = 0.0;
		graphicdraw(w);
		break;
	case 2: /* Zoom+ */
		graphiczoomat(w, g->zoom * 1.25, mid);
		break;
	case 3: /* Zoom- */
		graphiczoomat(w, g->zoom / 1.25, mid);
		break;
	case 4: /* Zoom [arg] */
		s = nil;
		getarg(argt, FALSE, FALSE, &r, &n);
		if(r != nil && n > 0)
			s = runetobyte(r, n);
		else if(narg > 0){
			/* Strip leading blanks so a selection like " 150"
			 * still parses; findbl returns arg untouched when
			 * the first rune is a blank. */
			while(narg > 0 && (arg[0]==' ' || arg[0]=='\t' || arg[0]=='\n')){
				arg++;
				narg--;
			}
			a = findbl(arg, narg, &na);
			if(a != arg)
				s = runetobyte(arg, narg - na);
		}
		free(r);
		if(s == nil || s[0] == '\0'){
			warning(nil, "%.*S: %dx%d %d%%\n",
				w->body.file->nname, w->body.file->name,
				g->w, g->h, (int)(g->zoom * 100.0 + 0.5));
			free(s);
			return;
		}
		if(s[0] == '+')
			graphiczoomat(w, g->zoom * 1.25, mid);
		else if(s[0] == '-')
			graphiczoomat(w, g->zoom / 1.25, mid);
		else{
			pct = atof(s);
			if(pct > 0.0)
				graphiczoomat(w, pct / 100.0, mid);
		}
		free(s);
		break;
	}
}
