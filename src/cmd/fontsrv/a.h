typedef struct XFont XFont;
extern XFont *xfont;
extern int nxfont;

enum {
	SubfontSize = 32,
	MaxSubfont = (Runemax+1)/SubfontSize,
};

enum {
	FontModFeat   = 0,	/* +tag (val=1) or -tag (val=0) */
	FontModAssign = 1,	/* tag=value (fvar axis float or feature uint) */
	MaxFontMods   = 32,
};

typedef struct FontMod FontMod;
struct FontMod
{
	u32int	tag;
	double	val;
	uchar	kind;
	uchar	isfloat;
};

typedef struct FontMods FontMods;
struct FontMods
{
	FontMod	mod[MaxFontMods];
	int	nmod;
};

struct XFont
{
	char *name;
	int loaded;
	uchar range[MaxSubfont]; // range[i] = fontfile starting at i*SubfontSize exists
	ushort file[MaxSubfont];	// file[i] == fontfile i's lo rune / SubfontSize
	int nfile;
	int unit;
	double height;
	double originy;
	void (*loadheight)(XFont*, int, int*, int*);
	char *fonttext;
	int nfonttext;

	// fontconfig workarround, as FC_FULLNAME does not work for matching fonts.
	char *fontfile;
	int  index;
	int  rank;	/* format priority for deduplication (SFNT > Type 1) */
	void *charset;	/* FcCharSet* for O(1) in-RAM coverage checks */
};

void	loadfonts(void);
void	load(XFont*);
Memsubfont*	mksubfont(XFont*, char*, int, int, int, int);
Memsubfont*	mksubfont_mods(XFont*, char*, int, int, int, int, const FontMods*);

int	xfont_has_rune(XFont*, Rune);
void	xfont_free_charset(XFont*);

extern XFont *xfont;
extern int nxfont;
void *emalloc9p(ulong);

void	drawpjw(Memimage*, Fontchar*, int, int, int, int);
