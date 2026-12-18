#include <u.h>

#include <fontconfig/fontconfig.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H

#include <libc.h>
#include <draw.h>
#include <memdraw.h>
#include "a.h"

static FcConfig    *fc;
static int         dpi = 96;

static FT_Library  lib;

void
loadfonts(void)
{
	int i;
	int e;
	FcFontSet *sysfonts;

#if defined(_WIN32)
	/*
	 * Load embedded fontconfig config programmatically so we don't
	 * need a fonts.conf file on disk next to the binary.  The
	 * per-user fonts directory is expanded here because fontconfig
	 * does not expand environment variables in <dir> elements;
	 * non-admin font installs live there.
	 */
	{
		static const char confhead[] =
			"<?xml version=\"1.0\"?>\n"
			"<!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\">\n"
			"<fontconfig>\n"
			"  <dir>C:\\Windows\\Fonts</dir>\n"
			"  <dir>WINDOWSFONTDIR</dir>\n";
		static const char conftail[] =
			"  <cachedir>LOCAL_APPDATA_FONTCONFIG_CACHE</cachedir>\n"
			"  <match target=\"pattern\">\n"
			"    <test qual=\"any\" name=\"family\"><string>mono</string></test>\n"
			"    <edit name=\"family\" mode=\"assign\" binding=\"same\"><string>Consolas</string></edit>\n"
			"  </match>\n"
			"</fontconfig>\n";
		const char *la;
		char *userdir, *conf;

		la = getenv("LOCALAPPDATA");
		userdir = NULL;
		if(la != NULL && la[0] != '\0')
			userdir = smprint("%s\\Microsoft\\Windows\\Fonts", la);
		if(userdir != NULL)
			conf = smprint("%s  <dir>%s</dir>\n%s", confhead, userdir, conftail);
		else
			conf = smprint("%s%s", confhead, conftail);
		free(userdir);
		fc = FcConfigCreate();
		if(fc == NULL || conf == NULL
		  || !FcConfigParseAndLoadFromMemory(fc, (const FcChar8*)conf, FcTrue)
		  || !FcConfigBuildFonts(fc)){
			fprint(2, "fontconfig initialization failed\n");
			exits("fontconfig failed");
		}
		free(conf);
		FcConfigSetCurrent(fc);
	}
#else
	if(!FcInit() || (fc=FcInitLoadConfigAndFonts()) == NULL) {
		fprint(2, "fontconfig initialization failed\n");
		exits("fontconfig failed");
	}
#endif

	e = FT_Init_FreeType(&lib);
	if(e) {
		fprint(2, "freetype initialization failed: %d\n", e);
		exits("freetype failed");
	}

	sysfonts = FcConfigGetFonts(fc, FcSetSystem);

	xfont = emalloc9p(sysfonts->nfont*sizeof xfont[0]);
	memset(xfont, 0, sysfonts->nfont*sizeof xfont[0]);
	for(i=0; i<sysfonts->nfont; i++) {
		FcChar8 *fullname, *fontfile, *fmt;
		FcCharSet *cs;
		FcBool scalable, variable;
		int index, rank;
		FcPattern *pat = sysfonts->fonts[i];

		scalable = FcFalse;
		if(FcPatternGetBool(pat, FC_SCALABLE, 0, &scalable) != FcResultMatch || !scalable)
			continue;
		if(FcPatternGetString(pat, FC_POSTSCRIPT_NAME, 0, &fullname) != FcResultMatch ||
		   FcPatternGetString(pat, FC_FILE, 0, &fontfile) != FcResultMatch     ||
		   FcPatternGetInteger(pat, FC_INDEX, 0, &index) != FcResultMatch)
			continue;

		rank = 1;
		if(FcPatternGetString(pat, FC_FONTFORMAT, 0, &fmt) == FcResultMatch){
			if(strcmp((char*)fmt, "TrueType") == 0 || strcmp((char*)fmt, "CFF") == 0)
				rank = 4;
			else if(strcmp((char*)fmt, "Type 1") == 0)
				rank = 2;
		}
		variable = FcFalse;
		if(FcPatternGetBool(pat, FC_VARIABLE, 0, &variable) == FcResultMatch && variable)
			rank += 1;

		/*
		 * Keep the charset for O(1) in-RAM coverage checks; the
		 * copy is a refcount bump, not a deep copy.
		 */
		cs = nil;
		if(FcPatternGetCharSet(pat, FC_CHARSET, 0, &cs) == FcResultMatch && cs != nil)
			xfont[nxfont].charset = FcCharSetCopy(cs);
		else
			xfont[nxfont].charset = nil;

		xfont[nxfont].name     = strdup((char*)fullname);
		xfont[nxfont].fontfile = strdup((char*)fontfile);
		xfont[nxfont].index    = index;
		xfont[nxfont].rank     = rank;
		nxfont++;
	}
	/* Do NOT call FcFontSetDestroy(sysfonts): FcConfigGetFonts() owns it. */
}

int
xfont_has_rune(XFont *xf, Rune r)
{
	if(xf == nil || xf->charset == nil)
		return 0;
	return FcCharSetHasChar((FcCharSet*)xf->charset, (FcChar32)r) ? 1 : 0;
}

void
xfont_free_charset(XFont *xf)
{
	if(xf != nil && xf->charset != nil){
		FcCharSetDestroy((FcCharSet*)xf->charset);
		xf->charset = nil;
	}
}

void
load(XFont *f)
{
	int e;
	int i;

	FT_Face face;
	FT_ULong ft_charcode;
	FT_UInt ft_glyph_index;

	if(f->loaded)
		return;

	e = FT_New_Face(lib, f->fontfile, f->index, &face);
	if(e){
		fprint(2, "load failed for %s (%s) index:%d\n", f->name, f->fontfile, f->index);
		return;
	}
	if(!FT_IS_SCALABLE(face)) {
		fprint(2, "%s is a non scalable font, skipping\n", f->name);
		FT_Done_Face(face);
		f->loaded = 1;
		return;
	}
	f->unit = face->units_per_EM;
	f->height = (int)((face->ascender - face->descender) * 1.35);
	f->originy = face->descender * 1.35;

	for(ft_charcode=FT_Get_First_Char(face, &ft_glyph_index); ft_glyph_index != 0;
		ft_charcode=FT_Get_Next_Char(face, ft_charcode, &ft_glyph_index)) {

		int idx = ft_charcode/SubfontSize;

		if(ft_charcode > Runemax)
			break;

		if(!f->range[idx])
			f->range[idx] = 1;
	}
	FT_Done_Face(face);

	if(!f->range[0])
		f->range[0] = 1;

	for(i=0; i<nelem(f->range); i++)
		if(f->range[i])
			f->file[f->nfile++] = i;

	f->loaded = 1;
}

static int
iscombining(int r)
{
	return (r >= 0x0300 && r <= 0x036F) ||
		(r >= 0x1AB0 && r <= 0x1AFF) ||
		(r >= 0x1DC0 && r <= 0x1DFF) ||
		(r >= 0x20D0 && r <= 0x20FF) ||
		(r >= 0xFE20 && r <= 0xFE2F);
}

static FT_Fixed
quantize_coord(double dv, FT_Fixed minv, FT_Fixed maxv)
{
	double dmin, dmax;
	long q;
	FT_Fixed v;

	dmin = (double)minv / 65536.0;
	dmax = (double)maxv / 65536.0;
	if(dv < dmin)
		dv = dmin;
	if(dv > dmax)
		dv = dmax;
	/* Quantize to 1/16 design unit without shifting negative ints */
	q = (long)(dv * 16.0 + (dv >= 0.0 ? 0.5 : -0.5));
	v = (FT_Fixed)(q * 4096L);
	if(v < minv)
		v = minv;
	if(v > maxv)
		v = maxv;
	return v;
}

static void
applyaxes(FT_Face face, int face_index, int size, const FontMods *mods)
{
	FT_MM_Var *mm;
	FT_Fixed *coords;
	int i, j, has_opsz, changed;

	if(!FT_HAS_MULTIPLE_MASTERS(face))
		return;
	if(FT_Get_MM_Var(face, &mm) != 0)
		return;

	coords = malloc(mm->num_axis * sizeof(FT_Fixed));
	if(coords == nil){
		FT_Done_MM_Var(lib, mm);
		return;
	}

	/* Seed defaults or the named instance already selected by face_index */
	if(FT_Get_Var_Design_Coordinates(face, mm->num_axis, coords) != 0){
		for(i = 0; i < (int)mm->num_axis; i++)
			coords[i] = mm->axis[i].def;
	}

	has_opsz = 0;
	changed = 0;
	if(mods != nil){
		for(j = 0; j < mods->nmod; j++){
			if(mods->mod[j].kind != FontModAssign)
				continue;
			for(i = 0; i < (int)mm->num_axis; i++){
				if(mm->axis[i].tag == mods->mod[j].tag){
					coords[i] = quantize_coord(mods->mod[j].val,
						mm->axis[i].minimum, mm->axis[i].maximum);
					changed = 1;
					if(mm->axis[i].tag == FT_MAKE_TAG('o','p','s','z'))
						has_opsz = 1;
					break;
				}
			}
		}
	}

	/* Auto-bind opsz to logical point size unless pinned or using a named instance */
	if(!has_opsz && (face_index >> 16) == 0){
		for(i = 0; i < (int)mm->num_axis; i++){
			if(mm->axis[i].tag == FT_MAKE_TAG('o','p','s','z')){
				coords[i] = quantize_coord((double)size,
					mm->axis[i].minimum, mm->axis[i].maximum);
				changed = 1;
				break;
			}
		}
	}

	if(changed)
		FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords);

	free(coords);
	FT_Done_MM_Var(lib, mm);
}

Memsubfont*
mksubfont_mods(XFont *xf, char *name, int lo, int hi, int size, int antialias, const FontMods *mods)
{
	int e;
	Memimage *m, *mc, *m1;
	double pixel_size;
	int w, x, y, y0;
	int i;
	Fontchar *fc0, *fc1;
	Memsubfont *sf;
	FT_Face face;

	USED(name);

	e = FT_New_Face(lib, xf->fontfile, xf->index, &face);
	if(e){
		fprint(2, "load failed for %s (%s) index:%d\n", xf->name, xf->fontfile, xf->index);
		return nil;
	}

	e = FT_Set_Char_Size(face, 0, size<<6, dpi, dpi);
	if(e){
		fprint(2, "FT_Set_Char_Size failed\n");
		FT_Done_Face(face);
		return nil;
	}
	applyaxes(face, xf->index, size, mods);

	pixel_size = (dpi*size)/72.0;
	w = x = (int)((face->max_advance_width) * pixel_size/xf->unit + 0.99999999);
	y = (int)((face->ascender - face->descender) * pixel_size/xf->unit + 0.99999999);
	y0 = (int)(-face->descender * pixel_size/xf->unit + 0.99999999);

	m = allocmemimage(Rect(0, 0, x*(hi+1-lo)+1, y+1), antialias ? GREY8 : GREY1);
	if(m == nil) {
		FT_Done_Face(face);
		return nil;
	}
	mc = allocmemimage(Rect(0, 0, x+1, y+1), antialias ? GREY8 : GREY1);
	if(mc == nil) {
		freememimage(m);
		FT_Done_Face(face);
		return nil;
	}
	memfillcolor(m, DBlack);
	memfillcolor(mc, DBlack);
	fc1 = malloc((hi+2 - lo) * sizeof fc1[0]);
	sf = malloc(sizeof *sf);
	if(fc1 == nil || sf == nil) {
		freememimage(m);
		freememimage(mc);
		free(fc1);
		free(sf);
		FT_Done_Face(face);
		return nil;
	}
	fc0 = fc1;

	x = 0;
	for(i=lo; i<=hi; i++, fc1++) {
		int k, r, gw, bleft, copybytes;
		int advance;

		memfillcolor(mc, DBlack);

		fc1->x = x;
		fc1->top = 0;
		fc1->bottom = Dy(m->r);
		e = 1;
		k = FT_Get_Char_Index(face, i);
		if(k != 0) {
			e = FT_Load_Glyph(face, k, FT_LOAD_RENDER|FT_LOAD_NO_AUTOHINT|(antialias ? 0:FT_LOAD_TARGET_MONO));
		}
		if(e || face->glyph->advance.x < 0 || (face->glyph->advance.x == 0 && face->glyph->bitmap.width == 0)) {
			fc1->width = 0;
			fc1->left = 0;
			if(i == 0) {
				drawpjw(m, fc1, x, w, y, y - y0);
				x += fc1->width;
			}
			continue;
		}

		FT_Bitmap *bitmap = &face->glyph->bitmap;
		advance = (face->glyph->advance.x+32) >> 6;
		if(iscombining(i))
			advance = 0;
		gw = (int)bitmap->width;
		bleft = face->glyph->bitmap_left;
		if(bleft < -128)
			bleft = -128;
		if(bleft > 127)
			bleft = 127;

		if(gw > 0 && bitmap->rows > 0) {
			if(gw + 4 > Dx(mc->r)) {
				Memimage *newmc = allocmemimage(Rect(0, 0, gw + 16, y + 1), antialias ? GREY8 : GREY1);
				if(newmc != nil) {
					freememimage(mc);
					mc = newmc;
					memfillcolor(mc, DBlack);
				}
			}
			if(x + gw + 1 > Dx(m->r)) {
				Memimage *newm = allocmemimage(Rect(0, 0, x + gw + 256, y + 1), antialias ? GREY8 : GREY1);
				if(newm != nil) {
					memfillcolor(newm, DBlack);
					memimagedraw(newm, Rect(0, 0, x, y + 1), m, m->r.min, memopaque, ZP, S);
					freememimage(m);
					m = newm;
				}
			}

			uchar *base = byteaddr(mc, mc->r.min);
			int mcstride = mc->width * sizeof(u32int);
			copybytes = antialias ? gw : ((gw + 7) / 8);
			if(copybytes > bitmap->pitch)
				copybytes = bitmap->pitch;
			if(copybytes > mcstride)
				copybytes = mcstride;

			for(r=0; r < (int)bitmap->rows && r < y; r++)
				memmove(base + r*mcstride, bitmap->buffer + r*bitmap->pitch, copybytes);

			memimagedraw(m, Rect(x, 0, x + gw, y), mc,
				Pt(0, -(y - y0 - face->glyph->bitmap_top)),
				memopaque, ZP, S);
		}

		fc1->width = advance;
		fc1->left = bleft;
		x += gw;
	}
	fc1->x = x;
	FT_Done_Face(face);

	if(x == 0)
		x = 1;
	if(y == 0)
		y = 1;
	if(antialias)
		x += -x & 3;
	else
		x += -x & 31;
	m1 = allocmemimage(Rect(0, 0, x, y), antialias ? GREY8 : GREY1);
	memimagedraw(m1, m1->r, m, m->r.min, memopaque, ZP, S);
	freememimage(m);
	freememimage(mc);

	sf->name = nil;
	sf->n = hi+1 - lo;
	sf->height = Dy(m1->r);
	sf->ascent = Dy(m1->r) - y0;
	sf->info = fc0;
	sf->bits = m1;

	return sf;
}

Memsubfont*
mksubfont(XFont *xf, char *name, int lo, int hi, int size, int antialias)
{
	return mksubfont_mods(xf, name, lo, hi, size, antialias, nil);
}
