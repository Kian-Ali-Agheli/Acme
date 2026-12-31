/*
 * Win command: interactive shell terminal in an acme window.
 *
 * Creates a new window, spawns a shell with a PTY (or ConPTY on Windows),
 * and bridges keyboard input and PTY output.  Typed text goes into the
 * acme buffer normally; pressing Enter (or middle-clicking Send) sends
 * the pending input to the shell.  PTY output is appended to the body
 * by the mousethread via flushptyout().
 */

#if defined(_WIN32) && !defined(__CYGWIN__)
/*
 * Native Windows: Win command via ConPTY (CreatePseudoConsole).
 * Requires Windows 10 1809+ (2018).
 *
 * ConPTY architecture:
 *   app -> [input pipe] -> ConPTY -> [shell stdin]
 *   app <- [output pipe] <- ConPTY <- [shell stdout/stderr]
 *
 * We wrap the input pipe's write end and the output pipe's read end
 * in POSIX file descriptors via _open_osfhandle so the rest of acme
 * can track PTY liveness uniformly via w->ptyfd.
 */
/* Request Windows 10 APIs (ConPTY) before any Windows headers */
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A000006	/* ConPTY (RS5): must precede windows.h,
					   which derives NTDDI_VERSION from
					   _WIN32_WINNT (= NTDDI_WIN10, too old) */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define NOGDI		/* avoid Rectangle/Polygon function conflicts */
#include <windows.h>

#if __MINGW64_VERSION_MAJOR >= 12 || defined(CONSOLEAPI_PRESENT)
/* Newer mingw-w64 splits ConPTY into consoleapi.h; 11.x keeps it in
 * wincon.h which windows.h already pulled in. */
#include <consoleapi.h>
#endif

#include <io.h>
#include <fcntl.h>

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
#include "winptystate.h"

static char *text_to_ptybytes(Text*, uint, uint, uint*, int);

/*
 * Pending PTY output (same mechanism as the POSIX build).
 */
typedef struct Ptyout Ptyout;
struct Ptyout
{
	int	winid;
	Rune	*r;
	int	nr;
	Ptyout	*next;
};

static QLock	ptyoutlk;
static Ptyout	*ptyouts;
static Ptyout	**ptyoutstail = &ptyouts;

/*
 * Side-table mapping Window* -> ConPTY state so we don't have to extend
 * the Window struct for Windows-only handles.
 */
typedef struct WinPty WinPty;
struct WinPty
{
	Window	*w;
	HPCON	hpc;
	HANDLE	hProcess;
	HANDLE	hInputWrite;	/* we write here, shell reads */
	HANDLE	hOutputRead;	/* shell writes, we read */
	int	writefd;	/* fd wrapping hInputWrite */
	int	readfd;		/* fd wrapping hOutputRead */
	WinPty	*next;
};

static QLock	winptylk;
static WinPty	*winptys;

static WinPty*
winpty_get(Window *w)
{
	WinPty *p;

	qlock(&winptylk);
	for(p = winptys; p != nil; p = p->next){
		if(p->w == w){
			qunlock(&winptylk);
			return p;
		}
	}
	qunlock(&winptylk);
	return nil;
}

static void
winpty_add(WinPty *p)
{
	qlock(&winptylk);
	p->next = winptys;
	winptys = p;
	qunlock(&winptylk);
}

static void
winpty_remove(Window *w)
{
	WinPty **pp, *p;

	qlock(&winptylk);
	for(pp = &winptys; (p = *pp) != nil; pp = &p->next){
		if(p->w == w){
			*pp = p->next;
			free(p);
			break;
		}
	}
	qunlock(&winptylk);
}

static void
ptywrite(Window *w, const char *buf, uint n)
{
	WinPty *p;
	DWORD wr;

	if(buf == nil || n == 0)
		return;
	p = winpty_get(w);
	if(p != nil)
		WriteFile(p->hInputWrite, buf, n, &wr, nil);
}

static void
addptyout(int winid, Rune *r, int nr)
{
	Ptyout *po;

	po = emalloc(sizeof *po);
	po->winid = winid;
	po->r = r;
	po->nr = nr;
	po->next = nil;

	qlock(&ptyoutlk);
	*ptyoutstail = po;
	ptyoutstail = &po->next;
	qunlock(&ptyoutlk);

	/* Wake the main thread so it drains the queue */
	nbsendp(cptyout, nil);
}

/* Drain queued PTY output into window bodies.  Called under row.lk. */
void
flushptyout(void)
{
	Ptyout *po, *next;
	Window *w;

	qlock(&ptyoutlk);
	po = ptyouts;
	ptyouts = nil;
	ptyoutstail = &ptyouts;
	qunlock(&ptyoutlk);

	for(; po != nil; po = next){
		next = po->next;
		w = lookid(po->winid, 0);
		if(w != nil){
			WinState *st = winstate(po->winid, 1);
			int atend;

			winlock(w, 'F');
			wincommit(w, &w->body);
			atend = (w->body.q0 == w->body.file->b.nc
			     && w->body.q1 == w->body.file->b.nc);
			/* hostpt discipline: insert at #ptyboundary */
			win_apply_pty_chunk(w, st, po->r, po->nr);
			w->body.iq1 = w->body.file->b.nc;
			if(w->ptyscroll)
				textshow(&w->body, w->body.file->b.nc, w->body.file->b.nc, 1);
			else if(atend)
				textsetselect(&w->body, w->body.file->b.nc, w->body.file->b.nc);
			textscrdraw(&w->body);
			winunlock(w);
			winsettag(w);
		}
		free(po->r);
		free(po);
	}
}

/*
 * Strip ANSI/VT100 control sequences that acme can't sensibly render:
 *  - Fold CRLF -> LF, keeping lone CRs for the window-level redraw
 *    processor in win_apply_pty_chunk().
 *  - Strip BEL, BS, and CSI/OSC/charset escapes inertly without
 *    synthesizing newlines.
 */
static int
ptyclean(char *buf, int n)
{
	char *r, *w, *e;

	r = w = buf;
	e = buf + n;
	while(r < e){
		if(*r == '\r'){
			r++;
			if(r < e && *r == '\n'){
				r++;
				*w++ = '\n';
			}else
				*w++ = '\r';
			continue;
		}
		if(*r == '\007' || *r == '\010'){
			r++;
			continue;
		}
		if(*r == '\033'){
			r++;
			if(r >= e)
				continue;
			if(*r == '['){
				r++;
				while(r < e && !(*r >= '@' && *r <= '~'))
					r++;
				if(r < e)
					r++;
			}else if(*r == ']'){
				r++;
				while(r < e && *r != '\007' && *r != '\033')
					r++;
				if(r < e && *r == '\007')
					r++;
				else if(r + 1 < e && *r == '\033' && *(r + 1) == '\\')
					r += 2;
			}else if(*r == '(' || *r == ')'){
				r++;
				if(r < e)
					r++;
			}else
				r++;
			continue;
		}
		*w++ = *r++;
	}
	return w - buf;
}

static void
ptyreadproc(void *v)
{
	Window *w;
	WinPty *p;
	char buf[4096];
	DWORD n;
	Rune *rp;
	int i, nr;

	w = v;
	p = winpty_get(w);
	if(p == nil){
		winclose(w);
		threadexits(nil);
	}

	for(;;){
		if(!ReadFile(p->hOutputRead, buf, sizeof(buf) - 1, &n, nil) || n == 0)
			break;
		n = (DWORD)ptyclean(buf, (int)n);
		if(n == 0)
			continue;
		buf[n] = '\0';
		rp = runemalloc(n);
		nr = 0;
		for(i = 0; i < (int)n; ){
			Rune r;
			int w2 = chartorune(&r, buf + i);
			rp[nr++] = r;
			i += w2;
		}
		addptyout(w->id, rp, nr);
	}
	winclose(w);
	threadexits(nil);
}

/*
 * Handle a rune typed into a Win window.  Non-printable keys that have
 * special meaning in a shell (Enter, Ctrl-C, Ctrl-D, etc.) get forwarded
 * to the shell; other keys are inserted into the buffer as normal typing.
 */
void
winptytype(Window *w, Text *t, Rune r)
{
	WinPty *p;
	char buf[8];
	int n;
	DWORD written;

	USED(t);

	if(w->ptyfd < 0)
		return;
	p = winpty_get(w);
	if(p == nil)
		return;

	/*
	 * hostpt discipline on Enter: transmit the draft slice
	 * [ptyboundary, last-\n-inclusive) (whole draft if unterminated --
	 * prompts have no trailing newline).  Hold mode keeps composing.
	 */
	if(r == '\n'){
		Text *t2 = &w->body;
		uint q0, q1, k, lastnl;
		Rune rr;

		if(win_holding(w))
			return;		/* composed newline stays literal */
		q0 = w->ptyboundary;
		if(q0 > t2->file->b.nc)
			q0 = t2->file->b.nc;
		q1 = t2->file->b.nc;
		lastnl = q1;
		for(k = q0; k < q1; k++){
			bufread(&t2->file->b, k, &rr, 1);
			if(rr == '\n')
				lastnl = k;
		}
		if(lastnl < q1)
			q1 = lastnl + 1;
		if(q1 > q0){
			char *out;
			uint nout;

			out = text_to_ptybytes(t2, q0, q1, &nout, 0);
			if(out != nil && nout > 0)
				WriteFile(p->hInputWrite, out, nout, &written, nil);
			free(out);
		}
		w->ptyboundary = q1;
		return;
	}

	n = runetochar(buf, &r);
	WriteFile(p->hInputWrite, buf, n, &written, nil);
}

void
winptyclose(Window *w)
{
	WinPty *p;

	p = winpty_get(w);
	if(p == nil)
		return;
	if(p->hpc)
		ClosePseudoConsole(p->hpc);
	if(p->hProcess){
		TerminateProcess(p->hProcess, 1);
		CloseHandle(p->hProcess);
	}
	if(p->writefd >= 0)
		close(p->writefd);
	if(p->readfd >= 0)
		close(p->readfd);
	w->ptyfd = -1;
	w->ptypid = 0;
	winpty_remove(w);
}

void
winexec(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *arg, int narg)
{
	Window *w;
	WinPty *p;
	Rune *rname;
	char *dir;
	int nname, i, ptyscroll;
	Runestr rs;
	HANDLE hInRead = nil, hInWrite = nil;
	HANDLE hOutRead = nil, hOutWrite = nil;
	HPCON hpc = nil;
	STARTUPINFOEXA si;
	PROCESS_INFORMATION pi;
	SIZE_T attrSize = 0;
	COORD size = {80, 25};
	char cmdline[512];
	char *comspec;

	USED(_0); USED(_1); USED(_2); USED(_3);

	ptyscroll = globalptyscroll;
	for(i = 0; arg != nil && i < narg; ){
		while(i < narg && (arg[i] == ' ' || arg[i] == '\t' || arg[i] == '\n'))
			i++;
		if(i + 1 < narg && arg[i] == '-'){
			if(arg[i+1] == 's')
				ptyscroll = TRUE;
			else if(arg[i+1] == 'n' || arg[i+1] == 'S')
				ptyscroll = FALSE;
		}
		while(i < narg && arg[i] != ' ' && arg[i] != '\t' && arg[i] != '\n')
			i++;
	}

	if(et->col == nil){
		warning(nil, "Win: no column\n");
		return;
	}

	rs = dirname(et, nil, 0);
	if(rs.nr == 1 && rs.r[0] == '.'){
		free(rs.r);
		rs.r = nil;
		rs.nr = 0;
	}
	if(rs.r != nil){
		dir = runetobyte(rs.r, rs.nr);
		free(rs.r);
	}else
		dir = estrdup(wdir);

	if(!CreatePipe(&hInRead, &hInWrite, nil, 0)
	|| !CreatePipe(&hOutRead, &hOutWrite, nil, 0)){
		warning(nil, "Win: CreatePipe failed\n");
		goto Err;
	}

	if(CreatePseudoConsole(size, hInRead, hOutWrite, 0, &hpc) != S_OK){
		warning(nil, "Win: CreatePseudoConsole failed (requires Windows 10 1809+)\n");
		goto Err;
	}
	/* After CreatePseudoConsole, close our copies of the ends owned by ConPTY. */
	CloseHandle(hInRead); hInRead = nil;
	CloseHandle(hOutWrite); hOutWrite = nil;

	InitializeProcThreadAttributeList(nil, 1, 0, &attrSize);
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	si.lpAttributeList = malloc(attrSize);
	if(si.lpAttributeList == nil)
		goto Err;
	if(!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize)){
		free(si.lpAttributeList);
		si.lpAttributeList = nil;
		goto Err;
	}
	if(!UpdateProcThreadAttribute(si.lpAttributeList, 0,
		PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof hpc, nil, nil)){
		DeleteProcThreadAttributeList(si.lpAttributeList);
		free(si.lpAttributeList);
		si.lpAttributeList = nil;
		goto Err;
	}

	comspec = getenv("COMSPEC");
	if(comspec == nil || !*comspec)
		comspec = "cmd.exe";
	snprint(cmdline, sizeof cmdline, "%s", comspec);

	memset(&pi, 0, sizeof pi);
	if(!CreateProcessA(nil, cmdline, nil, nil, FALSE,
		EXTENDED_STARTUPINFO_PRESENT,
		nil, dir, &si.StartupInfo, &pi)){
		warning(nil, "Win: CreateProcess failed (%lu)\n", (ulong)GetLastError());
		DeleteProcThreadAttributeList(si.lpAttributeList);
		free(si.lpAttributeList);
		goto Err;
	}
	DeleteProcThreadAttributeList(si.lpAttributeList);
	free(si.lpAttributeList);
	CloseHandle(pi.hThread);

	p = mallocz(sizeof *p, 1);
	p->hpc = hpc;
	p->hProcess = pi.hProcess;
	p->hInputWrite = hInWrite;
	p->hOutputRead = hOutRead;
	p->writefd = _open_osfhandle((intptr_t)hInWrite, _O_WRONLY|_O_BINARY);
	p->readfd = _open_osfhandle((intptr_t)hOutRead, _O_RDONLY|_O_BINARY);

	w = makenewwindow(et);
	p->w = w;
	winpty_add(p);

	nname = utflen(dir) + 5;
	rname = runemalloc(nname + 1);
	runesnprint(rname, nname + 1, "%s/-win", dir);
	rs = cleanrname(runestr(rname, runestrlen(rname)));
	winsetname(w, rs.r, rs.nr);
	free(rs.r);
	free(dir);

	w->ptyfd = p->readfd;
	w->ptypid = (int)pi.dwProcessId;
	w->ptyscroll = ptyscroll;
	w->isscratch = TRUE;
	w->dirty = FALSE;
	w->autoindent = FALSE;
	w->body.iq1 = 0;

	winsettag(w);
	winseedtagcontrols(w);
	xfidlog(w, "new");

	incref(&w->ref);
	proccreate(ptyreadproc, w, STACK);
	return;

Err:
	if(hpc) ClosePseudoConsole(hpc);
	if(hInRead) CloseHandle(hInRead);
	if(hInWrite) CloseHandle(hInWrite);
	if(hOutRead) CloseHandle(hOutRead);
	if(hOutWrite) CloseHandle(hOutWrite);
	free(dir);
}

/*
 * acme.exe is linked -mwindows (GUI subsystem), so it has no console
 * and fds 1 and 2 go nowhere when run from cmd.exe.  Before printing
 * output and exiting (--help, --fonts, usage), attach to the parent's
 * console and point any unredirected fd at it.  Only for those paths:
 * staying attached would let the console's Ctrl-C kill acme.
 */
void
winattachconsole(void)
{
	int fd, nfd;
	HANDLE h;

	if((intptr_t)_get_osfhandle(1) >= 0 && (intptr_t)_get_osfhandle(2) >= 0)
		return;	/* already redirected */
	if(!AttachConsole(ATTACH_PARENT_PROCESS))
		return;
	for(fd = 1; fd <= 2; fd++){
		if((intptr_t)_get_osfhandle(fd) >= 0)
			continue;
		h = CreateFileA("CONOUT$", GENERIC_READ|GENERIC_WRITE,
			FILE_SHARE_READ|FILE_SHARE_WRITE, nil, OPEN_EXISTING, 0, nil);
		if(h == INVALID_HANDLE_VALUE)
			continue;
		nfd = _open_osfhandle((intptr_t)h, _O_WRONLY|_O_BINARY);
		if(nfd < 0){
			CloseHandle(h);
			continue;
		}
		if(nfd != fd){
			_dup2(nfd, fd);
			_close(nfd);
		}
	}
}

#else /* POSIX */

/*
 * Include system PTY/terminal headers before Plan 9 headers
 * to avoid wait/waitpid macro conflicts.
 */
#include <sys/types.h>
#include <termios.h>
#include <signal.h>
#include <sys/ioctl.h>
extern int openpty(int *, int *, char *, struct termios *, struct winsize *);
extern ssize_t readlink(const char *, char *, size_t);
extern pid_t tcgetpgrp(int);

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
#include "winptystate.h"

static char *text_to_ptybytes(Text*, uint, uint, uint*, int);

/*
 * Pending PTY output: a linked list of buffers, flushed into
 * the window body by flushptyout() under row.lk.
 */
typedef struct Ptyout Ptyout;
struct Ptyout
{
	int	winid;
	Rune	*r;
	int	nr;
	Ptyout	*next;
};

static QLock	ptyoutlk;
static Ptyout	*ptyouts;
static Ptyout	**ptyoutstail = &ptyouts;

static void
ptywritefd(int fd, const char *buf, uint n)
{
	uint off;

	if(fd < 0 || buf == nil || n == 0)
		return;
	for(off = 0; off < n; ){
		long nw = write(fd, buf + off, n - off);
		if(nw <= 0)
			break;
		off += (uint)nw;
	}
}

static void
ptywrite(Window *w, const char *buf, uint n)
{
	ptywritefd(w->ptyfd, buf, n);
}

static void
addptyout(int winid, Rune *r, int nr)
{
	Ptyout *p;

	p = emalloc(sizeof(Ptyout));
	p->winid = winid;
	p->r = runemalloc(nr);
	runemove(p->r, r, nr);
	p->nr = nr;
	p->next = nil;
	qlock(&ptyoutlk);
	*ptyoutstail = p;
	ptyoutstail = &p->next;
	qunlock(&ptyoutlk);
	nbsendp(cptyout, nil);
}

#ifdef __linux__
/*
 * Sync the Win window's tag name with the shell's current working directory
 * so Acme's filename completion (Ctrl-F / Insert) and plumbing follow cd.
 * Must be called with row.lk and winlock(w) held.
 */
static void
winsynccwd(Window *w)
{
	char procpath[64], dir[4096];
	ssize_t n;
	pid_t pid;
	Rune *rname;
	int nname;
	Runestr rs;

	if(w->ptypid <= 0)
		return;

	/* Prefer foreground process group (tracks nested shells), fall back to shell pid */
	n = -1;
	if(w->ptyfd >= 0){
		pid = tcgetpgrp(w->ptyfd);
		if(pid > 0 && pid != w->ptypid){
			snprint(procpath, sizeof procpath, "/proc/%d/cwd", (int)pid);
			n = readlink(procpath, dir, sizeof(dir) - 1);
		}
	}
	if(n <= 0){
		snprint(procpath, sizeof procpath, "/proc/%d/cwd", (int)w->ptypid);
		n = readlink(procpath, dir, sizeof(dir) - 1);
	}
	if(n <= 0)
		return;
	dir[n] = '\0';

	nname = utflen(dir) + 5;
	rname = runemalloc(nname + 1);
	runesnprint(rname, nname + 1, "%s/-win", dir);
	rs = cleanrname(runestr(rname, runestrlen(rname)));

	/* Only redraw the tag when the directory actually changed */
	if(rs.nr != w->body.file->nname ||
	   memcmp(rs.r, w->body.file->name, rs.nr * sizeof(Rune)) != 0)
		winsetname(w, rs.r, rs.nr);

	free(rs.r);
}
#endif

/*
 * Called from mousethread with row.lk held.
 * Flushes all pending PTY output into the respective windows.
 */
void
flushptyout(void)
{
	Ptyout *p, *next, *list;
	Window *w;
	Text *t;
	int owner, atend;
	uint nc0;

	qlock(&ptyoutlk);
	list = ptyouts;
	ptyouts = nil;
	ptyoutstail = &ptyouts;
	qunlock(&ptyoutlk);

	for(p = list; p != nil; p = next){
		next = p->next;
		w = lookid(p->winid, 0);
		if(w != nil){
			WinState *st = winstate(p->winid, 1);

			winlock(w, 'F');
			t = &w->body;
			owner = w->owner;
			if(owner == 0)
				w->owner = 'W';
			wincommit(w, t);
			nc0 = t->file->b.nc;
			atend = (t->q0 == nc0 && t->q1 == nc0);
			/* hostpt discipline: insert at #ptyboundary,
			 * \r redraws confined to [line_start, ptyb) */
			win_apply_pty_chunk(w, st, p->r, p->nr);
			w->body.iq1 = t->file->b.nc;
			if(w->ptyscroll)
				textshow(t, t->file->b.nc, t->file->b.nc, 1);
			else if(atend)
				textsetselect(t, t->file->b.nc, t->file->b.nc);
			textscrdraw(t);
			w->dirty = FALSE;
#ifdef __linux__
			winsynccwd(w);
#endif
			w->owner = owner;
			winunlock(w);
		}
		free(p->r);
		free(p);
	}
}

/*
 * Fold CRLF -> LF and keep lone CRs for the window-level redraw processor
 * in flushptyout() ([line_start, hostpt) overwrite).  ANSI/OSC escapes are
 * stripped inertly.  Returns the cleaned byte length.
 */
static int
ptyclean(char *buf, int n)
{
	int i, j;

	j = 0;
	for(i = 0; i < n; i++){
		if(buf[i] == '\r'){
			if(i + 1 < n && buf[i+1] == '\n'){
				i++;			/* fold CRLF */
				buf[j++] = '\n';
			}else
				buf[j++] = '\r';	/* lone CR: kept */
			continue;
		}
		/* ESC [ ... final_byte  (CSI sequences) */
		if(buf[i] == '\033' && i + 1 < n && buf[i+1] == '['){
			i += 2;
			while(i < n && (buf[i] < 0x40 || buf[i] > 0x7E))
				i++;
			continue;
		}
		/* ESC ] ... BEL  or  ESC ] ... ESC \  (OSC sequences) */
		if(buf[i] == '\033' && i + 1 < n && buf[i+1] == ']'){
			i += 2;
			while(i < n){
				if(buf[i] == '\007')
					break;
				if(buf[i] == '\033' && i + 1 < n && buf[i+1] == '\\'){
					i++;
					break;
				}
				i++;
			}
			continue;
		}
		/* Bare ESC + single char (e.g. ESC =, ESC >) */
		if(buf[i] == '\033' && i + 1 < n && buf[i+1] != '[' && buf[i+1] != ']'){
			i++;
			continue;
		}
		buf[j++] = buf[i];
	}
	return j;
}

/* Reader proc: reads PTY output and queues it for the main thread. */
static void
ptyreadproc(void *v)
{
	Window *w;
	int fd, n, nr, nulls, winid;
	char buf[8192];
	Rune rbuf[8192];

	w = v;
	fd = w->ptyfd;
	winid = w->id;

	threadsetname("ptyreadproc");
	for(;;){
		n = read(fd, buf, sizeof(buf) - 1);
		if(n <= 0)
			break;
		n = ptyclean(buf, n);
		if(n == 0)
			continue;
		buf[n] = '\0';
		cvttorunes(buf, n, rbuf, &n, &nr, &nulls);
		if(nr > 0)
			addptyout(winid, rbuf, nr);
	}
	/* PTY closed (shell exited).  Drop the reference taken by winexec;
	 * last one out frees the window, closes the master fd, and hangs up
	 * the shell. */
	winclose(w);
}

/*
 * Handle keystrokes in a Win window body.
 * Types text into the buffer normally; on Enter (when not holding),
 * sends the unsent draft [ptyboundary, last-\n-inclusive) to the PTY.
 */
void
winptytype(Window *w, Text *t, Rune r)
{
	int i;
	uint q0, q1;

	texttype(t, r);
	if(t->what == Body)
		for(i = 0; i < t->file->ntext; i++)
			textscrdraw(t->file->text[i]);
	winsettag(w);

	/*
	 * On newline, send the draft bounded by hostpt discipline:
	 *   [ptyboundary, nc) is the unsent draft; transmit through the
	 *   last \n (multi-paste friendly: complete lines go out, any
	 *   trailing partial line stays draft).  An unterminated draft
	 *   sends whole.  Hold mode keeps the literal newline without
	 *   transmitting until Hold is released or Send is clicked.
	 */
	if(r == '\n' && w->ptyfd >= 0 && !win_holding(w)){
		uint k, lastnl;
		Rune rr;

		q0 = w->ptyboundary;
		if(q0 > t->file->b.nc)
			q0 = t->file->b.nc;
		q1 = t->file->b.nc;
		lastnl = q1;
		for(k = q0; k < q1; k++){
			bufread(&t->file->b, k, &rr, 1);
			if(rr == '\n')
				lastnl = k;		/* position OF the \n */
		}
		if(lastnl < q1)
			q1 = lastnl + 1;		/* inclusive of the \n */
		if(q1 > q0){
			char *out;
			uint nout;

			out = text_to_ptybytes(t, q0, q1, &nout, 0);
			ptywrite(w, out, nout);
			free(out);
		}
		w->ptyboundary = q1;
	}
}

/* Clean up PTY and shell process. */
void
winptyclose(Window *w)
{
	if(w->ptyfd >= 0){
		close(w->ptyfd);
		w->ptyfd = -1;
	}
	if(w->ptypid > 0){
		kill(w->ptypid, SIGHUP);
		w->ptypid = 0;
	}
}

/* Win command: create a new window with an interactive shell session. */
void
winexec(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *arg, int narg)
{
	Window *w;
	int master, slave;
	pid_t pid;
	Rune *rname;
	char *dir, *shell;
	int nname, i, ptyscroll;
	Runestr rs;
	struct termios term;
	struct winsize wsz;

	USED(_0); USED(_1); USED(_2); USED(_3);

	ptyscroll = globalptyscroll;
	for(i = 0; arg != nil && i < narg; ){
		while(i < narg && (arg[i] == ' ' || arg[i] == '\t' || arg[i] == '\n'))
			i++;
		if(i + 1 < narg && arg[i] == '-'){
			if(arg[i+1] == 's')
				ptyscroll = TRUE;
			else if(arg[i+1] == 'n' || arg[i+1] == 'S')
				ptyscroll = FALSE;
		}
		while(i < narg && arg[i] != ' ' && arg[i] != '\t' && arg[i] != '\n')
			i++;
	}

	if(et->col == nil){
		warning(nil, "Win: no column\n");
		return;
	}

	rs = dirname(et, nil, 0);
	if(rs.nr == 1 && rs.r[0] == '.'){
		free(rs.r);
		rs.r = nil;
		rs.nr = 0;
	}
	if(rs.r != nil){
		dir = runetobyte(rs.r, rs.nr);
		free(rs.r);
	}else
		dir = estrdup(wdir);

	if(openpty(&master, &slave, nil, nil, nil) < 0){
		warning(nil, "Win: openpty failed: %r\n");
		free(dir);
		return;
	}
	/* Don't leak PTY fds into unrelated fork/exec children (other Win
	 * windows, |cmd).  A child holding a spare master keeps the session
	 * alive after acme closes its own, so the shell never gets hung up. */
	fcntl(master, F_SETFD, FD_CLOEXEC);
	fcntl(slave, F_SETFD, FD_CLOEXEC);

	/* Set PTY to 1 column wide: forces ls and similar to single-column output.
	 * Acme is a text editor, not a terminal; column formatting just makes a mess. */
	memset(&wsz, 0, sizeof wsz);
	wsz.ws_col = 1;
	wsz.ws_row = 24;
	ioctl(master, TIOCSWINSZ, &wsz);

	/* Disable echo since acme handles display */
	if(tcgetattr(slave, &term) == 0){
		term.c_lflag &= ~(ECHO | ECHOE | ECHOK | ECHONL);
		tcsetattr(slave, TCSANOW, &term);
	}

	pid = fork();
	if(pid < 0){
		warning(nil, "Win: fork failed: %r\n");
		close(master);
		close(slave);
		free(dir);
		return;
	}
	if(pid == 0){
		close(master);
		setsid();
		ioctl(slave, TIOCSCTTY, 0);
		dup2(slave, 0);
		dup2(slave, 1);
		dup2(slave, 2);
		if(slave > 2)
			close(slave);
		chdir(dir);

		/* Dumb terminal: suppress ANSI escapes, color prompts, VTE hooks */
		setenv("TERM", "dumb", 1);
		unsetenv("PROMPT_COMMAND");
		unsetenv("VTE_VERSION");
		unsetenv("COLORTERM");
		unsetenv("LS_COLORS");
		setenv("PS1", "$ ", 1);

		shell = getenv("SHELL");
		if(shell == nil || shell[0] == 0)
			shell = "/bin/bash";
		execl(shell, shell, "--noediting", "--norc", "--noprofile", "-i", nil);
		execl(shell, shell, "-i", nil);
		execl("/bin/sh", "sh", "-i", nil);
		_exit(1);
	}

	close(slave);

	w = makenewwindow(et);
	nname = utflen(dir) + 5;
	rname = runemalloc(nname + 1);
	runesnprint(rname, nname + 1, "%s/-win", dir);
	rs = cleanrname(runestr(rname, runestrlen(rname)));
	winsetname(w, rs.r, rs.nr);
	free(rs.r);
	free(dir);

	w->ptyfd = master;
	w->ptypid = pid;
	w->ptyscroll = ptyscroll;
	w->isscratch = TRUE;
	w->dirty = FALSE;
	w->autoindent = FALSE;
	w->body.iq1 = 0;

	winsettag(w);
	winseedtagcontrols(w);
	xfidlog(w, "new");

	incref(&w->ref);
	proccreate(ptyreadproc, w, STACK);
}

#endif /* !_WIN32 */

void sendx(Text*, Text*, Text*, int, int, Rune*, int);

/*
 * ==================== Hold mode & Send ====================
 */

/*
 * Encode runes in t->file->b[q0, q1) into a newly allocated byte buffer
 * suitable for writing to the PTY (translating '\n' to '\r' on Windows).
 * If append_nl is non-zero, appends a trailing line terminator.
 */
static char*
text_to_ptybytes(Text *t, uint q0, uint q1, uint *noutp, int append_nl)
{
	char *out;
	uint q, nout;

	*noutp = 0;
	if(q1 <= q0 && !append_nl)
		return nil;

	out = emalloc((q1 - q0) * UTFmax + 2);
	nout = 0;
	for(q = q0; q < q1; ){
		Rune tmp[256];
		int tn = (q1 - q < 256) ? (int)(q1 - q) : 256;
		int k;

		bufread(&t->file->b, q, tmp, tn);
		for(k = 0; k < tn; k++){
			if(tmp[k] == '\n')
#if defined(_WIN32) && !defined(__CYGWIN__)
				out[nout++] = '\r';
#else
				out[nout++] = '\n';
#endif
			else
				nout += runetochar(out + nout, &tmp[k]);
		}
		q += tn;
	}
	if(append_nl)
#if defined(_WIN32) && !defined(__CYGWIN__)
		out[nout++] = '\r';
#else
		out[nout++] = '\n';
#endif
	out[nout] = '\0';
	*noutp = nout;
	return out;
}

/*
 * Rewrite one tag word ("Hold" <-> "Unhold") in the user region of the
 * tag (right of the first '|' after the window name), preserving everything else.
 */
static void
win_tag_swap_word(Window *w, char *from, char *to)
{
	Text *t = &w->tag;
	uint i, nc, start;
	Rune *rfrom, *rto;
	int nfl, nto, k, match;

	wincommit(w, t);
	nc = t->file->b.nc;
	start = nc;
	for(i = w->body.file->nname; i < nc; i++){
		Rune r;

		bufread(&t->file->b, i, &r, 1);
		if(r == '|'){
			start = i + 1;
			break;
		}
	}
	if(start >= nc)
		return;

	rfrom = bytetorune(from, &nfl);
	for(i = start; i + (uint)nfl <= nc; i++){
		match = 1;
		for(k = 0; k < nfl; k++){
			Rune r;

			bufread(&t->file->b, i + k, &r, 1);
			if(r != rfrom[k]){
				match = 0;
				break;
			}
		}
		if(match){
			rto = bytetorune(to, &nto);
			textdelete(t, i, i + nfl, TRUE);
			textinsert(t, i, rto, nto, TRUE);
			free(rto);
			free(rfrom);
			textscrdraw(t);
			winsettag(w);
			return;
		}
	}
	free(rfrom);
}

static void
win_flush_draft(Window *w, int force_newline)
{
	Text *t = &w->body;
	uint q0, q1, nout;
	Rune rr;
	char *out;
	int need_nl;

	if(w->ptyfd < 0)
		return;
	wincommit(w, t);
	q0 = w->ptyboundary;
	if(q0 > t->file->b.nc)
		q0 = t->file->b.nc;	/* external edits shifted things */
	q1 = t->file->b.nc;
	if(q1 <= q0)
		return;

	bufread(&t->file->b, q1 - 1, &rr, 1);
	need_nl = (force_newline && rr != '\n');

	out = text_to_ptybytes(t, q0, q1, &nout, need_nl);
	if(need_nl){
		/* Mirror the newline in the window so PTY output starts on a fresh line. */
		Rune nl = '\n';
		textinsert(t, t->file->b.nc, &nl, 1, TRUE);
	}
	w->ptyboundary = t->file->b.nc;

	ptywrite(w, out, nout);
	free(out);
	textscrdraw(t);
}

/* Tag command: Hold / Unhold (single toggle). */
void
winholdtoggle(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *arg, int narg)
{
	Window *w;
	WinState *st;
	int locked_here;

	USED(_0); USED(_1); USED(_2); USED(_3);
	USED(arg); USED(narg);
	if(et == nil || et->w == nil)
		return;
	w = et->w;
	if(w->ptyfd < 0)
		return;
	st = winstate(w->id, 1);
	if(st == nil)
		return;

	locked_here = (w->owner != 'M' && w->owner != 'H');
	if(locked_here)
		winlock(w, 'H');

	st->holding = !st->holding;
	if(st->holding)
		win_tag_swap_word(w, "Hold", "Unhold");
	else{
		win_tag_swap_word(w, "Unhold", "Hold");
		/* Release flushes the composed draft with a newline. */
		win_flush_draft(w, 1);
	}

	if(locked_here)
		winunlock(w);
}

/*
 * Tag command: Send.  Semantics by mode:
 *   non-Win window          : delegates to classic sendx().
 *   holding && selection    : transmit the selected text verbatim.
 *   holding && no selection : flush the whole draft (newline forced),
 *                             staying in Hold mode (compose-then-Send).
 *   !holding && selection   : snarf selection, append at end of body
 *                             (unless it already is the full unsent draft),
 *                             and flush with a trailing newline.
 *   !holding && no selection: flush unsent draft (or paste snarf if empty)
 *                             with a trailing newline.
 */
void
winsend(Text *et, Text *_0, Text *_1, int _2, int _3, Rune *arg, int narg)
{
	Window *w;
	Text *t;
	uint q0, q1;
	int locked_here;

	USED(_1); USED(_2); USED(_3); USED(arg); USED(narg);
	if(et == nil || et->w == nil)
		return;
	w = et->w;
	if(w->ptyfd < 0){
		sendx(et, _0, _1, _2, _3, arg, narg);
		return;
	}

	t = &w->body;
	if(_0 == nil)
		_0 = t;
	if(_0 == t){
		q0 = t->q0;
		q1 = t->q1;
	}else{
		q0 = 0;
		q1 = 0;
	}

	/*
	 * Avoid self-deadlock when called from mousethread (owner 'M') and
	 * avoid holding winlock across blocking PTY writes when we acquired it.
	 */
	locked_here = (w->owner != 'M' && w->owner != 'S');
	if(locked_here)
		winlock(w, 'S');

	if(win_holding(w)){
		if(q1 > q0){
			char *out;
			uint nout;
#if defined(_WIN32) && !defined(__CYGWIN__)
			WinPty *p;
			HANDLE hwrite;
#else
			int ptyfd;
#endif

			wincommit(w, t);
			out = text_to_ptybytes(t, q0, q1, &nout, 0);
#if defined(_WIN32) && !defined(__CYGWIN__)
			p = winpty_get(w);
			hwrite = (p != nil) ? p->hInputWrite : INVALID_HANDLE_VALUE;
#else
			ptyfd = w->ptyfd;
#endif
			if(q1 > w->ptyboundary)
				w->ptyboundary = q1;
			textshow(t, t->file->b.nc, t->file->b.nc, 1);
			textscrdraw(t);
			if(locked_here)
				winunlock(w);

#if defined(_WIN32) && !defined(__CYGWIN__)
			if(hwrite != INVALID_HANDLE_VALUE && out != nil && nout > 0){
				DWORD wr;
				WriteFile(hwrite, out, nout, &wr, nil);
			}
#else
			ptywritefd(ptyfd, out, nout);
#endif
			free(out);
			return;
		}
		win_flush_draft(w, 1);	/* no selection: whole draft, stay holding */
	}else{
		wincommit(w, t);
		if(q1 > q0){
			cut(t, t, nil, TRUE, FALSE, nil, 0);	/* snarf without deleting */
			if(!(q0 == w->ptyboundary && q1 == t->file->b.nc)){
				textsetselect(t, t->file->b.nc, t->file->b.nc);
				paste(t, t, nil, TRUE, TRUE, nil, 0);
			}
		}else if(w->ptyboundary >= t->file->b.nc){
			textsetselect(t, t->file->b.nc, t->file->b.nc);
			paste(t, t, nil, TRUE, TRUE, nil, 0);
		}
		win_flush_draft(w, 1);
		textsetselect(t, t->file->b.nc, t->file->b.nc);
		textshow(t, t->file->b.nc, t->file->b.nc, 1);
	}

	textscrdraw(t);
	if(locked_here)
		winunlock(w);
}

/*
 * Seed the Win tag with Hold/Send controls in the user region (right of '|',
 * so winsettag's left-half management never removes them).
 */
void
winseedtagcontrols(Window *w)
{
	Text *t = &w->tag;
	Rune *ins;
	int ni, hasbar;
	uint nc, i;

	wincommit(w, t);
	nc = t->file->b.nc;
	hasbar = 0;
	for(i = 0; i < nc; i++){
		Rune r;

		bufread(&t->file->b, i, &r, 1);
		if(r == '|'){
			hasbar = 1;
			break;
		}
	}
	if(!hasbar){
		Rune rbar[3] = { ' ', '|', ' ' };

		textinsert(t, nc, rbar, 3, TRUE);
		nc += 3;
	}
	ins = bytetorune(" Hold Send", &ni);
	textinsert(t, nc, ins, ni, TRUE);
	free(ins);
	textscrdraw(t);
}

static int
runeieq(Rune *a, int na, char *b)
{
	int i;
	Rune r;

	for(i = 0; b[i] != '\0'; i++){
		if(i >= na)
			return 0;
		r = a[i];
		if(r >= 'A' && r <= 'Z')
			r += 'a' - 'A';
		if(r != (Rune)b[i])
			return 0;
	}
	return i == na;
}

/*
 * Scroll / Noscroll command: toggle or set PTY autoscroll.
 * In a Win window, affects that window; in the top/column tag, affects globalptyscroll.
 */
void
winscroll(Text *et, Text *_0, Text *_1, int flag1, int _3, Rune *arg, int narg)
{
	Window *w;
	int *target, newval;

	USED(_0); USED(_1); USED(_3);

	if(arg == nil)
		narg = 0;

	while(narg > 0 && (arg[0] == ' ' || arg[0] == '\t' || arg[0] == '\n')){
		arg++;
		narg--;
	}
	while(narg > 0 && (arg[narg-1] == ' ' || arg[narg-1] == '\t' || arg[narg-1] == '\n'))
		narg--;

	w = (et != nil) ? et->w : nil;
	if(w == nil)
		target = &globalptyscroll;
	else if(w->ptyfd >= 0)
		target = &w->ptyscroll;
	else
		return;

	if(flag1 == 0)
		newval = FALSE;
	else if(narg > 0){
		if(runeieq(arg, narg, "on") || runeieq(arg, narg, "1"))
			newval = TRUE;
		else if(runeieq(arg, narg, "off") || runeieq(arg, narg, "0"))
			newval = FALSE;
		else{
			warning(nil, "Scroll: expected ON or OFF\n");
			return;
		}
	}else
		newval = !*target;

	*target = newval;

	/* Snap to the latest output when turning autoscroll back on */
	if(w != nil){
		if(w->ptyscroll){
			wincommit(w, &w->body);
			textshow(&w->body, w->body.file->b.nc, w->body.file->b.nc, 1);
			textscrdraw(&w->body);
		}
		winsettag(w);
	}
}
