/*
#pragma	varargck	argpos	warning	2
#pragma	varargck	argpos	warningew	2
*/

void	warning(Mntdir*, char*, ...);
void	warningew(Window*, Mntdir*, char*, ...);

#define	fbufalloc()	emalloc(BUFSIZE)
#define	fbuffree(x)	free(x)

void bookcmd(Text*, Text*, Text*, int, int, Rune*, int);
void booknav(Text*, Text*, Text*, int, int, Rune*, int);
void bookclose(Window*);
int  isbookwin(Window*);
void	deskinit(Row*);
void	desksync(Row*);
void	desksettag(Row*);
void	deskensuretag(Row*);
void	deskredraw(Row*);
void	deskswitch(Row*, Desk*);
void	deskswitchid(Row*, int);
void	deskloadswitch(Row*, int);
int	deskcleanall(Row*);
void	deskallwindows(void(*)(Window*, void*), void*);
int	winisvisible(Window*);
int	textisvisible(Text*);
Window*	desklookid(int, int);
void	newdesk(Text*, Text*, Text*, int, int, Rune*, int);
void	deldesk(Text*, Text*, Text*, int, int, Rune*, int);
void	deskcmd(Text*, Text*, Text*, int, int, Rune*, int);
void	movewin(Text*, Text*, Text*, int, int, Rune*, int);
int	isimagefile(char*);
int	graphicload(Window*, char*);
void	graphicdraw(Window*);
void	graphicclose(Window*);
void	graphicmouse(Window*, Mouse);
void	graphictype(Window*, Rune);
void	graphiccmd(Text*, Text*, Text*, int, int, Rune*, int);
void	foreignresize(Window*, Rectangle);
void	foreignhide(Window*);
void	foreignfocus(Window*);
void	foreignpaste(Window*);
void	foreignunfocus(void);
int	foreigngetsel(Window*, char**, long*);
void	foreignpastetext(Window*, char*, long);
void	foreignshutdown(void);
int	foreigndebug(void);
void	crashinit(void);
void	acme_close_hook(void);
void	foreign_supervised_exits(char*);
void	foreignclose(Window*);
void	foreignkill(Window*);
void	embedcmd(Text*, Text*, Text*, int, int, Rune*, int);
void	foreigncmd(Text*, Text*, Text*, int, int, Rune*, int);
void	foreigndraw(Window*);
void	flushforeign(void);
int	foreignlaunch(char*, char*);
void	foreignhover(Text*, Mouse);
void	foreignmouse(Window*, Mouse);
int	foreigngrabbed(Mouse);
int	foreigncanundock(Window*);
int	foreignmenucmd(Window*, Rune*, int, uint);
void	plumblook(Plumbmsg *m);
void	plumbshow(Plumbmsg*m);
void	acmeputsnarf(void);
void	acmegetsnarf(void);
void	acmesyncsnarftowl(void);
int	tempfile(void);
void	scrlresize(void);
Font*	getfont(int, int, char*);
char*	getarg(Text*, int, int, Rune**, int*);
char*	getbytearg(Text*, int, int, char**);
void	new(Text*, Text*, Text*, int, int, Rune*, int);
void	undo(Text*, Text*, Text*, int, int, Rune*, int);
void	scrsleep(uint);
void	savemouse(Window*);
int	restoremouse(Window*);
void	clearmouse(void);
void	allwindows(void(*)(Window*, void*), void*);
uint seqof(Window*, int);

uint loadfile(int, uint, int*, int(*)(void*, uint, Rune*, int), void*, DigestState*);
void	movetodel(Window*);

Window*	errorwin(Mntdir*, int);
Window*	errorwinforwin(Window*);
Runestr cleanrname(Runestr);
void	run(Window*, char*, Rune*, int, int, char*, char*, int);
void fsysclose(void);
void	setcurtext(Text*, int);
int	isfilec(Rune);
int	isabspath(char*);
int	runeisabspath(Rune*, int);
void	rxinit(void);
int rxnull(void);
Runestr	dirname(Text*, Rune*, int);
void	error(char*);
void	cvttorunes(char*, int, Rune*, int*, int*, int*);
void*	tmalloc(uint);
void	tfree(void);
void	killprocs(void);
void	killtasks(void);
int	runeeq(Rune*, uint, Rune*, uint);
int	ALEF_tid(void);
void	iconinit(void);
Timer*	timerstart(int);
void	timerstop(Timer*);
void	timercancel(Timer*);
void	timerinit(void);
void	cut(Text*, Text*, Text*, int, int, Rune*, int);
void	paste(Text*, Text*, Text*, int, int, Rune*, int);
void	get(Text*, Text*, Text*, int, int, Rune*, int);
void	put(Text*, Text*, Text*, int, int, Rune*, int);
void	putfile(File*, int, int, Rune*, int);
void	fontx(Text*, Text*, Text*, int, int, Rune*, int);
#undef isalnum
#define isalnum acmeisalnum
int	isalnum(Rune);
void	execute(Text*, uint, uint, int, Text*);
int	search(Text*, Rune*, uint, int);
void	look3(Text*, uint, uint, int, int);
void	editcmd(Text*, Rune*, uint);
uint	min(uint, uint);
uint	max(uint, uint);
Window*	lookfile(Rune*, int);
Window*	lookid(int, int);
char*	runetobyte(Rune*, int);
Rune*	bytetorune(char*, int*);
void	fsysinit(void);
Mntdir*	fsysmount(Rune*, int, Rune**, int);
void		fsysdelid(Mntdir*);
void		fsysincid(Mntdir*);
Xfid*		respond(Xfid*, Fcall*, char*);
int		rxcompile(Rune*);
int		rgetc(void*, uint);
int		tgetc(void*, uint);
int		isaddrc(int);
int		isregexc(int);
void *emalloc(uint);
void *erealloc(void*, uint);
char	*estrdup(char*);
Range		address(uint, Text*, Range, Range, void*, uint, uint, int (*)(void*, uint),  int*, uint*, int);
int		rxexecute(Text*, Rune*, uint, uint, Rangeset*);
int		rxbexecute(Text*, uint, Rangeset*);
Window*	makenewwindow(Text *t);
int	expand(Text*, uint, uint, Expand*, int);
Rune*	skipbl(Rune*, int, int*);
Rune*	findbl(Rune*, int, int*);
char*	edittext(Window*, int, Rune*, int);
void		flushwarnings(void);
void		startplumbing(void);
long	nlcount(Text*, long, long, long*);
long	nlcounttopos(Text*, long, long, long);
Rune*	parsetag(Window*, int, int*);

Runestr	runestr(Rune*, uint);
Range range(int, int);

#define	runemalloc(a)		(Rune*)emalloc((a)*sizeof(Rune))
#define	runerealloc(a, b)	(Rune*)erealloc((a), (b)*sizeof(Rune))
#define	runemove(a, b, c)	memmove((a), (b), (c)*sizeof(Rune))

int	ismtpt(char*);

void	winexec(Text*, Text*, Text*, int, int, Rune*, int);
void	winptytype(Window*, Text*, Rune);
void	winptyclose(Window*);
void	winscroll(Text*, Text*, Text*, int, int, Rune*, int);
void	winseedtagcontrols(Window*);
void	winholdtoggle(Text*, Text*, Text*, int, int, Rune*, int);
void	winsend(Text*, Text*, Text*, int, int, Rune*, int);
void	flushptyout(void);

extern Channel	*cptyout;	/* chan(void*) */

int	pipesel(int, int);
int	pipewrsel(int);
void	flushpipeout(void);
