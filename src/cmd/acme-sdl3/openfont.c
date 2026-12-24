/*
 * Local copy of libdraw/openfont.c.
 * The _fontpipe() function is provided by fontpipe.c (embedded fontsrv).
 * This file must be compiled as an explicit .o to prevent the linker
 * from pulling in libdraw's openfont.o (which defines a conflicting
 * _fontpipe that fork/execs fontsrv).
 */

#include <u.h>
#include <libc.h>
#include <draw.h>

extern vlong _drawflength(int);
int _fontpipe(char*);

int
parsefontscale(char *name, char **base)
{
	char *p;
	int scale;

	p = name;
	scale = 0;
	while('0' <= *p && *p <= '9') {
		scale = scale*10 + *p - '0';
		p++;
	}
	if(*p == '*' && scale > 0)
		*base = p+1;
	else {
		*base = name;
		scale = 1;
	}
	return scale;
}

extern char _defontfile[];

Font*
openfont1(Display *d, char *name)
{
	Font *fnt;
	int fd, i, n, scale;
	char *buf, *fname, *freename;

	freename = nil;
	scale = parsefontscale(name, &fname);

	if(strcmp(fname, "*default*") == 0) {
		buf = strdup(_defontfile);
		goto build;
	}
	fd = open(fname, OREAD);
	if(fd >= 0)
		n = _drawflength(fd);
	if(fd < 0) {
		fd = _fontpipe(fname);
		n = 1024*1024;
	}
	if(fd < 0){
		free(freename);
		return 0;
	}

	buf = malloc(n+1);
	if(buf == 0){
		close(fd);
		free(freename);
		return 0;
	}
	i = readn(fd, buf, n);
	close(fd);
	if(i <= 0){
		free(buf);
		free(freename);
		return 0;
	}
	buf[i] = 0;
build:
	fnt = buildfont(d, buf, name);
	free(buf);
	free(freename);
	if(scale != 1) {
		fnt->scale = scale;
		fnt->height *= scale;
		fnt->ascent *= scale;
		fnt->width *= scale;
	}
	return fnt;
}

void
swapfont(Font *targ, Font **oldp, Font **newp)
{
	Font f, *old, *new;

	if(targ != *oldp)
		sysfatal("bad swapfont %p %p %p", targ, *oldp, *newp);

	old = *oldp;
	new = *newp;

	f.name = old->name;
	f.display = old->display;
	f.height = old->height;
	f.ascent = old->ascent;
	f.width = old->width;
	f.nsub = old->nsub;
	f.age = old->age;
	f.maxdepth = old->maxdepth;
	f.ncache = old->ncache;
	f.nsubf = old->nsubf;
	f.scale = old->scale;
	f.cache = old->cache;
	f.subf = old->subf;
	f.sub = old->sub;
	f.cacheimage = old->cacheimage;

	old->name = new->name;
	old->display = new->display;
	old->height = new->height;
	old->ascent = new->ascent;
	old->width = new->width;
	old->nsub = new->nsub;
	old->age = new->age;
	old->maxdepth = new->maxdepth;
	old->ncache = new->ncache;
	old->nsubf = new->nsubf;
	old->scale = new->scale;
	old->cache = new->cache;
	old->subf = new->subf;
	old->sub = new->sub;
	old->cacheimage = new->cacheimage;

	new->name = f.name;
	new->display = f.display;
	new->height = f.height;
	new->ascent = f.ascent;
	new->width = f.width;
	new->nsub = f.nsub;
	new->age = f.age;
	new->maxdepth = f.maxdepth;
	new->ncache = f.ncache;
	new->nsubf = f.nsubf;
	new->scale = f.scale;
	new->cache = f.cache;
	new->subf = f.subf;
	new->sub = f.sub;
	new->cacheimage = f.cacheimage;

	*oldp = new;
	*newp = old;
}

static char*
hidpiname(Font *f)
{
	char *p, *q;
	int size;

	// If font name has form x,y return y.
	p = strchr(f->namespec, ',');
	if(p != nil)
		return strdup(p+1);

	// If font name is [/mnt/font/]Name/Size/font, scale Size.
	{
		char *base;
		base = f->name;
		if(strncmp(base, "/mnt/font/", 10) == 0)
			base += 10;
		p = strchr(base, '/');
	}
	if(p != nil && *++p >= '0' && *p <= '9') {
		int dpi, nsize;

		q = p;
		size = 0;
		while('0' <= *q && *q <= '9')
			size = size*10 + *q++ - '0';
		/*
		 * Choose the pixel size proportional to the display
		 * density (queried from devdraw: 96 at 1x, 192 at 2x) so
		 * glyphs keep their intended physical size at any scale.
		 * Never shrink: environments reporting a nominal dpi
		 * without a scaled display (e.g. 100) must keep the
		 * requested size.
		 */
		nsize = size;
		dpi = (f->display != nil) ? f->display->dpi : 0;
		if(dpi >= 116){
			nsize = (int)(size * (dpi / 96.0) + 0.5);
			if(nsize < size)
				nsize = size;
		}
		/* %.*s precision counts BYTES; p-f->name is exactly the
		 * prefix length.  utfnlen would miscount for non-ASCII
		 * font names and truncate mid-UTF-8-sequence. */
		return smprint("%.*s%d%s", (int)(p - f->name), f->name, nsize, q);
	}

	// Otherwise use pixel doubling.
	return smprint("%d*%s", f->scale*2, f->name);
}

void
loadhidpi(Font *f)
{
	char *name;
	Font *fnew;

	if(f->hidpi == f)
		return;
	if(f->hidpi != nil) {
		swapfont(f, &f->lodpi, &f->hidpi);
		return;
	}

	name = hidpiname(f);
	fnew = openfont1(f->display, name);
	free(name);
	if(fnew == nil)
		return;
	f->hidpi = fnew;

	swapfont(f, &f->lodpi, &f->hidpi);
}

Font*
openfont(Display *d, char *name)
{
	Font *f;
	char *p;
	char *namespec;

	// If font name has form x,y use x for lodpi, y for hidpi.
	name = strdup(name);
	namespec = strdup(name);
	if((p = strchr(name, ',')) != nil)
		*p = '\0';

	f = openfont1(d, name);
	if(!f){
		free(name);
		free(namespec);
		return nil;
	}
	f->lodpi = f;
	free(f->namespec);
	f->namespec = namespec;

	/* add to display list for when dpi changes */
	/* d can be nil when invoked from mc. */
	if(d != nil) {
		f->ondisplaylist = 1;
		f->prev = d->lastfont;
		f->next = nil;
		if(f->prev)
			f->prev->next = f;
		else
			d->firstfont = f;
		d->lastfont = f;

		/* Pick a denser font variant when the display is denser;
		 * the density is 96 at 1x, 192 at 2x, 144 at 1.5x.  (The
		 * historical DefaultDPI*3/2 = 199 threshold sat just above
		 * a 2x display's 192, so it never fired there.) */
		if(d->dpi >= 116)
			loadhidpi(f);
	}

	free(name);

	return f;
}
