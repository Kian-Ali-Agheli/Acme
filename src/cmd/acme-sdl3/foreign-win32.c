#include "foreign-backend.h"
#include "foreign-menu.h"
#include <stdio.h>
#ifdef _WIN32
/* Pure Win32 TU: nothing from plan9's headers beyond foreign-backend.h
 * (stddef-only) and appicon.h (plain ints) is used, so keep plan9
 * types OUT entirely -- this avoids all four classic collisions
 * (Rectangle fn-vs-typedef, Point, min/max macros, uchar). */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef unsigned char uchar;	/* plan9 spelling used below */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <io.h>
#include <fcntl.h>
#include <stdint.h>
#include <ctype.h>

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

#define ACME_CLIP_MAX	(4 * 1024 * 1024)
#define CONTAINER_CLASS	L"AcmeEmbedContainer"

/*
 * App icon (anvil in Acme colors) for the taskbar / ALT-TAB.
 * appicon.h stores premultiplied ARGB (0xAARRGGBB); Win32 wants
 * un-premultiplied BGRA in a 32bpp DIB, converted here.  Hosts are
 * built lazily once and reused; applied to the window class (covers
 * all future embed containers) and to the SDL host window (taskbar
 * tile).  Sizes: 16 (titlebar/small), 32 (classic), 48/64 (jumbo
 * taskbar views) -- created only as the system asks for each scale.
 */
#include "appicon.h"

typedef struct Win32IconCache Win32IconCache;
struct Win32IconCache {
	int	inited;
	HICON	by_size[9];	/* indexed by log2(width)-3: 8..256 */
};

static Win32IconCache w32_icons;

/* Native menubar scanning (definitions near the backend table; used by
 * attach_child_on_worker as soon as a child window lands) */
struct FMBuilder;
typedef struct Win32Slot Win32Slot;
static void win32_menu_scan(HMENU hm, FMBuilder *b, int depth);
static void win32_slot_feed_menu(Win32Slot *s, HMENU hm);

static HICON
w32_icon_for(int width)
{
	BITMAPV5HEADER bi;
	HBITMAP cmask, ccolor;
	uchar *bits, *dst;
	const AppIcon *ic;
	HICON h;
	int i, idx, slot;

	/* Prefer the icon linked into the binary as resource id 1
	 * (acme.rc + acme.ico): sharper multi-res scaling, one code path
	 * for taskbar/titlebar, and it doubles as the explorer icon. */
	h = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1),
		IMAGE_ICON, width, width, LR_DEFAULTCOLOR);
	if(h != NULL){
		slot = 0;
		for(i = width; i > 8; i >>= 1)
			slot++;
		if(slot < 0 || slot >= 9)
			slot = 0;
		if(w32_icons.by_size[slot] == NULL)
			w32_icons.by_size[slot] = h;
		else if(w32_icons.by_size[slot] != h)
			DestroyIcon(h);	/* cached one wins */
		return w32_icons.by_size[slot];
	}

	idx = -1;
	for(i = 0; i < NAPPICON; i++)
		if(appicons[i].w == width)
			idx = i;
	if(idx < 0){
		/* nearest size fallback: pick smallest larger, else largest */
		for(i = 0; i < NAPPICON; i++)
			if(appicons[i].w >= width)
				break;
		idx = i < NAPPICON ? i : NAPPICON - 1;
		width = appicons[idx].w;
	}
	slot = 0;
	for(i = width; i > 8; i >>= 1)
		slot++;
	if(slot < 0 || slot >= 9)
		slot = 0;
	if(w32_icons.by_size[slot] != NULL)
		return w32_icons.by_size[slot];

	ic = &appicons[idx];
	memset(&bi, 0, sizeof bi);
	bi.bV5Size = sizeof bi;
	bi.bV5Width = ic->w;
	bi.bV5Height = -ic->h;		/* negative: top-down rows (px[]) */
	bi.bV5Planes = 1;
	bi.bV5BitCount = 32;
	bi.bV5Compression = BI_BITFIELDS;
	bi.bV5RedMask = 0x00FF0000;
	bi.bV5GreenMask = 0x0000FF00;
	bi.bV5BlueMask = 0x000000FF;
	bi.bV5AlphaMask = 0xFF000000;

	cmask = NULL;
	ccolor = CreateDIBSection(NULL, (BITMAPINFO*)&bi, DIB_RGB_COLORS,
		(void**)&bits, NULL, 0);
	if(ccolor == NULL)
		return NULL;
	/* top-down rows after the double-height trick: fill directly */
	for(i = 0; i < ic->w * ic->h; i++){
		unsigned int p = ic->px[i];
		uchar a = (uchar)((p >> 24) & 0xFF);
		uchar r = (uchar)((p >> 16) & 0xFF);
		uchar g = (uchar)((p >> 8) & 0xFF);
		uchar b = (uchar)(p & 0xFF);

		if(a){			/* un-premultiply */
			r = (uchar)(r * 255 / a);
			g = (uchar)(g * 255 / a);
			b = (uchar)(b * 255 / a);
		}
		dst = bits + (size_t)i * 4;
		dst[0] = b;
		dst[1] = g;
		dst[2] = r;
		dst[3] = a;
	}
	/* CreateIconIndirect requires a valid monochrome mask even for
	 * 32bpp alpha icons: an all-opaque mask keeps every path honest. */
	cmask = CreateBitmap(ic->w, ic->h, 1, 1, NULL);
	if(cmask == NULL){
		DeleteObject(ccolor);
		return NULL;
	}
	h = CreateIconIndirect(&(ICONINFO){
		.fIcon = TRUE, .xHotspot = 0, .yHotspot = 0,
		.hbmMask = cmask, .hbmColor = ccolor,
	});
	DeleteObject(cmask);
	DeleteObject(ccolor);
	if(h == NULL)
		return NULL;
	w32_icons.by_size[slot] = h;
	return h;
}

static void
w32_apply_icons(HWND hwnd)
{
	HICON big, small;

	if(hwnd == NULL)
		return;
	big = w32_icon_for(32);
	small = w32_icon_for(16);
	if(big != NULL)
		SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)big);
	if(small != NULL)
		SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)small);
}

typedef HRESULT (WINAPI *DwmGetWindowAttributeFn)(HWND, DWORD, PVOID, DWORD);

typedef struct Win32Slot Win32Slot;
struct Win32Slot
{
	HWND		container;
	HWND		child;
	HWND		pending_adopt;	/* initial HWND for Embed -id */
	HANDLE		job;
	HANDLE		hproc;
	DWORD		pid;
	DWORD		child_pid;
	int		owns_job;
	int		adopted;
	int		auto_adopted;
	int		ever_mapped;

	LONG_PTR	saved_style;
	LONG_PTR	saved_exstyle;
	int		styles_saved;

	int		x, y, w, h;
	int		visible;
	int		geom_dirty;
	int		undock_req;
	int		destroy_req;
	int		kill_req;

	HWND		*snap;
	int		nsnap;
	int		snap_cap;
	char		*cmdname;
	char		*title;
	void		*menu;		/* ForeignMenu* fed from the child's HMENU */
	HMENU		saved_menu;	/* captured BEFORE WS_CHILD/SetParent */

	int		reacquiring;
	int		scan_over;
	int		exited;
	DWORD		exit_code;
	ULONGLONG	deadline_ms;
	ULONGLONG	exit_at_ms;
	int		unmap_pending;
	ULONGLONG	unmap_at_ms;
	int		poke_pending;
	ULONGLONG	poke_at_ms;

	int		exit_state;	/* 0=running, 1=clean close, -1=error */
	char		errbuf[256];

	Win32Slot	*next;
	Win32Slot	*pending_next;
};

typedef struct Win32Launch Win32Launch;
struct Win32Launch
{
	HANDLE		job;
	HANDLE		hproc;
	DWORD		pid;
	ULONGLONG	deadline_ms;
	int		exited;
	ULONGLONG	exit_at_ms;
	HWND		*snap;
	int		nsnap;
	int		snap_cap;
	Win32Launch	*next;
};

typedef struct HwndList HwndList;
struct HwndList
{
	HWND	*v;
	int	n;
	int	cap;
};

static CRITICAL_SECTION		w32_cs;
static int			w32_cs_init;
static int			w32_started;
static int			w32_debug;
static volatile LONG		w32_stopping;
static HWND			w32_host;
static double			w32_sx = 1.0, w32_sy = 1.0;
static HANDLE			w32_thread;
static HANDLE			w32_wake_event;
static HANDLE			w32_ready_event;
static int			w32_notify_pipe[2] = { -1, -1 };
static volatile LONG		w32_notify_pending;
static DwmGetWindowAttributeFn	pDwmGetWindowAttribute;

static Win32Slot		*w32_slots;
static Win32Slot		*w32_pending_head, *w32_pending_tail;
static Win32Launch		*w32_launches;
static HwndList			w32_ignored;

/* Focus / unfocus requests */
static Win32Slot		*w32_focus_target;
static int			w32_focus_req;
static int			w32_unfocus_req;
static int			w32_focus_hold;
static ULONGLONG		w32_focus_hold_until;

/* Blocking selection read (for | and >) */
static CRITICAL_SECTION		w32_sel_cs;
static CONDITION_VARIABLE	w32_sel_cv;
static int			w32_sel_req_id;
static int			w32_sel_done_id;
static Win32Slot		*w32_sel_slot;
static char			*w32_sel_buf;
static size_t			w32_sel_len;
static int			w32_sel_state;	/* 0=idle, 1=wait focus, 2=wait clip change */
static DWORD			w32_sel_seq_before;
static ULONGLONG		w32_sel_at_ms;

/* Paste / non-destructive clipboard swap (for Paste, |, <) */
static Win32Slot		*w32_paste_slot;
static int			w32_paste_req;		/* 1=paste/delete, 2=swap+paste */
static int			w32_paste_delete;
static int			w32_paste_pending;	/* 1=waiting to send keys */
static ULONGLONG		w32_paste_at_ms;
static char			*w32_paste_staged;
static size_t			w32_paste_staged_len;
static wchar_t			*w32_clip_backup;
static int			w32_clip_backup_valid;
static int			w32_clip_restore_pending;
static ULONGLONG		w32_clip_restore_at_ms;

static volatile LONG		w32_winevent_dirty;

static ULONGLONG
now_ms(void)
{
	return GetTickCount64();
}

static void
w32_wake(void)
{
	if(w32_wake_event != NULL)
		SetEvent(w32_wake_event);
}

static void
w32_notify_acme(void)
{
	if(w32_notify_pipe[1] >= 0 && InterlockedExchange(&w32_notify_pending, 1) == 0){
		char b = 'w';
		int r = _write(w32_notify_pipe[1], &b, 1);
		(void)r;
	}
}

static wchar_t*
utf8_to_wide(const char *s)
{
	int n;
	wchar_t *w;

	if(s == NULL)
		return NULL;
	n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	if(n <= 0)
		return NULL;
	w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
	if(w == NULL)
		return NULL;
	MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
	return w;
}

static char*
wide_to_utf8(const wchar_t *w, size_t *outlen)
{
	int n;
	char *s;

	if(outlen != NULL)
		*outlen = 0;
	if(w == NULL)
		return NULL;
	n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
	if(n <= 0)
		return NULL;
	s = (char*)malloc((size_t)n);
	if(s == NULL)
		return NULL;
	WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
	if(outlen != NULL)
		*outlen = (size_t)(n - 1);
	return s;
}

static void
scale_rect(int x, int y, int w, int h, int *sx, int *sy, int *sw, int *sh)
{
	*sx = (int)(x * w32_sx + 0.5);
	*sy = (int)(y * w32_sy + 0.5);
	*sw = (int)(w * w32_sx + 0.5);
	*sh = (int)(h * w32_sy + 0.5);
	if(*sw < 1) *sw = 1;
	if(*sh < 1) *sh = 1;
}

static void
hwnd_list_push_unique(HwndList *l, HWND h)
{
	int i;

	if(h == NULL)
		return;
	for(i = 0; i < l->n; i++)
		if(l->v[i] == h)
			return;
	if(l->n >= l->cap){
		int ncap = l->cap > 0 ? l->cap * 2 : 64;
		HWND *nv = (HWND*)realloc(l->v, (size_t)ncap * sizeof(HWND));
		if(nv == NULL)
			return;
		l->v = nv;
		l->cap = ncap;
	}
	l->v[l->n++] = h;
}

static int
hwnd_in_array(const HWND *arr, int n, HWND h)
{
	int i;

	for(i = 0; i < n; i++)
		if(arr[i] == h)
			return 1;
	return 0;
}

static void
ignore_hwnd_locked(HWND h)
{
	hwnd_list_push_unique(&w32_ignored, h);
}

static void
unignore_hwnd_locked(HWND h)
{
	int i;

	for(i = 0; i < w32_ignored.n; i++){
		if(w32_ignored.v[i] == h){
			w32_ignored.v[i] = w32_ignored.v[--w32_ignored.n];
			return;
		}
	}
}

static int
is_ignored_hwnd_locked(HWND h)
{
	return hwnd_in_array(w32_ignored.v, w32_ignored.n, h);
}

static int
slot_owns_hwnd_locked(HWND h)
{
	Win32Slot *s;

	if(h == NULL)
		return 0;
	if(h == w32_host)
		return 1;
	for(s = w32_slots; s != NULL; s = s->next){
		if(s->container == h || s->child == h || s->pending_adopt == h)
			return 1;
	}
	return 0;
}

static int
is_window_cloaked(HWND h)
{
	DWORD cloaked = 0;

	if(pDwmGetWindowAttribute == NULL)
		return 0;
	if(SUCCEEDED(pDwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked)))
		return cloaked != 0;
	return 0;
}

static int
is_embeddable_toplevel(HWND h)
{
	LONG_PTR style, exstyle;
	RECT r;

	if(h == NULL || h == w32_host || !IsWindow(h))
		return 0;
	if(!IsWindowVisible(h) || IsIconic(h))
		return 0;
	if(GetWindow(h, GW_OWNER) != NULL)
		return 0;
	style = GetWindowLongPtrW(h, GWL_STYLE);
	exstyle = GetWindowLongPtrW(h, GWL_EXSTYLE);
	if((style & WS_CHILD) != 0)
		return 0;
	if((exstyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0)
		return 0;
	if(is_window_cloaked(h))
		return 0;
	if(!GetWindowRect(h, &r) || (r.right - r.left) <= 1 || (r.bottom - r.top) <= 1)
		return 0;
	return 1;
}

static BOOL CALLBACK
enum_toplevel_cb(HWND h, LPARAM lp)
{
	HwndList *l = (HwndList*)lp;

	if(is_embeddable_toplevel(h))
		hwnd_list_push_unique(l, h);
	return TRUE;
}

static int
collect_toplevels(HWND **out)
{
	HwndList l;

	memset(&l, 0, sizeof l);
	EnumWindows(enum_toplevel_cb, (LPARAM)&l);
	*out = l.v;
	return l.n;
}

/* Query whether a Job Object contains a given PID, and/or count active PIDs. */
static int
job_query_pid(HANDLE job, DWORD target_pid, int *out_count)
{
	BYTE buf[4096];
	JOBOBJECT_BASIC_PROCESS_ID_LIST *list = (JOBOBJECT_BASIC_PROCESS_ID_LIST*)buf;
	DWORD i;

	if(out_count != NULL)
		*out_count = -1;
	if(job == NULL)
		return 0;
	memset(buf, 0, sizeof buf);
	if(!QueryInformationJobObject(job, JobObjectBasicProcessIdList,
		buf, sizeof buf, NULL)){
		if(GetLastError() != ERROR_MORE_DATA)
			return 0;
	}
	if(out_count != NULL)
		*out_count = (int)list->NumberOfProcessIdsInList;
	if(target_pid == 0)
		return 0;
	for(i = 0; i < list->NumberOfProcessIdsInList; i++){
		if((DWORD)list->ProcessIdList[i] == target_pid)
			return 1;
	}
	return 0;
}

/* Fallback parent-PID walk when a process could not be placed in a Job Object. */
static int
pid_is_descendant(DWORD cand, DWORD ancestor)
{
	HANDLE snap;
	PROCESSENTRY32W pe;
	DWORD cur = cand;
	int depth;

	if(cand == 0 || ancestor == 0)
		return 0;
	if(cand == ancestor)
		return 1;
	snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if(snap == INVALID_HANDLE_VALUE)
		return 0;
	for(depth = 0; depth < 16 && cur > 0; depth++){
		DWORD ppid = 0;
		pe.dwSize = sizeof pe;
		if(Process32FirstW(snap, &pe)){
			do{
				if(pe.th32ProcessID == cur){
					ppid = pe.th32ParentProcessID;
					break;
				}
			}while(Process32NextW(snap, &pe));
		}
		if(ppid == 0 || ppid == cur)
			break;
		if(ppid == ancestor){
			CloseHandle(snap);
			return 1;
		}
		cur = ppid;
	}
	CloseHandle(snap);
	return 0;
}

static int
hwnd_matches_owner(HWND h, HANDLE job, DWORD root_pid)
{
	DWORD wpid = 0;

	GetWindowThreadProcessId(h, &wpid);
	if(wpid == 0)
		return 0;
	if(job != NULL && job_query_pid(job, wpid, NULL))
		return 1;
	if(root_pid != 0 && pid_is_descendant(wpid, root_pid))
		return 1;
	return 0;
}

static void
get_process_basename(DWORD pid, char *out, size_t outsz)
{
	HANDLE hp;
	wchar_t wpath[MAX_PATH];
	DWORD sz = MAX_PATH;
	wchar_t *base, *dot;
	char *u8;
	size_t i;

	out[0] = '\0';
	if(pid == 0)
		return;
	hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if(hp == NULL)
		return;
	if(QueryFullProcessImageNameW(hp, 0, wpath, &sz)){
		base = wcsrchr(wpath, L'\\');
		base = base ? base + 1 : wpath;
		dot = wcsrchr(base, L'.');
		if(dot != NULL && _wcsicmp(dot, L".exe") == 0)
			*dot = L'\0';
		u8 = wide_to_utf8(base, NULL);
		if(u8 != NULL){
			for(i = 0; u8[i] != '\0' && i + 1 < outsz; i++){
				unsigned char c = (unsigned char)u8[i];
				out[i] = (c <= ' ' || c == 0x7f) ? '-' : (char)c;
			}
			out[i] = '\0';
			free(u8);
		}
	}
	CloseHandle(hp);
}

static void
pick_window_name(HWND h, char *out, size_t outsz)
{
	DWORD wpid = 0;
	wchar_t wtitle[128];
	char *u8;
	size_t i;

	GetWindowThreadProcessId(h, &wpid);
	get_process_basename(wpid, out, outsz);
	if(out[0] != '\0')
		return;
	if(GetWindowTextW(h, wtitle, (int)(sizeof wtitle / sizeof wtitle[0])) > 0){
		u8 = wide_to_utf8(wtitle, NULL);
		if(u8 != NULL){
			for(i = 0; u8[i] != '\0' && i + 1 < outsz; i++){
				unsigned char c = (unsigned char)u8[i];
				out[i] = (c <= ' ' || c == 0x7f) ? '-' : (char)c;
			}
			out[i] = '\0';
			free(u8);
			if(out[0] != '\0')
				return;
		}
	}
	snprintf(out, outsz, "window");
}

static char*
slot_cmdname(const char *cmd)
{
	char buf[256], *base, *dot, *p;
	size_t i;
	int quoted = 0;

	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	if(*cmd == '"' || *cmd == '\''){
		quoted = *cmd++;
		for(p = buf; p < buf + sizeof buf - 1 && *cmd && *cmd != quoted;)
			*p++ = *cmd++;
	}else{
		for(p = buf; p < buf + sizeof buf - 1 && *cmd && *cmd != ' ' && *cmd != '\t';)
			*p++ = *cmd++;
	}
	*p = '\0';
	base = strrchr(buf, '\\');
	if(strrchr(buf, '/') > base)
		base = strrchr(buf, '/');
	base = base ? base + 1 : buf;
	dot = strrchr(base, '.');
	if(dot != NULL && _stricmp(dot, ".exe") == 0)
		*dot = '\0';
	for(i = 0; base[i] != '\0'; i++)
		base[i] = (char)tolower((unsigned char)base[i]);
	return _strdup(base);
}

static char*
expand_cmd_wid(const char *cmd, unsigned long long wid)
{
	char idbuf[32];
	size_t idlen, len = 0;
	const char *p;
	char *out, *q;

	snprintf(idbuf, sizeof idbuf, "0x%llx", wid);
	idlen = strlen(idbuf);
	for(p = cmd; *p; p++){
		if(p[0] == '%' && p[1] == 'w'){
			len += idlen;
			p++;
		}else
			len++;
	}
	out = (char*)malloc(len + 1);
	if(out == NULL)
		return NULL;
	for(p = cmd, q = out; *p; p++){
		if(p[0] == '%' && p[1] == 'w'){
			memcpy(q, idbuf, idlen);
			q += idlen;
			p++;
		}else
			*q++ = *p;
	}
	*q = '\0';
	return out;
}

static void
slot_finish_locked(Win32Slot *s, int state, const char *err)
{
	if(s == NULL || s->exit_state != 0)
		return;
	s->exit_state = state;
	if(state < 0 && err != NULL && err[0] != '\0')
		snprintf(s->errbuf, sizeof s->errbuf, "%s", err);
	else
		s->errbuf[0] = '\0';
	w32_notify_acme();
}

static void
focus_hwnd(HWND child)
{
	DWORD cur_tid, dst_tid;

	if(child == NULL || !IsWindow(child))
		return;
	cur_tid = GetCurrentThreadId();
	dst_tid = GetWindowThreadProcessId(child, NULL);
	/* The embedded child just took input: drop any phantom modifier
	 * or button state SDL3 tracked while Acme owned the keyboard. */
	sdl3_reset_input_state();
	if(dst_tid != 0 && dst_tid != cur_tid){
		AttachThreadInput(cur_tid, dst_tid, TRUE);
		SetFocus(child);
		AttachThreadInput(cur_tid, dst_tid, FALSE);
	}else{
		SetFocus(child);
	}
}

static void
unfocus_to_host(void)
{
	DWORD host_tid, cur_tid;
	GUITHREADINFO gti;
	Win32Slot *s;
	int focused_in_slot = 0;

	if(w32_host == NULL || !IsWindow(w32_host))
		return;
	memset(&gti, 0, sizeof gti);
	gti.cbSize = sizeof gti;
	if(!GetGUIThreadInfo(0, &gti) || gti.hwndFocus == NULL)
		return;
	if(gti.hwndFocus == w32_host)
		return;

	EnterCriticalSection(&w32_cs);
	for(s = w32_slots; s != NULL; s = s->next){
		if(s->child != NULL && (gti.hwndFocus == s->child || IsChild(s->child, gti.hwndFocus))){
			focused_in_slot = 1;
			break;
		}
	}
	LeaveCriticalSection(&w32_cs);
	if(!focused_in_slot)
		return;

	cur_tid = GetCurrentThreadId();
	host_tid = GetWindowThreadProcessId(w32_host, NULL);
	if(host_tid != 0 && host_tid != cur_tid){
		AttachThreadInput(cur_tid, host_tid, TRUE);
		SetFocus(w32_host);
		AttachThreadInput(cur_tid, host_tid, FALSE);
	}else{
		SetFocus(w32_host);
	}
}

static LRESULT CALLBACK
container_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch(msg){
	case WM_PARENTNOTIFY:
		if(LOWORD(wp) == WM_LBUTTONDOWN || LOWORD(wp) == WM_RBUTTONDOWN
		|| LOWORD(wp) == WM_MBUTTONDOWN){
			HWND child = GetWindow(hwnd, GW_CHILD);
			if(child != NULL)
				focus_hwnd(child);
		}
		break;
	case WM_LBUTTONDOWN:
		{
			HWND child = GetWindow(hwnd, GW_CHILD);
			if(child != NULL)
				focus_hwnd(child);
		}
		return 0;
	case WM_ERASEBKGND:
		{
			RECT r;
			GetClientRect(hwnd, &r);
			FillRect((HDC)wp, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
			return 1;
		}
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void CALLBACK
winevent_cb(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject,
	LONG idChild, DWORD tid, DWORD time)
{
	(void)hook; (void)event; (void)hwnd; (void)idChild; (void)tid; (void)time;
	if(idObject == OBJID_WINDOW){
		InterlockedExchange(&w32_winevent_dirty, 1);
		w32_wake();
	}
}

static HWND
create_container_on_worker(int sx, int sy, int sw, int sh, int visible)
{
	DWORD style = WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN
		| (visible ? WS_VISIBLE : 0);

	return CreateWindowExW(0, CONTAINER_CLASS, L"", style,
		sx, sy, sw, sh, w32_host, NULL, GetModuleHandleW(NULL), NULL);
}

static void
apply_slot_geometry_on_worker(Win32Slot *s)
{
	HWND container, child;
	int x, y, w, h, vis, sx, sy, sw, sh;

	EnterCriticalSection(&w32_cs);
	container = s->container;
	child = s->child;
	x = s->x; y = s->y; w = s->w; h = s->h;
	vis = s->visible;
	s->geom_dirty = 0;
	LeaveCriticalSection(&w32_cs);

	scale_rect(x, y, w, h, &sx, &sy, &sw, &sh);
	if(container == NULL){
		container = create_container_on_worker(sx, sy, sw, sh, vis && w > 0 && h > 0);
		EnterCriticalSection(&w32_cs);
		s->container = container;
		LeaveCriticalSection(&w32_cs);
	}
	if(container == NULL)
		return;
	if(!vis || w <= 0 || h <= 0){
		ShowWindow(container, SW_HIDE);
		return;
	}
	SetWindowPos(container, HWND_TOP, sx, sy, sw, sh,
		SWP_SHOWWINDOW | SWP_NOACTIVATE);
	if(child != NULL && IsWindow(child)){
		SetWindowPos(child, NULL, 0, 0, sw, sh,
			SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
	}
}

static void
attach_child_on_worker(Win32Slot *s, HWND child)
{
	HWND container;
	HMENU hmenu;
	LONG_PTR style, exstyle, new_style, new_exstyle;
	int x, y, w, h, vis, sx, sy, sw, sh;
	DWORD cpid = 0;

	if(child == NULL || !IsWindow(child))
		return;

	EnterCriticalSection(&w32_cs);
	container = s->container;
	x = s->x; y = s->y; w = s->w; h = s->h;
	vis = s->visible;
	LeaveCriticalSection(&w32_cs);

	scale_rect(x, y, w, h, &sx, &sy, &sw, &sh);
	if(container == NULL){
		container = create_container_on_worker(sx, sy, sw, sh, vis && w > 0 && h > 0);
		EnterCriticalSection(&w32_cs);
		s->container = container;
		LeaveCriticalSection(&w32_cs);
	}
	if(container == NULL)
		return;

	GetWindowThreadProcessId(child, &cpid);
	/* The menubar handle must be captured BEFORE the window becomes a
	 * WS_CHILD: GetMenu() on child windows is undefined (NULL or a
	 * control id), and reparenting never re-establishes it reliably. */
	hmenu = GetMenu(child);
	style = GetWindowLongPtrW(child, GWL_STYLE);
	exstyle = GetWindowLongPtrW(child, GWL_EXSTYLE);

	new_style = (style & ~(WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX
		| WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME))
		| WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
	new_exstyle = exstyle & ~(WS_EX_APPWINDOW | WS_EX_WINDOWEDGE
		| WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME);

	SetWindowLongPtrW(child, GWL_STYLE, new_style);
	SetWindowLongPtrW(child, GWL_EXSTYLE, new_exstyle);
	SetParent(child, container);

	if(vis && w > 0 && h > 0)
		SetWindowPos(container, HWND_TOP, sx, sy, sw, sh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
	else
		ShowWindow(container, SW_HIDE);

	SetWindowPos(child, NULL, 0, 0, sw, sh,
		SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);

	EnterCriticalSection(&w32_cs);
	s->child = child;
	s->child_pid = cpid;
	s->saved_style = style;
	s->saved_exstyle = exstyle;
	s->styles_saved = 1;
	s->saved_menu = hmenu;
	s->ever_mapped = 1;
	s->reacquiring = 0;
	s->scan_over = 0;
	s->unmap_pending = 0;
	s->poke_pending = 1;
	s->poke_at_ms = now_ms() + 150;
	LeaveCriticalSection(&w32_cs);

	/* Import whatever menubar the app brought: tokens appear in the
	 * tag bar immediately, and w32_notify_acme() inside wakes Acme. */
	if(hmenu != NULL)
		win32_slot_feed_menu(s, hmenu);

	if(w32_debug)
		fprintf(stderr, "foreign-win32: attach child=0x%p -> container=0x%p pid=%lu geom=%dx%d menu=%p\n",
			(void*)child, (void*)container, (unsigned long)cpid, sw, sh, (void*)hmenu);
}

static void
undock_child_on_worker(Win32Slot *s)
{
	HWND child, container;
	LONG_PTR style, exstyle;
	int styles_saved, sx, sy, sw, sh;
	POINT pt;

	EnterCriticalSection(&w32_cs);
	child = s->child;
	container = s->container;
	style = s->saved_style;
	exstyle = s->saved_exstyle;
	styles_saved = s->styles_saved;
	scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
	s->child = NULL;
	if(child != NULL)
		ignore_hwnd_locked(child);
	LeaveCriticalSection(&w32_cs);

	if(child == NULL || !IsWindow(child))
		return;
	pt.x = sx;
	pt.y = sy;
	ClientToScreen(w32_host, &pt);
	if(container != NULL)
		ShowWindowAsync(container, SW_HIDE);
	SetParent(child, NULL);
	if(styles_saved){
		SetWindowLongPtrW(child, GWL_STYLE, style);
		SetWindowLongPtrW(child, GWL_EXSTYLE, exstyle);
	}
	SetWindowPos(child, HWND_TOP, pt.x, pt.y, sw, sh,
		SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
}

/* Clipboard helpers (always called from worker thread) */
static wchar_t*
clip_read_wide(void)
{
	HANDLE h;
	const wchar_t *src;
	wchar_t *copy = NULL;
	int tries;

	/* The clipboard is a momentary-lock resource shared with every
	 * app on the desktop: retry briefly instead of failing a whole
	 * copy/paste because a browser held it for a millisecond. */
	for(tries = 0; ; tries++){
		if(OpenClipboard(NULL))
			break;
		if(tries >= 8)
			return NULL;
		Sleep(15);
	}
	h = GetClipboardData(CF_UNICODETEXT);
	if(h != NULL){
		src = (const wchar_t*)GlobalLock(h);
		if(src != NULL){
			copy = _wcsdup(src);
			GlobalUnlock(h);
		}
	}
	CloseClipboard();
	return copy;
}

static int
clip_write_wide(const wchar_t *w)
{
	int tries;
	size_t bytes;
	HGLOBAL hg;
	void *dst;

	for(tries = 0; ; tries++){
		if(OpenClipboard(w32_host))
			break;
		if(tries >= 8)
			return 0;
		Sleep(15);
	}
	EmptyClipboard();
	if(w != NULL){
		bytes = (wcslen(w) + 1) * sizeof(wchar_t);
		hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
		if(hg != NULL){
			dst = GlobalLock(hg);
			if(dst != NULL){
				memcpy(dst, w, bytes);
				GlobalUnlock(hg);
				if(SetClipboardData(CF_UNICODETEXT, hg) == NULL)
					GlobalFree(hg);
			}else{
				GlobalFree(hg);
			}
		}
	}
	CloseClipboard();
	return 1;
}

static void
clip_save_backup(void)
{
	if(w32_clip_backup_valid)
		return;
	w32_clip_backup = clip_read_wide();
	w32_clip_backup_valid = 1;
}

static void
clip_restore_backup(void)
{
	w32_clip_restore_pending = 0;
	if(!w32_clip_backup_valid)
		return;
	clip_write_wide(w32_clip_backup);
	free(w32_clip_backup);
	w32_clip_backup = NULL;
	w32_clip_backup_valid = 0;
}

/* Synthesized keys land in whatever window owns the keyboard:
 * make sure that is our host (and thereby the focused embed). */
static void
ensure_host_foreground(void)
{
	HWND fg = GetForegroundWindow();
	DWORD cur_tid, host_tid;

	if(w32_host == NULL || !IsWindow(w32_host))
		return;
	if(fg == w32_host)
		return;
	if(fg != NULL && IsChild(w32_host, fg))
		return;
	cur_tid = GetCurrentThreadId();
	host_tid = GetWindowThreadProcessId(w32_host, NULL);
	if(host_tid != 0 && host_tid != cur_tid)
		AttachThreadInput(cur_tid, host_tid, TRUE);
	BringWindowToTop(w32_host);
	SetForegroundWindow(w32_host);
	if(host_tid != 0 && host_tid != cur_tid)
		AttachThreadInput(cur_tid, host_tid, FALSE);
}

static void
send_key_combo(WORD vk, int with_ctrl)
{
	INPUT in[4];
	int n = 0;

	memset(in, 0, sizeof in);
	if(with_ctrl){
		in[n].type = INPUT_KEYBOARD;
		in[n].ki.wVk = VK_CONTROL;
		n++;
	}
	in[n].type = INPUT_KEYBOARD;
	in[n].ki.wVk = vk;
	n++;
	in[n].type = INPUT_KEYBOARD;
	in[n].ki.wVk = vk;
	in[n].ki.dwFlags = KEYEVENTF_KEYUP;
	n++;
	if(with_ctrl){
		in[n].type = INPUT_KEYBOARD;
		in[n].ki.wVk = VK_CONTROL;
		in[n].ki.dwFlags = KEYEVENTF_KEYUP;
		n++;
	}
	SendInput((UINT)n, in, sizeof(INPUT));
}

static void
complete_selection(const char *data, size_t len)
{
	char *copy = NULL;

	if(data != NULL && len > 0){
		if(len > ACME_CLIP_MAX)
			len = ACME_CLIP_MAX;
		copy = (char*)malloc(len + 1);
		if(copy != NULL){
			memcpy(copy, data, len);
			copy[len] = '\0';
		}else
			len = 0;
	}else
		len = 0;

	EnterCriticalSection(&w32_sel_cs);
	free(w32_sel_buf);
	w32_sel_buf = copy;
	w32_sel_len = len;
	w32_sel_done_id = w32_sel_req_id;
	WakeAllConditionVariable(&w32_sel_cv);
	LeaveCriticalSection(&w32_sel_cs);
}

static HWND
find_spawn_window_on_worker(Win32Slot *s)
{
	HWND *list = NULL, found = NULL;
	int n, i;
	HANDLE job;
	DWORD pid;
	char *cmdname;
	int reacq;

	n = collect_toplevels(&list);
	if(list == NULL)
		return NULL;

	EnterCriticalSection(&w32_cs);
	job = s->job;
	pid = s->pid;
	cmdname = s->cmdname ? _strdup(s->cmdname) : NULL;
	reacq = s->reacquiring;
	LeaveCriticalSection(&w32_cs);

	/* Stage 1: Job Object / PID-tree match */
	for(i = 0; i < n; i++){
		HWND h = list[i];
		int skip;

		EnterCriticalSection(&w32_cs);
		skip = slot_owns_hwnd_locked(h) || hwnd_in_array(s->snap, s->nsnap, h);
		LeaveCriticalSection(&w32_cs);
		if(skip)
			continue;
		if(hwnd_matches_owner(h, job, pid)){
			found = h;
			break;
		}
	}

	/* Stage 2: new-window diff matching executable basename */
	if(found == NULL && cmdname != NULL && cmdname[0] != '\0'){
		for(i = 0; i < n; i++){
			HWND h = list[i];
			DWORD wpid = 0;
			char pname[128];
			int skip;

			EnterCriticalSection(&w32_cs);
			skip = slot_owns_hwnd_locked(h) || hwnd_in_array(s->snap, s->nsnap, h);
			LeaveCriticalSection(&w32_cs);
			if(skip)
				continue;
			GetWindowThreadProcessId(h, &wpid);
			get_process_basename(wpid, pname, sizeof pname);
			if(pname[0] != '\0' && _stricmp(pname, cmdname) == 0){
				found = h;
				break;
			}
		}
	}

	/* Stage 3: initial spawn fallback if a single brand-new top-level appeared */
	if(found == NULL && !reacq){
		HWND single = NULL;
		int count = 0;
		for(i = 0; i < n; i++){
			HWND h = list[i];
			int skip;
			EnterCriticalSection(&w32_cs);
			skip = slot_owns_hwnd_locked(h) || hwnd_in_array(s->snap, s->nsnap, h)
				|| is_ignored_hwnd_locked(h);
			LeaveCriticalSection(&w32_cs);
			if(skip)
				continue;
			single = h;
			count++;
		}
		if(count == 1)
			found = single;
	}

	free(cmdname);
	free(list);
	return found;
}

static void
adopt_discovered_on_worker(HWND h, HANDLE owned_job, HANDLE owned_proc, DWORD owned_pid)
{
	Win32Slot *s;
	char name[128];

	pick_window_name(h, name, sizeof name);
	s = (Win32Slot*)calloc(1, sizeof *s);
	if(s == NULL)
		return;
	s->x = 0; s->y = 0; s->w = 640; s->h = 480;
	s->visible = 0; /* stay hidden until Acme places via win32_resize */
	s->auto_adopted = 1;
	s->job = owned_job;
	s->hproc = owned_proc;
	s->pid = owned_pid;
	s->owns_job = (owned_job != NULL || owned_pid != 0);
	s->title = _strdup(name);

	EnterCriticalSection(&w32_cs);
	s->next = w32_slots;
	w32_slots = s;
	LeaveCriticalSection(&w32_cs);

	attach_child_on_worker(s, h);

	EnterCriticalSection(&w32_cs);
	if(w32_pending_tail != NULL)
		w32_pending_tail->pending_next = s;
	else
		w32_pending_head = s;
	w32_pending_tail = s;
	LeaveCriticalSection(&w32_cs);

	w32_notify_acme();
	if(w32_debug)
		fprintf(stderr, "foreign-win32: auto-adopted hwnd=0x%p title=%s\n", (void*)h, name);
}

static void
scan_auto_adopt_on_worker(void)
{
	HWND *list = NULL;
	int n, i;

	EnterCriticalSection(&w32_cs);
	if(w32_slots == NULL && w32_launches == NULL){
		LeaveCriticalSection(&w32_cs);
		return;
	}
	LeaveCriticalSection(&w32_cs);

	n = collect_toplevels(&list);
	if(list == NULL)
		return;

	for(i = 0; i < n; i++){
		HWND h = list[i];
		HANDLE owned_job = NULL, owned_proc = NULL;
		DWORD owned_pid = 0;
		int matched = 0;
		Win32Launch **lp;
		Win32Slot *s;

		EnterCriticalSection(&w32_cs);
		if(slot_owns_hwnd_locked(h) || is_ignored_hwnd_locked(h)){
			LeaveCriticalSection(&w32_cs);
			continue;
		}
		/* 1. Pending win32_launch() */
		for(lp = &w32_launches; *lp != NULL; lp = &(*lp)->next){
			Win32Launch *l = *lp;
			if(hwnd_matches_owner(h, l->job, l->pid)){
				owned_job = l->job;
				owned_proc = l->hproc;
				owned_pid = l->pid;
				*lp = l->next;
				free(l->snap);
				free(l);
				matched = 1;
				break;
			}
		}
		/* 2. Secondary top-level window from an active Embed slot */
		if(!matched){
			for(s = w32_slots; s != NULL; s = s->next){
				if(s->child == NULL || s->destroy_req || s->exit_state != 0)
					continue;
				if(hwnd_matches_owner(h, s->job, s->pid)
				|| (s->child_pid != 0 && hwnd_matches_owner(h, NULL, s->child_pid))){
					matched = 1;
					break;
				}
			}
		}
		LeaveCriticalSection(&w32_cs);

		if(matched)
			adopt_discovered_on_worker(h, owned_job, owned_proc, owned_pid);
	}
	free(list);
}

static void
destroy_slot_on_worker(Win32Slot *s)
{
	HWND container, child;
	HANDLE job, hproc;
	int undock, killproc, adopted, stopping;
	void *menu = NULL;
	Win32Slot **pp;

	stopping = InterlockedCompareExchange(&w32_stopping, 0, 0) != 0;

	EnterCriticalSection(&w32_cs);
	if(s->menu != NULL){
		menu = s->menu;
		s->menu = NULL;
	}
	if(w32_paste_slot == s){
		w32_paste_slot = NULL;
		w32_paste_req = 0;
		w32_paste_pending = 0;
		free(w32_paste_staged);
		w32_paste_staged = NULL;
		w32_paste_staged_len = 0;
	}
	if(w32_sel_slot == s)
		w32_sel_slot = NULL;
	if(w32_focus_target == s){
		w32_focus_target = NULL;
		w32_focus_req = 0;
	}
	for(pp = &w32_slots; *pp != NULL; pp = &(*pp)->next){
		if(*pp == s){
			*pp = s->next;
			break;
		}
	}
	container = s->container;
	child = s->child;
	job = s->owns_job ? s->job : NULL;
	hproc = s->owns_job ? s->hproc : NULL;
	undock = s->undock_req;
	killproc = s->kill_req;
	adopted = s->adopted;
	LeaveCriticalSection(&w32_cs);

	/* Kill owned children FIRST during shutdown: notepad parked on a
	 * modal save dialog would otherwise eat the WM_CLOSE and wedge the
	 * cross-thread parent/child coupling below. */
	if(job != NULL && (killproc || (stopping && !adopted && !undock)))
		TerminateJobObject(job, 1);

	if(child != NULL && IsWindow(child)){
		if(undock || (adopted && !killproc)){
			/* Adopted or explicitly undocked windows survive: peel
			 * them back to their desktop life asynchronously. */
			undock_child_on_worker(s);
		}else{
			/* Everything here can block on the host (SDL) thread's
			 * queue: use the async variants so a blocked or dying
			 * host thread can never wedge the worker. */
			if(container != NULL)
				ShowWindowAsync(container, SW_HIDE);
			ShowWindowAsync(child, SW_HIDE);
			SetParent(child, NULL);
			PostMessageW(child, WM_CLOSE, 0, 0);
		}
	}
	if(container != NULL && IsWindow(container))
		DestroyWindow(container);

	if(hproc != NULL)
		CloseHandle(hproc);
	if(job != NULL)
		CloseHandle(job);

	free(s->snap);
	free(s->cmdname);
	free(s->title);
	free(s);

	if(menu != NULL)
		foreign_menu_destroy((ForeignMenu*)menu);
}

static void
service_clipboard_on_worker(ULONGLONG now)
{
	int want_sel;
	Win32Slot *sel_slot = NULL;

	EnterCriticalSection(&w32_sel_cs);
	want_sel = (w32_sel_req_id > w32_sel_done_id);
	LeaveCriticalSection(&w32_sel_cs);

	if(want_sel && w32_sel_state == 0){
		EnterCriticalSection(&w32_cs);
		sel_slot = w32_sel_slot;
		LeaveCriticalSection(&w32_cs);
		if(sel_slot == NULL || sel_slot->child == NULL || !IsWindow(sel_slot->child)){
			complete_selection(NULL, 0);
		}else{
			clip_save_backup();
			clip_write_wide(NULL);
			w32_sel_seq_before = GetClipboardSequenceNumber();
			focus_hwnd(sel_slot->child);
			w32_sel_state = 1;
			w32_sel_at_ms = now + 60;
		}
	}else if(w32_sel_state == 1 && now >= w32_sel_at_ms){
		w32_sel_state = 2;
		w32_sel_at_ms = now + 280;
		ensure_host_foreground();
		send_key_combo('C', 1);
	}else if(w32_sel_state == 2){
		if(GetClipboardSequenceNumber() != w32_sel_seq_before){
			wchar_t *w = clip_read_wide();
			size_t len = 0;
			char *u8 = wide_to_utf8(w, &len);
			free(w);
			w32_sel_state = 0;
			clip_restore_backup();
			complete_selection(u8, len);
			free(u8);
		}else if(now >= w32_sel_at_ms){
			w32_sel_state = 0;
			clip_restore_backup();
			complete_selection(NULL, 0);
		}
	}

	/* Paste / pastetext */
	{
		int preq = 0, pdel = 0;
		Win32Slot *pslot = NULL;
		char *staged = NULL;

		EnterCriticalSection(&w32_cs);
		if(w32_paste_req != 0){
			preq = w32_paste_req;
			pdel = w32_paste_delete;
			pslot = w32_paste_slot;
			staged = w32_paste_staged;
			w32_paste_req = 0;
			w32_paste_staged = NULL;
			w32_paste_staged_len = 0;
		}
		LeaveCriticalSection(&w32_cs);

		if(preq != 0){
			if(pslot != NULL && pslot->child != NULL && IsWindow(pslot->child)){
				if(preq == 2 && staged != NULL){
					wchar_t *w = utf8_to_wide(staged);
					clip_save_backup();
					clip_write_wide(w);
					free(w);
					w32_clip_restore_pending = 1;
					w32_clip_restore_at_ms = now + 600;
				}
				focus_hwnd(pslot->child);
				w32_paste_pending = 1;
				w32_paste_delete = pdel;
				w32_paste_at_ms = now + 80;
			}
			free(staged);
		}
	}

	if(w32_paste_pending && now >= w32_paste_at_ms){
		w32_paste_pending = 0;
		EnterCriticalSection(&w32_cs);
		w32_focus_hold = 1;
		w32_focus_hold_until = now + 350;
		LeaveCriticalSection(&w32_cs);
		ensure_host_foreground();
		send_key_combo(w32_paste_delete ? VK_DELETE : 'V', !w32_paste_delete);
	}

	if(w32_clip_restore_pending && now >= w32_clip_restore_at_ms)
		clip_restore_backup();
}

static DWORD WINAPI
win32_worker_thread(void *arg)
{
	WNDCLASSEXW wc;
	HWINEVENTHOOK h_show = NULL, h_destroy = NULL;
	ULONGLONG last_adopt_ms = 0;
	HWND *init_list = NULL;
	int init_n, i;

	(void)arg;
	memset(&wc, 0, sizeof wc);
	wc.cbSize = sizeof wc;
	wc.style = CS_DBLCLKS;
	wc.lpfnWndProc = container_wndproc;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
	wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
	wc.lpszClassName = CONTAINER_CLASS;
	{
		HICON big = w32_icon_for(32);
		HICON small = w32_icon_for(16);

		if(big != NULL)
			wc.hIcon = big;
		if(small != NULL)
			wc.hIconSm = small;
	}
	RegisterClassExW(&wc);

	/* Snapshot pre-existing desktop windows so Acme never steals them */
	init_n = collect_toplevels(&init_list);
	EnterCriticalSection(&w32_cs);
	for(i = 0; i < init_n; i++)
		ignore_hwnd_locked(init_list[i]);
	LeaveCriticalSection(&w32_cs);
	free(init_list);

	h_show = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE,
		NULL, winevent_cb, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
	h_destroy = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW,
		NULL, winevent_cb, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

	SetEvent(w32_ready_event);

	while(!InterlockedCompareExchange(&w32_stopping, 0, 0)){
		MSG msg;
		DWORD timeout;
		ULONGLONG now;

		timeout = (w32_paste_pending || w32_clip_restore_pending || w32_sel_state != 0)
			? 15 : 50;
		MsgWaitForMultipleObjects(1, &w32_wake_event, FALSE, timeout, QS_ALLINPUT);

		while(PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)){
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}

		now = now_ms();

		/* Service focus / unfocus */
		{
			HWND fchild = NULL;
			int do_unfocus = 0;

			EnterCriticalSection(&w32_cs);
			if(w32_focus_req && w32_focus_target != NULL){
				fchild = w32_focus_target->child;
				w32_focus_req = 0;
			}
			if(w32_unfocus_req){
				w32_unfocus_req = 0;
				if(w32_focus_hold && now >= w32_focus_hold_until)
					w32_focus_hold = 0;
				if(!w32_focus_hold && !w32_paste_pending && w32_paste_req == 0
				&& w32_sel_state == 0)
					do_unfocus = 1;
			}
			LeaveCriticalSection(&w32_cs);

			if(fchild != NULL)
				focus_hwnd(fchild);
			else if(do_unfocus)
				unfocus_to_host();
		}

		service_clipboard_on_worker(now);

		/* Destroy requested slots (loop: destroy may cascade requests) */
		for(;;){
			Win32Slot *to_destroy = NULL;
			EnterCriticalSection(&w32_cs);
			for(Win32Slot *s = w32_slots; s != NULL; s = s->next){
				if(s->destroy_req){
					to_destroy = s;
					break;
				}
			}
			LeaveCriticalSection(&w32_cs);
			if(to_destroy == NULL)
				break;
			destroy_slot_on_worker(to_destroy);
		}

		/* Process active slots */
		{
			Win32Slot *snap_slots[128];
			int nslots = 0;

			EnterCriticalSection(&w32_cs);
			for(Win32Slot *s = w32_slots; s != NULL && nslots < 128; s = s->next){
				if(!s->destroy_req)
					snap_slots[nslots++] = s;
			}
			LeaveCriticalSection(&w32_cs);

			for(i = 0; i < nslots; i++){
				Win32Slot *s = snap_slots[i];
				HWND padopt = NULL, child = NULL, container = NULL;
				int dirty = 0, exit_st = 0, do_poke = 0;

				EnterCriticalSection(&w32_cs);
				if(s->destroy_req){
					LeaveCriticalSection(&w32_cs);
					continue;
				}
				padopt = s->pending_adopt;
				s->pending_adopt = NULL;
				dirty = s->geom_dirty;
				child = s->child;
				container = s->container;
				exit_st = s->exit_state;
				if(s->poke_pending && child != NULL && now >= s->poke_at_ms){
					s->poke_pending = 0;
					do_poke = 1;
				}
				LeaveCriticalSection(&w32_cs);

				if(padopt != NULL){
					attach_child_on_worker(s, padopt);
					continue;
				}
				if(dirty || do_poke)
					apply_slot_geometry_on_worker(s);
				if(exit_st != 0)
					continue;

				/* Reap primary process / check Job Object liveness */
				EnterCriticalSection(&w32_cs);
				if(s->owns_job && !s->exited){
					int job_alive = -1;
					if(s->job != NULL)
						job_query_pid(s->job, 0, &job_alive);
					if(s->hproc != NULL && WaitForSingleObject(s->hproc, 0) == WAIT_OBJECT_0){
						GetExitCodeProcess(s->hproc, &s->exit_code);
						if(job_alive <= 0){
							s->exited = 1;
							if(s->child == NULL){
								if(s->ever_mapped){
									slot_finish_locked(s, 1, NULL);
									LeaveCriticalSection(&w32_cs);
									continue;
								}
								s->exit_at_ms = now + (s->exit_code != 0 ? 400 : 1500);
							}
						}
					}else if(job_alive == 0){
						s->exited = 1;
						if(s->child == NULL && s->ever_mapped){
							slot_finish_locked(s, 1, NULL);
							LeaveCriticalSection(&w32_cs);
							continue;
						}
					}
				}
				child = s->child;
				container = s->container;
				LeaveCriticalSection(&w32_cs);

				/* Detect destroyed or self-hidden child windows */
				if(child != NULL){
					if(!IsWindow(child)){
						if(container != NULL)
							ShowWindow(container, SW_HIDE);
						EnterCriticalSection(&w32_cs);
						s->child = NULL;
						s->unmap_pending = 0;
						if(s->adopted || s->auto_adopted || !s->owns_job || s->exited){
							slot_finish_locked(s, 1, NULL);
						}else{
							s->reacquiring = 1;
							s->scan_over = 0;
							s->deadline_ms = now + 800;
						}
						LeaveCriticalSection(&w32_cs);
						continue;
					}
					/* Check child's own WS_VISIBLE bit (unaffected by container being hidden) */
					if((GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) == 0){
						EnterCriticalSection(&w32_cs);
						if(!s->unmap_pending){
							s->unmap_pending = 1;
							s->unmap_at_ms = now + 500;
						}else if(now >= s->unmap_at_ms){
							s->unmap_pending = 0;
							s->child = NULL;
							if(s->adopted || s->auto_adopted || !s->owns_job || s->exited){
								slot_finish_locked(s, 1, NULL);
							}else{
								s->reacquiring = 1;
								s->scan_over = 0;
								s->deadline_ms = now + 800;
							}
						}
						LeaveCriticalSection(&w32_cs);
						if(s->child == NULL && container != NULL)
							ShowWindow(container, SW_HIDE);
						continue;
					}else{
						EnterCriticalSection(&w32_cs);
						s->unmap_pending = 0;
						LeaveCriticalSection(&w32_cs);
					}
				}

				/* Primary window acquisition / brief splash-screen reacquire */
				{
					int need_scan = 0, keep = 0;
					EnterCriticalSection(&w32_cs);
					if(s->child == NULL && !s->adopted && !s->auto_adopted && !s->scan_over){
						need_scan = 1;
						keep = (now < s->deadline_ms)
							&& (!s->exited || now < s->exit_at_ms);
					}
					LeaveCriticalSection(&w32_cs);

					if(need_scan){
						if(keep){
							HWND found = find_spawn_window_on_worker(s);
							if(found != NULL)
								attach_child_on_worker(s, found);
						}else{
							EnterCriticalSection(&w32_cs);
							s->scan_over = 1;
							s->reacquiring = 0;
							free(s->snap);
							s->snap = NULL;
							s->nsnap = s->snap_cap = 0;
							if(s->ever_mapped){
								slot_finish_locked(s, 1, NULL);
							}else if(s->exited && s->exit_code != 0){
								char msg[160];
								snprintf(msg, sizeof msg, "%s exited with status %lu",
									s->cmdname ? s->cmdname : "command",
									(unsigned long)s->exit_code);
								slot_finish_locked(s, -1, msg);
							}else{
								slot_finish_locked(s, 1, NULL);
							}
							LeaveCriticalSection(&w32_cs);
						}
					}
				}
			}
		}

		/* Expire timed-out headless win32_launch() entries */
		EnterCriticalSection(&w32_cs);
		for(Win32Launch **lp = &w32_launches; *lp != NULL; ){
			Win32Launch *l = *lp;
			int cnt = -1;
			if(l->job != NULL)
				job_query_pid(l->job, 0, &cnt);
			if(!l->exited && cnt == 0){
				l->exited = 1;
				l->exit_at_ms = now + 2000;
			}
			if(now >= l->deadline_ms || (l->exited && now >= l->exit_at_ms)){
				*lp = l->next;
				if(l->hproc != NULL) CloseHandle(l->hproc);
				if(l->job != NULL) CloseHandle(l->job);
				free(l->snap);
				free(l);
				continue;
			}
			lp = &l->next;
		}
		LeaveCriticalSection(&w32_cs);

		/* Scan for newly spawned child/launched windows */
		if(InterlockedExchange(&w32_winevent_dirty, 0) || now >= last_adopt_ms){
			scan_auto_adopt_on_worker();
			last_adopt_ms = now + 150;
		}
	}

	if(h_show != NULL)
		UnhookWinEvent(h_show);
	if(h_destroy != NULL)
		UnhookWinEvent(h_destroy);

	/* Teardown remaining slots.  Anything we own is killed outright:
	 * apps stuck in modal dialogs must never outlive acme.  Adopted
	 * windows keep undock semantics (handled inside destroy). */
	for(;;){
		Win32Slot *s;
		EnterCriticalSection(&w32_cs);
		s = w32_slots;
		if(s != NULL){
			s->destroy_req = 1;
			if(!s->adopted)
				s->kill_req = 1;
		}
		LeaveCriticalSection(&w32_cs);
		if(s == NULL)
			break;
		destroy_slot_on_worker(s);
	}
	return 0;
}

static int
spawn_in_job(const char *cmd, const char *dir, HANDLE job,
	HANDLE *out_hproc, DWORD *out_pid, char *err, int errsz)
{
	wchar_t *wcmd, *wdir = NULL;
	STARTUPINFOW si;
	PROCESS_INFORMATION pi;
	BOOL ok;

	wcmd = utf8_to_wide(cmd);
	if(wcmd == NULL){
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "invalid UTF-8 command");
		return -1;
	}
	if(dir != NULL && dir[0] != '\0')
		wdir = utf8_to_wide(dir);

	memset(&si, 0, sizeof si);
	si.cb = sizeof si;
	memset(&pi, 0, sizeof pi);

	ok = CreateProcessW(NULL, wcmd, NULL, NULL, FALSE,
		CREATE_SUSPENDED, NULL, wdir, &si, &pi);
	if(!ok){
		DWORD gle = GetLastError();
		if(gle == ERROR_FILE_NOT_FOUND || gle == ERROR_BAD_EXE_FORMAT
		|| gle == ERROR_PATH_NOT_FOUND){
			size_t len = strlen(cmd) + 16;
			char *shcmd = (char*)malloc(len);
			if(shcmd != NULL){
				wchar_t *wsh;
				snprintf(shcmd, len, "cmd.exe /c %s", cmd);
				wsh = utf8_to_wide(shcmd);
				free(shcmd);
				if(wsh != NULL){
					ok = CreateProcessW(NULL, wsh, NULL, NULL, FALSE,
						CREATE_SUSPENDED | CREATE_NO_WINDOW,
						NULL, wdir, &si, &pi);
					free(wsh);
				}
			}
		}
	}
	free(wcmd);
	free(wdir);

	if(!ok){
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "CreateProcess failed (error %lu)",
				(unsigned long)GetLastError());
		return -1;
	}
	if(job != NULL)
		AssignProcessToJobObject(job, pi.hProcess);
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);

	*out_hproc = pi.hProcess;
	*out_pid = pi.dwProcessId;
	return 0;
}

static int
win32_init(unsigned long long nativewin, void *wldpy, void *wlsurf,
	double scalex, double scaley, char *err, int errsz)
{
	HMODULE dwm;
	LONG_PTR style;

	(void)wldpy;
	(void)wlsurf;
	w32_debug = getenv("ACME_EMBED_DEBUG") != NULL
		|| getenv("ACME_DEBUG_FOREIGN") != NULL;

	/* Native menubar -> tag engine (foreign-menu.c _WIN32 branch) */
	foreign_menu_init(w32_notify_acme);

	if(!w32_cs_init){
		InitializeCriticalSection(&w32_cs);
		InitializeCriticalSection(&w32_sel_cs);
		InitializeConditionVariable(&w32_sel_cv);
		w32_cs_init = 1;
	}
	EnterCriticalSection(&w32_cs);
	if(w32_started){
		w32_sx = scalex > 0 ? scalex : 1.0;
		w32_sy = scaley > 0 ? scaley : 1.0;
		LeaveCriticalSection(&w32_cs);
		return 0;
	}
	if(nativewin == 0 || !IsWindow((HWND)(uintptr_t)nativewin)){
		LeaveCriticalSection(&w32_cs);
		snprintf(err, (size_t)errsz, "SDL window has no Win32 HWND");
		return -1;
	}

	w32_host = (HWND)(uintptr_t)nativewin;
	w32_sx = scalex > 0 ? scalex : 1.0;
	w32_sy = scaley > 0 ? scaley : 1.0;
	w32_apply_icons(w32_host);	/* taskbar/ALT-TAB tile */

	/* Prevent SDL3 host painting from overwriting embedded WS_CHILD HWNDs */
	style = GetWindowLongPtrW(w32_host, GWL_STYLE);
	if((style & WS_CLIPCHILDREN) == 0){
		SetWindowLongPtrW(w32_host, GWL_STYLE, style | WS_CLIPCHILDREN);
		SetWindowPos(w32_host, NULL, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
			| SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
	}

	dwm = LoadLibraryW(L"dwmapi.dll");
	if(dwm != NULL)
		pDwmGetWindowAttribute = (DwmGetWindowAttributeFn)
			GetProcAddress(dwm, "DwmGetWindowAttribute");

	if(_pipe(w32_notify_pipe, 4096, _O_BINARY) != 0){
		w32_notify_pipe[0] = w32_notify_pipe[1] = -1;
	}
	w32_wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	w32_ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	InterlockedExchange(&w32_stopping, 0);

	w32_thread = CreateThread(NULL, 0, win32_worker_thread, NULL, 0, NULL);
	if(w32_thread == NULL){
		LeaveCriticalSection(&w32_cs);
		snprintf(err, (size_t)errsz, "CreateThread failed");
		return -1;
	}
	w32_started = 1;
	LeaveCriticalSection(&w32_cs);

	WaitForSingleObject(w32_ready_event, 2000);
	return 0;
}

static void*
win32_spawn(const char *cmd, const char *dir, int x, int y, int w, int h,
	int *outpid, char *err, int errsz)
{
	Win32Slot *s;
	char *expanded;

	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	s = (Win32Slot*)calloc(1, sizeof *s);
	if(s == NULL){
		snprintf(err, (size_t)errsz, "out of memory");
		return NULL;
	}
	s->x = x; s->y = y; s->w = w; s->h = h;
	s->visible = 1;
	s->geom_dirty = 1;
	s->cmdname = slot_cmdname(cmd);
	s->nsnap = collect_toplevels(&s->snap);
	s->snap_cap = s->nsnap;
	s->job = CreateJobObjectW(NULL, NULL);
	if(s->job != NULL){
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl;

		memset(&jl, 0, sizeof jl);
		jl.BasicLimitInformation.LimitFlags =
			JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(s->job, JobObjectExtendedLimitInformation,
			&jl, sizeof jl);
	}
	s->owns_job = 1;

	expanded = expand_cmd_wid(cmd, (unsigned long long)(uintptr_t)w32_host);
	if(expanded == NULL){
		if(s->job != NULL) CloseHandle(s->job);
		free(s->snap);
		free(s->cmdname);
		free(s);
		snprintf(err, (size_t)errsz, "out of memory");
		return NULL;
	}

	if(spawn_in_job(expanded, dir, s->job, &s->hproc, &s->pid, err, errsz) < 0){
		free(expanded);
		if(s->job != NULL) CloseHandle(s->job);
		free(s->snap);
		free(s->cmdname);
		free(s);
		return NULL;
	}
	free(expanded);
	s->deadline_ms = now_ms() + 10000;

	EnterCriticalSection(&w32_cs);
	s->next = w32_slots;
	w32_slots = s;
	LeaveCriticalSection(&w32_cs);

	if(outpid != NULL)
		*outpid = (int)s->pid;
	w32_wake();
	return s;
}

static void*
win32_adopt(unsigned long winid, int x, int y, int w, int h, char *err, int errsz)
{
	HWND target = (HWND)(uintptr_t)winid;
	HWND *list = NULL;
	int n, i;
	Win32Slot *s;

	if(target == NULL || target == w32_host || !IsWindow(target)){
		snprintf(err, (size_t)errsz, "window 0x%lx not found", winid);
		return NULL;
	}
	s = (Win32Slot*)calloc(1, sizeof *s);
	if(s == NULL){
		snprintf(err, (size_t)errsz, "out of memory");
		return NULL;
	}
	s->x = x; s->y = y; s->w = w; s->h = h;
	s->visible = 1;
	s->adopted = 1;
	s->pending_adopt = target;

	n = collect_toplevels(&list);
	EnterCriticalSection(&w32_cs);
	for(i = 0; i < n; i++){
		if(list[i] != target)
			ignore_hwnd_locked(list[i]);
	}
	unignore_hwnd_locked(target);
	s->next = w32_slots;
	w32_slots = s;
	LeaveCriticalSection(&w32_cs);
	free(list);

	w32_wake();
	return s;
}

static void
win32_resize(void *handle, int x, int y, int w, int h, int visible)
{
	Win32Slot *s = (Win32Slot*)handle;

	if(s == NULL)
		return;
	EnterCriticalSection(&w32_cs);
	s->x = x; s->y = y; s->w = w; s->h = h;
	s->visible = visible;
	s->geom_dirty = 1;
	LeaveCriticalSection(&w32_cs);
	w32_wake();
}

static void
win32_setvisible(void *handle, int visible)
{
	Win32Slot *s = (Win32Slot*)handle;

	if(s == NULL)
		return;
	EnterCriticalSection(&w32_cs);
	s->visible = visible;
	s->geom_dirty = 1;
	LeaveCriticalSection(&w32_cs);
	w32_wake();
}

static void
win32_focus(void *handle)
{
	Win32Slot *s = (Win32Slot*)handle;

	if(s == NULL)
		return;
	EnterCriticalSection(&w32_cs);
	w32_focus_target = s;
	w32_focus_req = 1;
	LeaveCriticalSection(&w32_cs);
	w32_wake();
}

static void
win32_unfocus(void)
{
	if(!w32_started)
		return;
	EnterCriticalSection(&w32_cs);
	w32_unfocus_req = 1;
	LeaveCriticalSection(&w32_cs);
	w32_wake();
}

static void
win32_undock(void *handle)
{
	Win32Slot *s = (Win32Slot*)handle;

	if(s == NULL)
		return;
	EnterCriticalSection(&w32_cs);
	s->undock_req = 1;
	LeaveCriticalSection(&w32_cs);
	w32_wake();
}

static void
win32_destroy(void *handle, int killproc)
{
	Win32Slot *s = (Win32Slot*)handle;
	Win32Slot **pp, *prev = NULL;

	if(s == NULL)
		return;
	EnterCriticalSection(&w32_cs);
	for(pp = &w32_pending_head; *pp != NULL; prev = *pp, pp = &(*pp)->pending_next){
		if(*pp == s){
			*pp = s->pending_next;
			if(w32_pending_tail == s)
				w32_pending_tail = prev;
			s->pending_next = NULL;
			break;
		}
	}
	s->destroy_req = 1;
	s->kill_req = killproc;
	if(s->menu != NULL){
		foreign_menu_destroy((ForeignMenu*)s->menu);
		s->menu = NULL;
	}
	LeaveCriticalSection(&w32_cs);
	w32_wake();
}

static int
win32_notifyfd(void)
{
	return w32_notify_pipe[0];
}

static int
win32_pollstatus(void *handle, char *err, int errsz)
{
	Win32Slot *s = (Win32Slot*)handle;
	int st;

	if(s == NULL)
		return 0;
	/* Clear the notification latch so consecutive window exits always
	 * trigger a fresh notification byte even if pollnew() is not called
	 * first. */
	InterlockedExchange(&w32_notify_pending, 0);
	EnterCriticalSection(&w32_cs);
	st = s->exit_state;
	if(st < 0 && err != NULL && errsz > 0)
		snprintf(err, (size_t)errsz, "%s", s->errbuf);
	LeaveCriticalSection(&w32_cs);
	return st;
}

static void
win32_paste(void *handle)
{
	Win32Slot *s = (Win32Slot*)handle;

	if(s == NULL || !w32_started)
		return;
	EnterCriticalSection(&w32_cs);
	free(w32_paste_staged);
	w32_paste_staged = NULL;
	w32_paste_staged_len = 0;
	w32_paste_slot = s;
	w32_paste_delete = 0;
	w32_paste_req = 1;
	LeaveCriticalSection(&w32_cs);
	w32_wake();
}

static int
win32_get_selection(void *handle, char **out, size_t *outlen)
{
	Win32Slot *s = (Win32Slot*)handle;
	int req;
	ULONGLONG deadline;

	*out = NULL;
	*outlen = 0;
	if(s == NULL || !w32_started)
		return -1;

	EnterCriticalSection(&w32_cs);
	w32_sel_slot = s;
	LeaveCriticalSection(&w32_cs);

	EnterCriticalSection(&w32_sel_cs);
	req = ++w32_sel_req_id;
	LeaveCriticalSection(&w32_sel_cs);
	w32_wake();

	deadline = now_ms() + 1200;
	EnterCriticalSection(&w32_sel_cs);
	while(w32_sel_done_id < req){
		ULONGLONG cur = now_ms();
		if(cur >= deadline)
			break;
		SleepConditionVariableCS(&w32_sel_cv, &w32_sel_cs, (DWORD)(deadline - cur));
	}
	if(w32_sel_done_id >= req && w32_sel_buf != NULL && w32_sel_len > 0){
		*out = (char*)malloc(w32_sel_len + 1);
		if(*out != NULL){
			memcpy(*out, w32_sel_buf, w32_sel_len);
			(*out)[w32_sel_len] = '\0';
			*outlen = w32_sel_len;
		}
	}
	LeaveCriticalSection(&w32_sel_cs);
	return 0;
}

static void
win32_paste_text(void *handle, const char *text, size_t len)
{
	Win32Slot *s = (Win32Slot*)handle;
	char *copy = NULL;

	if(s == NULL || !w32_started)
		return;
	if(text != NULL && len > 0){
		if(len > ACME_CLIP_MAX)
			len = ACME_CLIP_MAX;
		copy = (char*)malloc(len + 1);
		if(copy == NULL)
			return;
		memcpy(copy, text, len);
		copy[len] = '\0';
	}
	EnterCriticalSection(&w32_cs);
	free(w32_paste_staged);
	w32_paste_staged = copy;
	w32_paste_staged_len = copy ? len : 0;
	w32_paste_slot = s;
	w32_paste_delete = (copy == NULL || len == 0);
	w32_paste_req = (copy != NULL && len > 0) ? 2 : 1;
	LeaveCriticalSection(&w32_cs);
	w32_wake();
}

static void*
win32_pollnew(char *name, int namesz, int *outpid)
{
	InterlockedExchange(&w32_notify_pending, 0);
	for(;;){
		Win32Slot *s;
		int dead;

		EnterCriticalSection(&w32_cs);
		s = w32_pending_head;
		if(s != NULL){
			w32_pending_head = s->pending_next;
			if(w32_pending_head == NULL)
				w32_pending_tail = NULL;
			s->pending_next = NULL;
		}
		if(s == NULL){
			LeaveCriticalSection(&w32_cs);
			return NULL;
		}
		dead = (s->exit_state != 0 || s->destroy_req);
		if(!dead && name != NULL && namesz > 0)
			snprintf(name, (size_t)namesz, "%s",
				(s->title != NULL && s->title[0] != '\0') ? s->title : "window");
		if(!dead && outpid != NULL)
			*outpid = s->owns_job ? (int)s->pid : 0;
		LeaveCriticalSection(&w32_cs);

		if(dead){
			win32_destroy(s, 0);
			continue;
		}
		return s;
	}
}

static int
win32_launch(const char *cmd, const char *dir, char *err, int errsz)
{
	Win32Launch *l;

	if(cmd == NULL)
		return -1;
	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	if(*cmd == '\0'){
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "empty command");
		return -1;
	}
	l = (Win32Launch*)calloc(1, sizeof *l);
	if(l == NULL){
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "out of memory");
		return -1;
	}
	l->nsnap = collect_toplevels(&l->snap);
	l->snap_cap = l->nsnap;
	l->job = CreateJobObjectW(NULL, NULL);
	if(l->job != NULL){
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl;

		memset(&jl, 0, sizeof jl);
		jl.BasicLimitInformation.LimitFlags =
			JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(l->job, JobObjectExtendedLimitInformation,
			&jl, sizeof jl);
	}

	if(spawn_in_job(cmd, dir, l->job, &l->hproc, &l->pid, err, errsz) < 0){
		if(l->job != NULL) CloseHandle(l->job);
		free(l->snap);
		free(l);
		return -1;
	}
	l->deadline_ms = now_ms() + 15000;

	EnterCriticalSection(&w32_cs);
	l->next = w32_launches;
	w32_launches = l;
	LeaveCriticalSection(&w32_cs);

	w32_wake();
	return 0;
}

void
win32_shutdown(void)
{
	if(!w32_started)
		return;
	InterlockedExchange(&w32_stopping, 1);
	w32_wake();
	if(w32_thread != NULL){
		/*
		 * The worker tears down containers/children with cross-thread
		 * messages aimed at the host (SDL) thread.  When shutdown runs
		 * ON that thread, a bare WaitForSingleObject deadlocks against
		 * our own pending work: wait in bounded slices and pump this
		 * thread's message queue between slices so sent messages are
		 * dispatched and the worker can proceed.
		 */
		DWORD tick = GetTickCount();

		for(;;){
			DWORD res = MsgWaitForMultipleObjects(1, &w32_thread,
				FALSE, 60, QS_ALLINPUT);

			if(res == WAIT_OBJECT_0)
				break;		/* worker finished */
			if(GetTickCount() - tick > 1200)
				break;		/* bound: donor Daemon lives on */
			if(res == WAIT_OBJECT_0 + 1){
				MSG msg;

				while(PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)){
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
				}
			}
		}
		/* Only close the thread handle once it actually exited;
		 * otherwise leave it: a still-running worker must keep its
		 * handle valid, and the OS reclaims everything at _exit. */
		if(WaitForSingleObject(w32_thread, 0) == WAIT_OBJECT_0){
			CloseHandle(w32_thread);
			w32_thread = NULL;
		}
	}
	/* Unblock any Acme thread parked on the notify pipe: EOF ends its
	 * read loop so Exit cannot hang behind a starving select(). */
	if(w32_notify_pipe[1] >= 0){
		_close(w32_notify_pipe[1]);
		w32_notify_pipe[1] = -1;
	}
	w32_started = 0;
}


/* ---------------- Native menubar -> tag dropdowns ---------------- */

/*
 * Classic Win32 applications (notepad, WordPad, regedit, ...) carry
 * their menu as an HMENU on the frame window.  Walk it and feed the
 * shared menu model; Acme's tag bar then offers every submenu, and
 * activations are posted back as WM_COMMAND (identical to what the
 * menu bar itself delivers).
 */
static void
win32_strip_amp(WCHAR *w)
{
	WCHAR *r = w, *wr = w;

	/* Drop the "\t<accelerator>" suffix menu strings carry (the tag
	 * tokens would otherwise read like "Open_Ctrl+O") */
	{
		WCHAR *tab;

		for(tab = w; *tab != 0; tab++)
			if(*tab == L'\t'){
				*tab = 0;
				break;
			}
	}
	while(*r){
		if(*r == L'&'){
			if(r[1] == L'&'){
				*wr++ = L'&';
				r += 2;
				continue;
			}
			r++;
			continue;
		}
		*wr++ = *r++;
	}
	*wr = 0;
}

static char*
win32_utf8(const WCHAR *w)
{
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
	char *s;

	if(n <= 1)
		return strdup("");
	s = (char*)malloc((size_t)n);
	if(s == NULL)
		return NULL;
	WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
	return s;
}

static void
win32_menu_scan(HMENU hm, FMBuilder *b, int depth)
{
	int cnt, i;

	if(hm == NULL || b == NULL || depth >= 6)
		return;
	cnt = GetMenuItemCount(hm);
	for(i = 0; i < cnt; i++){
		WCHAR txt[192];
		UINT st, id;
		HMENU sub;
		char *u;

		st = GetMenuState(hm, (UINT)i, MF_BYPOSITION);
		if(st == (UINT)-1)
			continue;
		if(st & MF_SEPARATOR){
			foreign_fmbuilder_separator(b);
			continue;
		}
		txt[0] = 0;
		GetMenuStringW(hm, (UINT)i, txt,
			(int)(sizeof txt / sizeof txt[0]) - 1, MF_BYPOSITION);
		sub = (st & MF_POPUP) ? GetSubMenu(hm, (UINT)i) : NULL;
		if(sub != NULL){
			win32_strip_amp(txt);
			u = win32_utf8(txt);
			if(u != NULL){
				foreign_fmbuilder_begin(b, u);
				free(u);
			}
			win32_menu_scan(sub, b, depth + 1);
			foreign_fmbuilder_end(b);
			continue;
		}
		id = GetMenuItemID(hm, (UINT)i);
		if(id == (UINT)-1 || txt[0] == 0)
			continue;
		win32_strip_amp(txt);
		u = win32_utf8(txt);
		if(u != NULL){
			foreign_fmbuilder_leaf(b, u, (int)(id & 0xFFFF),
				!(st & (MF_DISABLED | MF_GRAYED)),
				(st & MF_CHECKED) != 0);
			free(u);
		}
	}
}

/*
 * (Re)import a menubar snapshot into the slot's ForeignMenu.  Safe to
 * call repeatedly: set_native diffs the rendered tag string internally
 * and only bumps the version (waking Acme) when the tokens change.
 * Callable from either the worker thread or Acme threads; lock order
 * is w32_cs -> fmw_cs everywhere, matching win32_destroy.
 */
static void
win32_slot_feed_menu(Win32Slot *s, HMENU hm)
{
	HWND childh;
	FMBuilder *b;
	void *menu;

	if(s == NULL || !w32_started)
		return;

	EnterCriticalSection(&w32_cs);
	childh = s->child;
	if(s->menu == NULL){
		s->menu = foreign_menu_create();
		menu = s->menu;
	}else
		menu = s->menu;
	LeaveCriticalSection(&w32_cs);
	if(menu == NULL)
		return;

	b = foreign_fmbuilder_new();
	if(b == NULL)
		return;
	if(hm != NULL)
		win32_menu_scan(hm, b, 0);
	foreign_menu_set_native((ForeignMenu*)menu, b,
		(hm != NULL && childh != NULL) ? (void*)childh : NULL);
}

static void*
win32_getmenu(void *handle)
{
	Win32Slot *s = (Win32Slot*)handle;
	HMENU hm = NULL;
	LONG_PTR sty;

	if(s == NULL || !w32_started)
		return NULL;

	/* Preferred: the HMENU captured before reparenting.  Fall back to
	 * a live GetMenu only when the child is not (yet) a WS_CHILD --
	 * asking a child window for its menu yields NULL or nonsense. */
	hm = s->saved_menu;
	if(hm == NULL && s->child != NULL && IsWindow(s->child)){
		sty = GetWindowLongPtrW(s->child, GWL_STYLE);
		if(!(sty & WS_CHILD))
			hm = GetMenu(s->child);
	}
	if(hm != NULL)
		win32_slot_feed_menu(s, hm);

	if(s->menu == NULL){
		/* Lazily allocate even without a menubar so the model exists
		 * for the day the app creates one (some apps set menus late) */
		EnterCriticalSection(&w32_cs);
		if(s->menu == NULL)
			s->menu = foreign_menu_create();
		LeaveCriticalSection(&w32_cs);
	}
	return s->menu;
}

ForeignBackend foreign_win32_backend = {
	"windows",
	win32_init,
	win32_spawn,
	win32_adopt,
	win32_resize,
	win32_setvisible,
	win32_focus,
	win32_unfocus,
	win32_undock,
	win32_destroy,
	NULL, NULL,
	win32_notifyfd,
	win32_pollstatus,
	win32_getmenu,
	win32_paste,
	win32_get_selection,
	win32_paste_text,
	win32_pollnew,
	win32_launch
};

#else /* !_WIN32 */

static int
nowin32_init(unsigned long long a, void *b, void *c, double d, double e, char *err, int errsz)
{
	(void)a; (void)b; (void)c; (void)d; (void)e;
	snprintf(err, (size_t)errsz, "built without Win32 embedding support");
	return -1;
}

ForeignBackend foreign_win32_backend = {
	"windows", nowin32_init, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

void win32_shutdown(void) { }

#endif
