#include <u.h>
#include <libc.h>
#include <draw.h>
#include <hbshape.h>

#ifdef HAVE_HARFBUZZ
#include <stdlib.h>
#include <string.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include <hb.h>
#include <hb-ft.h>
#include <hb-ot.h>

extern int fontpipe_lookup_mods(const char *fontname, int *pxsize, int *antialias,
                                u32int *tags, double *vals, uchar *kinds, uchar *isfloat,
                                int maxmods, int *nmods);
extern const char *fontpipe_filepath(int xidx, int *face_index);
extern int fontpipe_fallbacks(int *out, int maxout);
extern int fontpipe_find_fallback(Rune r);
extern int fontpipe_find_fallback_for(int primidx, Rune r);

enum {
	HB_MOD_FEAT   = 0,
	HB_MOD_ASSIGN = 1,
	MAX_HBMODS    = 32,
	MAX_HBAXES    = 16,
	MAX_HBFACES   = 256,
	MAX_HBSTYLES  = 64,
	FB_CACHE_SIZE = 4096,	/* power of 2 */
};

typedef struct HbMod HbMod;
struct HbMod {
	u32int tag;
	double val;
	uchar  kind;
	uchar  isfloat;
};

/* --- Per-(xidx, pxsize, quantized axis coords) FT_Face + hb_font_t cache --- */
typedef struct HbFace HbFace;
struct HbFace {
	int        xidx;
	int        pxsize;
	int        face_idx;
	int        primary_h;	/* 0 for primary faces; fallbacks fit to it */
	int        naxes;
	u32int     axis_tags[MAX_HBAXES];
	FT_Fixed   axis_min[MAX_HBAXES];
	FT_Fixed   axis_max[MAX_HBAXES];
	FT_Fixed   axis_base[MAX_HBAXES];   /* defaults or named-instance coords */
	FT_Fixed   axis_coords[MAX_HBAXES]; /* active quantized coords */
	FT_Face    ft;
	hb_font_t *hb;
	const char *path;	/* font file, for diagnostics */
	ulong      last_used;
	int        valid;
};

/* --- Per-Font->name style cache (separates features from glyph-atlas HbFace) --- */
typedef struct HbStyle HbStyle;
struct HbStyle {
	char         name[512];
	HbFace      *primary;
	int          xidx;		/* primary's xfont index (fallback scoring) */
	int          pxsize;
	int          aa;
	hb_feature_t feats[MAX_HBMODS];
	int          nfeats;
	HbMod        fwd_axes[MAX_HBAXES];
	int          nfwd_axes;
	ulong        last_used;
	int          valid;
};

static FT_Library g_ftlib;
static HbFace     g_faces[MAX_HBFACES];
static int        g_nfaces;
static HbStyle    g_styles[MAX_HBSTYLES];
static ulong      g_use_clock;
static int        g_disabled = -1;

/* (Primary xfont index, rune) -> fallback xfont index (xidx -1 = no
 * fallback covers it).  The answer depends on the primary once
 * relatedness ordering is in effect, so the key includes it. */
typedef struct FbCacheEnt FbCacheEnt;
struct FbCacheEnt {
	Rune rune;
	int  prim;
	int  xidx;	/* >= 0: fallback xfont index; -1: uncovered */
	int  valid;
};

static FbCacheEnt g_fbcache[FB_CACHE_SIZE];
static ulong      g_pin_floor;

/* --- Shelf-packed GREY8 Image* atlas (zero devdraw protocol changes) --- */
#define ATLAS_W       1024
#define ATLAS_H       1024
#define GLYPH_BUCKETS 4096

typedef struct GlyphEnt GlyphEnt;
struct GlyphEnt {
	HbFace *face;
	uint    gid;
	int     aa;
	int     ax, ay;     /* position in atlas */
	int     bw, bh;     /* bitmap size */
	int     left, top;  /* FT bearings */
	int     valid;
};

static Image    *g_atlas;
static int       g_shelf_x, g_shelf_y, g_shelf_h;
static GlyphEnt  g_gcache[GLYPH_BUCKETS];

static int
hb_enabled(void)
{
	if(g_disabled < 0) {
		char *e = getenv("ACME_HARFBUZZ");
		g_disabled = (e != nil && strcmp(e, "0") == 0);
	}
	return !g_disabled;
}

void hb_flush_atlas(void);

static FT_Fixed
hb_quantize_coord(double dv, FT_Fixed minv, FT_Fixed maxv)
{
	double dmin = (double)minv / 65536.0;
	double dmax = (double)maxv / 65536.0;
	long q;
	FT_Fixed v;

	if(dv < dmin) dv = dmin;
	if(dv > dmax) dv = dmax;
	q = (long)(dv * 16.0 + (dv >= 0.0 ? 0.5 : -0.5));
	v = (FT_Fixed)(q * 4096L);
	if(v < minv) v = minv;
	if(v > maxv) v = maxv;
	return v;
}

static int
compute_target_coords(int naxes, const u32int *tags,
                      const FT_Fixed *mins, const FT_Fixed *maxs,
                      const FT_Fixed *base, int face_idx, int pxsize,
                      const HbMod *mods, int nmods, FT_Fixed *out)
{
	int i, j, has_opsz = 0, changed = 0;

	for(i = 0; i < naxes; i++)
		out[i] = base[i];

	for(j = 0; j < nmods; j++) {
		if(mods[j].kind != HB_MOD_ASSIGN)
			continue;
		for(i = 0; i < naxes; i++) {
			if(tags[i] == mods[j].tag) {
				out[i] = hb_quantize_coord(mods[j].val, mins[i], maxs[i]);
				changed = 1;
				if(tags[i] == FT_MAKE_TAG('o','p','s','z'))
					has_opsz = 1;
				break;
			}
		}
	}

	if(!has_opsz && (face_idx >> 16) == 0) {
		for(i = 0; i < naxes; i++) {
			if(tags[i] == FT_MAKE_TAG('o','p','s','z')) {
				out[i] = hb_quantize_coord((double)pxsize, mins[i], maxs[i]);
				changed = 1;
				break;
			}
		}
	}
	return changed;
}

static int
coords_equal(const FT_Fixed *a, const FT_Fixed *b, int n)
{
	int i;
	for(i = 0; i < n; i++)
		if(a[i] != b[i])
			return 0;
	return 1;
}

static HbFace*
alloc_hbface_slot(HbFace *pin)
{
	int i, victim = -1;
	ulong best = ~(ulong)0;

	if(g_nfaces < MAX_HBFACES)
		return &g_faces[g_nfaces++];

	for(i = 0; i < g_nfaces; i++) {
		if(&g_faces[i] == pin)
			continue;
		if(g_pin_floor != 0 && g_faces[i].last_used >= g_pin_floor)
			continue;
		if(g_faces[i].last_used < best) {
			best = g_faces[i].last_used;
			victim = i;
		}
	}
	if(victim < 0)
		return nil;

	/* Invalidate styles and atlas entries referencing the evicted HbFace */
	for(i = 0; i < MAX_HBSTYLES; i++)
		if(g_styles[i].valid && g_styles[i].primary == &g_faces[victim])
			g_styles[i].valid = 0;
	hb_flush_atlas();

	if(g_faces[victim].hb != nil)
		hb_font_destroy(g_faces[victim].hb);
	if(g_faces[victim].ft != nil)
		FT_Done_Face(g_faces[victim].ft);
	memset(&g_faces[victim], 0, sizeof(HbFace));
	return &g_faces[victim];
}

static HbFace*
get_hbface(int xidx, int pxsize, const HbMod *mods, int nmods, HbFace *pin, int primary_h)
{
	int i, face_idx = 0, naxes = 0, changed = 0;
	const char *path;
	HbFace *proto = nil, *hf;
	FT_Face ft;
	FT_MM_Var *mm = nil;
	FT_Fixed target[MAX_HBAXES];

	if(g_ftlib == nil && FT_Init_FreeType(&g_ftlib) != 0)
		return nil;

	/* Fast RAM-only check if we already loaded metadata for this xidx */
	for(i = 0; i < g_nfaces; i++) {
		if(g_faces[i].valid && g_faces[i].xidx == xidx) {
			proto = &g_faces[i];
			break;
		}
	}
	if(proto != nil) {
		if(proto->naxes > 0)
			compute_target_coords(proto->naxes, proto->axis_tags,
			                      proto->axis_min, proto->axis_max,
			                      proto->axis_base, proto->face_idx,
			                      pxsize, mods, nmods, target);
		for(i = 0; i < g_nfaces; i++) {
			if(g_faces[i].valid && g_faces[i].xidx == xidx &&
			   g_faces[i].pxsize == pxsize &&
			   g_faces[i].primary_h == primary_h &&
			   coords_equal(g_faces[i].axis_coords, target, proto->naxes)) {
				g_faces[i].last_used = ++g_use_clock;
				return &g_faces[i];
			}
		}
	}

	path = fontpipe_filepath(xidx, &face_idx);
	if(path == nil || FT_New_Face(g_ftlib, path, face_idx, &ft) != 0)
		return nil;

	FT_Set_Char_Size(ft, 0, (FT_F26Dot6)pxsize << 6, 96, 96);

	/*
	 * Fit oversized fallback faces to the primary's line box so tall
	 * scripts (e.g. Tamil vowel loops) sit inside the band instead of
	 * being trimmed at the edges.  Primary faces are untouched.  The
	 * rescale goes through FT_Set_Char_Size (not Set_Pixel_Sizes) to
	 * stay in the same point-size domain as the initial setup.
	 */
	if(primary_h > 0) {
		int fb_h = (int)((ft->size->metrics.ascender - ft->size->metrics.descender + 63) >> 6);
		if(fb_h > primary_h) {
			int scaled = (pxsize * primary_h) / fb_h;
			if(scaled < (pxsize * 2) / 3)
				scaled = (pxsize * 2) / 3;
			if(scaled < 6)
				scaled = 6;
			if(scaled != pxsize)
				FT_Set_Char_Size(ft, 0, (FT_F26Dot6)scaled << 6, 96, 96);
		}
	}

	hf = alloc_hbface_slot(pin);
	if(hf == nil) {
		FT_Done_Face(ft);
		return nil;
	}
	memset(hf, 0, sizeof(*hf));
	hf->xidx = xidx;
	hf->pxsize = pxsize;
	hf->face_idx = face_idx;
	hf->primary_h = primary_h;
	hf->path = path;

	if(FT_HAS_MULTIPLE_MASTERS(ft) && FT_Get_MM_Var(ft, &mm) == 0) {
		FT_Fixed *ft_coords;
		int total = (int)mm->num_axis;
		naxes = (total < MAX_HBAXES) ? total : MAX_HBAXES;
		hf->naxes = naxes;

		ft_coords = malloc(mm->num_axis * sizeof(FT_Fixed));
		if(ft_coords != nil) {
			if(FT_Get_Var_Design_Coordinates(ft, mm->num_axis, ft_coords) != 0) {
				for(i = 0; i < total; i++)
					ft_coords[i] = mm->axis[i].def;
			}
			for(i = 0; i < naxes; i++) {
				hf->axis_tags[i] = (u32int)mm->axis[i].tag;
				hf->axis_min[i]  = mm->axis[i].minimum;
				hf->axis_max[i]  = mm->axis[i].maximum;
				hf->axis_base[i] = ft_coords[i];
			}
			changed = compute_target_coords(naxes, hf->axis_tags,
			                                hf->axis_min, hf->axis_max,
			                                hf->axis_base, face_idx,
			                                pxsize, mods, nmods, hf->axis_coords);
			if(changed) {
				for(i = 0; i < naxes; i++)
					ft_coords[i] = hf->axis_coords[i];
				FT_Set_Var_Design_Coordinates(ft, mm->num_axis, ft_coords);
			}
			free(ft_coords);
		}
		FT_Done_MM_Var(g_ftlib, mm);
	}

	hf->ft = ft;
	hf->hb = hb_ft_font_create_referenced(ft);
	hb_ft_font_set_load_flags(hf->hb, FT_LOAD_DEFAULT);
	hb_ft_font_changed(hf->hb);
	hf->last_used = ++g_use_clock;
	hf->valid = 1;
	return hf;
}

static int
face_has_axis(const HbFace *hf, u32int tag)
{
	int i;
	for(i = 0; i < hf->naxes; i++)
		if(hf->axis_tags[i] == tag)
			return 1;
	return 0;
}

static int
face_has_feature(HbFace *hf, u32int tag)
{
	hb_face_t *face;
	hb_tag_t buf[128];
	uint cnt, i;

	face = hb_font_get_face(hf->hb);
	if(face == nil)
		return 1;	/* cannot tell; assume present */
	cnt = nelem(buf);
	hb_ot_layout_table_get_feature_tags(face, HB_OT_TAG_GSUB, 0, &cnt, buf);
	for(i = 0; i < cnt; i++)
		if((u32int)buf[i] == tag)
			return 1;
	cnt = nelem(buf);
	hb_ot_layout_table_get_feature_tags(face, HB_OT_TAG_GPOS, 0, &cnt, buf);
	for(i = 0; i < cnt; i++)
		if((u32int)buf[i] == tag)
			return 1;
	return 0;
}

/* One-time unknown-modifier-tag notices, keyed by (face, tag). */
enum { MAX_TAGWARNS = 64 };
static struct { int xidx; u32int tag; } g_tagwarns[MAX_TAGWARNS];
static int g_ntagwarns;

static void
hb_warn_unknown_tag(HbFace *hf, u32int tag)
{
	int i;

	for(i = 0; i < g_ntagwarns; i++)
		if(g_tagwarns[i].xidx == hf->xidx && g_tagwarns[i].tag == tag)
			return;
	if(g_ntagwarns < MAX_TAGWARNS){
		g_tagwarns[g_ntagwarns].xidx = hf->xidx;
		g_tagwarns[g_ntagwarns].tag = tag;
		g_ntagwarns++;
	}
	fprint(2, "fontpipe: %s: modifier tag %c%c%c%c matches no fvar axis, GSUB or GPOS feature\n",
		hf->path != nil ? hf->path : "(font)",
		(int)((tag>>24)&0xff), (int)((tag>>16)&0xff),
		(int)((tag>>8)&0xff), (int)(tag&0xff));
}

static int
is_std_fwd_axis(u32int tag)
{
	return tag == FT_MAKE_TAG('w','g','h','t') ||
	       tag == FT_MAKE_TAG('w','d','t','h') ||
	       tag == FT_MAKE_TAG('s','l','n','t') ||
	       tag == FT_MAKE_TAG('i','t','a','l') ||
	       tag == FT_MAKE_TAG('o','p','s','z');
}

static HbStyle*
get_hbstyle(const char *fontname)
{
	u32int tags[MAX_HBMODS];
	double vals[MAX_HBMODS];
	uchar kinds[MAX_HBMODS], isf[MAX_HBMODS];
	HbMod mods[MAX_HBMODS];
	int i, xidx, pxsize, aa, nmods = 0, slot = -1;
	ulong best = ~(ulong)0;
	HbFace *primary;
	HbStyle *st;

	if(fontname == nil || strlen(fontname) >= sizeof(g_styles[0].name))
		return nil;

	for(i = 0; i < MAX_HBSTYLES; i++) {
		if(g_styles[i].valid && strcmp(g_styles[i].name, fontname) == 0) {
			g_styles[i].last_used = ++g_use_clock;
			g_styles[i].primary->last_used = g_use_clock;
			return &g_styles[i];
		}
		if(!g_styles[i].valid && slot < 0)
			slot = i;
	}

	xidx = fontpipe_lookup_mods(fontname, &pxsize, &aa,
	                            tags, vals, kinds, isf, MAX_HBMODS, &nmods);
	if(xidx < 0)
		return nil;

	for(i = 0; i < nmods; i++) {
		mods[i].tag = tags[i];
		mods[i].val = vals[i];
		mods[i].kind = kinds[i];
		mods[i].isfloat = isf[i];
	}

	primary = get_hbface(xidx, pxsize, mods, nmods, nil, 0);
	if(primary == nil)
		return nil;

	if(slot < 0) {
		for(i = 0; i < MAX_HBSTYLES; i++) {
			if(g_styles[i].last_used < best) {
				best = g_styles[i].last_used;
				slot = i;
			}
		}
	}

	st = &g_styles[slot];
	memset(st, 0, sizeof(*st));
	strcpy(st->name, fontname);
	st->primary = primary;
	st->xidx    = xidx;
	st->pxsize  = pxsize;
	st->aa      = aa;

	/* Option A classification against primary's fvar axes */
	for(i = 0; i < nmods; i++) {
		if(mods[i].kind == HB_MOD_FEAT) {
			if(!face_has_feature(primary, mods[i].tag) && !face_has_axis(primary, mods[i].tag))
				hb_warn_unknown_tag(primary, mods[i].tag);
			if(st->nfeats < MAX_HBMODS) {
				hb_feature_t *f = &st->feats[st->nfeats++];
				f->tag   = mods[i].tag;
				f->value = (mods[i].val != 0.0) ? 1u : 0u;
				f->start = HB_FEATURE_GLOBAL_START;
				f->end   = HB_FEATURE_GLOBAL_END;
			}
		} else if(face_has_axis(primary, mods[i].tag)) {
			if(is_std_fwd_axis(mods[i].tag) && st->nfwd_axes < MAX_HBAXES)
				st->fwd_axes[st->nfwd_axes++] = mods[i];
		} else if(!mods[i].isfloat && mods[i].val >= 0.0 && mods[i].val <= 65535.0) {
			if(!face_has_feature(primary, mods[i].tag))
				hb_warn_unknown_tag(primary, mods[i].tag);
			if(st->nfeats < MAX_HBMODS) {
				hb_feature_t *f = &st->feats[st->nfeats++];
				f->tag   = mods[i].tag;
				f->value = (uint32_t)(long)(mods[i].val + 0.5);
				f->start = HB_FEATURE_GLOBAL_START;
				f->end   = HB_FEATURE_GLOBAL_END;
			}
		} else {
			/* float or out-of-range value with no matching axis */
			hb_warn_unknown_tag(primary, mods[i].tag);
		}
	}

	st->last_used = ++g_use_clock;
	st->valid = 1;
	return st;
}

void
hb_flush_atlas(void)
{
	memset(g_gcache, 0, sizeof(g_gcache));
	g_shelf_x = g_shelf_y = g_shelf_h = 0;
	if(g_atlas != nil) {
		freeimage(g_atlas);
		g_atlas = nil;
	}
}

static uint
glyph_hash(HbFace *face, uint gid, int aa)
{
	uintptr k = (uintptr)face ^ ((uintptr)gid * 2654435761u) ^ (aa ? 0x9e3779b9u : 0);
	return (uint)(k & (GLYPH_BUCKETS - 1));
}

static GlyphEnt*
get_glyph(Display *d, HbFace *hf, uint gid, int aa)
{
	uint idx = glyph_hash(hf, gid, aa);
	int probe;
	GlyphEnt *e;
	FT_GlyphSlot slot;
	FT_Bitmap *bm;
	uchar *buf;
	int bw, bh, y;

	for(probe = 0; probe < GLYPH_BUCKETS; probe++) {
		e = &g_gcache[(idx + probe) & (GLYPH_BUCKETS - 1)];
		if(!e->valid)
			break;
		if(e->face == hf && e->gid == gid && e->aa == aa)
			return e;
	}

	if(FT_Load_Glyph(hf->ft, gid, aa ? FT_LOAD_DEFAULT : FT_LOAD_TARGET_MONO) != 0)
		return nil;
	if(FT_Render_Glyph(hf->ft->glyph, aa ? FT_RENDER_MODE_NORMAL : FT_RENDER_MODE_MONO) != 0)
		return nil;

	slot = hf->ft->glyph;
	bm = &slot->bitmap;
	bw = (int)bm->width;
	bh = (int)bm->rows;

	if(g_atlas == nil && d != nil) {
		g_atlas = allocimage(d, Rect(0, 0, ATLAS_W, ATLAS_H), GREY8, 0, DBlack);
		if(g_atlas == nil)
			return nil;
	}

	/* Allocate shelf slot in atlas */
	if(bw > 0 && bh > 0 && g_atlas != nil) {
		if(g_shelf_x + bw + 1 > ATLAS_W) {
			g_shelf_x = 0;
			g_shelf_y += g_shelf_h + 1;
			g_shelf_h = 0;
		}
		if(g_shelf_y + bh + 1 > ATLAS_H) {
			/* Atlas full: reset and re-insert */
			hb_flush_atlas();
			return get_glyph(d, hf, gid, aa);
		}

		/* Pack bitmap into tight GREY8 rows for loadimage() */
		buf = malloc(bw * bh);
		if(buf == nil)
			return nil;
		for(y = 0; y < bh; y++) {
			uchar *srcrow = bm->buffer + y * abs(bm->pitch);
			uchar *dstrow = buf + y * bw;
			if(bm->pixel_mode == FT_PIXEL_MODE_GRAY) {
				memmove(dstrow, srcrow, bw);
			} else if(bm->pixel_mode == FT_PIXEL_MODE_MONO) {
				int x;
				for(x = 0; x < bw; x++)
					dstrow[x] = (srcrow[x >> 3] & (0x80 >> (x & 7))) ? 0xFF : 0x00;
			} else {
				memset(dstrow, 0, bw);
			}
		}
		loadimage(g_atlas, Rect(g_shelf_x, g_shelf_y, g_shelf_x + bw, g_shelf_y + bh),
		          buf, bw * bh);
		free(buf);
	}

	/* Populate cache entry (evict direct slot if table saturated) */
	if(probe == GLYPH_BUCKETS)
		e = &g_gcache[idx];
	e->face  = hf;
	e->gid   = gid;
	e->aa    = aa;
	e->ax    = g_shelf_x;
	e->ay    = g_shelf_y;
	e->bw    = bw;
	e->bh    = bh;
	e->left  = slot->bitmap_left;
	e->top   = slot->bitmap_top;
	e->valid = 1;

	if(bw > 0 && bh > 0) {
		g_shelf_x += bw + 1;
		if(bh > g_shelf_h)
			g_shelf_h = bh;
	}
	return e;
}

/* --- Multi-font run itemizer --- */
static HbFace*
resolve_rune_face(HbStyle *style, Rune r)
{
	uint slot;
	int xidx, ph;
	HbFace *fb;

	if(FT_Get_Char_Index(style->primary->ft, (FT_ULong)r) != 0)
		return style->primary;

	slot = ((uint)r * 2654435761u) & (FB_CACHE_SIZE - 1);
	if(g_fbcache[slot].valid && g_fbcache[slot].rune == r
	&& g_fbcache[slot].prim == style->xidx) {
		xidx = g_fbcache[slot].xidx;
	} else {
		xidx = fontpipe_find_fallback_for(style->xidx, r);
		g_fbcache[slot].rune  = r;
		g_fbcache[slot].prim  = style->xidx;
		g_fbcache[slot].xidx  = xidx;
		g_fbcache[slot].valid = 1;
	}

	if(xidx < 0)
		return style->primary;

	ph = (int)((style->primary->ft->size->metrics.ascender
	            - style->primary->ft->size->metrics.descender + 63) >> 6);
	fb = get_hbface(xidx, style->pxsize,
	                style->fwd_axes, style->nfwd_axes,
	                style->primary, ph);
	if(fb != nil && FT_Get_Char_Index(fb->ft, (FT_ULong)r) != 0)
		return fb;
	return style->primary;
}

static int
is_combining_rune(Rune r)
{
	return (r >= 0x0300 && r <= 0x036F) ||
	       (r >= 0x0591 && r <= 0x05BD) ||
	       r == 0x05BF || r == 0x05C1 || r == 0x05C2 ||
	       r == 0x05C4 || r == 0x05C5 || r == 0x05C7 ||
	       (r >= 0x0610 && r <= 0x061A) ||
	       (r >= 0x064B && r <= 0x065F) ||
	       r == 0x0670 ||
	       (r >= 0x06D6 && r <= 0x06ED) ||
	       (r >= 0x1AB0 && r <= 0x1AFF) ||
	       (r >= 0x1DC0 && r <= 0x1DFF) ||
	       (r >= 0x20D0 && r <= 0x20FF) ||
	       (r >= 0xFE20 && r <= 0xFE2F);
}

enum {
	BIDI_NEUTRAL = 0,
	BIDI_LTR     = 1,
	BIDI_RTL     = 2,
	BIDI_NUM     = 3
};

static int
classify_bidi(Rune r)
{
	if(r == 0x200F || r == 0x061C || r == 0x202B || r == 0x202E || r == 0x2067)
		return BIDI_RTL;
	if(r == 0x200E || r == 0x202A || r == 0x202D || r == 0x2066)
		return BIDI_LTR;
	if((r >= '0' && r <= '9') ||
	   (r >= 0x0660 && r <= 0x0669) ||
	   (r >= 0x06F0 && r <= 0x06F9))
		return BIDI_NUM;
	if((r >= 0x0590 && r <= 0x08FF) ||
	   (r >= 0xFB1D && r <= 0xFDFF) ||
	   (r >= 0xFE70 && r <= 0xFEFF) ||
	   (r >= 0x10800 && r <= 0x10FFF) ||
	   (r >= 0x1E800 && r <= 0x1E95F))
		return BIDI_RTL;
	if(r <= 0x0040 ||
	   (r >= 0x005B && r <= 0x0060) ||
	   (r >= 0x007B && r <= 0x00BF) ||
	   (r >= 0x2000 && r <= 0x2BFF) ||
	   (r >= 0x3000 && r <= 0x303F) ||
	   (r >= 0xFE00 && r <= 0xFE6F) ||
	   (r >= 0xFF01 && r <= 0xFF0F) ||
	   (r >= 0xFF1A && r <= 0xFF20) ||
	   is_combining_rune(r))
		return BIDI_NEUTRAL;
	return BIDI_LTR;
}

typedef struct BidiRun BidiRun;
struct BidiRun {
	int start;
	int end;
	hb_direction_t dir;
};

typedef struct FontSubRun FontSubRun;
struct FontSubRun {
	int start;
	int end;
	HbFace *hf;
};

/*
 * Shape a run [run_start, run_start + run_len) with a single HbFace
 * and invoke callback in visual left-to-right order.
 */
typedef void (*ShapeCb)(void *aux, HbFace *hf, int run_start, int run_len,
                        hb_direction_t dir,
                        hb_glyph_info_t *info, hb_glyph_position_t *pos,
                        uint nglyphs);

static void
shape_runs_dir(Font *f, const Rune *r, int nr, int base_rtl, ShapeCb cb, void *aux)
{
	HbStyle *style;
	HbFace *primary;
	hb_buffer_t *buf;
	uchar cls_stack[256], *cls;
	BidiRun druns_stack[64], *druns;
	FontSubRun fruns_stack[64], *fruns;
	int ndruns, dcap, m, i;
	int base_cls = base_rtl ? BIDI_RTL : BIDI_LTR;
	ulong prev_pin;

	prev_pin = g_pin_floor;
	if(g_pin_floor == 0)
		g_pin_floor = ++g_use_clock;

	if(r == nil || nr <= 0)
		goto out;
	style = get_hbstyle(f->name);
	if(style == nil)
		goto out;
	primary = style->primary;
	primary->last_used = ++g_use_clock;

	cls = (nr <= (int)nelem(cls_stack)) ? cls_stack : malloc(nr);
	if(cls == nil)
		goto out;

	for(i = 0; i < nr; i++)
		cls[i] = (uchar)classify_bidi(r[i]);

	/* Resolve neutrals per UAX #9 W7/N1/N2 */
	for(i = 0; i < nr; ) {
		if(cls[i] != BIDI_NEUTRAL) {
			i++;
			continue;
		}
		int j = i;
		int prev = (i > 0) ? cls[i - 1] : base_cls;
		int next, resolved;
		while(j < nr && cls[j] == BIDI_NEUTRAL)
			j++;
		next = (j < nr) ? cls[j] : base_cls;
		if(prev == BIDI_RTL && next == BIDI_RTL)
			resolved = BIDI_RTL;
		else if((prev == BIDI_LTR || prev == BIDI_NUM) &&
		        (next == BIDI_LTR || next == BIDI_NUM))
			resolved = BIDI_LTR;
		else
			resolved = base_cls;
		while(i < j)
			cls[i++] = (uchar)resolved;
	}
	for(i = 0; i < nr; i++) {
		if(cls[i] == BIDI_NUM)
			cls[i] = BIDI_LTR;
	}

	/* Collect contiguous directional runs in logical order */
	druns = druns_stack;
	dcap = (int)nelem(druns_stack);
	ndruns = 0;
	for(i = 0; i < nr; ) {
		int j = i + 1;
		while(j < nr && cls[j] == cls[i])
			j++;
		if(ndruns >= dcap) {
			int ncap = dcap * 2;
			BidiRun *nb = (druns == druns_stack)
			            ? malloc(ncap * sizeof(BidiRun))
			            : realloc(druns, ncap * sizeof(BidiRun));
			if(nb == nil)
				break;
			if(druns == druns_stack)
				memmove(nb, druns_stack, ndruns * sizeof(BidiRun));
			druns = nb;
			dcap = ncap;
		}
		druns[ndruns].start = i;
		druns[ndruns].end = j;
		druns[ndruns].dir = (cls[i] == BIDI_RTL) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
		ndruns++;
		i = j;
	}

	buf = hb_buffer_create();
	hb_buffer_set_cluster_level(buf, HB_BUFFER_CLUSTER_LEVEL_MONOTONE_CHARACTERS);

	/* Visit directional runs in visual left-to-right order */
	for(m = 0; m < ndruns; m++) {
		int dm = base_rtl ? (ndruns - 1 - m) : m;
		int d_start = druns[dm].start;
		int d_end = druns[dm].end;
		hb_direction_t dir = druns[dm].dir;
		int nfruns = 0, fcap = (int)nelem(fruns_stack), k, start;
		HbFace *cur_face;

		fruns = fruns_stack;
		start = d_start;
		cur_face = resolve_rune_face(style, r[d_start]);

		for(i = d_start + 1; i <= d_end; i++) {
			HbFace *next_face = nil;
			if(i < d_end) {
				if(is_combining_rune(r[i]) && FT_Get_Char_Index(cur_face->ft, (FT_ULong)r[i]) != 0)
					next_face = cur_face;
				else
					next_face = resolve_rune_face(style, r[i]);
			}
			if(next_face != cur_face) {
				if(nfruns >= fcap) {
					int ncap = fcap * 2;
					FontSubRun *nb = (fruns == fruns_stack)
					               ? malloc(ncap * sizeof(FontSubRun))
					               : realloc(fruns, ncap * sizeof(FontSubRun));
					if(nb == nil)
						break;
					if(fruns == fruns_stack)
						memmove(nb, fruns_stack, nfruns * sizeof(FontSubRun));
					fruns = nb;
					fcap = ncap;
				}
				fruns[nfruns].start = start;
				fruns[nfruns].end = i;
				fruns[nfruns].hf = cur_face;
				nfruns++;
				start = i;
				cur_face = next_face;
			}
		}

		/* Visit font sub-runs in visual left-to-right order */
		for(k = 0; k < nfruns; k++) {
			int fk = (dir == HB_DIRECTION_RTL) ? (nfruns - 1 - k) : k;
			int rstart = fruns[fk].start;
			int rlen = fruns[fk].end - rstart;
			uint ng = 0;
			hb_glyph_info_t *info;
			hb_glyph_position_t *pos;

			hb_buffer_clear_contents(buf);
			hb_buffer_add_utf32(buf, (const uint32_t *)(r + rstart),
			                    rlen, 0, rlen);
			hb_buffer_guess_segment_properties(buf);
			hb_buffer_set_direction(buf, dir);
			if(fruns[fk].hf == style->primary && style->nfeats > 0)
				hb_shape(fruns[fk].hf->hb, buf, style->feats, style->nfeats);
			else
				hb_shape(fruns[fk].hf->hb, buf, nil, 0);

			info = hb_buffer_get_glyph_infos(buf, &ng);
			pos  = hb_buffer_get_glyph_positions(buf, &ng);
			cb(aux, fruns[fk].hf, rstart, rlen, dir, info, pos, ng);
		}

		if(fruns != fruns_stack)
			free(fruns);
	}

	hb_buffer_destroy(buf);
	if(druns != druns_stack)
		free(druns);
	if(cls != cls_stack)
		free(cls);

out:
	g_pin_floor = prev_pin;
}

int
hb_font_supported(Font *f)
{
	if(!hb_enabled() || f == nil || f->name == nil)
		return 0;
	return get_hbstyle(f->name) != nil;
}

/* --- Drawing --- */
typedef struct DrawCtx DrawCtx;
struct DrawCtx {
	Image  *dst;
	Image  *src;
	Point   sp;
	Font   *f;
	Point   origin;
	int     aa;
	Drawop  op;
	int     pen_x; /* 26.6 fixed point */
	int     pen_y;
	int     clip_en;
	int     clip_x0;
	int     clip_x1;
};

static void
draw_cb(void *aux, HbFace *hf, int run_start, int run_len,
        hb_direction_t dir,
        hb_glyph_info_t *info, hb_glyph_position_t *pos, uint ng)
{
	DrawCtx *c = aux;
	uint i;
	USED(run_start); USED(run_len); USED(dir);

	for(i = 0; i < ng; i++) {
		GlyphEnt *g = get_glyph(c->dst->display, hf, info[i].codepoint, c->aa);
		if(g != nil && g->bw > 0 && g->bh > 0 && g_atlas != nil) {
			int gx = c->origin.x + ((c->pen_x + pos[i].x_offset + 32) >> 6) + g->left;
			int gy = c->origin.y + c->f->ascent
			       - ((c->pen_y + pos[i].y_offset + 32) >> 6) - g->top;
			Rectangle r = Rect(gx, gy, gx + g->bw, gy + g->bh);
			Point mp = Pt(g->ax, g->ay);
			Point sp = c->sp;
			int band_left = c->origin.x;
			int band_top = c->origin.y;
			int band_bot = c->origin.y + c->f->height;

			/*
			 * Keep every glyph inside its own line band: no
			 * fallback glyph or combining mark may ever paint
			 * onto the tag bar, the previous line, or past the
			 * background fill's left edge (Plan 9 subfont
			 * invariant).  Advance the mask (and source) point
			 * when clipping an edge.
			 */
			if(c->clip_en && c->clip_x0 > band_left)
				band_left = c->clip_x0;

			if(r.min.x < band_left) {
				int dx = band_left - r.min.x;
				r.min.x = band_left;
				mp.x += dx;
				sp.x += dx;
			}
			if(c->clip_en && r.max.x > c->clip_x1)
				r.max.x = c->clip_x1;
			if(r.min.y < band_top) {
				int dy = band_top - r.min.y;
				r.min.y = band_top;
				mp.y += dy;
				sp.y += dy;
			}
			if(r.max.y > band_bot)
				r.max.y = band_bot;
			if(r.min.x >= r.max.x || r.min.y >= r.max.y)
				goto next;

			gendrawop(c->dst, r, c->src, sp, g_atlas, mp, c->op);
		}
	next:
		c->pen_x += pos[i].x_advance;
		c->pen_y += pos[i].y_advance;
	}
}

Point
hb_drawrunes_dir(Image *dst, Point pt, Image *src, Point sp,
                 Font *f, const Rune *r, int nr,
                 Image *bg, Point bgp, Drawop op, int base_rtl)
{
	DrawCtx ctx;
	HbStyle *style;
	int w;
	ulong prev_pin;

	if(nr <= 0)
		return pt;
	prev_pin = g_pin_floor;
	if(g_pin_floor == 0)
		g_pin_floor = ++g_use_clock;
	style = get_hbstyle(f->name);
	if(style == nil){
		g_pin_floor = prev_pin;
		return pt;
	}

	if(bg != nil) {
		w = hb_runeswidth_dir(f, r, nr, base_rtl);
		drawop(dst, Rect(pt.x, pt.y, pt.x + w, pt.y + f->height), bg, nil, bgp, op);
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.dst    = dst;
	ctx.src    = src;
	ctx.sp     = sp;
	ctx.f      = f;
	ctx.origin = pt;
	ctx.aa     = style->aa;
	ctx.op     = op;

	shape_runs_dir(f, r, nr, base_rtl, draw_cb, &ctx);
	g_pin_floor = prev_pin;
	return Pt(pt.x + ((ctx.pen_x + 32) >> 6), pt.y);
}

Point
hb_drawrunes(Image *dst, Point pt, Image *src, Point sp,
             Font *f, const Rune *r, int nr,
             Image *bg, Point bgp, Drawop op)
{
	return hb_drawrunes_dir(dst, pt, src, sp, f, r, nr, bg, bgp, op, 0);
}

/* --- Measurement, Hit-Testing & Line-Fit --- */
typedef struct MeasCtx MeasCtx;
struct MeasCtx {
	int pen_x;       /* 26.6 */
	int target_x;    /* px, for charoffset_at_x / fitrunes */
	int target_char; /* rune idx, for x_at_charoffset */
	int out_char;
	int out_x;
	int found;
};

static void
width_cb(void *aux, HbFace *hf, int run_start, int run_len,
         hb_direction_t dir,
         hb_glyph_info_t *info, hb_glyph_position_t *pos, uint ng)
{
	MeasCtx *m = aux;
	uint i;
	USED(hf); USED(run_start); USED(run_len); USED(dir); USED(info);

	for(i = 0; i < ng; i++)
		m->pen_x += pos[i].x_advance;
}

int
hb_runeswidth_dir(Font *f, const Rune *r, int nr, int base_rtl)
{
	MeasCtx m;
	memset(&m, 0, sizeof(m));
	shape_runs_dir(f, r, nr, base_rtl, width_cb, &m);
	return (m.pen_x + 32) >> 6;
}

int
hb_runeswidth(Font *f, const Rune *r, int nr)
{
	return hb_runeswidth_dir(f, r, nr, 0);
}

static void
x_at_char_cb(void *aux, HbFace *hf, int run_start, int run_len,
             hb_direction_t dir,
             hb_glyph_info_t *info, hb_glyph_position_t *pos, uint ng)
{
	MeasCtx *m = aux;
	uint i, j;
	USED(hf);

	for(i = 0; i < ng; i = j) {
		int c_start = run_start + (int)info[i].cluster;
		int c_adv26 = 0;
		int c_end, x0, x1;

		for(j = i; j < ng && info[j].cluster == info[i].cluster; j++)
			c_adv26 += pos[j].x_advance;

		if(dir == HB_DIRECTION_RTL) {
			c_end = (i > 0) ? (run_start + (int)info[i - 1].cluster)
			                : (run_start + run_len);
		} else {
			c_end = (j < ng) ? (run_start + (int)info[j].cluster)
			                 : (run_start + run_len);
		}
		x0 = (m->pen_x + 32) >> 6;
		x1 = (m->pen_x + c_adv26 + 32) >> 6;

		if(!m->found && m->target_char >= c_start && m->target_char < c_end) {
			int cl_runes = c_end - c_start;
			int sub = m->target_char - c_start;
			if(dir == HB_DIRECTION_RTL)
				m->out_x = (sub == 0) ? x1 : (x1 - ((x1 - x0) * sub) / cl_runes);
			else
				m->out_x = (sub == 0) ? x0 : (x0 + ((x1 - x0) * sub) / cl_runes);
			m->found = 1;
		}
		m->pen_x += c_adv26;
	}
}

int
hb_x_at_charoffset_dir(Font *f, const Rune *r, int nr, int char_idx, int base_rtl)
{
	MeasCtx m;
	if(nr <= 0)
		return 0;
	if(char_idx <= 0)
		return base_rtl ? hb_runeswidth_dir(f, r, nr, base_rtl) : 0;
	if(char_idx >= nr)
		return base_rtl ? 0 : hb_runeswidth_dir(f, r, nr, base_rtl);
	memset(&m, 0, sizeof(m));
	m.target_char = char_idx;
	shape_runs_dir(f, r, nr, base_rtl, x_at_char_cb, &m);
	return m.found ? m.out_x : (base_rtl ? 0 : ((m.pen_x + 32) >> 6));
}

int
hb_x_at_charoffset(Font *f, const Rune *r, int nr, int char_idx)
{
	return hb_x_at_charoffset_dir(f, r, nr, char_idx, 0);
}

static void
char_at_x_cb(void *aux, HbFace *hf, int run_start, int run_len,
             hb_direction_t dir,
             hb_glyph_info_t *info, hb_glyph_position_t *pos, uint ng)
{
	MeasCtx *m = aux;
	uint i, j;
	USED(hf);

	for(i = 0; i < ng; i = j) {
		int c_start = run_start + (int)info[i].cluster;
		int c_adv26 = 0;
		int c_end, x0, x1;

		for(j = i; j < ng && info[j].cluster == info[i].cluster; j++)
			c_adv26 += pos[j].x_advance;

		if(dir == HB_DIRECTION_RTL) {
			c_end = (i > 0) ? (run_start + (int)info[i - 1].cluster)
			                : (run_start + run_len);
		} else {
			c_end = (j < ng) ? (run_start + (int)info[j].cluster)
			                 : (run_start + run_len);
		}
		x0 = (m->pen_x + 32) >> 6;
		x1 = (m->pen_x + c_adv26 + 32) >> 6;

		if(!m->found && x1 > m->target_x) {
			int cl_runes = c_end - c_start;
			int c_adv = x1 - x0;
			int dx = (dir == HB_DIRECTION_RTL) ? (x1 - 1 - m->target_x)
			                                   : (m->target_x - x0);
			if(dx < 0)
				dx = 0;
			if(cl_runes > 1 && c_adv > 0) {
				int sub = (dx * cl_runes) / c_adv;
				if(sub >= cl_runes)
					sub = cl_runes - 1;
				m->out_char = c_start + sub;
			} else {
				m->out_char = c_start;
			}
			m->found = 1;
		}
		m->pen_x += c_adv26;
	}
}

int
hb_charoffset_at_x_dir(Font *f, const Rune *r, int nr, int target_x, int base_rtl)
{
	MeasCtx m;
	if(nr <= 0)
		return 0;
	if(target_x <= 0)
		return base_rtl ? nr : 0;
	memset(&m, 0, sizeof(m));
	m.target_x = target_x;
	m.out_char = base_rtl ? 0 : nr;
	shape_runs_dir(f, r, nr, base_rtl, char_at_x_cb, &m);
	return m.out_char;
}

int
hb_charoffset_at_x(Font *f, const Rune *r, int nr, int target_x)
{
	return hb_charoffset_at_x_dir(f, r, nr, target_x, 0);
}

static void
fit_cb(void *aux, HbFace *hf, int run_start, int run_len,
       hb_direction_t dir,
       hb_glyph_info_t *info, hb_glyph_position_t *pos, uint ng)
{
	MeasCtx *m = aux;
	USED(hf);

	if(m->found || ng == 0)
		return;

	if(dir == HB_DIRECTION_RTL) {
		int i, j;
		for(i = (int)ng - 1; i >= 0; i = j) {
			int c_adv26 = 0;
			int c_end, x1;

			for(j = i; j >= 0 && info[j].cluster == info[i].cluster; j--)
				c_adv26 += pos[j].x_advance;

			c_end = (j >= 0) ? (run_start + (int)info[j].cluster)
			                 : (run_start + run_len);
			x1 = (m->pen_x + c_adv26 + 32) >> 6;
			if(x1 > m->target_x) {
				m->found = 1;
				return;
			}
			m->pen_x += c_adv26;
			m->out_char = c_end;
		}
	} else {
		uint i, j;
		for(i = 0; i < ng; i = j) {
			int c_adv26 = 0;
			int c_end, x1;

			for(j = i; j < ng && info[j].cluster == info[i].cluster; j++)
				c_adv26 += pos[j].x_advance;

			c_end = (j < ng) ? (run_start + (int)info[j].cluster)
			                 : (run_start + run_len);
			x1 = (m->pen_x + c_adv26 + 32) >> 6;
			if(x1 > m->target_x) {
				m->found = 1;
				return;
			}
			m->pen_x += c_adv26;
			m->out_char = c_end;
		}
	}
}

static int
hb_fitrunes_once(Font *f, const Rune *r, int nr, int maxw)
{
	MeasCtx m;
	if(maxw <= 0 || nr <= 0)
		return 0;
	memset(&m, 0, sizeof(m));
	m.target_x = maxw;
	m.out_char = 0;
	shape_runs_dir(f, r, nr, 0, fit_cb, &m);
	return m.out_char;
}

int
hb_fitrunes(Font *f, const Rune *r, int nr, int maxw)
{
	int n;

	n = hb_fitrunes_once(f, r, nr, maxw);
	while(n > 0 && hb_runeswidth(f, r, n) > maxw) {
		int next = hb_fitrunes_once(f, r, n, maxw);
		n = (next < n) ? next : (n - 1);
	}
	return n;
}

/* --- UTF-8 wrappers for libframe --- */
static Rune*
utf8_to_runes(const char *s, Rune *stackbuf, int stackcap, int *out_nr)
{
	int nr = utflen((char *)s);
	Rune *rbuf;
	const char *p;
	int i;

	*out_nr = nr;
	if(nr <= 0)
		return nil;

	rbuf = (nr <= stackcap) ? stackbuf : malloc(nr * sizeof(Rune));
	if(rbuf == nil) {
		*out_nr = 0;
		return nil;
	}
	for(p = s, i = 0; i < nr; i++)
		p += chartorune(&rbuf[i], (char *)p);
	return rbuf;
}

void
fontdrawclip_dir(Image *dst, Point pt, Image *src, Point sp,
                 Font *f, const char *s, int clip_x0, int clip_x1, int base_rtl)
{
	Rune stack[256], *rbuf;
	DrawCtx ctx;
	HbStyle *style;
	int nr;
	ulong prev_pin;

	if(s == nil || s[0] == '\0' || clip_x0 >= clip_x1)
		return;
	prev_pin = g_pin_floor;
	if(g_pin_floor == 0)
		g_pin_floor = ++g_use_clock;
	style = get_hbstyle(f->name);
	if(style == nil){
		g_pin_floor = prev_pin;
		return;
	}

	rbuf = utf8_to_runes(s, stack, nelem(stack), &nr);
	if(rbuf == nil){
		g_pin_floor = prev_pin;
		return;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.dst     = dst;
	ctx.src     = src;
	ctx.sp      = sp;
	ctx.f       = f;
	ctx.origin  = pt;
	ctx.aa      = style->aa;
	ctx.op      = SoverD;
	ctx.clip_en = 1;
	ctx.clip_x0 = clip_x0;
	ctx.clip_x1 = clip_x1;

	shape_runs_dir(f, rbuf, nr, base_rtl, draw_cb, &ctx);
	g_pin_floor = prev_pin;
	if(rbuf != stack)
		free(rbuf);
}

typedef struct SelSpan SelSpan;
struct SelSpan {
	int x0;
	int x1;
};

enum {
	MAX_SEL_SPANS = 64,
};

typedef struct SelCtx SelCtx;
struct SelCtx {
	int     origin_x;
	int     clip_max_x;
	int     off0;
	int     off1;
	int     pen_x;		/* 26.6 fixed point across runs */
	SelSpan spans[MAX_SEL_SPANS];
	int     nspans;
};

static void
sel_add_span(SelCtx *sc, int x0, int x1)
{
	if(x0 < sc->origin_x)
		x0 = sc->origin_x;
	if(x1 > sc->clip_max_x)
		x1 = sc->clip_max_x;
	if(x0 >= x1)
		return;
	if(sc->nspans > 0 && sc->spans[sc->nspans - 1].x1 >= x0) {
		if(x1 > sc->spans[sc->nspans - 1].x1)
			sc->spans[sc->nspans - 1].x1 = x1;
		return;
	}
	if(sc->nspans < MAX_SEL_SPANS) {
		sc->spans[sc->nspans].x0 = x0;
		sc->spans[sc->nspans].x1 = x1;
		sc->nspans++;
	}
}

static void
sel_collect_cb(void *aux, HbFace *hf, int run_start, int run_len,
               hb_direction_t dir,
               hb_glyph_info_t *info, hb_glyph_position_t *pos, uint ng)
{
	SelCtx *sc = aux;
	uint i = 0;
	int is_rtl = (dir == HB_DIRECTION_RTL);
	int run_end = run_start + run_len;

	USED(hf);
	while(i < ng) {
		uint j = i + 1;
		int pen_start = sc->pen_x;
		int adv = pos[i].x_advance;
		int cl_lo, cl_hi, ov0, ov1;

		/* Group all glyphs sharing the same HarfBuzz cluster */
		while(j < ng && info[j].cluster == info[i].cluster) {
			adv += pos[j].x_advance;
			j++;
		}
		sc->pen_x += adv;

		/*
		 * Logical rune range [cl_lo, cl_hi) owned by this cluster.
		 * buf uses run-local clusters 0..run_len-1, so run_start is
		 * added to make them box-global.
		 */
		cl_lo = run_start + (int)info[i].cluster;
		if(is_rtl)
			cl_hi = (i > 0) ? run_start + (int)info[i - 1].cluster : run_end;
		else
			cl_hi = (j < ng) ? run_start + (int)info[j].cluster : run_end;
		if(cl_hi <= cl_lo)
			cl_hi = cl_lo + 1;

		ov0 = (cl_lo > sc->off0) ? cl_lo : sc->off0;
		ov1 = (cl_hi < sc->off1) ? cl_hi : sc->off1;
		if(ov0 < ov1) {
			int gx0 = sc->origin_x + ((pen_start + 32) >> 6);
			int gx1 = sc->origin_x + ((sc->pen_x + 32) >> 6);
			int sx0, sx1;

			if(ov0 == cl_lo && ov1 == cl_hi) {
				sx0 = gx0;
				sx1 = gx1;
			} else if(is_rtl) {
				/* Partial selection inside an RTL ligature (e.g. lam-alef) */
				sx0 = gx0 + ((gx1 - gx0) * (cl_hi - ov1)) / (cl_hi - cl_lo);
				sx1 = gx0 + ((gx1 - gx0) * (cl_hi - ov0)) / (cl_hi - cl_lo);
			} else {
				sx0 = gx0 + ((gx1 - gx0) * (ov0 - cl_lo)) / (cl_hi - cl_lo);
				sx1 = gx0 + ((gx1 - gx0) * (ov1 - cl_lo)) / (cl_hi - cl_lo);
			}
			sel_add_span(sc, sx0, sx1);
		}
		i = j;
	}
}

/*
 * Selection highlight for a partially selected shaped box: collect the
 * visual x spans of the shaped clusters overlapping [off0, off1), fill
 * each span with back, then redraw the box's glyphs clipped to each
 * span.  Cluster-accurate, so RTL runs and mixed LTR+RTL boxes get one
 * span per visually contiguous run instead of a single [x0,x1) slice.
 */
void
fontdrawsel_dir(Image *dst, Point pt, Image *text, Point sp, Image *back,
                Font *f, const char *s, int off0, int off1, int clip_max_x, int base_rtl)
{
	Rune stack[256], *rbuf;
	HbStyle *style;
	SelCtx sc;
	int nr, k;
	ulong prev_pin;

	if(s == nil || s[0] == '\0' || off0 >= off1)
		return;
	prev_pin = g_pin_floor;
	if(g_pin_floor == 0)
		g_pin_floor = ++g_use_clock;
	style = get_hbstyle(f->name);
	if(style == nil) {
		g_pin_floor = prev_pin;
		return;
	}

	rbuf = utf8_to_runes(s, stack, nelem(stack), &nr);
	if(rbuf == nil) {
		g_pin_floor = prev_pin;
		return;
	}

	memset(&sc, 0, sizeof(sc));
	sc.origin_x   = pt.x;
	sc.clip_max_x = clip_max_x;
	sc.off0       = off0;
	sc.off1       = off1;
	shape_runs_dir(f, rbuf, nr, base_rtl, sel_collect_cb, &sc);

	for(k = 0; k < sc.nspans; k++) {
		Rectangle r = Rect(sc.spans[k].x0, pt.y, sc.spans[k].x1, pt.y + f->height);
		draw(dst, r, back, nil, r.min);
	}
	for(k = 0; k < sc.nspans; k++) {
		DrawCtx ctx;
		memset(&ctx, 0, sizeof(ctx));
		ctx.dst     = dst;
		ctx.src     = text;
		ctx.sp      = sp;
		ctx.f       = f;
		ctx.origin  = pt;
		ctx.aa      = style->aa;
		ctx.op      = SoverD;
		ctx.clip_en = 1;
		ctx.clip_x0 = sc.spans[k].x0;
		ctx.clip_x1 = sc.spans[k].x1;
		shape_runs_dir(f, rbuf, nr, base_rtl, draw_cb, &ctx);
	}

	g_pin_floor = prev_pin;
	if(rbuf != stack)
		free(rbuf);
}

void
fontdrawsel(Image *dst, Point pt, Image *text, Point sp, Image *back,
            Font *f, const char *s, int off0, int off1, int clip_max_x)
{
	fontdrawsel_dir(dst, pt, text, sp, back, f, s, off0, off1, clip_max_x, 0);
}

void
fontdrawclip(Image *dst, Point pt, Image *src, Point sp,
             Font *f, const char *s, int clip_x0, int clip_x1)
{
	fontdrawclip_dir(dst, pt, src, sp, f, s, clip_x0, clip_x1, 0);
}

int
fontxofchar_dir(Font *f, const char *s, int target_rune, int base_rtl)
{
	Rune stack[256], *rbuf;
	int nr, x;

	if(s == nil || s[0] == '\0')
		return 0;
	if(!hb_font_supported(f)) {
		int tot = stringwidth(f, (char *)s);
		int w = (target_rune <= 0) ? 0 : stringnwidth(f, (char *)s, target_rune);
		return base_rtl ? (tot - w) : w;
	}

	rbuf = utf8_to_runes(s, stack, nelem(stack), &nr);
	if(rbuf == nil)
		return 0;
	x = hb_x_at_charoffset_dir(f, rbuf, nr, target_rune, base_rtl);
	if(rbuf != stack)
		free(rbuf);
	return x;
}

int
fontxofchar(Font *f, const char *s, int target_rune)
{
	return fontxofchar_dir(f, s, target_rune, 0);
}

int
fontcharofx_dir(Font *f, const char *s, int xtarget, int base_rtl)
{
	Rune stack[256], *rbuf;
	int nr, idx;

	if(s == nil || s[0] == '\0')
		return 0;
	if(!hb_font_supported(f)) {
		const char *p = s;
		Rune r;
		int x = 0;
		int target = base_rtl ? (stringwidth(f, (char *)s) - xtarget) : xtarget;
		if(target <= 0)
			return 0;
		idx = 0;
		while(*p) {
			int l = chartorune(&r, (char*)p);
			x += stringnwidth(f, (char *)p, 1);
			if(x > target)
				break;
			p += l;
			idx++;
		}
		return idx;
	}

	rbuf = utf8_to_runes(s, stack, nelem(stack), &nr);
	if(rbuf == nil)
		return 0;
	idx = hb_charoffset_at_x_dir(f, rbuf, nr, xtarget, base_rtl);
	if(rbuf != stack)
		free(rbuf);
	return idx;
}

int
fontcharofx(Font *f, const char *s, int xtarget)
{
	return fontcharofx_dir(f, s, xtarget, 0);
}

int
fontfitrunes(Font *f, const char *s, int maxw)
{
	Rune stack[256], *rbuf;
	int nr, n;

	if(maxw <= 0 || s == nil || s[0] == '\0')
		return 0;
	if(!hb_font_supported(f)) {
		const char *p = s;
		Rune r;
		int x = 0;
		n = 0;
		while(*p) {
			int l = chartorune(&r, (char*)p);
			int w = stringnwidth(f, (char *)p, 1);
			if(x + w > maxw)
				break;
			x += w;
			p += l;
			n++;
		}
		return n;
	}

	rbuf = utf8_to_runes(s, stack, nelem(stack), &nr);
	if(rbuf == nil)
		return 0;
	n = hb_fitrunes(f, rbuf, nr, maxw);
	if(rbuf != stack)
		free(rbuf);
	return n;
}

static const char*
ot_feature_fallback_name(hb_tag_t tag)
{
	static const struct { hb_tag_t tag; const char *name; } known[] = {
		{ HB_TAG('a','a','l','t'), "Access All Alternates" },
		{ HB_TAG('c','2','s','c'), "Capitals to Small Capitals" },
		{ HB_TAG('c','a','l','t'), "Contextual Alternates" },
		{ HB_TAG('c','a','s','e'), "Case-Sensitive Forms" },
		{ HB_TAG('c','c','m','p'), "Glyph Composition/Decomposition" },
		{ HB_TAG('c','l','i','g'), "Contextual Ligatures" },
		{ HB_TAG('c','p','s','p'), "Capital Spacing" },
		{ HB_TAG('d','l','i','g'), "Discretionary Ligatures" },
		{ HB_TAG('f','r','a','c'), "Fractions" },
		{ HB_TAG('h','i','s','t'), "Historical Forms" },
		{ HB_TAG('h','l','i','g'), "Historical Ligatures" },
		{ HB_TAG('k','e','r','n'), "Kerning" },
		{ HB_TAG('l','i','g','a'), "Standard Ligatures" },
		{ HB_TAG('l','n','u','m'), "Lining Figures" },
		{ HB_TAG('l','o','c','l'), "Localized Forms" },
		{ HB_TAG('m','a','r','k'), "Mark Positioning" },
		{ HB_TAG('m','k','m','k'), "Mark-to-Mark Positioning" },
		{ HB_TAG('o','n','u','m'), "Oldstyle Figures" },
		{ HB_TAG('o','r','d','n'), "Ordinals" },
		{ HB_TAG('p','c','a','p'), "Petite Capitals" },
		{ HB_TAG('p','n','u','m'), "Proportional Figures" },
		{ HB_TAG('r','l','i','g'), "Required Ligatures" },
		{ HB_TAG('s','a','l','t'), "Stylistic Alternates" },
		{ HB_TAG('s','m','c','p'), "Small Capitals" },
		{ HB_TAG('s','u','b','s'), "Subscript" },
		{ HB_TAG('s','u','p','s'), "Superscript" },
		{ HB_TAG('s','w','s','h'), "Swash" },
		{ HB_TAG('t','i','t','l'), "Titling" },
		{ HB_TAG('t','n','u','m'), "Tabular Figures" },
		{ HB_TAG('z','e','r','o'), "Slashed Zero" },
	};
	int i;
	for(i = 0; i < (int)nelem(known); i++)
		if(known[i].tag == tag)
			return known[i].name;
	return nil;
}

typedef struct DescFeat DescFeat;
struct DescFeat {
	hb_tag_t tag;
	char     label[128];
};

static int
descfeat_cmp(const void *va, const void *vb)
{
	const DescFeat *a = va;
	const DescFeat *b = vb;
	if(a->tag < b->tag) return -1;
	if(a->tag > b->tag) return 1;
	return 0;
}

static void
collect_table_feats(hb_face_t *face, hb_tag_t tbl,
                    DescFeat **listp, int *np, int *capp)
{
	uint total, cnt, i;
	hb_tag_t *tags;

	total = hb_ot_layout_table_get_feature_tags(face, tbl, 0, nil, nil);
	if(total == 0)
		return;
	tags = malloc(total * sizeof(hb_tag_t));
	if(tags == nil)
		return;
	cnt = total;
	hb_ot_layout_table_get_feature_tags(face, tbl, 0, &cnt, tags);

	for(i = 0; i < cnt; i++) {
		char lbuf[128];
		hb_ot_name_id_t lid = HB_OT_NAME_ID_INVALID;
		int j, found = -1;

		lbuf[0] = '\0';
		if(hb_ot_layout_feature_get_name_ids(face, tbl, i, &lid,
		                                     nil, nil, nil, nil) &&
		   lid != HB_OT_NAME_ID_INVALID) {
			uint lsz = sizeof(lbuf);
			if(hb_ot_name_get_utf8(face, lid, HB_LANGUAGE_INVALID, &lsz, lbuf) == 0)
				lbuf[0] = '\0';
		}

		for(j = 0; j < *np; j++) {
			if((*listp)[j].tag == tags[i]) {
				found = j;
				break;
			}
		}
		if(found >= 0) {
			if((*listp)[found].label[0] == '\0' && lbuf[0] != '\0')
				snprint((*listp)[found].label, sizeof((*listp)[found].label), "%s", lbuf);
			continue;
		}
		if(*np >= *capp) {
			int ncap = (*capp == 0) ? 32 : (*capp * 2);
			DescFeat *nl = realloc(*listp, ncap * sizeof(DescFeat));
			if(nl == nil)
				break;
			*listp = nl;
			*capp = ncap;
		}
		(*listp)[*np].tag = tags[i];
		snprint((*listp)[*np].label, sizeof((*listp)[*np].label), "%s", lbuf);
		(*np)++;
	}
	free(tags);
}

char*
hb_describe_font(const char *path, int face_index, const char *name)
{
	hb_blob_t *blob;
	hb_face_t *face;
	Fmt fmt;
	uint ttc_idx = (uint)(face_index & 0xFFFF);
	int inst_idx = (face_index >> 16) - 1;
	uint naxes = 0, ninst = 0, i, j;
	hb_ot_var_axis_info_t axes[MAX_HBAXES];
	float active_coords[MAX_HBAXES];
	int has_active = 0;
	DescFeat *feats = nil;
	int nfeats = 0, fcap = 0;

	if(path == nil)
		return smprint("%s: missing font file path\n", name ? name : "(unknown)");

	blob = hb_blob_create_from_file(path);
	if(blob == nil || hb_blob_get_length(blob) == 0) {
		if(blob != nil)
			hb_blob_destroy(blob);
		return smprint("%s (%s): could not read font file\n",
		               name ? name : path, path);
	}
	face = hb_face_create(blob, ttc_idx);
	hb_blob_destroy(blob);

	fmtstrinit(&fmt);
	fmtprint(&fmt, "%s (%s", name ? name : path, path);
	if(ttc_idx != 0)
		fmtprint(&fmt, " #%ud", ttc_idx);
	fmtprint(&fmt, ")\n");

	/* Variable axes and named instances */
	if(hb_ot_var_has_data(face)) {
		uint acnt = MAX_HBAXES;
		hb_ot_var_get_axis_infos(face, 0, &acnt, axes);
		naxes = acnt;

		if(inst_idx >= 0) {
			uint icnt = naxes;
			if(hb_ot_var_named_instance_get_design_coords(face, (uint)inst_idx,
			                                              &icnt, active_coords) > 0 &&
			   icnt == naxes)
				has_active = 1;
		}

		if(naxes > 0) {
			fmtprint(&fmt, "  axes:\n");
			for(i = 0; i < naxes; i++) {
				char nbuf[128];
				uint nsz = sizeof(nbuf);
				nbuf[0] = '\0';
				if(axes[i].name_id != HB_OT_NAME_ID_INVALID &&
				   hb_ot_name_get_utf8(face, axes[i].name_id,
				                       HB_LANGUAGE_INVALID, &nsz, nbuf) == 0)
					nbuf[0] = '\0';

				fmtprint(&fmt, "    %c%c%c%c  %g..%g  (",
				         (axes[i].tag>>24)&0xff, (axes[i].tag>>16)&0xff,
				         (axes[i].tag>>8)&0xff,  axes[i].tag&0xff,
				         (double)axes[i].min_value, (double)axes[i].max_value);
				if(has_active && active_coords[i] != axes[i].default_value)
					fmtprint(&fmt, "instance %g, default %g",
					         (double)active_coords[i], (double)axes[i].default_value);
				else
					fmtprint(&fmt, "default %g", (double)axes[i].default_value);
				fmtprint(&fmt, ")");
				if(nbuf[0] != '\0')
					fmtprint(&fmt, "  %s", nbuf);
				if(axes[i].flags & HB_OT_VAR_AXIS_FLAG_HIDDEN)
					fmtprint(&fmt, " [hidden]");
				fmtprint(&fmt, "\n");
			}
		}

		ninst = hb_ot_var_get_named_instance_count(face);
		if(ninst > 0 && naxes > 0) {
			fmtprint(&fmt, "  instances:\n");
			for(i = 0; i < ninst; i++) {
				char nbuf[128];
				uint nsz = sizeof(nbuf);
				float coords[MAX_HBAXES];
				uint ccnt = naxes;
				hb_ot_name_id_t sid;

				nbuf[0] = '\0';
				sid = hb_ot_var_named_instance_get_subfamily_name_id(face, i);
				if(sid != HB_OT_NAME_ID_INVALID &&
				   hb_ot_name_get_utf8(face, sid, HB_LANGUAGE_INVALID, &nsz, nbuf) == 0)
					nbuf[0] = '\0';
				hb_ot_var_named_instance_get_design_coords(face, i, &ccnt, coords);

				fmtprint(&fmt, "    %s (", nbuf[0] ? nbuf : "(unnamed)");
				for(j = 0; j < ccnt && j < naxes; j++) {
					if(j > 0)
						fmtprint(&fmt, " ");
					fmtprint(&fmt, "%c%c%c%c=%g",
					         (axes[j].tag>>24)&0xff, (axes[j].tag>>16)&0xff,
					         (axes[j].tag>>8)&0xff,  axes[j].tag&0xff,
					         (double)coords[j]);
				}
				fmtprint(&fmt, ")%s\n", ((int)i == inst_idx) ? " *" : "");
			}
		}
	}

	/* OpenType GSUB + GPOS features */
	collect_table_feats(face, HB_OT_TAG_GSUB, &feats, &nfeats, &fcap);
	collect_table_feats(face, HB_OT_TAG_GPOS, &feats, &nfeats, &fcap);
	if(nfeats > 0) {
		qsort(feats, nfeats, sizeof(DescFeat), descfeat_cmp);
		fmtprint(&fmt, "  features:\n");
		for(i = 0; i < (uint)nfeats; i++) {
			const char *lbl = feats[i].label[0]
			                ? feats[i].label
			                : ot_feature_fallback_name(feats[i].tag);
			fmtprint(&fmt, "    %c%c%c%c",
			         (feats[i].tag>>24)&0xff, (feats[i].tag>>16)&0xff,
			         (feats[i].tag>>8)&0xff,  feats[i].tag&0xff);
			if(lbl != nil)
				fmtprint(&fmt, "  %s", lbl);
			fmtprint(&fmt, "\n");
		}
		free(feats);
	}

	if(naxes == 0 && nfeats == 0)
		fmtprint(&fmt, "  (no OpenType variable axes or features)\n");

	hb_face_destroy(face);
	return fmtstrflush(&fmt);
}

#endif
