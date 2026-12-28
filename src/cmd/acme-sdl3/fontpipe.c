/*
 * Embedded fontsrv: replaces fork/exec of fontsrv with in-process
 * FreeType/fontconfig font rendering.
 *
 * Provides _fontpipe() that generates font data via a pipe,
 * using fontsrv's x11.c rendering engine linked directly.
 */

#include <u.h>

#include <fontconfig/fontconfig.h>

#include <libc.h>
#include <draw.h>
#include <thread.h>
#include <memdraw.h>
#include "../fontsrv/a.h"
#ifdef HAVE_HARFBUZZ
#include <hbshape.h>
#endif

/* These are declared extern in a.h but defined in fontsrv/main.c
 * which we don't compile. Define them here. */
XFont *xfont;
int nxfont;

static int fontsrv_ready;
static QLock fontsrv_lk;

int fontcmp(const void*, const void*);

static void
fontsrv_init(void)
{
	int i, out;

	qlock(&fontsrv_lk);
	if(!fontsrv_ready){
		loadfonts();
		if(nxfont > 0 && xfont != nil)
			qsort(xfont, nxfont, sizeof xfont[0], fontcmp);
		out = 0;
		for(i = 0; i < nxfont; i++){
			if(out > 0 && strcmp(xfont[out-1].name, xfont[i].name) == 0){
				free(xfont[i].name);
				free(xfont[i].fontfile);
				xfont_free_charset(&xfont[i]);
				continue;
			}
			if(out != i)
				xfont[out] = xfont[i];
			out++;
		}
		nxfont = out;
		fontsrv_ready = 1;
	}
	qunlock(&fontsrv_lk);
}

int
fontcmp(const void *va, const void *vb)
{
	XFont *a, *b;
	int c;

	a = (XFont*)va;
	b = (XFont*)vb;
	c = strcmp(a->name, b->name);
	if(c != 0)
		return c;
	if(a->rank != b->rank)
		return b->rank - a->rank;
	return a->index - b->index;
}

typedef struct FontSpec FontSpec;
struct FontSpec
{
	char     name[256];
	int      scale;
	int      size;
	int      antialias;
	int      issubfont;
	int      range;
	FontMods mods;
};

static int
validtag4(const char *s)
{
	int i;
	uchar c;

	for(i = 0; i < 4; i++){
		c = (uchar)s[i];
		if(c < 0x21 || c > 0x7E || c == ',' || c == ':' || c == '/' || c == '=')
			return 0;
	}
	return 1;
}

static u32int
packtag4(const char *s)
{
	return ((u32int)(uchar)s[0] << 24) |
	       ((u32int)(uchar)s[1] << 16) |
	       ((u32int)(uchar)s[2] << 8)  |
	       (u32int)(uchar)s[3];
}

static void
putmod(FontMods *mods, FontMod m)
{
	int i;

	/* Later tokens override earlier tokens for the same tag */
	for(i = 0; i < mods->nmod; i++){
		if(mods->mod[i].tag == m.tag){
			mods->mod[i] = m;
			return;
		}
	}
	if(mods->nmod < MaxFontMods)
		mods->mod[mods->nmod++] = m;
	else
		fprint(2, "fontpipe: modifier limit %d reached; dropping tag %c%c%c%c\n",
			MaxFontMods,
			(m.tag>>24)&0xff, (m.tag>>16)&0xff, (m.tag>>8)&0xff, m.tag&0xff);
}

static void
delmod(FontMods *mods, u32int tag)
{
	int i;

	for(i = 0; i < mods->nmod; i++){
		if(mods->mod[i].tag == tag){
			memmove(&mods->mod[i], &mods->mod[i+1],
				(mods->nmod - i - 1) * sizeof(mods->mod[0]));
			mods->nmod--;
			return;
		}
	}
}

/*
 * Parse one Option A modifier token: +tag, -tag, tag=val, or (if allow_del) tag=.
 * Sets *isdel=1 when tag= is parsed.
 */
static int
parsetoken(const char *p, int toklen, FontMod *m, int *isdel, const char *ctx)
{
	char numbuf[64], *endp;
	const char *vstr;
	int vlen, i, isf;
	double val;

	memset(m, 0, sizeof *m);
	if(isdel != nil)
		*isdel = 0;

	if(toklen <= 0){
		werrstr("empty modifier in '%s'", ctx);
		return -1;
	}
	if(p[0] == '+' || p[0] == '-'){
		if(toklen != 5 || !validtag4(p + 1)){
			werrstr("bad feature modifier '%.*s' in '%s': expected +tag or -tag",
				toklen, p, ctx);
			return -1;
		}
		m->tag = packtag4(p + 1);
		m->val = (p[0] == '+') ? 1.0 : 0.0;
		m->kind = FontModFeat;
		m->isfloat = 0;
		return 0;
	}
	if(toklen == 5 && p[4] == '=' && validtag4(p) && isdel != nil){
		m->tag = packtag4(p);
		*isdel = 1;
		return 0;
	}
	if(toklen >= 6 && p[4] == '=' && validtag4(p)){
		vstr = p + 5;
		vlen = toklen - 5;
		if(vlen <= 0 || vlen >= (int)sizeof(numbuf) ||
		   vstr[0] == ' ' || vstr[0] == '\t'){
			werrstr("bad value in modifier '%.*s' in '%s'", toklen, p, ctx);
			return -1;
		}
		/* Locale-independent: strtod obeys LC_NUMERIC ('wght=450,5'
		 * parsed as 450 under , locales and 450.5 failed).  Manual
		 * scan handles '.' only, C99-hex forms rejected. */
		{
			int dots = 0, exp = 0, idig = 0;

			for(i = 0; i < vlen; i++){
				char c2 = vstr[i];

				if(c2 >= '0' && c2 <= '9')
					idig++;
				else if(c2 == '.')
					dots++;
				else if(c2 == 'e' || c2 == 'E'){
					exp++;
					if(exp > 1 || idig == 0 || i + 1 >= vlen)
						break;
					if(vstr[i+1] == '+' || vstr[i+1] == '-')
						i++;
				}else
					break;
			}
			if(i != vlen || dots > 1 || idig == 0){
				werrstr("bad numeric value in modifier '%.*s' in '%s'",
					toklen, p, ctx);
				return -1;
			}
			/* ASCII '.' normalized copy for strtod */
			for(i = 0; i < vlen; i++)
				numbuf[i] = vstr[i] == ',' ? '.' : vstr[i];
			numbuf[vlen] = '\0';
		}
		(void)0;
		val = strtod(numbuf, &endp);
		/* Reject partial parses, NaN, and Inf without needing <math.h> */
		if(endp != numbuf + vlen || !(val == val) || (val - val != 0.0)){
			werrstr("bad numeric value in modifier '%.*s' in '%s'", toklen, p, ctx);
			return -1;
		}
	isf = 0;
	for(i = 0; i < vlen; i++){
		if(numbuf[i] == '.' || numbuf[i] == 'e' || numbuf[i] == 'E' || numbuf[i] == '-')
			isf = 1;
	}
		m->tag = packtag4(p);
		m->val = val;
		m->kind = FontModAssign;
		m->isfloat = (uchar)isf;
		return 0;
	}

	werrstr("bad font modifier '%.*s' in '%s': expected +tag, -tag, or tag=val",
		toklen, p, ctx);
	return -1;
}

static int
parsemods(const char *s, FontMods *mods, const char *fullpath)
{
	const char *p, *comma, *tokend;
	int toklen;
	FontMod m;

	mods->nmod = 0;
	if(*s == '\0')
		return 0;
	if(*s != ':'){
		werrstr("bad size modifier '%s' in font path '%s': expected colon-separated tags, e.g. 13a:wght=450:+calt",
			s, fullpath);
		return -1;
	}

	p = s;
	while(*p == ':'){
		p++;
		comma = strchr(p, ':');
		tokend = comma ? comma : p + strlen(p);
		toklen = (int)(tokend - p);
		if(parsetoken(p, toklen, &m, nil, fullpath) < 0)
			return -1;
		putmod(mods, m);
		p = tokend;
	}
	return 0;
}

static int
parsefontspec(const char *path, FontSpec *out)
{
	const char *p, *q, *s1, *s2;
	char sizebuf[512];
	char *endp;
	int nlen, slen, sz;

	memset(out, 0, sizeof *out);
	out->scale = 1;
	if(path == nil)
		return -1;

	p = path;
	if(strncmp(p, "/mnt/font/", 10) == 0)
		p += 10;
	q = p;
	while('0' <= *q && *q <= '9')
		q++;
	if(q > p && *q == '*'){
		char sbuf[16];
		int sl = (int)(q - p), sc2;

		if(sl > 0 && sl < (int)sizeof(sbuf)){
			char *send;

			memmove(sbuf, p, sl);
			sbuf[sl] = '\0';
			sc2 = (int)strtol(sbuf, &send, 10);
			out->scale = (sc2 >= 1 && sc2 <= 64) ? sc2 : 1;
		}else
			out->scale = 1;
		p = q + 1;
	}

	s1 = strchr(p, '/');
	if(s1 == nil){
		werrstr("bad font path '%s': expected Name/Size/font, e.g. DejaVuSansMono/13a/font", path);
		return -1;
	}
	nlen = (int)(s1 - p);
	if(nlen <= 0 || nlen >= (int)sizeof(out->name)){
		werrstr("bad font name in '%s'", path);
		return -1;
	}
	memmove(out->name, p, nlen);
	out->name[nlen] = '\0';

	s2 = strchr(s1 + 1, '/');
	if(s2 == nil){
		werrstr("bad font path '%s': expected Name/Size/font, e.g. DejaVuSansMono/13a/font", path);
		return -1;
	}
	slen = (int)(s2 - (s1 + 1));
	if(slen <= 0 || slen >= (int)sizeof(sizebuf)){
		werrstr("bad size segment in '%s'", path);
		return -1;
	}
	memmove(sizebuf, s1 + 1, slen);
	sizebuf[slen] = '\0';

	if(sizebuf[0] < '0' || sizebuf[0] > '9'){
		werrstr("bad size '%s' in font path '%s': expected points, e.g. 13 or 13a (antialiased)",
			sizebuf, path);
		return -1;
	}
	sz = (int)strtol(sizebuf, &endp, 10);
	if(sz <= 0 || sz > 4096 || endp == sizebuf){	/* bound vs packinfo 8-bit wrap */
		werrstr("bad size '%s' in font path '%s': expected points, e.g. 13 or 13a (antialiased)",
			sizebuf, path);
		return -1;
	}
	out->size = sz;
	if(*endp == 'a'){
		out->antialias = 1;
		endp++;
	}
	if(parsemods(endp, &out->mods, path) < 0)
		return -1;

	q = s2 + 1;
	if(strcmp(q, "font") == 0){
		out->issubfont = 0;
		out->range = 0;
	}else if(q[0] == 'x' && strlen(q) > 7 && strcmp(q + 7, ".bit") == 0){
		/* STRICT hex: exactly 6 hex digits, no sign, no 0x, no
		 * whitespace (strtoul happily accepted "+/-/0x/leading ws"
		 * and fabricated ranges like -1 from "x-00100.bit"). */
		int k2, bad = 0;
		uvlong uv = 0;

		if(strlen(q) != 6 + 1 + 4){	/* 'x' + 6 hex + ".bit" */
			bad = 1;
		}else{
			for(k2 = 1; k2 <= 6; k2++){
				int hc = q[k2];

				if(hc >= '0' && hc <= '9')
					uv = uv*16 + (hc - '0');
				else if(hc >= 'a' && hc <= 'f')
					uv = uv*16 + (hc - 'a' + 10);
				else if(hc >= 'A' && hc <= 'F')
					uv = uv*16 + (hc - 'A' + 10);
				else{
					bad = 1;
					break;
				}
			}
		}
		if(bad || uv > 0x10FFFF || uv % SubfontSize != 0){
			werrstr("bad subfont file '%s' in font path '%s'", q, path);
			return -1;
		}
		out->range = (int)(uv / SubfontSize);
		out->issubfont = 1;
	}else{
		werrstr("bad font path '%s': last element must be 'font', e.g. DejaVuSansMono/13a/font", path);
		return -1;
	}
	return 0;
}

static int
findxfont(char *name)
{
	int i;

	for(i=0; i<nxfont; i++)
		if(strcmp(xfont[i].name, name) == 0)
			return i;
	return -1;
}

/*
 * Ask fontconfig for the installed monospace font that best matches
 * the missing font name.  Returns the name of an installed font
 * (points into xfont, do not free), or nil.
 */
static QLock fclk;	/* fontconfig serialization (distinct from fontsrv_lk) */
static void fontconfig_init_once_locked(void);

static char*
matchmono(char *missing)
{
	FcPattern *pat, *match;
	FcResult res;
	FcChar8 *ps;
	char *name;
	int i;

	name = nil;
	qlock(&fclk);
	fontconfig_init_once_locked();
	pat = FcPatternCreate();
	if(pat == nil){
		qunlock(&fclk);
		return nil;
	}
	if(missing != nil && missing[0] != '\0')
		FcPatternAddString(pat, FC_FAMILY, (FcChar8*)missing);
	FcPatternAddString(pat, FC_FAMILY, (FcChar8*)"monospace");
	FcPatternAddInteger(pat, FC_SPACING, FC_MONO);
	FcConfigSubstitute(0, pat, FcMatchPattern);
	FcDefaultSubstitute(pat);
	match = FcFontMatch(0, pat, &res);
	FcPatternDestroy(pat);
	if(match != nil){
		if(FcPatternGetString(match, FC_POSTSCRIPT_NAME, 0, &ps) == FcResultMatch){
			i = findxfont((char*)ps);
			if(i >= 0)
				name = xfont[i].name;
		}
		FcPatternDestroy(match);
	}
	qunlock(&fclk);
	if(name == nil){
		for(i=0; i<nxfont; i++)
			if(cistrstr(xfont[i].name, "mono") != nil){
				name = xfont[i].name;
				break;
			}
	}
	return name;
}

void
fontsrv_listfonts(void)
{
	int i;

	fontsrv_init();
	for(i=0; i<nxfont; i++)
		print("%s\n", xfont[i].name);
}

static int
parsesizetok(const char *p, int len, int *szp, int *aap)
{
	char buf[32], *endp;
	long sz;

	if(len <= 0 || len >= (int)sizeof(buf) || p[0] < '0' || p[0] > '9')
		return 0;
	memmove(buf, p, len);
	buf[len] = '\0';
	sz = strtol(buf, &endp, 10);
	if(sz <= 0 || sz > 1000)
		return 0;
	if(*endp == 'a' && endp[1] == '\0'){
		*szp = (int)sz;
		*aap = 1;
		return 1;
	}
	if(*endp == '\0'){
		*szp = (int)sz;
		*aap = 0;
		return 1;
	}
	return 0;
}

static char*
patchonefont(const char *entry, int elen, const char *args, int scale_ratio_num, int scale_ratio_den)
{
	char *ebuf;
	const char *p, *q, *prefix_end;
	FontSpec spec;
	Fmt fmt;
	int i, has_mnt, has_scale;

	ebuf = malloc(elen + 1);
	if(ebuf == nil)
		return nil;
	memmove(ebuf, entry, elen);
	ebuf[elen] = '\0';

	if(parsefontspec(ebuf, &spec) < 0){
		free(ebuf);		/* parsefontspec set a specific %r */
		return nil;
	}
	if(spec.issubfont){
		werrstr("cannot patch non-scalable font '%s'", ebuf);
		free(ebuf);
		return nil;
	}

	/* Detect prefixes so reconstructed path matches libdraw conventions */
	p = ebuf;
	has_mnt = (strncmp(p, "/mnt/font/", 10) == 0);
	if(has_mnt)
		p += 10;
	q = p;
	while('0' <= *q && *q <= '9')
		q++;
	has_scale = (q > p && *q == '*');
	prefix_end = has_scale ? q + 1 : p;
	USED(prefix_end);
	free(ebuf);

	fontsrv_init();	/* idempotent: ready-check was unsynchronized */

	/* Apply whitespace-separated patch tokens left to right */
	p = args;
	while(*p){
		const char *tok;
		int tlen, sz, aa, isdel, idx;
		FontMod m;
		char fbuf[256];

		while(*p == ' ' || *p == '\t' || *p == '\n')
			p++;
		if(*p == '\0')
			break;
		tok = p;
		while(*p && *p != ' ' && *p != '\t' && *p != '\n')
			p++;
		tlen = (int)(p - tok);

		if(tlen == 5 && strncmp(tok, "reset", 5) == 0){
			spec.mods.nmod = 0;
			continue;
		}
		if(parsesizetok(tok, tlen, &sz, &aa)){
			/* Ratio semantics: caller passes (num, den) =
			 * (this entry's N*, FIRST entry's N*); size scales
			 * by num/den.  fontpipe_patchfont's previous
			 * argument ORDER inverted this (2*FontB shrank
			 * instead of doubling). */
			if(scale_ratio_den > 0)
				sz = (sz * scale_ratio_num + scale_ratio_den/2) / scale_ratio_den;
			if(sz < 1)
				sz = 1;
			if(sz > 4096)
				sz = 4096;
			spec.size = sz;
			spec.antialias = aa;
			continue;
		}
		if(parsetoken(tok, tlen, &m, &isdel, args) == 0){
			if(isdel)
				delmod(&spec.mods, m.tag);
			else
				putmod(&spec.mods, m);
			continue;
		}
		/* Allow bare installed font name to switch family while keeping size/AA */
		if(tlen < (int)sizeof(fbuf)){
			memmove(fbuf, tok, tlen);
			fbuf[tlen] = '\0';
			idx = findxfont(fbuf);
			if(idx >= 0){
				snprint(spec.name, sizeof(spec.name), "%s", xfont[idx].name);
				spec.mods.nmod = 0;
				continue;
			}
		}
		return nil;	/* werrstr already set by parsetoken */
	}

	fmtstrinit(&fmt);
	if(has_mnt)
		fmtprint(&fmt, "/mnt/font/");
	if(has_scale)
		fmtprint(&fmt, "%d*", spec.scale);
	fmtprint(&fmt, "%s/%d%s", spec.name, spec.size, spec.antialias ? "a" : "");
	for(i = 0; i < spec.mods.nmod; i++){
		u32int tag = spec.mods.mod[i].tag;
		if(spec.mods.mod[i].kind == FontModFeat){
			fmtprint(&fmt, ":%c%c%c%c%c",
				spec.mods.mod[i].val != 0.0 ? '+' : '-',
				(tag>>24)&0xff, (tag>>16)&0xff, (tag>>8)&0xff, tag&0xff);
		}else{
			fmtprint(&fmt, ":%c%c%c%c=%g",
				(tag>>24)&0xff, (tag>>16)&0xff, (tag>>8)&0xff, tag&0xff,
				spec.mods.mod[i].val);
		}
	}
	fmtprint(&fmt, "/font");
	return fmtstrflush(&fmt);
}

char*
fontpipe_patchfont(const char *curfont, const char *args)
{
	const char *p, *comma;
	int first_scale = 0, first = 1;
	Fmt fmt;

	if(curfont == nil || args == nil)
		return nil;

	fmtstrinit(&fmt);
	p = curfont;
	while(*p){
		int elen, sc = 1;
		const char *q;
		char *one;

		comma = strchr(p, ',');
		elen = comma ? (int)(comma - p) : (int)strlen(p);

		q = p;
		if(elen > 10 && strncmp(q, "/mnt/font/", 10) == 0)
			q += 10;
		{
			const char *r = q;
			while(r < p + elen && '0' <= *r && *r <= '9')
				r++;
			if(r > q && r < p + elen && *r == '*'){
				sc = atoi((char*)q);
				if(sc < 1)
					sc = 1;
			}
		}
		if(first)
			first_scale = sc;

		one = patchonefont(p, elen, args, first ? 1 : sc, first ? 0 : first_scale);
		if(one == nil){
			free(fmtstrflush(&fmt));
			return nil;
		}
		if(!first)
			fmtprint(&fmt, ",");
		fmtprint(&fmt, "%s", one);
		free(one);
		first = 0;

		if(comma == nil)
			break;
		p = comma + 1;
	}
	return fmtstrflush(&fmt);
}

char*
fontpipe_describefont(const char *spec)
{
	char first[512];
	const char *comma;
	FontSpec fs;
	int idx, is_spec;
	char *desc, *out;

	if(spec == nil || spec[0] == '\0')
		return smprint("no font specified\n");

	fontsrv_init();

	comma = strchr(spec, ',');
	if(comma != nil){
		/* first[] sized for full up-to-512 bytes; longer commas are
		 * rare but were silently truncated mid-UTF-8 */
		int n = (int)(comma - spec);
		int lim = (int)sizeof(first) - 1;

		if(n > lim)
			n = lim;
		memmove(first, spec, n);
		first[n] = '\0';
	}else
		snprint(first, sizeof(first), "%s", spec);

	is_spec = (strchr(first, '/') != nil);
	if(is_spec){
		char why[128];

		why[0] = '\0';
		if(parsefontspec(first, &fs) < 0){
			char eb[ERRMAX];

			rerrstr(eb, sizeof eb);
			snprint(why, sizeof why, "  (not a scalable font spec: %s)\n", eb);
			return smprint("current: %s\n%s", spec, why);
		}
		idx = findxfont(fs.name);
	}else{
		idx = findxfont(first);
	}

	if(idx < 0)
		return smprint("font '%s' is not installed ('acme --fonts' lists all)\n",
			is_spec ? fs.name : first);

#ifdef HAVE_HARFBUZZ
	desc = hb_describe_font(xfont[idx].fontfile, xfont[idx].index, xfont[idx].name);
#else
	desc = smprint("%s (%s)\n  (built without HarfBuzz; OpenType inspection unavailable)\n",
		xfont[idx].name, xfont[idx].fontfile);
#endif
	if(desc == nil)
		desc = smprint("(no OpenType description available)\n");
	if(is_spec){
		out = smprint("current: %s\n%s", spec, desc);
		free(desc);
		return out;
	}
	return desc;
}

void
fontsrv_describefont(char *name)
{
	char *desc;
	int i, shown;

	fontsrv_init();

	/* Accept either a bare font name or a full Name/Size/font spec */
	if(strchr(name, '/') == nil && findxfont(name) < 0){
		fprint(2, "acme: font '%s' is not installed\n", name);
		shown = 0;
		for(i = 0; i < nxfont; i++){
			if(cistrstr(xfont[i].name, name) != nil){
				if(shown == 0)
					fprint(2, "	matching installed fonts:\n");
				if(shown < 12)
					fprint(2, "	  %s\n", xfont[i].name);
				shown++;
			}
		}
		if(shown > 12)
			fprint(2, "	  ... (%d total matches)\n", shown);
		threadexitsall("font");
	}

	/*
	 * A FULL SPEC naming an unknown font used to print to STDOUT and
	 * exit 0.  Route failure through stderr, mirroring the bare-name
	 * path above.
	 */
	desc = fontpipe_describefont(name);
	if(desc != nil && strncmp(desc, "font '", 6) == 0){
		fprint(2, "acme: %s", desc + 0);
		free(desc);
		threadexitsall("font");
	}
	if(desc != nil){
		print("%s", desc);
		free(desc);
	}
}

/*
 * Resolve a font path before the display is opened.  A path naming
 * an existing file (a Plan 9 bitmap font) is returned unchanged.
 * Otherwise the Name/Size/font form is checked against the installed
 * fonts.  If Name is not installed: a font the user asked for
 * (command line or $font) is a fatal error with an explanation;
 * for the built-in default, the closest installed monospace font
 * is substituted with a warning.  Returns the path to use.
 */
char*
fontsrv_resolvefont(char *path, int userspecified)
{
	FontSpec spec;
	char *p, *q, *slash, *sub, *new;

	if(access(path, AEXIST) == 0)	/* a Plan 9 bitmap font file on disk */
		return path;

	if(parsefontspec(path, &spec) < 0 || spec.issubfont){
		if(!userspecified)
			return path;
		fprint(2, "acme: %r\n");
		fprint(2, "	example: -f 'DejaVuSansMono/13a/font' or 'CascadiaCode-Regular/13a:wght=450:+calt/font'\n");
		fprint(2, "	run 'acme --fonts' to list installed font names, 'acme --help' for details\n");
		threadexitsall("font");
	}

	fontsrv_init();
	if(findxfont(spec.name) >= 0)
		return path;

	/* Locate tail after Name/ so fallback substitution preserves Size+modifiers/font */
	p = path;
	if(strncmp(p, "/mnt/font/", 10) == 0)
		p += 10;
	q = p;
	while('0' <= *q && *q <= '9')
		q++;
	if(q > p && *q == '*')
		p = q + 1;
	slash = strchr(p, '/');

	sub = matchmono(spec.name);
	if(sub == nil){
		fprint(2, "acme: font '%s' is not installed and fontconfig found no monospace substitute\n", spec.name);
		threadexitsall("font");
	}

	if(userspecified){
		fprint(2, "acme: font '%s' is not installed (fontconfig has no font by that name)\n", spec.name);
		fprint(2, "	run 'acme --fonts' to list installed font names\n");
		fprint(2, "	closest installed monospace font: try -f '%s/%s'\n", sub, slash+1);
		if(strcmp(spec.name, "DejaVuSansMono") == 0)
			fprint(2, "	on Fedora, 'sudo dnf install dejavu-sans-mono-fonts' installs it\n");
		fprint(2, "	fonts are set with -f, -F or $font; run 'acme --help' for details\n");
		threadexitsall("font");
	}

	new = smprint("%.*s%s/%s", (int)(p-path), path, sub, slash+1);
	if(new == nil)
		sysfatal("out of memory");
	fprint(2, "acme: default font %s is not installed; using %s instead\n", spec.name, sub);
	if(strcmp(spec.name, "DejaVuSansMono") == 0)
		fprint(2, "	(on Fedora, 'sudo dnf install dejavu-sans-mono-fonts' restores it;\n"
			"	or choose a font with -f or $font — run 'acme --help' for details)\n");
	else
		fprint(2, "	(install it, or choose a font with -f or $font — run 'acme --help' for details)\n");
	return new;
}

void*
emalloc9p(ulong n)
{
	void *p;

	p = malloc(n);
	if(p == nil)
		sysfatal("emalloc9p: out of memory");
	memset(p, 0, n);
	return p;
}

static void
packinfo(Fontchar *fc, uchar *p, int n)
{
	int j;

	for(j=0; j<=n; j++){
		/* Field widths are 16-bit x and 8-bit metrics; a runaway
		 * merged strip (>65535 px) or giant size silently wrapped
		 * the table into garbage.  Clamp at the representable
		 * extremes instead. */
		int x = fc->x, top = fc->top, bot = fc->bottom;

		if(x < 0) x = 0;
		if(x > 0xFFFF) x = 0xFFFF;
		if(top < -128) top = -128;
		if(top > 127) top = 127;
		if(bot < -128) bot = -128;
		if(bot > 127) bot = 127;
		p[0] = x;
		p[1] = x>>8;
		p[2] = top;
		p[3] = bot;
		p[4] = fc->left;
		p[5] = fc->width;
		fc++;
		p += 6;
	}
}

typedef struct Fontarg Fontarg;
struct Fontarg
{
	int	fd;		/* write end of pipe */
	int	fontidx;
	int	size;
	int	antialias;
	int	issubfont;	/* 0 = font header, 1 = subfont bitmap */
	int	range;		/* subfont range index */
	FontMods mods;
};

static int g_fbs[512];
static int g_nfbs = -1;

static int
hasrange(XFont *f, int r)
{
	int i;

	for(i = 0; i < f->nfile; i++)
		if(f->file[i] == r)
			return 1;
	return 0;
}

static int
findxfont_fuzzy(const char *fcname)
{
	int i, j, k;
	char clean[256];

	i = findxfont((char*)fcname);
	if(i >= 0)
		return i;

	j = 0;
	for(k = 0; fcname[k] && j < (int)sizeof(clean)-1; k++){
		if(fcname[k] != ' ' && fcname[k] != '-')
			clean[j++] = fcname[k];
	}
	clean[j] = '\0';

	i = findxfont(clean);
	if(i >= 0)
		return i;

	if(j == 0)
		return -1;	/* all-space/-dash input: empty needle matches spuriously */
	for(i = 0; i < nxfont; i++){
		if(cistrstr(xfont[i].name, clean) != nil)
			return i;
	}
	return -1;
}

/* fontconfig's first call initializes its config; two threads racing
 * FcInit historically deadlocked on older builds.  Pair every public
 * entry: matchchar_idx (already called under fontsrv_lk) and matchmono
 * (which ran unlocked -- now wrapped by its callers). */
static void
fontconfig_init_once_locked(void)
{
	static int fc_init;
	static QLock lk;	/* nested vs fontsrv_lk: plain, taken first */

	if(fc_init)
		return;
	qlock(&lk);
	if(!fc_init){
		FcInit();
		fc_init = 1;
	}
	qunlock(&lk);
}

static int
matchchar_idx(uint rune)
{
	FcPattern *pat, *match;
	FcCharSet *cs;
	FcResult res;
	FcChar8 *ps, *fam;
	int i;

	i = -1;
	fontconfig_init_once_locked();
	qlock(&fclk);
	pat = FcPatternCreate();
	if(pat == nil){
		qunlock(&fclk);
		return -1;
	}
	cs = FcCharSetCreate();
	if(cs == nil){
		FcPatternDestroy(pat);
		return -1;
	}
	FcCharSetAddChar(cs, (FcChar32)rune);
	FcPatternAddCharSet(pat, FC_CHARSET, cs);
	FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
	FcConfigSubstitute(0, pat, FcMatchPattern);
	FcDefaultSubstitute(pat);
	match = FcFontMatch(0, pat, &res);
	FcCharSetDestroy(cs);
	FcPatternDestroy(pat);
	if(match != nil){
		if(FcPatternGetString(match, FC_POSTSCRIPT_NAME, 0, &ps) == FcResultMatch)
			i = findxfont_fuzzy((char*)ps);
		if(i < 0 && FcPatternGetString(match, FC_FAMILY, 0, &fam) == FcResultMatch)
			i = findxfont_fuzzy((char*)fam);
		FcPatternDestroy(match);
	}
	qunlock(&fclk);
	return i;
}

static void
addfb(int idx)
{
	int i;
	char *n;

	if(idx < 0 || idx >= nxfont || g_nfbs >= (int)nelem(g_fbs))
		return;
	n = xfont[idx].name;
	if(strchr(n, ' ') != nil || strchr(n, '\t') != nil || strchr(n, '/') != nil)
		return;
	if(cistrstr(n, "ColorEmoji") != nil)
		return;
	for(i = 0; i < g_nfbs; i++)
		if(g_fbs[i] == idx)
			return;
	g_fbs[g_nfbs++] = idx;
}

static int
isfbname(char *name)
{
	return cistrstr(name, "DejaVuSans") != nil ||
		cistrstr(name, "NotoSans") != nil ||
		cistrstr(name, "Gentium") != nil ||
		cistrstr(name, "Doulos") != nil ||
		cistrstr(name, "Charis") != nil ||
		cistrstr(name, "LiberationSans") != nil ||
		cistrstr(name, "FreeSans") != nil ||
		cistrstr(name, "CJK") != nil ||
		cistrstr(name, "SourceHan") != nil ||
		cistrstr(name, "Symbol") != nil ||
		cistrstr(name, "Unifont") != nil ||
		cistrstr(name, "WenQuanYi") != nil ||
		cistrstr(name, "WQY") != nil ||
		cistrstr(name, "IPAG") != nil ||
		cistrstr(name, "DroidSansFallback") != nil ||
		cistrstr(name, "UMing") != nil ||
		cistrstr(name, "UKai") != nil;
}

static int
isstyled(char *name)
{
	return cistrstr(name, "Bold") != nil ||
		cistrstr(name, "Italic") != nil ||
		cistrstr(name, "Oblique") != nil ||
		cistrstr(name, "Light") != nil ||
		cistrstr(name, "Thin") != nil ||
		cistrstr(name, "Black") != nil;
}

/*
 * Fallback relatedness.
 *
 * The base fallback list is a global pan-Unicode priority.  A missing
 * glyph is usually best served by a sibling of the font in use --
 * "Playpen Sans Arabic" when "Playpen Sans" lacks Arabic, the whole
 * "NotoSans*" script family when the primary is Noto Sans -- so the
 * list is walked through a per-primary permutation that floats
 * family relatives to the front.  PostScript-style names are split on
 * separators and camelCase humps; style words are noise, and the
 * generic {sans,serif,mono} words only ever contribute when shared
 * by BOTH names, so they can never alone relate "Comic Sans" to
 * "Source Sans".
 */
enum { FBMAXTOK = 16, FBTOKLEN = 28 };

static int
fbtok(char *name, char tok[][FBTOKLEN], int gen[])
{
	static char *genwords[] = { "sans", "serif", "mono", nil };
	static char *stylewords[] = {
		"regular", "bold", "italic", "oblique", "light", "thin",
		"black", "medium", "semibold", "demibold", "extrabold",
		"condensed", "narrow", "wide", "ui", nil
	};
	char buf[512];
	int i, j, n, k, l, c, istyle;

	/* normalize: separators to space, space at camelCase humps */
	j = 0;
	for(i = 0; name[i] != '\0' && j < (int)sizeof(buf)-2; i++){
		c = name[i];
		if(c == '-' || c == '_' || c == '/')
			c = ' ';
		if(c >= 'A' && c <= 'Z' && j > 0
		&& buf[j-1] >= 'a' && buf[j-1] <= 'z')
			buf[j++] = ' ';
		buf[j++] = c;
	}
	buf[j] = '\0';

	n = 0;
	i = 0;
	while(buf[i] != '\0' && n < FBMAXTOK){
		while(buf[i] == ' ')
			i++;
		if(buf[i] == '\0')
			break;
		k = i;
		while(buf[k] != '\0' && buf[k] != ' ')
			k++;
		istyle = 0;
		for(l = 0; stylewords[l] != nil; l++)
			if(strlen(stylewords[l]) == (size_t)(k-i)
			&& cistrncmp(buf+i, stylewords[l], k-i) == 0){
				istyle = 1;
				break;
			}
		if(!istyle){
			int glen;
			gen[n] = 0;
			for(l = 0; genwords[l] != nil; l++){
				glen = strlen(genwords[l]);
				if(glen == k-i && cistrncmp(buf+i, genwords[l], glen) == 0)
					gen[n] = 1;
			}
			{
				int clen = k - i;

				if(clen >= FBTOKLEN)
					clen = FBTOKLEN - 1;
				for(l = 0; l < clen; l++)
					tok[n][l] = tolower((uchar)buf[i+l]);
				tok[n][clen] = '\0';
				n++;
			}
		}
		i = k;	/* ALWAYS consume the whole token: clamping only
				 * shortened the copy, so a >=28-char token's
				 * tail is skipped instead of re-parsed as a
				 * bogus second token. */
	}
	return n;
}

static int
fbscore(char *prim, char *cand)
{
	char pt[FBMAXTOK][FBTOKLEN], ct[FBMAXTOK][FBTOKLEN];
	int pgen[FBMAXTOK], cgen[FBMAXTOK];
	int np, nc, i, j, rel, pd, mono, adj;

	if(prim == nil || cand == nil)
		return 0;
	np = fbtok(prim, pt, pgen);
	nc = fbtok(cand, ct, cgen);
	if(np == 0 || nc == 0)
		return 0;

	rel = 0;
	pd = 0;
	mono = 0;
	adj = 0;
	for(i = 0; i < np; i++){
		for(j = 0; j < nc; j++){
			if(strcmp(pt[i], ct[j]) != 0)
				continue;
			if(pgen[i] == 1 || cgen[j] == 1){
				/* generic word counts only when both sides
				 * share it: "mono" nudges mono primaries
				 * toward mono siblings, and a shared family
				 * adjective (sans/sans) breaks ties between
				 * script siblings such as NotoSansArabic
				 * vs NotoSerifArabic for a Noto Sans primary */
				if(pgen[i] == 1 && cgen[j] == 1){
					if(strcmp(pt[i], "mono") == 0)
						mono = 1;
					adj = 1;
				}
				continue;
			}
			rel++;		/* shared distinctive token */
			break;
		}
		if(pgen[i] == 0)
			pd++;
	}
	if(pd == 0)
		return 0;
	if(rel == 0)
		return mono ? 3 : 0;
	return 100 + (200*rel)/pd + (adj ? 10 : 0) + (mono ? 5 : 0);
}

/*
 * The fallback pool (g_fbs) and its per-primary permutation (g_fbperm)
 * are guarded by fontsrv_lk FOR READS TOO: fontproc() runs as a
 * separate proc per open, and two concurrent opens would otherwise
 * mutate/iterate the permutation simultaneously (wrong order,
 * duplicates, skipped fallbacks).  Readers either hold the lock or
 * COPY under it.
 */
static int g_fbperm[512];
static int g_permfor = -1;

/* Stable sort of g_fbs indices by relatedness to the primary font,
 * descending.  Equal scores keep the base (pan-Unicode) order.
 * CALLER HOLDS fontsrv_lk. */
static void
orderfallbacks(int primidx)
{
	char *pn;
	int sc[nelem(g_fbs)];
	int i, j, k, t;

	pn = "";
	if(primidx >= 0 && primidx < nxfont)
		pn = xfont[primidx].name;
	for(i = 0; i < g_nfbs; i++){
		g_fbperm[i] = i;
		sc[i] = fbscore(pn, xfont[g_fbs[i]].name);
	}
	for(i = 1; i < g_nfbs; i++){
		k = g_fbperm[i];
		t = sc[k];
		for(j = i-1; j >= 0 && sc[g_fbperm[j]] < t; j--)
			g_fbperm[j+1] = g_fbperm[j];
		g_fbperm[j+1] = k;
	}
	g_permfor = primidx;
}



static void
initfallbacks(int primidx)
{
	int i, j;
	static const uint probes[] = {
		0x00C0, 0x0255, 0x0288, 0x0361, 0x0391, 0x0410, 0x05D0, 0x0627,
		0x0905, 0x0E01, 0x2014, 0x2190, 0x2200, 0x25A0, 0x2605, 0x2713,
		0x3042, 0x4E2D, 0xAC00, 0x1F600
	};

	qlock(&fontsrv_lk);
	if(g_nfbs < 0){
		g_nfbs = 0;
		for(i = 0; i < (int)(sizeof(probes)/sizeof(probes[0])); i++)
			addfb(matchchar_idx(probes[i]));
		for(j = 0; j < nxfont; j++)
			if(!isstyled(xfont[j].name) && (
			   strcmp(xfont[j].name, "NotoSans-Regular") == 0 ||
			   strcmp(xfont[j].name, "NotoSerif-Regular") == 0 ||
			   cistrstr(xfont[j].name, "DejaVuSans") != nil ||
			   cistrstr(xfont[j].name, "Gentium") != nil ||
			   cistrstr(xfont[j].name, "Doulos") != nil ||
			   cistrstr(xfont[j].name, "Charis") != nil ||
			   cistrstr(xfont[j].name, "LiberationSans") != nil ||
			   cistrstr(xfont[j].name, "FreeSans") != nil))
				addfb(j);
		for(j = 0; j < nxfont; j++)
			if(isfbname(xfont[j].name) && !isstyled(xfont[j].name))
				addfb(j);
		for(j = 0; j < nxfont; j++)
			if(isfbname(xfont[j].name))
				addfb(j);
	}
	/*
	 * Family relatives of the primary: ANY newly-seen primary extends
	 * the pool with its script siblings ("Playpen Sans" pulls in
	 * "Playpen Sans Arabic"; "NotoSans" pulls the Noto families).
	 * The old one-shot (g_nfbs < 0) gate meant only the first font
	 * ever opened contributed relatives.  addfb() de-duplicates, so
	 * re-running for an already-covered primary is cheap.  Holds the
	 * lock (initfallbacks contract).
	 */
	if(primidx >= 0 && primidx < nxfont){
		char *pn = xfont[primidx].name;

		for(j = 0; j < nxfont; j++)
			if(j != primidx && fbscore(pn, xfont[j].name) >= 100)
				addfb(j);
	}
	/*
	 * Sticky primary: the FIRST font that seeds the permutation owns
	 * it.  Opening a fallback SUBFONT (fb->name/size/xXXX.bit) later
	 * passes the fallback's index as primidx; re-permuting for it
	 * would scramble the primary's carefully ordered fallback chain
	 * for everyone.  Only an explicit reset (g_permfor == -1) or a
	 * genuinely new pool reorders.
	 */
	if(g_permfor < 0)
		orderfallbacks(primidx);
	qunlock(&fontsrv_lk);
}

static void
writefontfile(Fontarg *a)
{
	XFont *f, *fb;
	int height, ascent, i, j, r, maxr, added;
	uchar *covered;
	Fmt fmt;
	char *s, *dbg;
	int debug;
	int pool[512], pooln;

	dbg = getenv("ACME_FONT_DEBUG");
	debug = (dbg != nil && dbg[0] != '\0');
	free(dbg);

	initfallbacks(a->fontidx);

	f = &xfont[a->fontidx];

	/* Snapshot the permuted fallback pool UNDER the lock: another
	 * fontproc could reorder g_fbperm in place mid-iteration. */
	{
		int nfb;

		qlock(&fontsrv_lk);
		nfb = g_nfbs > 0 ? g_nfbs : 0;
		if(nfb > (int)nelem(pool))
			nfb = nelem(pool);
		for(i = 0; i < nfb; i++)
			pool[i] = g_fbs[g_fbperm[i]];
		qunlock(&fontsrv_lk);
		pooln = nfb;
	}
	if(debug){
		int k;

		fprint(2, "fontpipe: fallback order for %s:", f->name);
		for(k = 0; k < pooln && k < 14; k++)
			fprint(2, " %s", xfont[pool[k]].name);
		fprint(2, "\n");
	}

	qlock(&fontsrv_lk);
	load(f);
	qunlock(&fontsrv_lk);

	if(f->unit == 0 && f->loadheight == nil){
		fprint(a->fd, "font missing\n");
		return;
	}

	height = 0;
	ascent = 0;
	if(f->unit > 0){
		/* Proper round-up on INTEGER operands: the 0.99999999
		 * add ran AFTER integer division (always a no-op). */
		height = (f->height * a->size + f->unit - 1) / f->unit;
		ascent = height - ((-f->originy * a->size + f->unit - 1) / f->unit);
	}
	if(f->loadheight != nil)
		f->loadheight(f, a->size, &height, &ascent);

	maxr = (0x110000 / SubfontSize) + 1;
	covered = malloc(maxr);
	if(covered != nil)
		memset(covered, 0, maxr);

	fmtstrinit(&fmt);
	fmtprint(&fmt, "%11d %11d\n", height, ascent);
	for(i = 0; i < f->nfile; i++){
		r = f->file[i];
		if(covered != nil && r >= 0 && r < maxr)
			covered[r] = 1;
		fmtprint(&fmt, "0x%06x 0x%06x x%06x.bit\n",
			r*SubfontSize,
			((r+1)*SubfontSize) - 1,
			r*SubfontSize);
	}

	if(covered != nil){
		for(j = 0; j < pooln; j++){
			if(pool[j] == a->fontidx)
				continue;
			fb = &xfont[pool[j]];
			qlock(&fontsrv_lk);
			load(fb);
			qunlock(&fontsrv_lk);
			added = 0;
			for(i = 0; i < fb->nfile; i++){
				r = fb->file[i];
				if(r < 0 || r >= maxr || covered[r])
					continue;
				covered[r] = 1;
				added++;
				fmtprint(&fmt, "0x%06x 0x%06x %s/%d%s/x%06x.bit\n",
					r*SubfontSize,
					((r+1)*SubfontSize) - 1,
					fb->name, a->size, a->antialias ? "a" : "",
					r*SubfontSize);
			}
			if(debug && added > 0)
				fprint(2, "fontpipe: fallback %s added %d subfont ranges\n", fb->name, added);
		}
		free(covered);
	}

	s = fmtstrflush(&fmt);
	if(s != nil){
		i = strlen(s);
		if(write(a->fd, s, i) != i)
			fprint(2, "fontpipe: short font write (%d/%d): %r\n", i, i);
		free(s);
	}
}

static int
glyphmissing(Memsubfont *sf, int i)
{
	Fontchar *fc;

	fc = &sf->info[i];
	return fc->width == 0 && sf->info[i+1].x == fc->x;
}

static int
runefillable(uint r)
{
	if(r < 0x20)
		return 0;
	if(r >= 0x7F && r <= 0x9F)
		return 0;
	if(r >= 0xD800 && r <= 0xDFFF)
		return 0;
	return 1;
}

static void
mergefallbacks(Fontarg *a, Memsubfont *sf, int debug)
{
	Memsubfont **src, *loaded[16], *fb_sf, *s;
	Memimage *out;
	Fontchar *outinfo, *fc;
	XFont *fb;
	int i, j, lo, hi, nmissing, nloaded, used, filled;
	int totalw, height, curx, gw, dy, sr_y0, sr_y1, dt, db, bsize;

	lo = a->range * SubfontSize;
	hi = ((a->range + 1) * SubfontSize) - 1;

	nmissing = 0;
	for(i = 0; i < sf->n; i++){
		if(runefillable(lo + i) && glyphmissing(sf, i))
			nmissing++;
	}
	if(nmissing == 0)
		return;

	initfallbacks(a->fontidx);

	/* Snapshot the permuted pool under the lock (same race as
	 * writefontfile). */
	{
		int pool[512], pooln, k;

		qlock(&fontsrv_lk);
		pooln = g_nfbs > 0 ? g_nfbs : 0;
		if(pooln > (int)nelem(pool))
			pooln = nelem(pool);
		for(k = 0; k < pooln; k++)
			pool[k] = g_fbs[g_fbperm[k]];
		qunlock(&fontsrv_lk);

	src = malloc(sf->n * sizeof(Memsubfont*));
	if(src == nil)
		return;
	for(i = 0; i < sf->n; i++)
		src[i] = sf;

	nloaded = 0;
	filled = 0;
	for(j = 0; j < pooln && nmissing > 0 && nloaded < (int)nelem(loaded); j++){
		if(pool[j] == a->fontidx)
			continue;
		fb = &xfont[pool[j]];
		qlock(&fontsrv_lk);
		load(fb);
		if(!hasrange(fb, a->range)){
			qunlock(&fontsrv_lk);
			continue;
		}
		fb_sf = mksubfont(fb, fb->name, lo, hi, a->size, a->antialias);
		qunlock(&fontsrv_lk);

		if(fb_sf == nil || fb_sf->bits == nil || sf->bits == nil)
			continue;
		if(fb_sf->n != sf->n || fb_sf->bits->chan != sf->bits->chan){
			freememimage(fb_sf->bits);
			free(fb_sf->info);
			free(fb_sf);
			continue;
		}

		used = 0;
		for(i = 0; i < sf->n; i++){
			if(src[i] == sf && runefillable(lo + i) && glyphmissing(sf, i) && !glyphmissing(fb_sf, i)){
				src[i] = fb_sf;
				used = 1;
				filled++;
				nmissing--;
			}
		}
		if(used)
			loaded[nloaded++] = fb_sf;
		else{
			freememimage(fb_sf->bits);
			free(fb_sf->info);
			free(fb_sf);
		}
	}
	}

	if(nloaded > 0){
		totalw = 0;
		for(i = 0; i < sf->n; i++)
			totalw += src[i]->info[i+1].x - src[i]->info[i].x;
		if(totalw < 1)
			totalw = 1;
		if(a->antialias)
			totalw += -totalw & 3;
		else
			totalw += -totalw & 31;
		height = sf->height;

		out = allocmemimage(Rect(0, 0, totalw, height), sf->bits->chan);
		outinfo = malloc((sf->n + 1) * sizeof(Fontchar));
		if(out != nil && outinfo != nil){
			bsize = bytesperline(out->r, chantodepth(out->chan)) * Dy(out->r);
			memset(byteaddr(out, out->r.min), 0, bsize);

			curx = 0;
			for(i = 0; i < sf->n; i++){
				s = src[i];
				fc = &s->info[i];
				gw = s->info[i+1].x - fc->x;
				outinfo[i].x = curx;
				outinfo[i].left = fc->left;
				outinfo[i].width = fc->width;
				if(gw > 0 && fc->bottom > fc->top){
					dy = (s == sf) ? 0 : (sf->ascent - s->ascent);
					sr_y0 = fc->top;
					sr_y1 = fc->bottom;
					dt = sr_y0 + dy;
					db = sr_y1 + dy;
					if(dt < 0){
						sr_y0 += -dt;
						dt = 0;
					}
					if(db > height){
						sr_y1 -= (db - height);
						db = height;
					}
					if(db > dt && sr_y1 > sr_y0){
						memimagedraw(out, Rect(curx, dt, curx + gw, db),
							s->bits, Pt(s->bits->r.min.x + fc->x, s->bits->r.min.y + sr_y0),
							nil, ZP, S);
						outinfo[i].top = dt;
						outinfo[i].bottom = db;
					}else{
						outinfo[i].top = 0;
						outinfo[i].bottom = 0;
					}
				}else{
					outinfo[i].top = 0;
					outinfo[i].bottom = 0;
				}
				curx += gw;
			}
			outinfo[sf->n].x = curx;
			outinfo[sf->n].top = 0;
			outinfo[sf->n].bottom = 0;
			outinfo[sf->n].left = 0;
			outinfo[sf->n].width = 0;

			freememimage(sf->bits);
			free(sf->info);
			sf->bits = out;
			sf->info = outinfo;

			if(debug)
				fprint(2, "fontpipe: range 0x%06x filled %d missing glyphs from %d fallback font(s)\n",
					lo, filled, nloaded);
		}else{
			if(out != nil)
				freememimage(out);
			free(outinfo);
		}
	}

	for(i = 0; i < nloaded; i++){
		freememimage(loaded[i]->bits);
		free(loaded[i]->info);
		free(loaded[i]);
	}
	free(src);
}

static void
writesubfontfile(Fontarg *a)
{
	XFont *f;
	Memsubfont *sf;
	Memimage *m;
	int size, debug;
	uchar *info;
	char hdr[5*12+1], shdr[3*12+1], *dbg;

	dbg = getenv("ACME_FONT_DEBUG");
	debug = (dbg != nil && dbg[0] != '\0');
	free(dbg);

	f = &xfont[a->fontidx];
	qlock(&fontsrv_lk);
	load(f);
	sf = mksubfont_mods(f, f->name, a->range*SubfontSize,
		((a->range+1)*SubfontSize)-1, a->size, a->antialias, &a->mods);
	qunlock(&fontsrv_lk);

	if(sf == nil)
		return;

	mergefallbacks(a, sf, debug);

	m = sf->bits;
	if(m == nil || sf->info == nil){
		freememimage(sf->bits);
		free(sf->info);
		free(sf);
		return;
	}

	/* image header: channel descriptor matches the AA flavor of the
	 * generated image (k8 antialiased, k1 bitplane) */
	snprint(hdr, sizeof hdr, "%11s %11d %11d %11d %11d ",
		a->antialias ? "k8" : "k1",
		m->r.min.x, m->r.min.y, m->r.max.x, m->r.max.y);
	if(write(a->fd, hdr, 5*12) != 5*12)
		fprint(2, "fontpipe: short subfont hdr write\n");

	/* write raw pixel data */
	size = bytesperline(m->r, chantodepth(m->chan)) * Dy(m->r);
	if(write(a->fd, byteaddr(m, m->r.min), size) != size)
		fprint(2, "fontpipe: short subfont pixel write\n");

	/* write subfont info */
	snprint(shdr, sizeof shdr, "%11d %11d %11d ", sf->n, sf->height, sf->ascent);
	if(write(a->fd, shdr, 3*12) != 3*12)
		fprint(2, "fontpipe: short subfont shdr write\n");

	info = malloc(6*(sf->n+1));
	if(info != nil){
		packinfo(sf->info, info, sf->n);
		if(write(a->fd, info, 6*(sf->n+1)) != 6*(sf->n+1))
			fprint(2, "fontpipe: short subfont info write\n");
		free(info);
	}else
		fprint(2, "fontpipe: out of memory; subfont info table omitted\n");
	freememimage(sf->bits);
	free(sf->info);
	free(sf);
}

static void
fontproc(void *v)
{
	Fontarg *a;

	a = v;
	if(a->issubfont)
		writesubfontfile(a);
	else
		writefontfile(a);
	close(a->fd);
	free(a);
}

#ifdef HAVE_HARFBUZZ
/*
 * Resolve a Font->name ("Brill-Roman/12a/font" or
 * "CascadiaCode-Regular/13a:wght=450:+calt/font") to its xfont index,
 * pixel size, antialias flag, and modifier list. Returns -1 for
 * bitmap/non-FT fonts.
 */
int
fontpipe_lookup_mods(const char *fontname, int *pxsize, int *antialias,
                     u32int *tags, double *vals, uchar *kinds, uchar *isfloat,
                     int maxmods, int *nmods)
{
	FontSpec spec;
	int i, n;

	if(nmods != nil)
		*nmods = 0;
	fontsrv_init();	/* idempotent: ready-check was unsynchronized */
	if(parsefontspec(fontname, &spec) < 0)
		return -1;
	i = findxfont(spec.name);
	if(i < 0)
		return -1;

	if(pxsize != nil)
		*pxsize = spec.size;
	if(antialias != nil)
		*antialias = spec.antialias;
	if(nmods != nil && tags != nil && vals != nil && kinds != nil && isfloat != nil
	&& maxmods > 0){
		n = spec.mods.nmod;
		if(n > maxmods)
			n = maxmods;
		for(int j = 0; j < n; j++){
			tags[j]    = spec.mods.mod[j].tag;
			vals[j]    = spec.mods.mod[j].val;
			kinds[j]   = spec.mods.mod[j].kind;
			isfloat[j] = spec.mods.mod[j].isfloat;
		}
		*nmods = n;
	}
	return i;
}

int
fontpipe_lookup(const char *fontname, int *pxsize, int *antialias)
{
	return fontpipe_lookup_mods(fontname, pxsize, antialias, nil, nil, nil, nil, 0, nil);
}

const char*
fontpipe_filepath(int xidx, int *face_index)
{
	if(xidx < 0 || xidx >= nxfont)
		return nil;
	if(face_index)
		*face_index = xfont[xidx].index; /* 0 if single-face font */
	return xfont[xidx].fontfile;
}

int
fontpipe_fallbacks(int *out, int maxout)
{
	int n;

	qlock(&fontsrv_lk);			/* pool populated concurrently */
	if(g_nfbs <= 0){
		qunlock(&fontsrv_lk);
		return 0;
	}
	n = g_nfbs < maxout ? g_nfbs : maxout;
	memmove(out, g_fbs, n * sizeof(int));
	qunlock(&fontsrv_lk);
	return n;
}

/*
 * Find the fallback font (from the fontpipe_fallbacks list) whose
 * charset covers r, using the in-RAM fontconfig charsets.  Returns
 * -1 when no fallback covers r.
 */
int
fontpipe_find_fallback(Rune r)
{
	int fbs[512], nfbs, i;

	fontsrv_init();	/* idempotent: ready-check was unsynchronized */
	initfallbacks(-1);		/* ensure the pool exists (was missing:
					* early callers got a permanent -1) */
	nfbs = fontpipe_fallbacks(fbs, nelem(fbs));
	for(i = 0; i < nfbs; i++){
		if(xfont_has_rune(&xfont[fbs[i]], r))
			return fbs[i];
	}
	return -1;
}

/*
 * Like fontpipe_find_fallback, but prefers pool members related to
 * the font primidx regardless of base order: the HarfBuzz renderer
 * asks for one missing rune at a time and never consults the
 * descriptor, so the relatedness ordering must be applied here.
 * Among related candidates the highest relatedness score wins; ties
 * fall back to base (pool) order.  When the primary relates to no
 * member that covers r, the classic base-order answer is returned.
 */
int
fontpipe_find_fallback_for(int primidx, Rune r)
{
	int i, best, bs, s;
	char *dbg;
	int debug;

	if(primidx < 0 || primidx >= nxfont)
		return fontpipe_find_fallback(r);

	initfallbacks(primidx);
	if(g_nfbs <= 0)
		return -1;

	dbg = getenv("ACME_FONT_DEBUG");
	debug = (dbg != nil && dbg[0] != '\0');
	free(dbg);

	best = -1;
	bs = 0;
	for(i = 0; i < g_nfbs; i++){
		if(g_fbs[i] == primidx)
			continue;
		if(!xfont_has_rune(&xfont[g_fbs[i]], r))
			continue;
		s = fbscore(xfont[primidx].name, xfont[g_fbs[i]].name);
		if(s > bs){
			bs = s;
			best = g_fbs[i];
		}
	}
	if(debug)
		fprint(2, "fontpipe: hb fallback for U+%04X -> %s\n",
			r, best >= 0 ? xfont[best].name : "(base order)");
	if(best >= 0)
		return best;
	return fontpipe_find_fallback(r);
}
#endif

/*
 * Parse a font path like "DejaVuSans/13a/font" or "DejaVuSans/13a/x000000.bit"
 * Returns -1 on error, fills in Fontarg fields.
 */
static int
parsefontpath(char *name, Fontarg *a)
{
	FontSpec spec;
	char *p;

	if(parsefontspec(name, &spec) < 0)
		return -1;

	a->fontidx = findxfont(spec.name);
	if(a->fontidx < 0){
		p = matchmono(spec.name);
		if(p != nil)
			werrstr("font '%s' is not installed; closest monospace font is '%s' ('acme --fonts' lists all)",
				spec.name, p);
		else
			werrstr("font '%s' is not installed ('acme --fonts' lists installed fonts)", spec.name);
		return -1;
	}

	a->size = spec.size;
	a->antialias = spec.antialias;
	a->issubfont = spec.issubfont;
	a->range = spec.range;
	a->mods = spec.mods;
	return 0;
}

int
_fontpipe(char *name)
{
	int p[2];
	Fontarg *a;
	char *orig, *dbg;
	int debug;

	if(name == nil)
		return -1;
	orig = name;
	dbg = getenv("ACME_FONT_DEBUG");
	debug = (dbg != nil && dbg[0] != '\0');
	free(dbg);

	/* strip /mnt/font/ prefix if present (backward compat) */
	if(strncmp(name, "/mnt/font/", 10) == 0)
		name += 10;

	/* If libdraw prepended PrimaryFont/Size/ to FallbackFont/Size/xXXXXXX.bit,
	 * strip PrimaryFont/Size/ -- but VERIFY the tail really is
	 * Fallback/Size/xNNNNNN.bit (4 slashes alone appear in arbitrary
	 * multi-directory paths and corrupting them broke legit opens). */
	{
		char *s1 = strchr(name, '/');
		char *s2 = s1 ? strchr(s1 + 1, '/') : nil;
		char *s3 = s2 ? strchr(s2 + 1, '/') : nil;
		char *s4 = s3 ? strchr(s3 + 1, '/') : nil;

		if(s4 != nil && s4 - (s3 + 1) == 7
		&& s4[1] == 'x' && strncmp(s4 + 8, ".bit", 4) == 0)
			name = s2 + 1;
	}

	if(debug)
		fprint(2, "fontpipe: open '%s' -> '%s'\n", orig, name);

	fontsrv_init();	/* idempotent: ready-check was unsynchronized */

	a = malloc(sizeof(Fontarg));
	if(a == nil)
		return -1;

	if(parsefontpath(name, a) < 0){
		if(debug)
			fprint(2, "fontpipe: parsefontpath failed for '%s': %r\n", name);
		free(a);
		return -1;
	}

	if(pipe(p) < 0){
		free(a);
		return -1;
	}
#if !defined(_WIN32) || defined(__CYGWIN__)
	/* Concurrent child spawns must not inherit the font pipe: a held
	 * write end delays EOF forever for the reader. */
	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	fcntl(p[1], F_SETFD, FD_CLOEXEC);
#endif

	a->fd = p[1];
	if(proccreate(fontproc, a, 256*1024) < 0){
		close(p[0]);
		close(p[1]);
		free(a);
		return -1;
	}
	return p[0];
}
