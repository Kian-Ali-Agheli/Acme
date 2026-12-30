#define _GNU_SOURCE
#include "foreign-backend.h"
#include "foreign-menu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_X11

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/XKBlib.h>
#ifdef HAVE_XRES
#include <X11/extensions/XRes.h>
#endif
#ifdef HAVE_XTST
#include <X11/extensions/XTest.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <unistd.h>
#include <ctype.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#define XEMBED_VERSION		0
#define XEMBED_EMBEDDED_NOTIFY	0
#define XEMBED_WINDOW_ACTIVATE	1
#define XEMBED_FOCUS_IN		4
#define XEMBED_FOCUS_CURRENT	0

#define ACME_CLIP_MAX	(4 * 1024 * 1024)

typedef struct X11Slot X11Slot;
struct X11Slot
{
	Window		container;
	Window		child;
	pid_t		pid;
	int		adopted;
	int		x, y, w, h;
	int		visible;
	int		poke_pending;
	ForeignMenu	*menu;
	int		owns_menu;
	Window		menu_win;
	Window		menu_leader;
	char		*last_menu_sig;
	struct timespec	poke_at;
	struct timespec	deadline;
	Window		*snap;		/* pre-spawn + retired windows (kept for re-acquire) */
	int		nsnap;
	int		snap_cap;
	char		*cmdname;	/* lowercase basename of the command */
	char		*child_class;	/* WM_CLASS of last attached child */
	Window		last_miss;	/* last unmatched candidate logged (debug) */
	int		reacquiring;	/* child destroyed; scanning for replacement window */
	int		scan_over;	/* acquisition scan window elapsed; no more attempts */
	int		exited;		/* child process has been reaped */
	struct timespec	exit_at;	/* grace deadline after child process exit */
	pid_t		child_pid;	/* host PID of attached child window */
	Window		child_leader;	/* WM_CLIENT_LEADER of attached child */
	int		auto_adopted;	/* 1 = opened automatically for child/launched window */
	int		owns_pid;	/* 1 = s->pid belongs to this slot */
	int		ever_mapped;	/* 1 = a child window has been attached */
	unsigned long	attach_serial;	/* NextRequest after attach; ignores our own unmap */
	int		unmap_pending;	/* client-initiated UnmapNotify grace active */
	struct timespec	unmap_at;
	int		exit_state;	/* 0=running, 1=closed cleanly, -1=failed */
	int		fullscreen;	/* pane-local _NET_WM_STATE_FULLSCREEN */
	int		hover_focus;	/* focus handed to this child via pointer entry */
	struct timespec	resize_suppress_until;	/* suppress synthetic EnterNotify after resize */
	int		exit_code;	/* monitor exit code when reaped */
	char		errbuf[256];
	char		*title;		/* initial name for auto-adopted Acme tag */
	X11Slot		*pending_next;	/* queue for x11_pollnew() */
	X11Slot		*next;
};

static pthread_mutex_t	x11_mu = PTHREAD_MUTEX_INITIALIZER;
static Display		*x11_dpy;
static Window		x11_host;
static double		x11_sx = 1.0, x11_sy = 1.0;
static Atom		atom_net_wm_pid;
static Atom		atom_net_client_list;
static Atom		atom_wm_protocols;
static Atom		atom_wm_delete_window;
static Atom		atom_xembed;
static Atom		atom_xembed_info;
static Atom		atom_wm_state;
static Atom		atom_net_wm_window_type;
static Atom		atom_net_wm_window_type_normal;
static X11Slot		*x11_slots;
static int		x11_started;
static int		x11_debug;
#ifdef HAVE_XRES
static int		xres_have;
#endif
static Atom		atom_wm_take_focus;
static Atom		atom_clipboard;
static Atom		atom_targets;
static Atom		atom_timestamp;
static Atom		atom_utf8;
static Atom		atom_text_utf8;
static Atom		atom_text_plain;
static Atom		atom_text;
static Atom		atom_incr;
static Atom		atom_acme_prim;
static Atom		atom_acme_clip;
static Window		x11_sel_win;
static Atom		atom_net_wm_name;
static Atom		atom_net_wm_window_type_dialog;
static Atom		atom_net_wm_window_type_utility;
static Atom		atom_net_wm_window_type_splash;
static Atom		atom_net_wm_state;
static Atom		atom_net_wm_state_fs;
static Atom		atom_net_wm_state_focused;
static Atom		atom_net_wm_window_type_menu;
static Atom		atom_net_wm_window_type_popup_menu;
static Atom		atom_net_wm_window_type_dropdown_menu;
static Atom		atom_net_wm_window_type_tooltip;

static int		x11_notify_pipe[2] = { -1, -1 };
static X11Slot		*x11_pending_head, *x11_pending_tail;

typedef struct X11Launch X11Launch;
struct X11Launch
{
	pid_t		pid;
	struct timespec	deadline;
	int		exited;
	struct timespec	exit_at;
	Window		*snap;
	int		nsnap;
	int		snap_cap;
	X11Launch	*next;
};
static X11Launch	*x11_launches;

/* Pre-existing desktop windows and undocked windows that must never be auto-adopted */
/* Watcher-thread lifecycle (x11_shutdown joins it before tearing down
 * Xlib state so no event handling races the shutdown sequence). */
static volatile int	x11_watch_stop;
static pthread_t	x11_watch_tid;

static Window		*x11_ignored;
static int		x11_nignored;
static int		x11_ignored_cap;

/* Exited/detached monitor PIDs still running secondary windows */
#define MAX_ORPHAN_PIDS 64
static pid_t		x11_orphan_pids[MAX_ORPHAN_PIDS];
static int		x11_norphan_pids;

static volatile sig_atomic_t x11_mon_got_term;
static Window		x11_shield = None;
static struct timespec	x11_layout_suppress_until;
static int		x11_wake_pipe[2] = { -1, -1 };
#ifdef HAVE_XTST
static int		xtst_have;
#endif

/* Blocking XA_PRIMARY read state (for | and >) */
static pthread_mutex_t	x11_prim_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	x11_prim_cond = PTHREAD_COND_INITIALIZER;
static int		x11_prim_req_id;
static int		x11_prim_done_id;
/* Which requester the IN-FLIGHT fetch belongs to.  Completion credits
 * THIS id, not whatever req_id happens to be current: a second
 * back-to-back request must never be satisfied by the first request's
 * result.  Watcher-thread-confined. */
static int		x11_prim_fetch_req;
static char		*x11_prim_buf;
static size_t		x11_prim_len;
static int		x11_prim_fetching;
static int		x11_prim_tried_string;
static int		x11_prim_incr_active;
static char		*x11_prim_incr_buf;
static size_t		x11_prim_incr_len, x11_prim_incr_cap;
static struct timespec	x11_prim_deadline;
static X11Slot		*x11_prim_slot;
static Atom		x11_prim_sel;
static int		x11_prim_copy_state;	/* 0=idle, 1=backup clip, 2=focus->Ctrl+C, 3=wait SelectionClear, 4=fetch clip */
static struct timespec	x11_prim_copy_at;

/* Paste + non-destructive CLIPBOARD swap state (for Paste, |, <) */
static X11Slot		*x11_paste_slot;
static int		x11_paste_req;		/* 1=paste/delete, 2=swap+paste */
static int		x11_paste_pending;	/* 1=backing up CLIPBOARD, 2=waiting to send keys */
static int		x11_paste_delete;
static struct timespec	x11_paste_at;
static int		x11_focus_hold;
static struct timespec	x11_focus_hold_until;
static char		*x11_paste_staged_buf;
static size_t		x11_paste_staged_len;
static char		*x11_clip_buf;
static size_t		x11_clip_len;
static int		x11_clip_owns;
static char		*x11_clip_saved_buf;
static size_t		x11_clip_saved_len;
static int		x11_clip_saved_valid;
static int		x11_clip_restore_pending;
static struct timespec	x11_clip_restore_at;
static int		x11_clip_fetching;
static int		x11_clip_tried_string;
static int		x11_clip_incr_active;
static char		*x11_clip_incr_buf;
static size_t		x11_clip_incr_len, x11_clip_incr_cap;
static struct timespec	x11_clip_fetch_deadline;

static void
x11_wake(void)
{
	char b = 'w';

	if(x11_wake_pipe[1] >= 0){
		ssize_t r = write(x11_wake_pipe[1], &b, 1);
		(void)r;
	}
}

static void
x11_notify_acme(void)
{
	char b = 'x';

	if(x11_notify_pipe[1] >= 0){
		ssize_t r = write(x11_notify_pipe[1], &b, 1);
		(void)r;
	}
}

static void
x11_slot_finish_locked(X11Slot *s, int state, const char *err)
{
	if(s == NULL || s->exit_state != 0)
		return;
	s->exit_state = state;
	if(state < 0 && err != NULL && err[0] != '\0')
		snprintf(s->errbuf, sizeof s->errbuf, "%s", err);
	else
		s->errbuf[0] = '\0';
	x11_notify_acme();
}

static void
x11_track_orphan_pid_locked(pid_t pid)
{
	if(pid <= 0)
		return;
	if(waitpid(pid, NULL, WNOHANG) == pid)
		return;
	if(x11_norphan_pids < MAX_ORPHAN_PIDS)
		x11_orphan_pids[x11_norphan_pids++] = pid;
}

static void
x11_reap_orphans_locked(void)
{
	int i = 0;

	while(i < x11_norphan_pids){
		pid_t r = waitpid(x11_orphan_pids[i], NULL, WNOHANG);
		if(r == x11_orphan_pids[i] || (r < 0 && errno == ECHILD))
			x11_orphan_pids[i] = x11_orphan_pids[--x11_norphan_pids];
		else
			i++;
	}
}

static void
x11_mon_term_handler(int sig)
{
	(void)sig;
	x11_mon_got_term = 1;
}

static void
add_event_mask_locked(Window w, long mask)
{
	XWindowAttributes wa;

	if(w == None)
		return;
	if(XGetWindowAttributes(x11_dpy, w, &wa))
		XSelectInput(x11_dpy, w, wa.your_event_mask | mask);
}

static int
x11_ignore_err(Display *dpy, XErrorEvent *ev)
{
	(void)dpy;
	(void)ev;
	return 0;
}

static void
scale_rect(int x, int y, int w, int h, int *sx, int *sy, int *sw, int *sh)
{
	*sx = (int)(x * x11_sx + 0.5);
	*sy = (int)(y * x11_sy + 0.5);
	*sw = (int)(w * x11_sx + 0.5);
	*sh = (int)(h * x11_sy + 0.5);
	if(*sw < 1) *sw = 1;
	if(*sh < 1) *sh = 1;
}

static void
send_xembed(Window dst, long msg, long detail, long d1, long d2)
{
	XEvent ev;

	if(dst == None || atom_xembed == None)
		return;
	memset(&ev, 0, sizeof ev);
	ev.xclient.type = ClientMessage;
	ev.xclient.window = dst;
	ev.xclient.message_type = atom_xembed;
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = CurrentTime;
	ev.xclient.data.l[1] = msg;
	ev.xclient.data.l[2] = detail;
	ev.xclient.data.l[3] = d1;
	ev.xclient.data.l[4] = d2;
	XSendEvent(x11_dpy, dst, False, NoEventMask, &ev);
}

static void
send_wm_delete(Window dst)
{
	XEvent ev;

	if(dst == None)
		return;
	memset(&ev, 0, sizeof ev);
	ev.xclient.type = ClientMessage;
	ev.xclient.window = dst;
	ev.xclient.message_type = atom_wm_protocols;
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = (long)atom_wm_delete_window;
	ev.xclient.data.l[1] = CurrentTime;
	XSendEvent(x11_dpy, dst, False, NoEventMask, &ev);
}

static int
is_pid_descendant(pid_t candidate, pid_t ancestor)
{
	pid_t cur;
	int depth;

	if(candidate <= 0 || ancestor <= 0)
		return 0;
	cur = candidate;
	for(depth = 0; depth < 16; depth++){
		char path[64], buf[512], *rp;
		FILE *fp;
		pid_t ppid = 0;

		if(cur == ancestor)
			return 1;
		if(cur <= 1)
			return 0;
		snprintf(path, sizeof path, "/proc/%d/stat", (int)cur);
		fp = fopen(path, "r");
		if(fp == NULL)
			return 0;
		if(fgets(buf, sizeof buf, fp) == NULL){
			fclose(fp);
			return 0;
		}
		fclose(fp);
		rp = strrchr(buf, ')');
		if(rp == NULL)
			return 0;
		if(sscanf(rp + 2, "%*c %d", &ppid) != 1 || ppid <= 0 || ppid == cur)
			return 0;
		cur = ppid;
	}
	return 0;
}

static pid_t
window_pid(Window w)
{
	Atom actual_type;
	int actual_fmt;
	unsigned long nitems, bytes_after;
	unsigned char *prop = NULL;
	pid_t pid = 0;

	if(atom_net_wm_pid == None)
		return 0;
	if(XGetWindowProperty(x11_dpy, w, atom_net_wm_pid, 0, 1, False,
		XA_CARDINAL, &actual_type, &actual_fmt, &nitems, &bytes_after, &prop) == Success){
		if(prop != NULL && nitems >= 1 && actual_fmt == 32)
			pid = (pid_t)(*(unsigned long*)prop);
		if(prop != NULL)
			XFree(prop);
	}
	return pid;
}

static int
slot_owns_window(Window w)
{
	X11Slot *s;

	if(w != None && w == x11_sel_win)
		return 1;
	for(s = x11_slots; s != NULL; s = s->next)
		if(s->container == w || s->child == w)
			return 1;
	return 0;
}

static int
window_list_push(Window **v, int *n, int *cap, Window w)
{
	if(*n >= *cap){
		int ncap = *cap > 0 ? *cap * 2 : 64;
		Window *nv = (Window*)realloc(*v, (size_t)ncap * sizeof *nv);

		if(nv == NULL)
			return 0;
		*v = nv;
		*cap = ncap;
	}
	(*v)[(*n)++] = w;
	return 1;
}

static int
in_snapshot_locked(X11Slot *s, Window w)
{
	int i;

	if(w == None)
		return 0;
	for(i = 0; i < s->nsnap; i++)
		if(s->snap[i] == w)
			return 1;
	return 0;
}

static void
x11_free_snapshot_locked(X11Slot *s)
{
	free(s->snap);
	s->snap = NULL;
	s->nsnap = 0;
	s->snap_cap = 0;
}

static void
snapshot_add_locked(X11Slot *s, Window w)
{
	if(w == None || in_snapshot_locked(s, w))
		return;
	window_list_push(&s->snap, &s->nsnap, &s->snap_cap, w);
}

static void
timespec_add_ms(struct timespec *ts, long ms)
{
	ts->tv_sec += ms / 1000;
	ts->tv_nsec += (ms % 1000) * 1000000L;
	if(ts->tv_nsec >= 1000000000L){
		ts->tv_sec += ts->tv_nsec / 1000000000L;
		ts->tv_nsec %= 1000000000L;
	}
}

static int
timespec_reached(const struct timespec *now, const struct timespec *target)
{
	return now->tv_sec > target->tv_sec
		|| (now->tv_sec == target->tv_sec && now->tv_nsec >= target->tv_nsec);
}

static long
get_wm_state_locked(Window w)
{
	Atom actual_type;
	int actual_fmt;
	unsigned long nitems, bytes_after;
	unsigned char *prop = NULL;
	long state = -1;

	if(atom_wm_state == None)
		return -1;
	if(XGetWindowProperty(x11_dpy, w, atom_wm_state, 0, 2, False,
		atom_wm_state, &actual_type, &actual_fmt, &nitems, &bytes_after, &prop) == Success){
		if(prop != NULL && nitems >= 1 && actual_fmt == 32)
			state = *(long*)prop;
		if(prop != NULL)
			XFree(prop);
	}
	return state;
}

static void
set_wm_state_locked(Window w, long state)
{
	long data[2];

	if(atom_wm_state == None || w == None)
		return;
	data[0] = state;
	data[1] = None;
	XChangeProperty(x11_dpy, w, atom_wm_state, atom_wm_state, 32,
		PropModeReplace, (unsigned char*)data, 2);
}

static void
wait_for_withdraw_locked(Window child)
{
	Window root = DefaultRootWindow(x11_dpy);
	int i;

	XWithdrawWindow(x11_dpy, child, DefaultScreen(x11_dpy));
	XSync(x11_dpy, False);

	/* NOTE: runs with x11_mu held during x11_spawn -- every tick the
	 * parent sleeps here, acme's main thread waits on the same mutex.
	 * Keep the wait short and densely sampled. */
	for(i = 0; i < 24; i++){
		Window rroot, rparent, *children = NULL;
		unsigned int nchildren = 0;
		XWindowAttributes wa;
		long st;

		if(!XGetWindowAttributes(x11_dpy, child, &wa))
			return;
		rparent = None;
		if(XQueryTree(x11_dpy, child, &rroot, &rparent, &children, &nchildren) && children != NULL)
			XFree(children);
		st = get_wm_state_locked(child);
		if(rparent == root && wa.map_state == IsUnmapped && st != NormalState)
			break;
		usleep(5000);
	}
}

static int
window_list_push_unique(Window **v, int *n, int *cap, Window w)
{
	int i;

	for(i = 0; i < *n; i++)
		if((*v)[i] == w)
			return 1;
	return window_list_push(v, n, cap, w);
}

static int
is_ignored_window_locked(Window w)
{
	int i;

	for(i = 0; i < x11_nignored; i++)
		if(x11_ignored[i] == w)
			return 1;
	return 0;
}

static void
ignore_window_locked(Window w)
{
	if(w != None)
		window_list_push_unique(&x11_ignored, &x11_nignored, &x11_ignored_cap, w);
}

static void
unignore_window_locked(Window w)
{
	int i;

	for(i = 0; i < x11_nignored; i++){
		if(x11_ignored[i] == w){
			x11_ignored[i] = x11_ignored[--x11_nignored];
			return;
		}
	}
}

static int
x11_is_embeddable(Window w, Atom require_wm_state)
{
	XWindowAttributes wa;
	Atom actual = None;
	int fmt = 0;
	unsigned long n = 0, after = 0;
	unsigned char *data = NULL;

	if(!XGetWindowAttributes(x11_dpy, w, &wa))
		return 0;
	if(wa.override_redirect || wa.class != InputOutput)
		return 0;
	if(wa.map_state != IsViewable || wa.width <= 1 || wa.height <= 1)
		return 0;

	if(atom_net_wm_window_type != None
	&& XGetWindowProperty(x11_dpy, w, atom_net_wm_window_type, 0, 8, False,
		XA_ATOM, &actual, &fmt, &n, &after, &data) == Success && data != NULL){
		int is_normal = 0;
		Atom *atoms = (Atom*)data;
		unsigned long i;

		for(i = 0; i < n; i++){
			if(atoms[i] == atom_net_wm_window_type_normal)
				is_normal = 1;
		}
		XFree(data);
		if(n > 0 && !is_normal)
			return 0;
	}

	if(require_wm_state != None && get_wm_state_locked(w) < 0)
		return 0;
	return 1;
}

static void
scan_tree_windows_locked(Window root, Window **v, int *n, int *cap,
	Atom require, int depth)
{
	Window rroot, rparent, *children = NULL;
	unsigned int nchildren = 0, i;

	if(depth > 8)
		return;
	if(!XQueryTree(x11_dpy, root, &rroot, &rparent, &children, &nchildren))
		return;
	for(i = 0; i < nchildren; i++){
		Window w = children[i];
		XWindowAttributes wa;

		if(w == x11_host || slot_owns_window(w))
			continue;
		if(!XGetWindowAttributes(x11_dpy, w, &wa))
			continue;
		if(wa.override_redirect || wa.map_state == IsUnmapped)
			continue;
		if(x11_is_embeddable(w, require)){
			if(!window_list_push_unique(v, n, cap, w))
				break;
		}else
			scan_tree_windows_locked(w, v, n, cap, require, depth + 1);
	}
	if(children != NULL)
		XFree(children);
}

static int
collect_windows_locked(Window **out)
{
	Window root = DefaultRootWindow(x11_dpy);
	Window *v = NULL;
	int n = 0, cap = 0;
	Atom actual_type;
	int actual_fmt;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *prop = NULL;
	unsigned long j;

	*out = NULL;
	if(atom_net_client_list != None
	&& XGetWindowProperty(x11_dpy, root, atom_net_client_list, 0, 4096, False,
		XA_WINDOW, &actual_type, &actual_fmt, &nitems, &bytes_after, &prop) == Success
	&& prop != NULL && actual_fmt == 32){
		Window *list = (Window*)prop;

		for(j = 0; j < nitems; j++){
			Window w = list[j];

			if(w == x11_host || slot_owns_window(w))
				continue;
			if(x11_is_embeddable(w, atom_wm_state))
				window_list_push_unique(&v, &n, &cap, w);
		}
		XFree(prop);
	}
	/* Also walk the WM tree requiring WM_STATE so clients omitted from
	 * (or lagging behind) _NET_CLIENT_LIST are still found. */
	scan_tree_windows_locked(root, &v, &n, &cap, atom_wm_state, 0);
	if(v != NULL){
		*out = v;
		return n;
	}
	/* Bare X server with no WM setting WM_STATE */
	scan_tree_windows_locked(root, &v, &n, &cap, None, 0);
	*out = v;
	return n;
}

static void
snapshot_existing_into_ignored_locked(Window exclude)
{
	Window *list = NULL;
	int n, i;

	n = collect_windows_locked(&list);
	for(i = 0; i < n; i++){
		if(list[i] != exclude)
			ignore_window_locked(list[i]);
	}
	free(list);
}

static void
send_configure_and_expose_locked(Window dst, int w, int h)
{
	XEvent ev;

	if(dst == None || w <= 0 || h <= 0)
		return;
	memset(&ev, 0, sizeof ev);
	ev.xconfigure.type = ConfigureNotify;
	ev.xconfigure.event = dst;
	ev.xconfigure.window = dst;
	ev.xconfigure.x = 0;
	ev.xconfigure.y = 0;
	ev.xconfigure.width = w;
	ev.xconfigure.height = h;
	XSendEvent(x11_dpy, dst, False, StructureNotifyMask, &ev);

	XClearArea(x11_dpy, dst, 0, 0, 0, 0, True);

	memset(&ev, 0, sizeof ev);
	ev.xexpose.type = Expose;
	ev.xexpose.window = dst;
	ev.xexpose.x = 0;
	ev.xexpose.y = 0;
	ev.xexpose.width = w;
	ev.xexpose.height = h;
	ev.xexpose.count = 0;
	XSendEvent(x11_dpy, dst, False, ExposureMask, &ev);
}

typedef struct X11MenuAtoms X11MenuAtoms;
struct X11MenuAtoms
{
	Atom	kde_service;
	Atom	kde_path;
	Atom	gtk_bus;
	Atom	gtk_menubar;
	Atom	gtk_appmenu;
	Atom	gtk_win;
	Atom	gtk_app;
	Atom	client_leader;
};

static X11MenuAtoms x11_matoms;

static void x11_inspect_window_menu(Display*, X11Slot*, const X11MenuAtoms*, Window);
static void x11_sync_shield_locked(void);
static pid_t x11_window_pid_locked(Window w);
static unsigned long x11_get_window_prop(Display*, Window, Atom);
static void x11_destroy(void *handle, int killproc);

static void
attach_child_locked(X11Slot *s, Window child, int do_reparent)
{
	int sx, sy, sw, sh;
	unsigned int btn;

	s->reacquiring = 0;
	s->scan_over = 0;
	{
		XClassHint ch;

		memset(&ch, 0, sizeof ch);
		if(XGetClassHint(x11_dpy, child, &ch)){
			const char *cls = (ch.res_class && ch.res_class[0])
				? ch.res_class : ch.res_name;
			if(cls != NULL && cls[0] != '\0'){
				free(s->child_class);
				s->child_class = strdup(cls);
			}
			if(ch.res_name != NULL)
				XFree(ch.res_name);
			if(ch.res_class != NULL)
				XFree(ch.res_class);
		}
	}

	s->child = child;
	s->ever_mapped = 1;
	s->unmap_pending = 0;
	s->child_pid = x11_window_pid_locked(child);
	s->child_leader = x11_get_window_prop(x11_dpy, child, x11_matoms.client_leader);
	scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
	if(x11_debug)
		fprintf(stderr, "foreign-x11: attach child=0x%lx -> container=0x%lx reparent=%d geom=%dx%d cmd=%s cls=%s\n",
			(unsigned long)child, (unsigned long)s->container, do_reparent, sw, sh,
			s->cmdname ? s->cmdname : "-",
			s->child_class ? s->child_class : "-");

	XSelectInput(x11_dpy, child, StructureNotifyMask | PropertyChangeMask);
	add_event_mask_locked(child, FocusChangeMask);
	XSetWindowBorderWidth(x11_dpy, child, 0);
	if(do_reparent){
		wait_for_withdraw_locked(child);
		XReparentWindow(x11_dpy, child, s->container, 0, 0);
		XSync(x11_dpy, False);
	}
	set_wm_state_locked(child, NormalState);

	if(s->visible && s->w > 0 && s->h > 0){
		XMoveResizeWindow(x11_dpy, s->container, sx, sy, (unsigned int)sw, (unsigned int)sh);
		XMapRaised(x11_dpy, s->container);
	}else
		XUnmapWindow(x11_dpy, s->container);

	XMapWindow(x11_dpy, child);
	XSync(x11_dpy, False);
	s->attach_serial = NextRequest(x11_dpy);

	XMoveResizeWindow(x11_dpy, child, 0, 0, (unsigned int)sw, (unsigned int)sh);
	if(s->visible && s->w > 0 && s->h > 0)
		send_configure_and_expose_locked(child, sw, sh);

	/* Grab only buttons 1-3: wheel events (and any other buttons) must
	 * bypass the synchronous grab entirely and go straight to the
	 * embedded app. */
	for(btn = Button1; btn <= Button3; btn++)
		XGrabButton(x11_dpy, btn, AnyModifier, s->container, True,
			ButtonPressMask, GrabModeSync, GrabModeAsync, None, None);

	send_xembed(child, XEMBED_EMBEDDED_NOTIFY, 0, (long)s->container, XEMBED_VERSION);
	send_xembed(child, XEMBED_WINDOW_ACTIVATE, 0, 0, 0);
	/* Inspect menus immediately so re-attached windows do not rely on
	 * catching a post-attach MapNotify */
	if(s->menu_win == 0)
		x11_inspect_window_menu(x11_dpy, s, &x11_matoms, child);
	x11_sync_shield_locked();
	XFlush(x11_dpy);

	s->poke_pending = 1;
	clock_gettime(CLOCK_MONOTONIC, &s->poke_at);
	timespec_add_ms(&s->poke_at, 150);
}

/*
 * The embedded child we believe holds the X input focus, tracked from
 * FocusIn/FocusOut (attach_child_locked subscribes FocusChangeMask on
 * every child) so focus_slot_locked and EnterNotify need no
 * XGetInputFocus/XQueryTree round-trips per event.  FocusOut with
 * detail NotifyInferior means focus moved to a descendant of the child
 * (e.g. GTK's internal focus window), so the slot still owns it.
 */
static Window	x11_focus_child;

static int
window_ids_equal(Window a, Window b)
{
	return a != None && b != None && a == b;
}


/* Read-modify-write a comma-capable atom LIST property (_NET_WM_STATE
 * and friends): adding or removing exactly ONE atom while preserving
 * all the others.  Overwriting wholesale would drop sibling state
 * (FULLSCREEN wiped by a FOCUSED transition and vice versa). */
static void
x11_atom_list_set(Display *dpy, Window w, Atom prop, Atom item, int want)
{
	Atom actual = None;
	int fmt = 0, i, n;
	unsigned long nitems = 0, after = 0;
	unsigned char *pdata = NULL;
	Atom *list, *out;
	int have = 0;

	if(prop == None || item == None || w == None)
		return;
	if(XGetWindowProperty(dpy, w, prop, 0, 64, False, XA_ATOM,
		&actual, &fmt, &nitems, &after, &pdata) == Success
	&& pdata != NULL && fmt == 32){
		list = (Atom*)pdata;
		out = (Atom*)malloc((nitems + 1) * sizeof(Atom));
		if(out == NULL){
			XFree(pdata);
			return;
		}
		for(i = 0, n = 0; (unsigned long)i < nitems; i++){
			if(list[i] == item){
				have = 1;
				if(!want)
					continue;	/* drop */
			}
			out[n++] = list[i];
		}
		if(want && !have && n <= 64)
			out[n++] = item;
		if(n > 0)
			XChangeProperty(dpy, w, prop, XA_ATOM, 32,
				PropModeReplace, (unsigned char*)out, n);
		else
			XDeleteProperty(dpy, w, prop);
		free(out);
	}else if(want){
		Atom one = item;

		XChangeProperty(dpy, w, prop, XA_ATOM, 32,
			PropModeReplace, (unsigned char*)&one, 1);
	}
	if(pdata != NULL)
		XFree(pdata);
}

static int
x11_has_protocol(Display *dpy, Window w, Atom protos_atom, Atom want)
{
	Atom *p = NULL;
	int n = 0, i, yes = 0;

	if(protos_atom == None || want == None)
		return 0;
	if(XGetWMProtocols(dpy, w, &p, &n) && p != NULL){
		for(i = 0; i < n; i++)
			if(p[i] == want){
				yes = 1;
				break;
			}
		XFree(p);
	}
	return yes;
}

/* ICCCM WM_TAKE_FOCUS: GTK3/Firefox gate real keyboard activation on
 * this client-message when the protocol is advertised. */
static void
x11_send_take_focus(Display *dpy, Window w, Time ts)
{
	if(atom_wm_protocols == None || atom_wm_take_focus == None)
		return;
	if(!x11_has_protocol(dpy, w, atom_wm_protocols, atom_wm_take_focus))
		return;
	{
		XClientMessageEvent cm;

		memset(&cm, 0, sizeof cm);
		cm.type = ClientMessage;
		cm.window = w;
		cm.message_type = atom_wm_protocols;
		cm.format = 32;
		cm.data.l[0] = (long)atom_wm_take_focus;
		cm.data.l[1] = (long)(ts != CurrentTime ? ts : CurrentTime);
		XSendEvent(dpy, w, False, NoEventMask, (XEvent*)&cm);
	}
}

static void
x11_arm_layout_suppress_locked(X11Slot *s, int ms)
{
	struct timespec until;

	clock_gettime(CLOCK_MONOTONIC, &until);
	timespec_add_ms(&until, ms);
	x11_layout_suppress_until = until;
	if(s != NULL)
		s->resize_suppress_until = until;
}

static int
x11_suppress_active_locked(X11Slot *s)
{
	struct timespec enow;
	int check_slot, check_layout;

	check_slot = (s != NULL
		&& (s->resize_suppress_until.tv_sec != 0 || s->resize_suppress_until.tv_nsec != 0));
	check_layout = (x11_layout_suppress_until.tv_sec != 0 || x11_layout_suppress_until.tv_nsec != 0);
	if(!check_slot && !check_layout)
		return 0;
	clock_gettime(CLOCK_MONOTONIC, &enow);
	if(check_slot && !timespec_reached(&enow, &s->resize_suppress_until))
		return 1;
	if(check_layout && !timespec_reached(&enow, &x11_layout_suppress_until))
		return 1;
	return 0;
}

static void
focus_slot_locked(X11Slot *s, const char *why)
{
	Atom *protos = NULL;
	int n = 0, i, wants_take = 0;

	if(s == NULL || s->child == None || !s->visible)
		return;
	if(x11_focus_child == s->child)
		return;

	if(x11_debug)
		fprintf(stderr, "foreign-x11: focus_slot why=%s child=0x%lx held=%d\n",
			why != NULL ? why : "-", (unsigned long)s->child, sdl3_buttons_held());
	XSetInputFocus(x11_dpy, s->child, RevertToParent, CurrentTime);
	/* Optimistic: the FocusIn on s->child confirms it. */
	x11_focus_child = s->child;
	/* EWMH twin of the X focus: GTK3 apps query _NET_WM_STATE_
	 * FOCUSED for styling chrome; without it text fields render
	 * unfocused even with the caret blinking. */
	x11_atom_list_set(x11_dpy, s->child, atom_net_wm_state,
		atom_net_wm_state_focused, 1);
	s->hover_focus = 1;
	/* The embedded child just took input: drop any phantom modifier
	 * or button state SDL3 tracked while Acme owned the keyboard. */
	if(!sdl3_buttons_held())
		sdl3_reset_input_state();
	if(atom_wm_take_focus != None
	&& XGetWMProtocols(x11_dpy, s->child, &protos, &n) && protos != NULL){
		for(i = 0; i < n; i++){
			if(protos[i] == atom_wm_take_focus){
				wants_take = 1;
				break;
			}
		}
		XFree(protos);
	}
	if(wants_take && atom_wm_protocols != None){
		XEvent cm;

		memset(&cm, 0, sizeof cm);
		cm.xclient.type = ClientMessage;
		cm.xclient.window = s->child;
		cm.xclient.message_type = atom_wm_protocols;
		cm.xclient.format = 32;
		cm.xclient.data.l[0] = (long)atom_wm_take_focus;
		cm.xclient.data.l[1] = CurrentTime;
		XSendEvent(x11_dpy, s->child, False, NoEventMask, &cm);
	}
	{
		Atom actual = None;
		int fmt = 0;
		unsigned long nitems = 0, after = 0;
		unsigned char *prop = NULL;
		if(atom_xembed_info != None
		&& XGetWindowProperty(x11_dpy, s->child, atom_xembed_info, 0, 2, False,
			AnyPropertyType, &actual, &fmt, &nitems, &after, &prop) == Success
		&& actual != None){
			send_xembed(s->child, XEMBED_WINDOW_ACTIVATE, 0, 0, 0);
			send_xembed(s->child, XEMBED_FOCUS_IN, XEMBED_FOCUS_CURRENT, 0, 0);
		}
		if(prop != NULL)
			XFree(prop);
	}
	XFlush(x11_dpy);
}

static void
x11_init_menu_atoms(Display *dpy, X11MenuAtoms *a)
{
	a->kde_service   = XInternAtom(dpy, "_KDE_NET_WM_APPMENU_SERVICE_NAME", False);
	a->kde_path      = XInternAtom(dpy, "_KDE_NET_WM_APPMENU_OBJECT_PATH", False);
	a->gtk_bus       = XInternAtom(dpy, "_GTK_UNIQUE_BUS_NAME", False);
	a->gtk_menubar   = XInternAtom(dpy, "_GTK_MENUBAR_OBJECT_PATH", False);
	a->gtk_appmenu   = XInternAtom(dpy, "_GTK_APP_MENU_OBJECT_PATH", False);
	a->gtk_win       = XInternAtom(dpy, "_GTK_WINDOW_OBJECT_PATH", False);
	a->gtk_app       = XInternAtom(dpy, "_GTK_APPLICATION_OBJECT_PATH", False);
	a->client_leader = XInternAtom(dpy, "WM_CLIENT_LEADER", False);
}

static int
x11_is_menu_atom(const X11MenuAtoms *a, Atom atom)
{
	return atom == a->kde_service || atom == a->kde_path
		|| atom == a->gtk_bus || atom == a->gtk_menubar
		|| atom == a->gtk_appmenu || atom == a->gtk_win
		|| atom == a->gtk_app || atom == a->client_leader;
}

static char*
x11_get_str_prop(Display *dpy, Window w, Atom prop)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;
	char *res = NULL;

	if(dpy == NULL || w == 0 || prop == None)
		return NULL;
	if(XGetWindowProperty(dpy, w, prop, 0, 1024, False, AnyPropertyType,
		&actual_type, &actual_format, &nitems, &bytes_after, &data) == Success
		&& data != NULL){
		if(actual_format == 8 && nitems > 0)
			res = strndup((const char*)data, (size_t)nitems);
		XFree(data);
	}
	return res;
}

static Window
x11_get_window_prop(Display *dpy, Window w, Atom prop)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;
	Window res = 0;

	if(dpy == NULL || w == 0 || prop == None)
		return 0;
	if(XGetWindowProperty(dpy, w, prop, 0, 1, False, AnyPropertyType,
		&actual_type, &actual_format, &nitems, &bytes_after, &data) == Success
		&& data != NULL){
		if(actual_format == 32 && nitems >= 1)
			res = (Window)(*(unsigned long*)data);
		XFree(data);
	}
	return res;
}

static char*
x11_get_str_prop_with_leader(Display *dpy, Window w, Window leader, Atom prop)
{
	char *s = x11_get_str_prop(dpy, w, prop);
	if(s == NULL && leader != 0 && leader != w)
		s = x11_get_str_prop(dpy, leader, prop);
	return s;
}

static void
x11_inspect_window_menu(Display *dpy, X11Slot *slot,
	const X11MenuAtoms *a, Window w)
{
	Window leader;
	char *ksvc, *kpth;
	char *gbus, *gmb, *gam, *gwin, *gapp;
	char sig[1024];

	if(dpy == NULL || slot == NULL || w == 0)
		return;

	leader = x11_get_window_prop(dpy, w, a->client_leader);
	add_event_mask_locked(w, StructureNotifyMask | PropertyChangeMask);
	if(leader != 0 && leader != w)
		add_event_mask_locked(leader, PropertyChangeMask);

	slot->menu_win = w;
	slot->menu_leader = leader;
	if(slot->menu == NULL)
		return;

	/* 1. Check KDE/Qt/Electron _KDE_NET_WM_APPMENU_* properties */
	ksvc = x11_get_str_prop_with_leader(dpy, w, leader, a->kde_service);
	kpth = x11_get_str_prop_with_leader(dpy, w, leader, a->kde_path);
	if(ksvc != NULL && ksvc[0] != '\0' && kpth != NULL && kpth[0] == '/'){
		snprintf(sig, sizeof sig, "dbus:%s:%s", ksvc, kpth);
		if(slot->last_menu_sig == NULL || strcmp(slot->last_menu_sig, sig) != 0){
			free(slot->last_menu_sig);
			slot->last_menu_sig = strdup(sig);
			foreign_menu_set_dbusmenu(slot->menu, ksvc, kpth);
		}
		free(ksvc);
		free(kpth);
		return;
	}
	free(ksvc);
	free(kpth);

	/* 2. Check GTK3/GTK4 _GTK_* properties */
	gbus = x11_get_str_prop_with_leader(dpy, w, leader, a->gtk_bus);
	gmb  = x11_get_str_prop_with_leader(dpy, w, leader, a->gtk_menubar);
	gam  = x11_get_str_prop_with_leader(dpy, w, leader, a->gtk_appmenu);
	gwin = x11_get_str_prop_with_leader(dpy, w, leader, a->gtk_win);
	gapp = x11_get_str_prop_with_leader(dpy, w, leader, a->gtk_app);
	if(gbus != NULL && gbus[0] != '\0'
	&& ((gmb != NULL && gmb[0] == '/') || (gam != NULL && gam[0] == '/'))){
		snprintf(sig, sizeof sig, "gtk:%s:%s:%s:%s:%s",
			gbus, gmb ? gmb : "", gam ? gam : "",
			gwin ? gwin : "", gapp ? gapp : "");
		if(slot->last_menu_sig == NULL || strcmp(slot->last_menu_sig, sig) != 0){
			free(slot->last_menu_sig);
			slot->last_menu_sig = strdup(sig);
			foreign_menu_set_gtk(slot->menu, gbus, gmb, gam, gwin, gapp);
		}
		free(gbus); free(gmb); free(gam); free(gwin); free(gapp);
		return;
	}
	free(gbus); free(gmb); free(gam); free(gwin); free(gapp);

	/* 3. Register XID with com.canonical.AppMenu.Registrar (Firefox, LibreOffice, etc.) */
	snprintf(sig, sizeof sig, "xid:0x%lx:0x%lx", (unsigned long)w, (unsigned long)leader);
	if(slot->last_menu_sig == NULL || strcmp(slot->last_menu_sig, sig) != 0){
		free(slot->last_menu_sig);
		slot->last_menu_sig = strdup(sig);
		foreign_menu_set_x11_window(slot->menu,
			(unsigned int)w, (unsigned int)leader);
	}
}

static int
class_token_matches(const char *cls, const char *name)
{
	size_t clen, nlen;

	if(cls == NULL || cls[0] == '\0' || name == NULL || name[0] == '\0')
		return 0;
	if(strcasestr(cls, name) != NULL)
		return 1;
	/* Also match suffixed binaries like "mupdf-x11" / "firefox-esr" against
	 * WM_CLASS "mupdf" / "firefox". */
	clen = strlen(cls);
	nlen = strlen(name);
	if(nlen > clen && strncasecmp(name, cls, clen) == 0
	&& (name[clen] == '-' || name[clen] == '_' || name[clen] == '.'))
		return 1;
	return 0;
}

static int
wm_class_matches(Window w, const char *name)
{
	XClassHint ch;
	int m = 0;

	if(name == NULL || name[0] == '\0')
		return 0;
	memset(&ch, 0, sizeof ch);
	if(!XGetClassHint(x11_dpy, w, &ch))
		return 0;
	if(class_token_matches(ch.res_name, name)
	|| class_token_matches(ch.res_class, name))
		m = 1;
	if(ch.res_name != NULL)
		XFree(ch.res_name);
	if(ch.res_class != NULL)
		XFree(ch.res_class);
	return m;
}

#ifdef HAVE_XRES
static Window
xres_find_by_pid_locked(X11Slot *s, Window *list, int n, pid_t target)
{
	int i;

	if(!xres_have || target <= 0 || n <= 0)
		return None;
	for(i = 0; i < n; i++){
		XResClientIdSpec spec;
		XResClientIdValue *ids = NULL;
		long nids = 0, j;
		Window found = None;

		if(in_snapshot_locked(s, list[i]))
			continue;
		spec.client = list[i];
		spec.mask = XRES_CLIENT_ID_PID_MASK;
		if(XResQueryClientIds(x11_dpy, 1, &spec, &nids, &ids) != Success
		|| ids == NULL)
			continue;
		for(j = 0; j < nids; j++){
			pid_t p;

			if(XResGetClientIdType(&ids[j]) != XRES_CLIENT_ID_PID)
				continue;
			p = XResGetClientPid(&ids[j]);
			if(p > 0 && is_pid_descendant(p, target)){
				/* Return the actual Window XID, not ids[j].spec.client
				 * (which XRes normalizes to the client resource_base). */
				found = list[i];
				break;
			}
		}
		XResClientIdsDestroy(nids, ids);
		if(found != None)
			return found;
	}
	return None;
}
#endif /* HAVE_XRES */

static pid_t
x11_xres_pid_locked(Window w)
{
#ifdef HAVE_XRES
	XResClientIdSpec spec;
	XResClientIdValue *ids = NULL;
	long nids = 0, j;
	pid_t pid = 0;

	if(!xres_have || w == None)
		return 0;
	spec.client = w;
	spec.mask = XRES_CLIENT_ID_PID_MASK;
	if(XResQueryClientIds(x11_dpy, 1, &spec, &nids, &ids) != Success || ids == NULL)
		return 0;
	for(j = 0; j < nids; j++){
		if(XResGetClientIdType(&ids[j]) == XRES_CLIENT_ID_PID){
			pid_t p = XResGetClientPid(&ids[j]);
			if(p > 0){
				pid = p;
				break;
			}
		}
	}
	XResClientIdsDestroy(nids, ids);
	return pid;
#else
	(void)w;
	return 0;
#endif
}

/* Prefer XRes (true host kernel PID, even for sandboxed/Flatpak apps),
 * falling back to _NET_WM_PID. */
static pid_t
x11_window_pid_locked(Window w)
{
	pid_t p = x11_xres_pid_locked(w);
	if(p > 0)
		return p;
	return window_pid(w);
}

static int
x11_window_matches_pid_locked(Window w, pid_t target)
{
	pid_t p;

	if(target <= 0 || w == None)
		return 0;
	p = x11_xres_pid_locked(w);
	if(p > 0 && is_pid_descendant(p, target))
		return 1;
	p = window_pid(w);
	if(p > 0 && is_pid_descendant(p, target))
		return 1;
	return 0;
}

static int
x11_is_auto_adoptable_locked(Window w)
{
	Window trans = None;
	Atom actual = None;
	int fmt = 0;
	unsigned long n = 0, after = 0;
	unsigned char *data = NULL;

	if(w == None || w == x11_host || slot_owns_window(w) || is_ignored_window_locked(w))
		return 0;
	/* Keep transient dialogs (Open/Save/Print/Find) floating over their parent */
	if(XGetTransientForHint(x11_dpy, w, &trans) && trans != None
	&& trans != DefaultRootWindow(x11_dpy))
		return 0;
	if(atom_net_wm_window_type != None
	&& XGetWindowProperty(x11_dpy, w, atom_net_wm_window_type, 0, 8, False,
		XA_ATOM, &actual, &fmt, &n, &after, &data) == Success && data != NULL){
		Atom *atoms = (Atom*)data;
		unsigned long i;
		int bad = 0;

		for(i = 0; i < n; i++){
			if(atoms[i] == atom_net_wm_window_type_dialog
			|| atoms[i] == atom_net_wm_window_type_utility
			|| atoms[i] == atom_net_wm_window_type_splash
			|| atoms[i] == atom_net_wm_window_type_menu
			|| atoms[i] == atom_net_wm_window_type_popup_menu
			|| atoms[i] == atom_net_wm_window_type_dropdown_menu
			|| atoms[i] == atom_net_wm_window_type_tooltip)
				bad = 1;
		}
		XFree(data);
		if(bad)
			return 0;
	}
	return 1;
}

static void
pick_x11_window_name_locked(Window w, pid_t wpid, char *out, size_t outsz)
{
	XClassHint ch;
	char *wmname = NULL;
	char comm[64];
	const char *name = NULL;
	size_t i;

	memset(&ch, 0, sizeof ch);
	if(XGetClassHint(x11_dpy, w, &ch)){
		if(ch.res_name != NULL && ch.res_name[0] != '\0')
			name = ch.res_name;
		else if(ch.res_class != NULL && ch.res_class[0] != '\0')
			name = ch.res_class;
	}
	if(name == NULL && atom_net_wm_name != None){
		wmname = x11_get_str_prop(x11_dpy, w, atom_net_wm_name);
		if(wmname != NULL && wmname[0] != '\0')
			name = wmname;
	}
	if(name == NULL && wpid > 0){
		char path[64];
		FILE *fp;
		snprintf(path, sizeof path, "/proc/%d/comm", (int)wpid);
		fp = fopen(path, "r");
		if(fp != NULL){
			if(fgets(comm, sizeof comm, fp) != NULL){
				size_t len = strlen(comm);
				while(len > 0 && (comm[len-1] == '\n' || comm[len-1] == '\r'))
					comm[--len] = '\0';
				if(len > 0)
					name = comm;
			}
			fclose(fp);
		}
	}
	if(name == NULL)
		name = "window";
	for(i = 0; name[i] != '\0' && i + 1 < outsz; i++){
		unsigned char c = (unsigned char)name[i];
		out[i] = (c <= ' ' || c == 0x7f) ? '-' : (char)c;
	}
	out[i] = '\0';
	free(wmname);
	if(ch.res_name != NULL)
		XFree(ch.res_name);
	if(ch.res_class != NULL)
		XFree(ch.res_class);
}

static Window
find_spawn_window_locked(X11Slot *s)
{
	Window *list = NULL;
	int n, i;
	Window found = None;

	n = collect_windows_locked(&list);
	if(list == NULL)
		return None;

	/* Stage 1: _NET_WM_PID ancestry */
	for(i = 0; i < n; i++){
		pid_t wpid;

		if(in_snapshot_locked(s, list[i]))
			continue;
		wpid = window_pid(list[i]);
		if(wpid > 0 && is_pid_descendant(wpid, s->pid)){
			found = list[i];
			if(x11_debug)
				fprintf(stderr, "foreign-x11: stage 1 pid match 0x%lx (pid %d)\n",
					(unsigned long)found, (int)wpid);
			goto out;
		}
	}

#ifdef HAVE_XRES
	/* Stage 2: kernel PID via XRes (handles mupdf when libXRes is available) */
	found = xres_find_by_pid_locked(s, list, n, s->pid);
	if(found != None){
		if(x11_debug)
			fprintf(stderr, "foreign-x11: stage 2 XRes match 0x%lx\n",
				(unsigned long)found);
		goto out;
	}
#endif

	/* Stage 3a: new-window diff matching command name or prior child's WM_CLASS */
	for(i = 0; i < n; i++){
		Window w = list[i];

		if(in_snapshot_locked(s, w))
			continue;
		if(wm_class_matches(w, s->cmdname)
		|| wm_class_matches(w, s->child_class)){
			found = w;
			if(x11_debug)
				fprintf(stderr, "foreign-x11: stage 3a class match 0x%lx (cmd=%s prev=%s)\n",
					(unsigned long)found,
					s->cmdname ? s->cmdname : "-",
					s->child_class ? s->child_class : "-");
			goto out;
		}
	}

	/* Stage 3b: initial spawn only — allow a newly mapped window with no
	 * _NET_WM_PID even if its WM_CLASS doesn't match the binary name */
	if(!s->reacquiring){
		for(i = 0; i < n; i++){
			Window w = list[i];

			if(in_snapshot_locked(s, w))
				continue;
			if(window_pid(w) == 0){
				found = w;
				if(x11_debug)
					fprintf(stderr, "foreign-x11: stage 3b pidless new-window match 0x%lx\n",
						(unsigned long)found);
				break;
			}
		}
	}

	if(found == None && x11_debug){
		for(i = 0; i < n; i++){
			Window w = list[i];
			XClassHint ch;

			if(in_snapshot_locked(s, w) || w == s->last_miss)
				continue;
			s->last_miss = w;
			memset(&ch, 0, sizeof ch);
			XGetClassHint(x11_dpy, w, &ch);
			fprintf(stderr, "foreign-x11: unmatched candidate 0x%lx pid=%d class=(%s,%s) want=(%s,%s)\n",
				(unsigned long)w, (int)window_pid(w),
				ch.res_name ? ch.res_name : "-",
				ch.res_class ? ch.res_class : "-",
				s->cmdname ? s->cmdname : "-",
				s->child_class ? s->child_class : "-");
			if(ch.res_name != NULL) XFree(ch.res_name);
			if(ch.res_class != NULL) XFree(ch.res_class);
		}
	}
out:
	free(list);
	return found;
}

static void
x11_complete_primary_id(const char *data, size_t len, int done_id)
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

	pthread_mutex_lock(&x11_prim_mu);
	free(x11_prim_buf);
	x11_prim_buf = copy;
	x11_prim_len = len;
	x11_prim_done_id = done_id;
	pthread_cond_broadcast(&x11_prim_cond);
	pthread_mutex_unlock(&x11_prim_mu);
}

/*
 * Aborts (no owner, no child, copy timeout) satisfy whoever is waiting
 * RIGHT NOW with an empty result.  Real fetch outcomes credit the
 * request that STARTED the fetch via x11_complete_primary_id(...,
 * x11_prim_fetch_req).
 */
static int
x11_prim_current_req(void)
{
	int r;

	pthread_mutex_lock(&x11_prim_mu);
	r = x11_prim_req_id;
	pthread_mutex_unlock(&x11_prim_mu);
	return r;
}

static void
x11_complete_primary(const char *data, size_t len)
{
	x11_complete_primary_id(data, len, x11_prim_current_req());
}

static void
x11_append_incr(char **buf, size_t *len, size_t *cap, const unsigned char *data, size_t add)
{
	if(*len + add > ACME_CLIP_MAX)
		add = (*len < ACME_CLIP_MAX) ? (ACME_CLIP_MAX - *len) : 0;
	if(add == 0)
		return;
	if(*len + add + 1 > *cap){
		size_t ncap = *cap ? *cap * 2 : 65536;
		char *nb;
		while(ncap < *len + add + 1)
			ncap *= 2;
		nb = (char*)realloc(*buf, ncap);
		if(nb == NULL)
			return;
		*buf = nb;
		*cap = ncap;
	}
	memcpy(*buf + *len, data, add);
	*len += add;
	(*buf)[*len] = '\0';
}

#ifdef HAVE_XTST
static int
slot_is_terminal_locked(X11Slot *s)
{
	static const char *terms[] = {
		"xterm", "urxvt", "rxvt", "st-256color", "st", "alacritty",
		"kitty", "foot", "wezterm", "konsole", "gnome-terminal",
		"xfce4-terminal", "tilix", "terminator", "sakura", "ghostty",
		NULL
	};
	XClassHint ch;
	int is_term = 0, i;

	if(s == NULL || s->child == None)
		return 0;
	memset(&ch, 0, sizeof ch);
	if(!XGetClassHint(x11_dpy, s->child, &ch))
		return 0;
	for(i = 0; terms[i] != NULL; i++){
		if((ch.res_name != NULL && strcasecmp(ch.res_name, terms[i]) == 0)
		|| (ch.res_class != NULL && strcasecmp(ch.res_class, terms[i]) == 0)){
			is_term = 1;
			break;
		}
	}
	if(ch.res_name != NULL)
		XFree(ch.res_name);
	if(ch.res_class != NULL)
		XFree(ch.res_class);
	return is_term;
}
#endif /* HAVE_XTST */

static void
x11_clip_restore_now_locked(void)
{
	x11_clip_restore_pending = 0;
	if(!x11_clip_saved_valid){
		/* Nothing to reinstate (clipboard was empty / non-text).
		 * Release ownership instead of leaving x11_sel_win holding
		 * CLIPBOARD with a NULL buffer -- requestors would be
		 * refused forever, wedging later pastes. */
		if(x11_clip_owns){
			XSetSelectionOwner(x11_dpy, atom_clipboard, None, CurrentTime);
			x11_clip_owns = (XGetSelectionOwner(x11_dpy, atom_clipboard) == x11_sel_win);
			XFlush(x11_dpy);
		}
		return;
	}
	free(x11_clip_buf);
	x11_clip_buf = x11_clip_saved_buf;
	x11_clip_len = x11_clip_saved_len;
	x11_clip_saved_buf = NULL;
	x11_clip_saved_len = 0;
	x11_clip_saved_valid = 0;
	XSetSelectionOwner(x11_dpy, atom_clipboard, x11_sel_win, CurrentTime);
	x11_clip_owns = (XGetSelectionOwner(x11_dpy, atom_clipboard) == x11_sel_win);
	XFlush(x11_dpy);
}

static void
x11_prim_begin_fetch_locked(Atom selection, Atom target)
{
	if(x11_sel_win == None || XGetSelectionOwner(x11_dpy, selection) == None){
		x11_prim_fetching = 0;
		if(x11_prim_copy_state == 4){
			x11_prim_copy_state = 0;
			x11_clip_restore_now_locked();
		}
		x11_complete_primary(NULL, 0);
		return;
	}
	x11_prim_sel = selection;
	x11_prim_fetching = 1;
	x11_prim_incr_active = 0;
	x11_prim_incr_len = 0;
	clock_gettime(CLOCK_MONOTONIC, &x11_prim_deadline);
	timespec_add_ms(&x11_prim_deadline, 350);
	XDeleteProperty(x11_dpy, x11_sel_win, atom_acme_prim);
	XConvertSelection(x11_dpy, selection, target, atom_acme_prim,
		x11_sel_win, CurrentTime);
	XFlush(x11_dpy);
}

static void
x11_prim_start_copy_locked(const struct timespec *now)
{
	if(x11_prim_slot == NULL || x11_prim_slot->child == None){
		x11_prim_copy_state = 0;
		x11_clip_restore_now_locked();
		x11_complete_primary(NULL, 0);
		return;
	}
	/* Claim CLIPBOARD with an empty sentinel so the app's Ctrl+C triggers SelectionClear */
	free(x11_clip_buf);
	x11_clip_buf = NULL;
	x11_clip_len = 0;
	XSetSelectionOwner(x11_dpy, atom_clipboard, x11_sel_win, CurrentTime);
	x11_clip_owns = (XGetSelectionOwner(x11_dpy, atom_clipboard) == x11_sel_win);
	focus_slot_locked(x11_prim_slot, "copy");
	XSync(x11_dpy, False);
	x11_prim_copy_state = 2;
	x11_prim_copy_at = *now;
	timespec_add_ms(&x11_prim_copy_at, 80);
}

static void
x11_prim_finish_fetch_locked(const char *data, size_t len)
{
	x11_prim_fetching = 0;
	x11_prim_tried_string = 0;
	x11_prim_incr_active = 0;
	if(x11_prim_copy_state == 4){
		x11_prim_copy_state = 0;
		x11_clip_restore_now_locked();
	}
	if(x11_debug)
		fprintf(stderr, "foreign-x11: get_selection done len=%zu\n", len);
	/* Credit the request that started THIS fetch.  A slow client's
	 * late SelectionNotify therefore cannot satisfy a request issued
	 * afterwards, and the 350ms-timeout empty result equally cannot. */
	x11_complete_primary_id(data, len, x11_prim_fetch_req);
}

static void
x11_prim_handle_notify_locked(XSelectionEvent *sev)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;

	/* Fetch already concluded (timeout / superseded): swallow the
	 * straggler instead of letting it overwrite x11_prim_buf and
	 * complete a request nobody is waiting on with stale data. */
	if(!x11_prim_fetching)
		return;
	if(sev->property == None){
		if(!x11_prim_tried_string){
			x11_prim_tried_string = 1;
			x11_prim_begin_fetch_locked(x11_prim_sel, XA_STRING);
		}else{
			x11_prim_finish_fetch_locked(NULL, 0);
		}
		return;
	}
	if(XGetWindowProperty(x11_dpy, x11_sel_win, sev->property, 0, ACME_CLIP_MAX / 4,
		True, AnyPropertyType, &actual_type, &actual_format,
		&nitems, &bytes_after, &data) != Success){
		x11_prim_finish_fetch_locked(NULL, 0);
		return;
	}
	if(actual_type == atom_incr){
		x11_prim_incr_active = 1;
		x11_prim_incr_len = 0;
		if(data != NULL)
			XFree(data);
		return;
	}
	if(actual_format == 8 && nitems > 0 && data != NULL)
		x11_prim_finish_fetch_locked((const char*)data, (size_t)nitems);
	else
		x11_prim_finish_fetch_locked(NULL, 0);
	if(data != NULL)
		XFree(data);
}

static void
x11_prim_handle_incr_locked(void)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;

	if(!x11_prim_incr_active)
		return;
	if(XGetWindowProperty(x11_dpy, x11_sel_win, atom_acme_prim, 0, ACME_CLIP_MAX / 4,
		True, AnyPropertyType, &actual_type, &actual_format,
		&nitems, &bytes_after, &data) != Success)
		return;
	if(nitems == 0){
		x11_prim_finish_fetch_locked(x11_prim_incr_buf, x11_prim_incr_len);
	}else if(actual_format == 8 && data != NULL){
		x11_append_incr(&x11_prim_incr_buf, &x11_prim_incr_len, &x11_prim_incr_cap,
			data, (size_t)nitems);
		/* Chunk progress refreshes the budget: a multi-second INCR
		 * stream of a huge selection must not die at the flat
		 * 350ms wall. */
		clock_gettime(CLOCK_MONOTONIC, &x11_prim_deadline);
		timespec_add_ms(&x11_prim_deadline, 350);
	}
	if(data != NULL)
		XFree(data);
}

/* The synthetic-key sequence inserts bounded pauses so the target app
 * observes modifier transitions.  Sleeping WHILE HOLDING x11_mu stalls
 * acme's main thread (resize/focus/unfocus all take it); release the
 * lock around the waits.  Callers run on the watcher thread. */
static void
sleep_unlocked(int us)
{
	pthread_mutex_unlock(&x11_mu);
	usleep(us);
	pthread_mutex_lock(&x11_mu);
}

static void
x11_send_key_locked(KeySym ks, int with_ctrl)
{
#ifdef HAVE_XTST
	static const unsigned int bad_mods =
		ShiftMask | ControlMask | Mod1Mask | Mod3Mask | Mod4Mask | Mod5Mask;
	static const int bad_rows[6] = {
		ShiftMapIndex, ControlMapIndex, Mod1MapIndex,
		Mod3MapIndex, Mod4MapIndex, Mod5MapIndex
	};
	Window qr = None, qc = None;
	int rx = 0, ry = 0, wx = 0, wy = 0;
	unsigned int qmask = 0;
	XkbStateRec xst;
	int have_xkb;
	unsigned int bad_latched = 0, bad_locked = 0;
	int cleared_any = 0;
	KeyCode kc_key;

	if(!xtst_have)
		return;

	memset(&xst, 0, sizeof xst);
	have_xkb = (XkbGetState(x11_dpy, XkbUseCoreKbd, &xst) == Success);
	XQueryPointer(x11_dpy, DefaultRootWindow(x11_dpy),
		&qr, &qc, &rx, &ry, &wx, &wy, &qmask);

	if((qmask & bad_mods) != 0 || (have_xkb && ((xst.mods & bad_mods) != 0))){
		char keys[32];
		XModifierKeymap *map;

		XQueryKeymap(x11_dpy, keys);
		map = XGetModifierMapping(x11_dpy);
		if(map != NULL){
			int r, k;
			for(r = 0; r < 6; r++){
				int row = bad_rows[r];
				for(k = 0; k < map->max_keypermod; k++){
					unsigned int kc = map->modifiermap[row * map->max_keypermod + k];
					if(kc != 0 && kc < 256
					&& ((unsigned char)keys[kc >> 3] & (1u << (kc & 7)))){
						XTestFakeKeyEvent(x11_dpy, (KeyCode)kc, False, CurrentTime);
						cleared_any = 1;
					}
				}
			}
			XFreeModifiermap(map);
		}
		if(have_xkb){
			bad_latched = xst.latched_mods & bad_mods;
			bad_locked  = xst.locked_mods  & bad_mods;
			if(bad_latched){
				XkbLatchModifiers(x11_dpy, XkbUseCoreKbd, bad_latched, 0);
				cleared_any = 1;
			}
			if(bad_locked){
				XkbLockModifiers(x11_dpy, XkbUseCoreKbd, bad_locked, 0);
				cleared_any = 1;
			}
		}
		if(cleared_any){
			XSync(x11_dpy, False);
			sleep_unlocked(10000);
		}
	}

	kc_key = XKeysymToKeycode(x11_dpy, ks);
	if(kc_key != 0){
		if(with_ctrl){
			KeyCode kc_ctrl = XKeysymToKeycode(x11_dpy, XK_Control_L);
			if(kc_ctrl == 0)
				kc_ctrl = XKeysymToKeycode(x11_dpy, XK_Control_R);
			if(kc_ctrl != 0){
				XTestFakeKeyEvent(x11_dpy, kc_ctrl, True, CurrentTime);
				XSync(x11_dpy, False);
				sleep_unlocked(15000);
				XTestFakeKeyEvent(x11_dpy, kc_key, True, CurrentTime);
				XSync(x11_dpy, False);
				sleep_unlocked(20000);
				XTestFakeKeyEvent(x11_dpy, kc_key, False, CurrentTime);
				XSync(x11_dpy, False);
				sleep_unlocked(15000);
				XTestFakeKeyEvent(x11_dpy, kc_ctrl, False, CurrentTime);
				XSync(x11_dpy, False);
			}
		}else{
			XTestFakeKeyEvent(x11_dpy, kc_key, True, CurrentTime);
			XSync(x11_dpy, False);
			sleep_unlocked(20000);
			XTestFakeKeyEvent(x11_dpy, kc_key, False, CurrentTime);
			XSync(x11_dpy, False);
		}
	}

	if(bad_locked){
		XkbLockModifiers(x11_dpy, XkbUseCoreKbd, bad_locked, bad_locked);
		XSync(x11_dpy, False);
	}
#else
	(void)ks;
	(void)with_ctrl;
#endif
}

static void
x11_send_paste_keys_locked(int delete_mode)
{
	x11_send_key_locked(delete_mode ? XK_Delete : XK_v, !delete_mode);
}

static void
x11_commit_staged_paste_locked(const struct timespec *now)
{
	if(x11_paste_slot == NULL || x11_paste_slot->child == None
	|| x11_paste_staged_buf == NULL || x11_paste_staged_len == 0){
		free(x11_paste_staged_buf);
		x11_paste_staged_buf = NULL;
		x11_paste_staged_len = 0;
		x11_paste_pending = 0;
		return;
	}
	free(x11_clip_buf);
	x11_clip_buf = x11_paste_staged_buf;
	x11_clip_len = x11_paste_staged_len;
	x11_paste_staged_buf = NULL;
	x11_paste_staged_len = 0;

	XSetSelectionOwner(x11_dpy, atom_clipboard, x11_sel_win, CurrentTime);
	x11_clip_owns = (XGetSelectionOwner(x11_dpy, atom_clipboard) == x11_sel_win);
	focus_slot_locked(x11_paste_slot, "paste-staged");
	XSync(x11_dpy, False);

	x11_paste_pending = 2;
	x11_paste_at = *now;
	timespec_add_ms(&x11_paste_at, 120);

	if(x11_clip_saved_valid){
		x11_clip_restore_pending = 1;
		x11_clip_restore_at = *now;
		timespec_add_ms(&x11_clip_restore_at, 700);
	}
}

static void
x11_clip_save_backup_locked(const char *data, size_t len)
{
	if(x11_clip_saved_valid || data == NULL || len == 0)
		return;
	if(len > ACME_CLIP_MAX)
		len = ACME_CLIP_MAX;
	x11_clip_saved_buf = (char*)malloc(len + 1);
	if(x11_clip_saved_buf == NULL)
		return;
	memcpy(x11_clip_saved_buf, data, len);
	x11_clip_saved_buf[len] = '\0';
	x11_clip_saved_len = len;
	x11_clip_saved_valid = 1;
}

static void
x11_clip_begin_fetch_locked(Atom target)
{
	x11_clip_fetching = 1;
	x11_clip_incr_active = 0;
	x11_clip_incr_len = 0;
	XDeleteProperty(x11_dpy, x11_sel_win, atom_acme_clip);
	XConvertSelection(x11_dpy, atom_clipboard, target, atom_acme_clip,
		x11_sel_win, CurrentTime);
	XFlush(x11_dpy);
}

static void
x11_clip_handle_request_locked(XSelectionRequestEvent *req)
{
	XEvent reply;
	Atom prop = (req->property != None) ? req->property : req->target;

	memset(&reply, 0, sizeof reply);
	reply.xselection.type      = SelectionNotify;
	reply.xselection.display   = req->display;
	reply.xselection.requestor = req->requestor;
	reply.xselection.selection = req->selection;
	reply.xselection.target    = req->target;
	reply.xselection.time      = req->time;
	reply.xselection.property  = None;

	if(req->selection == atom_clipboard && x11_clip_owns && x11_clip_buf != NULL){
		if(req->target == atom_targets){
			Atom list[7] = {
				atom_targets, atom_timestamp, atom_utf8,
				atom_text_utf8, atom_text_plain, XA_STRING, atom_text
			};
			XChangeProperty(x11_dpy, req->requestor, prop, XA_ATOM, 32,
				PropModeReplace, (unsigned char*)list, 7);
			reply.xselection.property = prop;
		}else if(req->target == atom_timestamp){
			unsigned long ts = 0;
			XChangeProperty(x11_dpy, req->requestor, prop, XA_INTEGER, 32,
				PropModeReplace, (unsigned char*)&ts, 1);
			reply.xselection.property = prop;
		}else if(req->target == atom_utf8 || req->target == atom_text_utf8
		      || req->target == atom_text_plain || req->target == XA_STRING
		      || req->target == atom_text){
			long maxreq = XExtendedMaxRequestSize(x11_dpy);
			size_t maxb = (maxreq > 0 ? (size_t)maxreq : (size_t)XMaxRequestSize(x11_dpy)) * 4;
			size_t n = x11_clip_len;
			Atom enc = req->target;

			if(maxb > 4096 && n > maxb - 4096)
				n = maxb - 4096;
			/* ICCCM: TEXT is a POLYMORPHIC target -- the reply
			 * must name a concrete encoding.  UTF-8 bytes ride
			 * as UTF8_STRING when they contain non-ASCII, and
			 * plain XA_STRING (Latin-1) when they don't. */
			if(enc == atom_text){
				size_t k;

				enc = XA_STRING;
				for(k = 0; k < n; k++){
					if((unsigned char)x11_clip_buf[k] > 0x7F){
						enc = atom_utf8;
						break;
					}
				}
			}
			XChangeProperty(x11_dpy, req->requestor, prop, enc, 8,
				PropModeReplace, (unsigned char*)x11_clip_buf, (int)n);
			reply.xselection.property = prop;
		}
	}
	if(x11_debug){
		char *tname = XGetAtomName(x11_dpy, req->target);
		fprintf(stderr, "foreign-x11: SelectionRequest req=0x%lx target=%lu(%s) prop=%lu owns=%d\n",
			(unsigned long)req->requestor, (unsigned long)req->target,
			tname ? tname : "?", (unsigned long)reply.xselection.property, x11_clip_owns);
		if(tname != NULL)
			XFree(tname);
	}
	XSendEvent(x11_dpy, req->requestor, False, 0, &reply);
	XFlush(x11_dpy);
}

static void
x11_clip_handle_notify_locked(XSelectionEvent *sev)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;
	struct timespec now;

	if(!x11_clip_fetching)
		return;
	if(sev->property == None){
		if(!x11_clip_tried_string){
			x11_clip_tried_string = 1;
			x11_clip_begin_fetch_locked(XA_STRING);
			return;
		}
		x11_clip_fetching = 0;
		x11_clip_tried_string = 0;
		if(x11_paste_pending == 1){
			clock_gettime(CLOCK_MONOTONIC, &now);
			x11_commit_staged_paste_locked(&now);
		}else if(x11_prim_copy_state == 1){
			clock_gettime(CLOCK_MONOTONIC, &now);
			x11_prim_start_copy_locked(&now);
		}
		return;
	}
	if(XGetWindowProperty(x11_dpy, x11_sel_win, sev->property, 0, ACME_CLIP_MAX / 4,
		True, AnyPropertyType, &actual_type, &actual_format,
		&nitems, &bytes_after, &data) != Success){
		x11_clip_fetching = 0;
		x11_clip_tried_string = 0;
		if(x11_paste_pending == 1){
			clock_gettime(CLOCK_MONOTONIC, &now);
			x11_commit_staged_paste_locked(&now);
		}else if(x11_prim_copy_state == 1){
			clock_gettime(CLOCK_MONOTONIC, &now);
			x11_prim_start_copy_locked(&now);
		}
		return;
	}
	if(actual_type == atom_incr){
		x11_clip_incr_active = 1;
		x11_clip_incr_len = 0;
		if(data != NULL)
			XFree(data);
		return;
	}
	x11_clip_fetching = 0;
	x11_clip_tried_string = 0;
	if(actual_format == 8 && nitems > 0 && data != NULL)
		x11_clip_save_backup_locked((const char*)data, (size_t)nitems);
	if(data != NULL)
		XFree(data);
	if(x11_paste_pending == 1){
		clock_gettime(CLOCK_MONOTONIC, &now);
		x11_commit_staged_paste_locked(&now);
	}else if(x11_prim_copy_state == 1){
		clock_gettime(CLOCK_MONOTONIC, &now);
		x11_prim_start_copy_locked(&now);
	}
}

static void
x11_clip_handle_incr_locked(void)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;

	if(!x11_clip_incr_active)
		return;
	if(XGetWindowProperty(x11_dpy, x11_sel_win, atom_acme_clip, 0, ACME_CLIP_MAX / 4,
		True, AnyPropertyType, &actual_type, &actual_format,
		&nitems, &bytes_after, &data) != Success)
		return;
	if(nitems == 0){
		struct timespec now;
		x11_clip_incr_active = 0;
		x11_clip_fetching = 0;
		x11_clip_tried_string = 0;	/* INCR done: allow STRING retry next time */
		x11_clip_save_backup_locked(x11_clip_incr_buf, x11_clip_incr_len);
		if(x11_paste_pending == 1){
			clock_gettime(CLOCK_MONOTONIC, &now);
			x11_commit_staged_paste_locked(&now);
		}else if(x11_prim_copy_state == 1){
			clock_gettime(CLOCK_MONOTONIC, &now);
			x11_prim_start_copy_locked(&now);
		}
	}else if(actual_format == 8 && data != NULL){
		x11_append_incr(&x11_clip_incr_buf, &x11_clip_incr_len, &x11_clip_incr_cap,
			data, (size_t)nitems);
		/* Chunk progress refreshes the shared fetch deadline (this
		 * window backs BOTH paste_text and copy-to-self fetches). */
		clock_gettime(CLOCK_MONOTONIC, &x11_clip_fetch_deadline);
		timespec_add_ms(&x11_clip_fetch_deadline, 350);
	}
	if(data != NULL)
		XFree(data);
}

static X11Slot *create_slot_locked(int x, int y, int w, int h);

static void
adopt_discovered_window_locked(Window w, pid_t owned_pid)
{
	X11Slot *s;
	char name[128];

	pick_x11_window_name_locked(w, x11_window_pid_locked(w), name, sizeof name);
	s = create_slot_locked(0, 0, 640, 480);
	if(s == NULL)
		return;
	/* Keep hidden until Acme places and resizes the new pane via x11_resize() */
	s->visible = 0;
	s->auto_adopted = 1;
	s->pid = owned_pid;
	s->owns_pid = (owned_pid > 0);
	s->menu = foreign_menu_create();
	s->owns_menu = 1;
	s->title = strdup(name);
	attach_child_locked(s, w, 1);

	if(x11_pending_tail != NULL)
		x11_pending_tail->pending_next = s;
	else
		x11_pending_head = s;
	x11_pending_tail = s;
	x11_notify_acme();

	if(x11_debug)
		fprintf(stderr, "foreign-x11: auto-adopted win=0x%lx title=%s owned_pid=%d\n",
			(unsigned long)w, name, (int)owned_pid);
}

static int
window_in_array(const Window *arr, int n, Window w)
{
	int i;
	for(i = 0; i < n; i++)
		if(arr[i] == w)
			return 1;
	return 0;
}

static void
scan_auto_adopt_locked(void)
{
	Window *list = NULL;
	int n, i;

	if(x11_slots == NULL && x11_launches == NULL)
		return;
	n = collect_windows_locked(&list);
	if(list == NULL)
		return;

	for(i = 0; i < n; i++){
		Window w = list[i];
		X11Launch **lp;
		X11Slot *s;
		Window wleader;
		int matched = 0;

		if(!x11_is_auto_adoptable_locked(w))
			continue;

		/* 1. Match pending x11_launch() (xdg-open plumbing rules) */
		for(lp = &x11_launches; *lp != NULL; lp = &(*lp)->next){
			X11Launch *l = *lp;
			if(x11_window_matches_pid_locked(w, l->pid)
			|| (!l->exited && !window_in_array(l->snap, l->nsnap, w)
			    && x11_window_pid_locked(w) == 0)){
				pid_t lpid = l->pid;
				*lp = l->next;
				free(l->snap);
				free(l);
				adopt_discovered_window_locked(w, lpid);
				matched = 1;
				break;
			}
		}
		if(matched)
			continue;

		/* 2. Match new top-level windows spawned from an existing Embed slot */
		wleader = x11_get_window_prop(x11_dpy, w, x11_matoms.client_leader);
		for(s = x11_slots; s != NULL; s = s->next){
			if(s->child == None || s->exit_state != 0)
				continue;
			if((s->pid > 0 && x11_window_matches_pid_locked(w, s->pid))
			|| (s->child_pid > 0 && x11_window_matches_pid_locked(w, s->child_pid))
			|| (s->child_leader != None && wleader != None && wleader == s->child_leader)){
				adopt_discovered_window_locked(w, 0);
				break;
			}
		}
	}
	free(list);
}

static void*
x11_watcher_thread(void *arg)
{
	(void)arg;
	/* Throttle state MUST live across loop iterations: declaring it
	 * inside for(;;) zeroed it every pass, so timespec_reached always
	 * fired and scan_auto_adopt_locked (full XQueryTree + property
	 * sweeps under x11_mu) ran per event / per 50ms tick. */
	struct timespec last_adopt_scan = { 0, 0 };

	while(!x11_watch_stop){
		struct pollfd pfds[2];
		int nfds = 1, timeout;
		struct timespec now;
		int want_adopt_scan = 0;

		pthread_mutex_lock(&x11_mu);
		timeout = (x11_paste_pending || x11_clip_restore_pending || x11_prim_fetching
			|| x11_prim_copy_state) ? 10 : 50;
		/* Synchronous pointer grabs (attach_child_locked) freeze the
		 * pointer until ButtonRelease is replayed.  Other threads'
		 * Xlib round-trips can pull those button events into Xlib's
		 * internal queue, leaving the socket quiet: poll() would then
		 * sleep the full timeout with the pointer frozen.  Events
		 * already dequeued mean poll must not wait at all. */
		if(XPending(x11_dpy) > 0)
			timeout = 0;
		pthread_mutex_unlock(&x11_mu);

		pfds[0].fd = ConnectionNumber(x11_dpy);
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		if(x11_wake_pipe[0] >= 0){
			pfds[1].fd = x11_wake_pipe[0];
			pfds[1].events = POLLIN;
			pfds[1].revents = 0;
			nfds = 2;
		}
		if(timeout == 0){
			pfds[0].revents = POLLIN;	/* skip the syscall */
			if(nfds == 2)
				pfds[1].revents = 0;
		}else
			poll(pfds, (nfds_t)nfds, timeout);
		if(nfds == 2 && (pfds[1].revents & POLLIN)){
			char drain[64];
			while(read(x11_wake_pipe[0], drain, sizeof drain) > 0)
				;
		}

		pthread_mutex_lock(&x11_mu);
		/* The Xlib error handler is PROCESS-global.  SDL (or any other
		 * Xlib user in-process) can replace it; our replies rely on
		 * ignoring raced BadWindow/BadMatch.  Re-arm every pass. */
		XSetErrorHandler(x11_ignore_err);
		while(XPending(x11_dpy) > 0){
			XEvent ev;
			X11Slot *s;

			XNextEvent(x11_dpy, &ev);
			switch(ev.type){
			case ClientMessage:
				if(ev.xclient.message_type == atom_net_wm_state
				&& ev.xclient.format == 32){
					/* GTK/Firefox ask the ROOT window for
					 * state changes; the host WM ignores
					 * messages about OUR reparented
					 * children, so we honor them here:
					 * pane-local fullscreen. */
					for(s = x11_slots; s != NULL; s = s->next){
						if(s->child != ev.xclient.window)
							continue;
						if(ev.xclient.data.l[1] != (long)atom_net_wm_state_fs
						&& ev.xclient.data.l[2] != (long)atom_net_wm_state_fs)
							break;
						{
							long act = ev.xclient.data.l[0];
							int want = s->fullscreen;

							if(act == 0)
								want = 0;
							else if(act == 1)
								want = 1;
							else if(act == 2)
								want = !s->fullscreen;
							if(want != s->fullscreen){
								s->fullscreen = want;
								x11_atom_list_set(x11_dpy,
									s->child, atom_net_wm_state,
									atom_net_wm_state_fs, want);
								XFlush(x11_dpy);
							}
						}
						break;
					}
				}
				break;

			case EnterNotify:
				/* Focus-follows-mouse INTO embeds.  Filters:
				 * grabs (Firefox menus/popups spam
				 * NotifyGrab/NotifyUngrab), inferior detail
				 * (movement among the child's own subwindows),
				 * and buttons-down (dragging an Acme handle
				 * across a pane must not yank focus). */
				if(ev.xcrossing.mode != NotifyNormal
				|| ev.xcrossing.detail == NotifyInferior
				|| (ev.xcrossing.state & (Button1Mask | Button2Mask | Button3Mask)))
					break;
				{
					int en_held = sdl3_buttons_held();
					int en_post = sdl3_post_release_active();
					if(en_held || en_post){
						if(x11_debug)
							fprintf(stderr, "foreign-x11: suppress EnterNotify win=0x%lx state=0x%x held=%d post=%d send=%d t=%lu root=(%d,%d)\n",
								(unsigned long)ev.xcrossing.window, ev.xcrossing.state,
								en_held, en_post, ev.xcrossing.send_event,
								(unsigned long)ev.xcrossing.time,
								ev.xcrossing.x_root, ev.xcrossing.y_root);
						break;
					}
				}
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->container != ev.xcrossing.window)
						continue;
					if(x11_suppress_active_locked(s)){
						if(x11_debug)
							fprintf(stderr, "foreign-x11: suppress EnterNotify child=0x%lx state=0x%x (post-resize)\n",
								(unsigned long)s->child, ev.xcrossing.state);
						break;
					}
					{
						Window cur = None;
						int rev;

						XGetInputFocus(x11_dpy, &cur, &rev);
						/* Steal only from within our
						 * own window tree (host or a
						 * sibling child) or from the
						 * pointer-focus anomaly
						 * (cur == PointerRoot /
						 * NotifyPointer artifacts):
						 * never from a foreign
						 * desktop app. */
						if(cur == x11_host || cur == PointerRoot
						|| (x11_focus_child != None && cur == x11_focus_child)
						|| cur == s->child){
							if(x11_debug)
								fprintf(stderr, "foreign-x11: enter child=0x%lx state=0x%x held=%d cur=0x%lx\n",
									(unsigned long)s->child, ev.xcrossing.state, sdl3_buttons_held(), (unsigned long)cur);
							focus_slot_locked(s, "enter");
						}
					}
					break;
				}
				break;

			case ButtonPress: {
				int bp_held = sdl3_buttons_held();
				int bp_post = sdl3_post_release_active();
				/* Release the synchronous pointer grab before any
				 * focus work: focus_slot_locked's Xlib round-trips
				 * (XGetWMProtocols, XGetWindowProperty, XFlush)
				 * must not extend the pointer freeze. */
				XAllowEvents(x11_dpy, ReplayPointer, ev.xbutton.time);
				XFlush(x11_dpy);
				if(x11_debug)
					fprintf(stderr, "foreign-x11: ButtonPress win=0x%lx sub=0x%lx btn=%u state=0x%x send=%d t=%lu root=(%d,%d) held=%d post=%d\n",
						(unsigned long)ev.xbutton.window,
						(unsigned long)ev.xbutton.subwindow,
						ev.xbutton.button, ev.xbutton.state,
						ev.xbutton.send_event,
						(unsigned long)ev.xbutton.time,
						ev.xbutton.x_root, ev.xbutton.y_root,
						bp_held, bp_post);
				if(bp_held || bp_post)
					break;
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->container == ev.xbutton.window){
						if(x11_suppress_active_locked(s)){
							if(x11_debug)
								fprintf(stderr, "foreign-x11: suppress ButtonPress child=0x%lx state=0x%x (post-resize)\n",
									(unsigned long)s->child, ev.xbutton.state);
							break;
						}
						focus_slot_locked(s, "button");
						break;
					}
				}
				break;
			}

			case CreateNotify:
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->container == ev.xcreatewindow.parent && s->child == None){
						attach_child_locked(s, ev.xcreatewindow.window, 0);
						break;
					}
				}
				break;

			case ReparentNotify:
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->container == ev.xreparent.parent && s->child == None){
						attach_child_locked(s, ev.xreparent.window, 0);
						break;
					}
				}
				break;

			case MapNotify:
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->child == ev.xmap.window){
						s->unmap_pending = 0;
						if(s->visible && s->w > 0 && s->h > 0){
							int sx, sy, sw, sh;
							scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
							XMapRaised(x11_dpy, s->container);
							send_configure_and_expose_locked(s->child, sw, sh);
							XFlush(x11_dpy);
						}
						/* Inspect menu properties when the app window appears */
						if(s->menu_win == 0)
							x11_inspect_window_menu(x11_dpy, s, &x11_matoms, s->child);
						break;
					}
				}
				if(s == NULL)
					want_adopt_scan = 1;
				break;

			case PropertyNotify:
				if(ev.xproperty.window == DefaultRootWindow(x11_dpy)
				&& ev.xproperty.atom == atom_net_client_list){
					want_adopt_scan = 1;
					break;
				}
				if(ev.xproperty.window == x11_sel_win
				&& ev.xproperty.state == PropertyNewValue){
					if(ev.xproperty.atom == atom_acme_prim)
						x11_prim_handle_incr_locked();
					else if(ev.xproperty.atom == atom_acme_clip)
						x11_clip_handle_incr_locked();
					break;
				}
				for(s = x11_slots; s != NULL; s = s->next){
					if(!x11_is_menu_atom(&x11_matoms, ev.xproperty.atom))
						break;
					if(ev.xproperty.window == s->menu_win
					|| (s->menu_leader != 0 && ev.xproperty.window == s->menu_leader))
						x11_inspect_window_menu(x11_dpy, s, &x11_matoms, s->menu_win);
				}
				break;

			case SelectionRequest:
				x11_clip_handle_request_locked(&ev.xselectionrequest);
				break;

			case SelectionClear:
				if(ev.xselectionclear.selection == atom_clipboard){
					if(x11_debug)
						fprintf(stderr, "foreign-x11: SelectionClear CLIPBOARD copy_state=%d\n",
							x11_prim_copy_state);
					x11_clip_owns = 0;
					if(x11_prim_copy_state == 3){
						x11_prim_copy_state = 4;
						x11_prim_tried_string = 0;
						x11_prim_begin_fetch_locked(atom_clipboard, atom_utf8);
					}else{
						x11_clip_restore_pending = 0;
						free(x11_clip_saved_buf);
						x11_clip_saved_buf = NULL;
						x11_clip_saved_len = 0;
						x11_clip_saved_valid = 0;
					}
				}
				break;

			case SelectionNotify:
				if(ev.xselection.property == atom_acme_prim
				|| (ev.xselection.property == None && x11_prim_fetching
				    && ev.xselection.selection == x11_prim_sel))
					x11_prim_handle_notify_locked(&ev.xselection);
				else if(ev.xselection.selection == atom_clipboard)
					x11_clip_handle_notify_locked(&ev.xselection);
				break;

			case FocusIn:
			case FocusOut:
				if(ev.type == FocusOut && ev.xfocus.window == x11_host){
					if(ev.xfocus.mode != NotifyGrab
					&& ev.xfocus.mode != NotifyUngrab
					&& ev.xfocus.detail != NotifyInferior){
						sdl3_reset_input_state();
						x11_focus_child = None;
					}
				}else if(ev.type == FocusIn
				&& ev.xfocus.window == x11_host
				&& ev.xfocus.mode == NotifyNormal
				&& ev.xfocus.detail != NotifyInferior){
					/* Workspace/Alt-Tab return with the
					 * pointer ALREADY parked over an
					 * embed: EnterNotify won't refire.
					 * Query and hand focus to whoever
					 * sits under it. */
					Window rr, cc;
					int rx, ry, wx, wy;
					unsigned int msk;
					X11Slot *hit = NULL;

					if(!sdl3_buttons_held()
					&& !sdl3_post_release_active()
					&& XQueryPointer(x11_dpy, x11_host,
						&rr, &cc, &rx, &ry, &wx, &wy, &msk)
					&& !(msk & (Button1Mask | Button2Mask | Button3Mask))){
						for(s = x11_slots; s != NULL; s = s->next)
							if(s->visible && (s->container == cc || s->child == cc)){
								hit = s;
								break;
							}
					}
					if(hit != NULL){
						if(x11_suppress_active_locked(hit)){
							if(x11_debug)
								fprintf(stderr, "foreign-x11: suppress focusin-query child=0x%lx (post-resize)\n",
									(unsigned long)hit->child);
						}else
							focus_slot_locked(hit, "focusin-query");
					}
				}
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->child == ev.xfocus.window){
						if(ev.type == FocusIn)
							x11_focus_child = s->child;
						else if(ev.xfocus.mode != NotifyGrab
						&& ev.xfocus.mode != NotifyUngrab
						&& ev.xfocus.detail != NotifyInferior)
							x11_focus_child = None;
						break;
					}
				}
				if(x11_debug){
					Window cur = None;
					int rev = 0;
					XGetInputFocus(x11_dpy, &cur, &rev);
					fprintf(stderr, "foreign-x11: %s win=0x%lx mode=%d detail=%d cur_focus=0x%lx (host=0x%lx)\n",
						ev.type == FocusIn ? "FocusIn" : "FocusOut",
						(unsigned long)ev.xfocus.window,
						ev.xfocus.mode, ev.xfocus.detail,
						(unsigned long)cur, (unsigned long)x11_host);
				}
				break;

			case ConfigureNotify:
				if(ev.xconfigure.window == x11_host && x11_shield != None
				&& ev.xconfigure.width > 0 && ev.xconfigure.height > 0){
					XResizeWindow(x11_dpy, x11_shield,
						(unsigned int)ev.xconfigure.width,
						(unsigned int)ev.xconfigure.height);
				}
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->child == ev.xconfigure.window
					&& s->visible && s->w > 0 && s->h > 0){
						int sx, sy, sw, sh;

						scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
						if(ev.xconfigure.x != 0 || ev.xconfigure.y != 0
						|| ev.xconfigure.width != sw || ev.xconfigure.height != sh){
							XMoveResizeWindow(x11_dpy, s->child, 0, 0,
								(unsigned int)sw, (unsigned int)sh);
							XFlush(x11_dpy);
						}
						break;
					}
				}
				break;

			case UnmapNotify:
				if(ev.xunmap.from_configure)
					break;
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->child == ev.xunmap.window && s->ever_mapped
					&& ev.xunmap.serial >= s->attach_serial){
						if(!s->unmap_pending){
							s->unmap_pending = 1;
							clock_gettime(CLOCK_MONOTONIC, &s->unmap_at);
							timespec_add_ms(&s->unmap_at, 500);
						}
						break;
					}
				}
				break;

			case DestroyNotify:
				unignore_window_locked(ev.xdestroywindow.window);
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->child == ev.xdestroywindow.window){
						Window dead = s->child;

						s->child = None;
						s->unmap_pending = 0;
						/* Dead XIDs recycle: don't let a
						 * stale focus child suppress the
						 * next focus switch. */
						if(x11_focus_child != None
						&& window_ids_equal(x11_focus_child, dead))
							x11_focus_child = None;
						snapshot_add_locked(s, dead);
						XUnmapWindow(x11_dpy, s->container);
						XFlush(x11_dpy);
						if(dead == s->menu_win){
							s->menu_win = 0;
							s->menu_leader = 0;
							free(s->last_menu_sig);
							s->last_menu_sig = NULL;
							if(s->menu != NULL)
								foreign_menu_clear(s->menu);
						}
						if(s->adopted || s->auto_adopted || !s->owns_pid || s->pid <= 0){
							x11_slot_finish_locked(s, 1, NULL);
						}else{
							Window next;

							if(!s->exited){
								int wst = 0;
								if(waitpid(s->pid, &wst, WNOHANG) == s->pid){
									s->exited = 1;
									s->exit_code = WIFEXITED(wst) ? WEXITSTATUS(wst)
										: (WIFSIGNALED(wst) ? 128 + WTERMSIG(wst) : 0);
								}
							}
							next = find_spawn_window_locked(s);
							if(next != None){
								attach_child_locked(s, next, 1);
							}else if(s->exited){
								x11_slot_finish_locked(s, 1, NULL);
							}else{
								s->reacquiring = 1;
								s->scan_over = 0;
								clock_gettime(CLOCK_MONOTONIC, &s->deadline);
								timespec_add_ms(&s->deadline, 800);
								if(x11_debug)
									fprintf(stderr, "foreign-x11: child 0x%lx destroyed, brief reacquire\n",
										(unsigned long)dead);
							}
						}
						break;
					}
				}
				break;
			}
		}

		/* Poll for newly mapped windows matching pending spawned PIDs */
		clock_gettime(CLOCK_MONOTONIC, &now);

		/* Service pending selection read requests (for | and >) */
		{
			int want_prim;
			pthread_mutex_lock(&x11_prim_mu);
			want_prim = (x11_prim_req_id > x11_prim_done_id);
			pthread_mutex_unlock(&x11_prim_mu);

			if(want_prim && !x11_prim_fetching && x11_prim_copy_state == 0
			&& x11_paste_pending == 0){
				/* Stamp WHICH requester this fetch/copy attempt
				 * serves before any of it begins (see
				 * x11_complete_primary_id). */
				pthread_mutex_lock(&x11_prim_mu);
				x11_prim_fetch_req = x11_prim_req_id;
				pthread_mutex_unlock(&x11_prim_mu);
#ifdef HAVE_XTST
				if(xtst_have && x11_prim_slot != NULL && x11_prim_slot->child != None
				&& !slot_is_terminal_locked(x11_prim_slot)){
					if(x11_clip_saved_valid){
						x11_prim_start_copy_locked(&now);
					}else if(x11_clip_owns && x11_clip_buf != NULL && x11_clip_len > 0){
						x11_clip_save_backup_locked(x11_clip_buf, x11_clip_len);
						x11_prim_start_copy_locked(&now);
					}else{
						Window own = XGetSelectionOwner(x11_dpy, atom_clipboard);
						if(own == None || own == x11_sel_win){
							x11_prim_start_copy_locked(&now);
						}else{
							x11_clip_tried_string = 0;
							x11_prim_copy_state = 1;
							x11_clip_fetch_deadline = now;
							timespec_add_ms(&x11_clip_fetch_deadline, 150);
							x11_clip_begin_fetch_locked(atom_utf8);
						}
					}
				}else
#endif
				{
					x11_prim_tried_string = 0;
					x11_prim_begin_fetch_locked(XA_PRIMARY, atom_utf8);
				}
			}else if(x11_prim_copy_state == 1 && timespec_reached(&now, &x11_clip_fetch_deadline)){
				x11_clip_fetching = 0;
				x11_clip_incr_active = 0;
				x11_prim_start_copy_locked(&now);
			}else if(x11_prim_copy_state == 2 && timespec_reached(&now, &x11_prim_copy_at)){
				x11_prim_copy_state = 3;
				x11_prim_copy_at = now;
				timespec_add_ms(&x11_prim_copy_at, 250);
				x11_send_key_locked(XK_c, 1);
			}else if(x11_prim_copy_state == 3 && timespec_reached(&now, &x11_prim_copy_at)){
				/* App did not copy anything to CLIPBOARD */
				x11_prim_copy_state = 0;
				x11_clip_restore_now_locked();
				x11_complete_primary(NULL, 0);
			}else if(x11_prim_fetching && timespec_reached(&now, &x11_prim_deadline)){
				x11_prim_finish_fetch_locked(NULL, 0);
			}
		}

		/* Service Paste / pastetext requests */
		if(x11_paste_req == 1){
			x11_paste_req = 0;
			/* Mid-restore-window x11_clip_buf still holds the
			 * STAGED paste_text payload; a plain Paste made now
			 * must convey the real clipboard.  Reinstate the
			 * backup (canceling the timer) before handing over. */
			if(x11_clip_restore_pending)
				x11_clip_restore_now_locked();
			if(x11_paste_slot != NULL && x11_paste_slot->child != None){
				focus_slot_locked(x11_paste_slot, "paste");
				XSync(x11_dpy, False);
				x11_paste_pending = 2;
				x11_paste_at = now;
				timespec_add_ms(&x11_paste_at, 120);
			}
		}else if(x11_paste_req == 2 && x11_prim_copy_state == 0){
			/* paste_text and get_selection share the CLIPBOARD
			 * fetch state (x11_clip_fetching / incr buffers /
			 * deadline): never start a paste fetch while a copy
			 * fetch is mid-flight, or the SelectionNotify routes
			 * into the paste branch and strands copy_state == 1
			 * until timeout.  Retry next tick instead. */
			x11_paste_req = 0;
			if(x11_clip_saved_valid){
				x11_commit_staged_paste_locked(&now);
			}else if(x11_clip_owns && x11_clip_buf != NULL && x11_clip_len > 0){
				x11_clip_save_backup_locked(x11_clip_buf, x11_clip_len);
				x11_commit_staged_paste_locked(&now);
			}else{
				Window own = XGetSelectionOwner(x11_dpy, atom_clipboard);
				if(own == None || own == x11_sel_win){
					x11_commit_staged_paste_locked(&now);
				}else{
					x11_clip_tried_string = 0;
					x11_paste_pending = 1;
					x11_clip_fetch_deadline = now;
					timespec_add_ms(&x11_clip_fetch_deadline, 150);
					x11_clip_begin_fetch_locked(atom_utf8);
				}
			}
		}

		if(x11_paste_pending == 1 && timespec_reached(&now, &x11_clip_fetch_deadline)){
			x11_clip_fetching = 0;
			x11_clip_incr_active = 0;
			x11_commit_staged_paste_locked(&now);
		}

		if(x11_paste_pending == 2 && timespec_reached(&now, &x11_paste_at)){
			x11_paste_pending = 0;
			if(x11_paste_slot != NULL && x11_paste_slot->child != None){
				x11_focus_hold = 1;
				x11_focus_hold_until = now;
				timespec_add_ms(&x11_focus_hold_until, 350);
				x11_send_paste_keys_locked(x11_paste_delete);
			}
			x11_paste_slot = NULL;
			x11_paste_delete = 0;
		}

		if(x11_clip_restore_pending && timespec_reached(&now, &x11_clip_restore_at))
			x11_clip_restore_now_locked();

		for(X11Slot *s = x11_slots; s != NULL; s = s->next){
			if(s->exit_state != 0)
				continue;

			if(s->poke_pending && s->child != None && timespec_reached(&now, &s->poke_at)){
				s->poke_pending = 0;
				if(s->visible && s->w > 0 && s->h > 0){
					int sx, sy, sw, sh;
					scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
					/* Coherent reappearance (desk-switch remaps,
					 * post-adopt poke): geometry FIRST while
					 * everything is still unmapped, then one
					 * grabbed map of container+child -- never a
					 * mapped-at-stale-size intermediate frame. */
					XGrabServer(x11_dpy);
					XMoveResizeWindow(x11_dpy, s->container, sx, sy, (unsigned int)sw, (unsigned int)sh);
					XMoveResizeWindow(x11_dpy, s->child, 0, 0, (unsigned int)sw, (unsigned int)sh);
					XMapRaised(x11_dpy, s->container);
					XMapWindow(x11_dpy, s->child);
					send_configure_and_expose_locked(s->child, sw, sh);
					XUngrabServer(x11_dpy);
					XFlush(x11_dpy);
				}
			}

			/* Check monitor process exit for all owned spawned slots */
			if(s->owns_pid && s->pid > 0 && !s->exited){
				int wst = 0;
				if(waitpid(s->pid, &wst, WNOHANG) == s->pid){
					s->exited = 1;
					s->exit_code = WIFEXITED(wst) ? WEXITSTATUS(wst)
						: (WIFSIGNALED(wst) ? 128 + WTERMSIG(wst) : 0);
					if(s->child == None){
						if(s->ever_mapped){
							x11_slot_finish_locked(s, 1, NULL);
							continue;
						}
						clock_gettime(CLOCK_MONOTONIC, &s->exit_at);
						timespec_add_ms(&s->exit_at, (s->exit_code != 0) ? 400 : 1500);
					}
					if(x11_debug)
						fprintf(stderr, "foreign-x11: pid %d exited (code %d)\n",
							(int)s->pid, s->exit_code);
				}
			}

			/* Safety check if process exited and DestroyNotify was missed */
			if(s->child != None && s->exited){
				XWindowAttributes wa;
				if(!XGetWindowAttributes(x11_dpy, s->child, &wa)){
					s->child = None;
					XUnmapWindow(x11_dpy, s->container);
					XFlush(x11_dpy);
					x11_slot_finish_locked(s, 1, NULL);
					continue;
				}
			}

			/* Client-initiated UnmapNotify grace timeout */
			if(s->unmap_pending && s->child != None && timespec_reached(&now, &s->unmap_at)){
				XWindowAttributes wa;
				s->unmap_pending = 0;
				if(!XGetWindowAttributes(x11_dpy, s->child, &wa) || wa.map_state == IsUnmapped){
					Window dead = s->child;
					s->child = None;
					snapshot_add_locked(s, dead);
					XUnmapWindow(x11_dpy, s->container);
					XFlush(x11_dpy);
					if(dead == s->menu_win){
						s->menu_win = 0;
						s->menu_leader = 0;
						free(s->last_menu_sig);
						s->last_menu_sig = NULL;
						if(s->menu != NULL)
							foreign_menu_clear(s->menu);
					}
					if(s->adopted || s->auto_adopted || !s->owns_pid || s->pid <= 0 || s->exited){
						x11_slot_finish_locked(s, 1, NULL);
						continue;
					}
					s->reacquiring = 1;
					s->scan_over = 0;
					clock_gettime(CLOCK_MONOTONIC, &s->deadline);
					timespec_add_ms(&s->deadline, 800);
				}
			}

			/* Primary slot window acquisition / splash-screen reacquire */
			if(s->child == None && s->pid > 0 && !s->adopted && !s->auto_adopted && !s->scan_over){
				int keep = !timespec_reached(&now, &s->deadline)
					&& (!s->exited || !timespec_reached(&now, &s->exit_at));
				if(keep){
					Window w = find_spawn_window_locked(s);
					if(w != None)
						attach_child_locked(s, w, 1);
				}else{
					s->scan_over = 1;
					s->reacquiring = 0;
					x11_free_snapshot_locked(s);
					if(s->ever_mapped){
						x11_slot_finish_locked(s, 1, NULL);
					}else if(s->exited && s->exit_code != 0){
						char msg[160];
						snprintf(msg, sizeof msg, "%s exited with status %d",
							s->cmdname ? s->cmdname : "command", s->exit_code);
						x11_slot_finish_locked(s, -1, msg);
					}else{
						x11_slot_finish_locked(s, 1, NULL);
					}
				}
			}
		}

		/* Expire finished/timed-out headless x11_launch() entries */
		for(X11Launch **lp = &x11_launches; *lp != NULL; ){
			X11Launch *l = *lp;
			if(!l->exited && waitpid(l->pid, NULL, WNOHANG) == l->pid){
				l->exited = 1;
				l->exit_at = now;
				timespec_add_ms(&l->exit_at, 2000);
			}
			if(timespec_reached(&now, &l->deadline)
			|| (l->exited && timespec_reached(&now, &l->exit_at))){
				if(!l->exited)
					x11_track_orphan_pid_locked(l->pid);
				*lp = l->next;
				free(l->snap);
				free(l);
				continue;
			}
			lp = &l->next;
		}

		/* Scan for newly spawned windows from embedded apps or xdg-open launches */
		if((x11_slots != NULL || x11_launches != NULL)
		&& (want_adopt_scan || timespec_reached(&now, &last_adopt_scan))){
			scan_auto_adopt_locked();
			last_adopt_scan = now;
			timespec_add_ms(&last_adopt_scan, 150);
		}

		x11_reap_orphans_locked();
		pthread_mutex_unlock(&x11_mu);
	}
	return NULL;
}

static int
spawn_masked_thread_tid(void *(*fn)(void*), void *arg, pthread_t *tid_out)
{
	sigset_t all, old;
	pthread_t tid;
	int rc;

	sigfillset(&all);
	sigdelset(&all, SIGSEGV);
	sigdelset(&all, SIGBUS);
	sigdelset(&all, SIGILL);
	sigdelset(&all, SIGFPE);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	rc = pthread_create(&tid, NULL, fn, arg);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if(rc == 0){
		if(tid_out != NULL)
			*tid_out = tid;
		else
			pthread_detach(tid);
	}
	return rc;
}

#define spawn_masked_thread(fn, arg) spawn_masked_thread_tid(fn, arg, NULL)

static void
reset_child_signals(void)
{
	sigset_t empty;

	sigemptyset(&empty);
	sigprocmask(SIG_SETMASK, &empty, NULL);
	signal(SIGPIPE, SIG_DFL);
	signal(SIGCHLD, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
}

static int
x11_init(unsigned long long x11win, void *wldpy, void *wlsurf,
	double scalex, double scaley, char *err, int errsz)
{
	(void)wldpy;
	(void)wlsurf;
	x11_debug = getenv("ACME_DEBUG_X11") != NULL
		|| getenv("ACME_EMBED_DEBUG") != NULL
		|| getenv("ACME_DEBUG_FOREIGN") != NULL;
	pthread_mutex_lock(&x11_mu);
	if(x11_started){
		x11_sx = scalex > 0 ? scalex : 1.0;
		x11_sy = scaley > 0 ? scaley : 1.0;
		pthread_mutex_unlock(&x11_mu);
		return 0;
	}
	if(x11win == 0){
		pthread_mutex_unlock(&x11_mu);
		snprintf(err, (size_t)errsz, "SDL window has no X11 window ID");
		return -1;
	}
	XSetErrorHandler(x11_ignore_err);
	x11_dpy = XOpenDisplay(NULL);
	if(x11_dpy == NULL){
		pthread_mutex_unlock(&x11_mu);
		snprintf(err, (size_t)errsz, "XOpenDisplay failed");
		return -1;
	}
	x11_host = (Window)x11win;
	add_event_mask_locked(x11_host, FocusChangeMask | StructureNotifyMask);
	x11_sx = scalex > 0 ? scalex : 1.0;
	x11_sy = scaley > 0 ? scaley : 1.0;

	atom_net_wm_pid = XInternAtom(x11_dpy, "_NET_WM_PID", False);
	atom_net_client_list = XInternAtom(x11_dpy, "_NET_CLIENT_LIST", False);
	atom_wm_protocols = XInternAtom(x11_dpy, "WM_PROTOCOLS", False);
	atom_wm_delete_window = XInternAtom(x11_dpy, "WM_DELETE_WINDOW", False);
	atom_xembed = XInternAtom(x11_dpy, "_XEMBED", False);
	atom_xembed_info = XInternAtom(x11_dpy, "_XEMBED_INFO", False);
	atom_wm_state = XInternAtom(x11_dpy, "WM_STATE", False);
	atom_net_wm_window_type = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE", False);
	atom_net_wm_window_type_normal = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE_NORMAL", False);
	atom_wm_take_focus = XInternAtom(x11_dpy, "WM_TAKE_FOCUS", False);
	atom_clipboard     = XInternAtom(x11_dpy, "CLIPBOARD", False);
	atom_targets       = XInternAtom(x11_dpy, "TARGETS", False);
	atom_timestamp     = XInternAtom(x11_dpy, "TIMESTAMP", False);
	atom_utf8          = XInternAtom(x11_dpy, "UTF8_STRING", False);
	atom_text_utf8     = XInternAtom(x11_dpy, "text/plain;charset=utf-8", False);
	atom_text_plain    = XInternAtom(x11_dpy, "text/plain", False);
	atom_text          = XInternAtom(x11_dpy, "TEXT", False);
	atom_incr          = XInternAtom(x11_dpy, "INCR", False);
	atom_acme_prim     = XInternAtom(x11_dpy, "_ACME_PRIM_DATA", False);
	atom_acme_clip     = XInternAtom(x11_dpy, "_ACME_CLIP_DATA", False);
	atom_net_wm_name = XInternAtom(x11_dpy, "_NET_WM_NAME", False);
	atom_net_wm_window_type_dialog = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
	atom_net_wm_window_type_utility = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE_UTILITY", False);
	atom_net_wm_window_type_splash = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE_SPLASH", False);
	atom_net_wm_state = XInternAtom(x11_dpy, "_NET_WM_STATE", False);
	atom_net_wm_state_fs = XInternAtom(x11_dpy, "_NET_WM_STATE_FULLSCREEN", False);
	atom_net_wm_state_focused = XInternAtom(x11_dpy, "_NET_WM_STATE_FOCUSED", False);
	atom_net_wm_window_type_menu = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE_MENU", False);
	atom_net_wm_window_type_popup_menu = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
	atom_net_wm_window_type_dropdown_menu = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", False);
	atom_net_wm_window_type_tooltip = XInternAtom(x11_dpy, "_NET_WM_WINDOW_TYPE_TOOLTIP", False);

	add_event_mask_locked(DefaultRootWindow(x11_dpy), SubstructureNotifyMask | PropertyChangeMask);

	if(pipe(x11_notify_pipe) == 0){
		int i;
		for(i = 0; i < 2; i++){
			int fl = fcntl(x11_notify_pipe[i], F_GETFL, 0);
			if(fl >= 0)
				fcntl(x11_notify_pipe[i], F_SETFL, fl | O_NONBLOCK);
			fcntl(x11_notify_pipe[i], F_SETFD, FD_CLOEXEC);
		}
	}

	x11_sel_win = XCreateSimpleWindow(x11_dpy, DefaultRootWindow(x11_dpy),
		-10, -10, 1, 1, 0, 0, 0);
	XSelectInput(x11_dpy, x11_sel_win, PropertyChangeMask);

	if(pipe(x11_wake_pipe) == 0){
		int i;
		for(i = 0; i < 2; i++){
			int fl = fcntl(x11_wake_pipe[i], F_GETFL, 0);
			if(fl >= 0)
				fcntl(x11_wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
			fcntl(x11_wake_pipe[i], F_SETFD, FD_CLOEXEC);
		}
	}

#ifdef HAVE_XTST
	{
		int xt_ev = 0, xt_err = 0, xt_maj = 0, xt_min = 0;
		xtst_have = XTestQueryExtension(x11_dpy, &xt_ev, &xt_err, &xt_maj, &xt_min) == True;
		if(x11_debug)
			fprintf(stderr, "foreign-x11: XTest %s (v%d.%d)\n",
				xtst_have ? "enabled" : "unavailable", xt_maj, xt_min);
	}
#endif

	x11_init_menu_atoms(x11_dpy, &x11_matoms);
#ifdef HAVE_XRES
	{
		int xres_ev = 0, xres_err = 0;
		int vmaj = 1, vmin = 2;

		xres_have = XResQueryExtension(x11_dpy, &xres_ev, &xres_err) == True
			&& XResQueryVersion(x11_dpy, &vmaj, &vmin) == 1
			&& (vmaj > 1 || (vmaj == 1 && vmin >= 2));
	}
#endif

	/* Menu worker (no wake pipe in the X11 backend; tags are polled
	 * by foreignsynctag on pointer activity) */
	foreign_menu_init(NULL);

	/* Pre-existing desktop windows must never be auto-adopted */
	snapshot_existing_into_ignored_locked(None);

	x11_started = 1;
	pthread_mutex_unlock(&x11_mu);

	if(spawn_masked_thread_tid(x11_watcher_thread, NULL, &x11_watch_tid) != 0){
		/* No watcher means no adoption, no teardown, no events:
		 * refuse the backend instead of limping with x11_started
		 * set. */
		pthread_mutex_lock(&x11_mu);
		x11_started = 0;
		pthread_mutex_unlock(&x11_mu);
		snprintf(err, (size_t)errsz, "cannot start X11 watcher thread");
		return -1;
	}
	return 0;
}

static void
x11_sync_shield_locked(void)
{
	X11Slot *s;
	int any_visible = 0;
	XSetWindowAttributes bsa;

	bsa.backing_store = Always;

	if(x11_host == None)
		return;
	/* Ask the server to retain host content while occluded/away
	 * (workspace switches): the reappearance frame is served from
	 * backing store instead of triggering a cold exposure storm that
	 * visibly tears against the children's repaints.  Best-effort:
	 * compositing servers may decline silently. */
	XChangeWindowAttributes(x11_dpy, x11_host, CWBackingStore, &bsa);
	for(s = x11_slots; s != NULL; s = s->next){
		if(s->visible && s->container != None){
			any_visible = 1;
			break;
		}
	}
	if(!any_visible){
		if(x11_shield != None)
			XUnmapWindow(x11_dpy, x11_shield);
		return;
	}
	if(x11_shield == None){
		Window root = None;
		int x = 0, y = 0;
		unsigned int w = 1, h = 1, bw = 0, depth = 0;
		XSetWindowAttributes swa;

		XGetGeometry(x11_dpy, x11_host, &root, &x, &y, &w, &h, &bw, &depth);
		if(w == 0) w = 1;
		if(h == 0) h = 1;
		memset(&swa, 0, sizeof swa);
		swa.event_mask = NoEventMask;
		swa.do_not_propagate_mask = NoEventMask;
		x11_shield = XCreateWindow(x11_dpy, x11_host, 0, 0, w, h, 0,
			0, InputOnly, CopyFromParent,
			CWEventMask | CWDontPropagate, &swa);
	}
	if(x11_shield != None){
		XLowerWindow(x11_dpy, x11_shield);
		XMapWindow(x11_dpy, x11_shield);
	}
}

static X11Slot*
create_slot_locked(int x, int y, int w, int h)
{
	X11Slot *s;
	XSetWindowAttributes attr;
	int sx, sy, sw, sh;

	scale_rect(x, y, w, h, &sx, &sy, &sw, &sh);
	memset(&attr, 0, sizeof attr);
	attr.background_pixel = BlackPixel(x11_dpy, DefaultScreen(x11_dpy));
	attr.event_mask = SubstructureNotifyMask | StructureNotifyMask;

	s = (X11Slot*)calloc(1, sizeof *s);
	if(s == NULL)
		return NULL;
	attr.backing_store = Always;
	s->container = XCreateWindow(x11_dpy, x11_host, sx, sy,
		(unsigned int)sw, (unsigned int)sh, 0,
		CopyFromParent, InputOutput, CopyFromParent,
		CWBackPixel | CWEventMask | CWBackingStore, &attr);
	s->x = x;
	s->y = y;
	s->w = w;
	s->h = h;
	s->visible = 1;
	s->next = x11_slots;
	x11_slots = s;
	/* EnterWindowMask drives the focus-follows-mouse handler in the watcher. */
	add_event_mask_locked(s->container, EnterWindowMask);
	x11_sync_shield_locked();
	XSync(x11_dpy, False);
	return s;
}

/* Replace %w occurrences in cmd with hex container XID */
static char*
expand_cmd_wid(const char *cmd, unsigned long wid)
{
	char idbuf[32];
	size_t idlen, len = 0;
	const char *p;
	char *out, *q;

	snprintf(idbuf, sizeof idbuf, "0x%lx", wid);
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

/* Lowercase basename of the command's first word, for WM_CLASS matching.
 * Skips leading VAR=val environment assignments. */
static char*
slot_cmdname(const char *cmd)
{
	char buf[256];
	size_t i;
	char *base, *p;

	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	for(;;){
		const char *t = cmd;

		if(!(*t == '_' || isalpha((unsigned char)*t)))
			break;
		while(*t == '_' || isalnum((unsigned char)*t))
			t++;
		if(*t != '=')
			break;
		cmd = t + 1;
		while(*cmd != '\0' && *cmd != ' ' && *cmd != '\t')
			cmd++;
		while(*cmd == ' ' || *cmd == '\t')
			cmd++;
	}
	for(p = buf; p < buf + sizeof buf - 1 && *cmd != '\0' && *cmd != ' ' && *cmd != '\t';)
		*p++ = *cmd++;
	*p = '\0';
	base = strrchr(buf, '/');
	base = (base == NULL) ? buf : base + 1;
	for(i = 0; base[i] != '\0'; i++)
		base[i] = (char)tolower((unsigned char)base[i]);
	return strdup(base);
}

static pid_t
spawn_monitored_child(const char *cmd, const char *dir, unsigned long cid, int for_xdg_open)
{
	/*
	 * Environment + argv are assembled HERE, before any fork:
	 * setenv/unsetenv/snprintf in a forked child of a multithreaded
	 * process can deadlock on glibc's heap/environ locks if another
	 * thread held them at fork() time.  The grandchild only execve()s
	 * with these pre-built allocations.
	 */
	static const char *drop_desktop[] = {
		"DESKTOP_SESSION", "KDE_FULL_SESSION",
		"GNOME_DESKTOP_SESSION_ID", "MATE_DESKTOP_SESSION_ID",
		"GIO_LAUNCHED_DESKTOP_FILE", "DESKTOP_STARTUP_ID", NULL
	};
	static const char *drop_add[][2] = {
		{ "ACME_EMBED_ID", NULL },
		{ "ACME_EMBED_DEC", NULL },
		{ "XDG_CURRENT_DESKTOP", NULL },
		{ NULL, NULL }
	};
	extern char **environ;
	char **envv;			/* NULL-terminated execve envp */
	char *hexid = NULL, *decid = NULL, *xdgdesk = NULL;
	char **shargs;			/* {"sh","-c",cmd,NULL} */
	char *cmdcopy;
	int envn, envi, cap, oversize;
	pid_t mid;

	envn = 0;
	oversize = 0;
	while(environ != NULL && environ[envn] != NULL)
		envn++;
	cap = envn + 4;
	envv = (char**)calloc((size_t)cap + 1, sizeof *envv);
	shargs = (char**)calloc(4, sizeof *shargs);
	cmdcopy = strdup(cmd);
	if(envv == NULL || shargs == NULL || cmdcopy == NULL){
		free(envv);
		free(shargs);
		free(cmdcopy);
		return -1;
	}
	if(cid != 0){
		if(asprintf(&hexid, "ACME_EMBED_ID=0x%lx", cid) < 0
		|| asprintf(&decid, "ACME_EMBED_DEC=%lu", cid) < 0)
			oversize = 1;
	}
	if(for_xdg_open && asprintf(&xdgdesk, "XDG_CURRENT_DESKTOP=X-Generic") < 0)
		oversize = 1;
	if(oversize){
		free(hexid); free(decid); free(xdgdesk);
		free(envv); free(shargs); free(cmdcopy);
		return -1;
	}

	envi = 0;
	for(int e = 0; environ != NULL && environ[e] != NULL && envi < cap; e++){
		const char *eq;
		size_t klen;
		int drop = 0;

		if(for_xdg_open){
			for(int d = 0; drop_desktop[d] != NULL; d++){
				size_t dl = strlen(drop_desktop[d]);
				if(strncmp(environ[e], drop_desktop[d], dl) == 0
				&& environ[e][dl] == '='){
					drop = 1;
					break;
				}
			}
		}
		/* additions below REPLACE any inherited variable of that name */
		eq = strchr(environ[e], '=');
		klen = eq ? (size_t)(eq - environ[e]) : strlen(environ[e]);
		for(int a = 0; drop_add[a][0] != NULL; a++)
			if(klen == strlen(drop_add[a][0])
			&& strncmp(environ[e], drop_add[a][0], klen) == 0)
				drop = 1;
		if(drop)
			continue;
		envv[envi++] = environ[e];
	}
	if(hexid != NULL && envi < cap)
		envv[envi++] = hexid;
	if(decid != NULL && envi < cap)
		envv[envi++] = decid;
	if(xdgdesk != NULL && envi < cap)
		envv[envi++] = xdgdesk;
	envv[envi] = NULL;

	shargs[0] = (char*)"sh";
	shargs[1] = (char*)"-c";
	shargs[2] = cmdcopy;

	mid = fork();
	if(mid < 0){
		free(hexid); free(decid); free(xdgdesk);
		free(envv); free(shargs); free(cmdcopy);
		return -1;
	}
	if(mid == 0){
		pid_t grand;
		int first_status = 0, got_first = 0;
		struct sigaction sa;

		setsid();
		reset_child_signals();
		x11_mon_got_term = 0;
#ifdef __linux__
		/* Keep forked GUI grandchildren inside our PID subtree */
		prctl(PR_SET_CHILD_SUBREAPER, 1);
#endif
		memset(&sa, 0, sizeof sa);
		sa.sa_handler = x11_mon_term_handler;
		sigemptyset(&sa.sa_mask);
		sigaction(SIGTERM, &sa, NULL);

		grand = fork();
		if(grand < 0)
			_exit(127);
		if(grand == 0){
			int devnull;

			reset_child_signals();
			devnull = open("/dev/null", O_RDONLY);
			if(devnull >= 0){
				dup2(devnull, 0);
				if(devnull > 2)
					close(devnull);
			}
			if(dir != NULL && dir[0] != '\0')
				if(chdir(dir) != 0)
					(void)0;
			/* Async-signal-safe by construction: all strings and
			 * the env vector predate fork(). */
			execve("/bin/sh", shargs, envv);
			_exit(127);
		}

		for(;;){
			int st = 0;
			pid_t r;

			/* A TERM landing between sigaction() and this
			 * waitpid sets x11_mon_got_term with no EINTR
			 * forthcoming (the handler may fire before the
			 * blocking syscall is entered): re-check BEFORE
			 * blocking so the ladder below still runs. */
			if(x11_mon_got_term){
			got_term:
				signal(SIGTERM, SIG_IGN);
				kill(-getpid(), SIGTERM);
				usleep(200000);
				kill(-getpid(), SIGKILL);
				_exit(143);
			}
			r = waitpid(-1, &st, 0);
			if(r > 0){
				if(r == grand){
					first_status = st;
					got_first = 1;
				}
				continue;
			}
			if(r < 0 && errno == EINTR && x11_mon_got_term)
				goto got_term;
			if(r < 0 && errno == EINTR)
				continue;
			break;
		}
		if(got_first){
			if(WIFEXITED(first_status))
				_exit(WEXITSTATUS(first_status));
			if(WIFSIGNALED(first_status))
				_exit(128 + WTERMSIG(first_status));
		}
		_exit(0);
	}
	/* Parent (acme) side: monitor keeps its own copies via fork. */
	free(hexid); free(decid); free(xdgdesk);
	free(envv); free(shargs); free(cmdcopy);
	return mid;
}

static void*
x11_spawn(const char *cmd, const char *dir, int x, int y, int w, int h,
	int *outpid, char *err, int errsz)
{
	X11Slot *s;
	unsigned long cid;
	char *expanded;
	pid_t pid;

	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	if(strncmp(cmd, "-x11", 4) == 0 && (cmd[4] == ' ' || cmd[4] == '\t')){
		cmd += 4;
		while(*cmd == ' ' || *cmd == '\t')
			cmd++;
	}

	pthread_mutex_lock(&x11_mu);
	s = create_slot_locked(x, y, w, h);
	if(s == NULL){
		pthread_mutex_unlock(&x11_mu);
		snprintf(err, (size_t)errsz, "out of memory");
		return NULL;
	}
	s->menu = foreign_menu_create();
	s->owns_menu = 1;
	s->cmdname = slot_cmdname(cmd);
	cid = (unsigned long)s->container;
	clock_gettime(CLOCK_MONOTONIC, &s->deadline);
	s->deadline.tv_sec += 10;
	/* Remember the pre-spawn desktop so later scans only see NEW windows */
	s->nsnap = collect_windows_locked(&s->snap);
	s->snap_cap = s->nsnap;
	pthread_mutex_unlock(&x11_mu);

	expanded = expand_cmd_wid(cmd, cid);
	if(expanded == NULL){
		snprintf(err, (size_t)errsz, "out of memory");
		x11_destroy(s, 0);	/* drop slot + container window */
		return NULL;
	}

	pid = spawn_monitored_child(expanded, dir, cid, 0);
	free(expanded);
	if(pid < 0){
		x11_destroy(s, 0);
		snprintf(err, (size_t)errsz, "fork failed");
		return NULL;
	}

	pthread_mutex_lock(&x11_mu);
	s->pid = pid;
	s->owns_pid = 1;
	pthread_mutex_unlock(&x11_mu);

	if(outpid != NULL)
		*outpid = (int)pid;
	return s;
}

static void*
x11_adopt(unsigned long winid, int x, int y, int w, int h, char *err, int errsz)
{
	X11Slot *s;
	XWindowAttributes wa;

	if(winid == 0 || (Window)winid == x11_host){
		snprintf(err, (size_t)errsz, "invalid window ID 0x%lx", winid);
		return NULL;
	}
	pthread_mutex_lock(&x11_mu);
	if(!XGetWindowAttributes(x11_dpy, (Window)winid, &wa)){
		pthread_mutex_unlock(&x11_mu);
		snprintf(err, (size_t)errsz, "window 0x%lx not found", winid);
		return NULL;
	}
	/* Sibling desktop windows of the manually adopted app must not be
	 * swept up by the auto-adopt scanner; unignore the target itself. */
	snapshot_existing_into_ignored_locked((Window)winid);
	unignore_window_locked((Window)winid);
	s = create_slot_locked(x, y, w, h);
	if(s == NULL){
		pthread_mutex_unlock(&x11_mu);
		snprintf(err, (size_t)errsz, "out of memory");
		return NULL;
	}
	/* Manual adoptions get menus too: attach_child_locked's
	 * x11_inspect_window_menu bails while slot->menu == NULL and
	 * x11_getmenu() would hand acme NULL (empty tag bar). */
	s->menu = foreign_menu_create();
	s->owns_menu = 1;
	s->adopted = 1;
	attach_child_locked(s, (Window)winid, 1);
	pthread_mutex_unlock(&x11_mu);
	return s;
}

static void
x11_resize(void *handle, int x, int y, int w, int h, int visible)
{
	X11Slot *s = (X11Slot*)handle;
	int sx, sy, sw, sh;
	int was_vis;

	if(s == NULL)
		return;
	pthread_mutex_lock(&x11_mu);
	was_vis = s->visible;
	s->x = x;
	s->y = y;
	s->w = w;
	s->h = h;
	s->visible = visible;
	if(!visible || w <= 0 || h <= 0){
		XUnmapWindow(x11_dpy, s->container);
		/* Re-evaluate the InputOnly shield here too: hiding the last
		 * visible slot must unmap it, or an unmapped slot keeps a
		 * ghost shield swallowing pointer events. */
		x11_arm_layout_suppress_locked(s, 80);
		x11_sync_shield_locked();
		XFlush(x11_dpy);
		pthread_mutex_unlock(&x11_mu);
		return;
	}
	scale_rect(x, y, w, h, &sx, &sy, &sw, &sh);
	XMoveResizeWindow(x11_dpy, s->container, sx, sy, (unsigned int)sw, (unsigned int)sh);
	if(s->child != None){
		XMoveResizeWindow(x11_dpy, s->child, 0, 0, (unsigned int)sw, (unsigned int)sh);
		if(!was_vis)
			XMapRaised(x11_dpy, s->container);
		XMapWindow(x11_dpy, s->child);
		if(!was_vis)
			send_configure_and_expose_locked(s->child, sw, sh);
	}
	x11_arm_layout_suppress_locked(s, 80);
	x11_sync_shield_locked();
	XFlush(x11_dpy);
	pthread_mutex_unlock(&x11_mu);
}

static void
x11_setvisible(void *handle, int visible)
{
	X11Slot *s = (X11Slot*)handle;

	if(s == NULL)
		return;
	pthread_mutex_lock(&x11_mu);
	s->visible = visible;
	if(visible && s->child != None && s->w > 0 && s->h > 0)
		XMapWindow(x11_dpy, s->container);
	else
		XUnmapWindow(x11_dpy, s->container);
	x11_arm_layout_suppress_locked(s, 80);
	x11_sync_shield_locked();
	XFlush(x11_dpy);
	pthread_mutex_unlock(&x11_mu);
}

static void
x11_focus(void *handle)
{
	X11Slot *s = (X11Slot*)handle;

	if(s == NULL)
		return;
	pthread_mutex_lock(&x11_mu);
	focus_slot_locked(s, "explicit");
	pthread_mutex_unlock(&x11_mu);
}

/* TRUE if ANY slot received pointer-driven focus and still displays
 * its focused state: even with x11_focus_child cleared, the child's
 * _NET_WM_STATE_FOCUSED must come down before we return to typing. */
static int
x11_any_hover_focus(void)
{
	X11Slot *s;

	for(s = x11_slots; s != NULL; s = s->next)
		if(s->hover_focus)
			return 1;
	return 0;
}

static void
x11_unfocus(void)
{
	if(!x11_started)
		return;
	pthread_mutex_lock(&x11_mu);
	if(x11_focus_child == None && !x11_any_hover_focus()){
		pthread_mutex_unlock(&x11_mu);
		return;
	}
	if(x11_focus_hold){
		struct timespec now;

		clock_gettime(CLOCK_MONOTONIC, &now);
		if(timespec_reached(&now, &x11_focus_hold_until))
			x11_focus_hold = 0;
	}
	if(x11_paste_req == 0 && x11_paste_pending == 0 && !x11_focus_hold
	&& x11_prim_copy_state == 0 && x11_host != None){
		if(x11_debug)
			fprintf(stderr, "foreign-x11: unfocus -> host=0x%lx\n", (unsigned long)x11_host);
		/* Dismount EWMH focused state from EVERY child that got it
		 * via pointer entry (usually one; walks all for safety). */
		for(X11Slot *hs = x11_slots; hs != NULL; hs = hs->next){
			if(hs->hover_focus && hs->child != None){
				x11_atom_list_set(x11_dpy, hs->child,
					atom_net_wm_state,
					atom_net_wm_state_focused, 0);
				hs->hover_focus = 0;
			}
		}
		XSetInputFocus(x11_dpy, x11_host, RevertToParent, CurrentTime);
		XFlush(x11_dpy);
		/* Track honestly: after returning focus to the host, no child
		 * owns X focus.  Without this, a later focus_slot_locked on the
		 * same child would be skipped (x11_focus_child equality) and
		 * drags/retags between embeds would leave focus stranded. */
		x11_focus_child = None;
	}else if(x11_debug && (x11_paste_req || x11_paste_pending || x11_focus_hold
	|| x11_prim_copy_state)){
		fprintf(stderr, "foreign-x11: unfocus suppressed (req=%d pend=%d hold=%d copy=%d)\n",
			x11_paste_req, x11_paste_pending, x11_focus_hold, x11_prim_copy_state);
	}
	pthread_mutex_unlock(&x11_mu);
}

static void undock_locked(X11Slot*);

void
x11_shutdown(void)
{
	X11Slot *s;
	X11Launch *l;

	if(!x11_started)
		return;
	if(x11_debug)
		fprintf(stderr, "foreign-x11: shutdown begin\n");

	/* 1. Stop + join the watcher FIRST: it consumes Xlib events and
	 *    mutates slot/linkage state; teardown below must not race it
	 *    (it polls in <=50ms slices, so the join is quick). */
	x11_watch_stop = 1;
	x11_wake();
	if(x11_watch_tid != 0)
		pthread_join(x11_watch_tid, NULL);

	/* 2. Manually/auto ADOPTED windows return to the desktop instead
	 *    of dying with our host window. */
	pthread_mutex_lock(&x11_mu);
	for(s = x11_slots; s != NULL; s = s->next){
		if(s->child != None && (s->adopted || s->auto_adopted))
			undock_locked(s);
	}
	/* 3. Term only children WE SPAWNED (owns_pid, still running). */
	for(s = x11_slots; s != NULL; s = s->next){
		if(s->owns_pid && s->pid > 0 && !s->exited){
			kill(-s->pid, SIGTERM);
			kill(s->pid, SIGTERM);
		}
	}
	for(l = x11_launches; l != NULL; l = l->next){
		if(!l->exited)
			kill(l->pid, SIGTERM);
	}
	pthread_mutex_unlock(&x11_mu);
	/* Bounded grace, then hard kill stragglers (e.g. firefox's process
	 * groups needing a shove).  The watcher is joined, so slot state
	 * is stable while we decide whom to shoot. */
	usleep(250000);
	pthread_mutex_lock(&x11_mu);
	for(s = x11_slots; s != NULL; s = s->next){
		if(s->owns_pid && s->pid > 0 && !s->exited){
			kill(-s->pid, SIGKILL);
			kill(s->pid, SIGKILL);
		}
	}
	pthread_mutex_unlock(&x11_mu);

	/* 4. Tear the shield down and flush immediately. */
	pthread_mutex_lock(&x11_mu);
	if(x11_shield != None){
		XDestroyWindow(x11_dpy, x11_shield);
		x11_shield = None;
		XFlush(x11_dpy);
	}
	pthread_mutex_unlock(&x11_mu);
	if(x11_debug)
		fprintf(stderr, "foreign-x11: shutdown done\n");
}

static void
undock_locked(X11Slot *s)
{
	Window root, dummy;
	int rx = 64, ry = 64, sx, sy, sw, sh;
	int i;

	if(s->child == None)
		return;
	root = DefaultRootWindow(x11_dpy);
	scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
	XTranslateCoordinates(x11_dpy, x11_host, root, sx, sy, &rx, &ry, &dummy);
	/* Exclude the freed window from THIS slot's re-adoption scan:
	 * find_spawn_window_locked only consults the snapshot (not
	 * x11_ignored), so without this an undock inside the 10s spawn
	 * deadline is instantly undone by the watcher's reacquire loop. */
	snapshot_add_locked(s, s->child);
	/* Mirror attach_child_locked: release only the buttons 1-3 grabs. */
	for(i = Button1; i <= Button3; i++)
		XUngrabButton(x11_dpy, i, AnyModifier, s->container);
	/* Server grab: reparent-to-root + remap must not interleave with
	 * acme's own draws (mixed frames read as tearing). */
	XGrabServer(x11_dpy);
	XUnmapWindow(x11_dpy, s->container);
	XSync(x11_dpy, False);
	ignore_window_locked(s->child);
	/* Pane-fullscreen is OUR concept; popping out should arrive as a
	 * NORMAL window, not inherit _NET_WM_STATE_FULLSCREEN into the
	 * host WM's true-fullscreen layout. */
	if(s->fullscreen){
		s->fullscreen = 0;
		x11_atom_list_set(x11_dpy, s->child, atom_net_wm_state,
			atom_net_wm_state_fs, 0);
	}
	XReparentWindow(x11_dpy, s->child, root, rx, ry);
	XMapWindow(x11_dpy, s->child);
	XUngrabServer(x11_dpy);
	if(x11_focus_child != None
	&& window_ids_equal(x11_focus_child, s->child))
		x11_focus_child = None;
	s->child = None;
	/* The pop-out takes its menu registration with it. */
	s->menu_win = 0;
	s->menu_leader = 0;
	free(s->last_menu_sig);
	s->last_menu_sig = NULL;
	if(s->menu != NULL)
		foreign_menu_clear(s->menu);
	x11_sync_shield_locked();
	XFlush(x11_dpy);
}

static void
x11_undock(void *handle)
{
	X11Slot *s = (X11Slot*)handle;

	if(s == NULL)
		return;
	pthread_mutex_lock(&x11_mu);
	undock_locked(s);
	pthread_mutex_unlock(&x11_mu);
}

static void
x11_destroy(void *handle, int killproc)
{
	X11Slot *s = (X11Slot*)handle;
	X11Slot **pp;
	pid_t pid;
	int i;

	if(s == NULL)
		return;
	if(x11_debug)
		fprintf(stderr, "foreign-x11: destroy container=0x%lx child=0x%lx pid=%d killproc=%d\n",
			(unsigned long)s->container, (unsigned long)s->child,
			(int)s->pid, killproc);
	pthread_mutex_lock(&x11_mu);
	if(x11_paste_slot == s){
		x11_paste_slot = NULL;
		x11_paste_req = 0;
		x11_paste_pending = 0;
		x11_focus_hold = 0;
		free(x11_paste_staged_buf);
		x11_paste_staged_buf = NULL;
		x11_paste_staged_len = 0;
	}
	if(x11_prim_slot == s)
		x11_prim_slot = NULL;
	if(x11_focus_child != None && s->child != None
	&& window_ids_equal(x11_focus_child, s->child))
		x11_focus_child = None;
	/* Unlink from the adoption pending queue if still queued */
	if(x11_pending_head == s){
		x11_pending_head = s->pending_next;
		if(x11_pending_head == NULL)
			x11_pending_tail = NULL;
	}else{
		X11Slot *q;
		for(q = x11_pending_head; q != NULL; q = q->pending_next){
			if(q->pending_next == s){
				q->pending_next = s->pending_next;
				if(x11_pending_tail == s)
					x11_pending_tail = q;
				break;
			}
		}
	}
	s->pending_next = NULL;
	for(pp = &x11_slots; *pp != NULL; pp = &(*pp)->next){
		if(*pp == s){
			*pp = s->next;
			break;
		}
	}
	pid = s->owns_pid ? s->pid : 0;
	if(s->child != None){
		if(s->adopted && !killproc)
			undock_locked(s);
		else{
			send_wm_delete(s->child);
			XFlush(x11_dpy);
			/* Grace so the client can READ the WM_DELETE_WINDOW
			 * ClientMessage and withdraw: XDestroyWindow(container)
			 * also destroys the reparented child on the server,
			 * yanking the app's window out from under it.  Bail out
			 * early the moment the child withdraws. */
			for(i = 0; i < 12; i++){
				XWindowAttributes cwa;
				long st;

				if(s->child == None)
					break;
				if(!XGetWindowAttributes(x11_dpy, s->child, &cwa))
					break;
				st = get_wm_state_locked(s->child);
				if(cwa.map_state == IsUnmapped && st != NormalState)
					break;
				pthread_mutex_unlock(&x11_mu);
				usleep(20000);
				pthread_mutex_lock(&x11_mu);
			}
		}
	}
	if(s->container != None){
		/* Anti-tear surgery: grab the server so no devdraw update from
		 * acme's own connection is interleaved between our unmap and
		 * destroy; sync after unmap so the "gone" frame is one clean
		 * exposure instead of a half-teardown the compositor races
		 * against. */
		XGrabServer(x11_dpy);
		XUnmapWindow(x11_dpy, s->container);
		XSync(x11_dpy, False);
		XDestroyWindow(x11_dpy, s->container);
		XUngrabServer(x11_dpy);
		/* Shield decision precedes the flush: syncing AFTER the flush
		 * left the shield's unmap buffered in the outgoing queue. */
		x11_sync_shield_locked();
		XFlush(x11_dpy);
	}
	pthread_mutex_unlock(&x11_mu);

	if(pid > 0){
		if(killproc)
			kill(-pid, SIGTERM);
		pthread_mutex_lock(&x11_mu);
		x11_track_orphan_pid_locked(pid);
		pthread_mutex_unlock(&x11_mu);
	}
	if(s->owns_menu && s->menu != NULL)
		foreign_menu_destroy(s->menu);
	free(s->last_menu_sig);
	free(s->child_class);
	free(s->cmdname);
	free(s->title);
	x11_free_snapshot_locked(s);
	free(s);
}

static void*
x11_getmenu(void *handle)
{
	X11Slot *s = (X11Slot*)handle;
	return (s != NULL) ? s->menu : NULL;
}

/*
 * Attach an EXTERNAL (Wayland-backend-managed) menu to an X11/Xwayland
 * slot.  Runs on Acme threads while x11_watcher_thread touches the very
 * same fields (PropertyNotify/MapNotify/DestroyNotify), so everything
 * happens under x11_mu.  An owned previous menu is released, not
 * leaked; and rather than blind foreign_menu_set_x11_window() (which
 * would miss KDE/GTK properties already living on a mapped window),
 * the full inspector re-runs against the child.
 */
void
foreign_x11_set_slot_menu(void *xwl_handle, void *menu)
{
	X11Slot *s = (X11Slot*)xwl_handle;
	ForeignMenu *stale = NULL;
	Window inspect_win;

	if(s == NULL)
		return;
	pthread_mutex_lock(&x11_mu);
	if(s->owns_menu && s->menu != NULL)
		stale = s->menu;		/* free after unlock (walker below) */
	s->menu = (ForeignMenu*)menu;
	s->owns_menu = 0;
	free(s->last_menu_sig);
	s->last_menu_sig = NULL;
	inspect_win = (s->child != None) ? s->child
		: (s->menu_win != 0 ? s->menu_win : None);
	if(s->menu != NULL && inspect_win != None)
		x11_inspect_window_menu(x11_dpy, s, &x11_matoms, inspect_win);
	pthread_mutex_unlock(&x11_mu);
	if(stale != NULL)
		foreign_menu_destroy(stale);
}

static void
x11_paste(void *handle)
{
	X11Slot *s = (X11Slot*)handle;
	Window child, owner;

	if(s == NULL || !x11_started)
		return;
	/* Xlib state (wire queue, error handling) is guarded by x11_mu:
	 * XInitThreads() is never called, so EVERY Xlib call on x11_dpy
	 * must serialize -- debug logging included. */
	pthread_mutex_lock(&x11_mu);
	child = s->child;
	owner = XGetSelectionOwner(x11_dpy, atom_clipboard);
	if(x11_debug)
		fprintf(stderr, "foreign-x11: x11_paste child=0x%lx clip_owner=0x%lx\n",
			(unsigned long)child, (unsigned long)owner);
	if(child != None){
		free(x11_paste_staged_buf);
		x11_paste_staged_buf = NULL;
		x11_paste_staged_len = 0;
		x11_paste_slot = s;
		x11_paste_delete = 0;
		x11_paste_req = 1;
	}
	pthread_mutex_unlock(&x11_mu);
	x11_wake();
}

static int
x11_get_selection(void *handle, char **out, size_t *outlen)
{
	X11Slot *s = (X11Slot*)handle;
	struct timespec ts;
	int req;

	*out = NULL;
	*outlen = 0;
	if(s == NULL || !x11_started)
		return -1;

	pthread_mutex_lock(&x11_mu);
	x11_prim_slot = s;
	pthread_mutex_unlock(&x11_mu);

	pthread_mutex_lock(&x11_prim_mu);
	req = ++x11_prim_req_id;
	pthread_mutex_unlock(&x11_prim_mu);
	x11_wake();

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += 1;
	ts.tv_nsec += 200000000L;
	if(ts.tv_nsec >= 1000000000L){
		ts.tv_sec += 1;
		ts.tv_nsec -= 1000000000L;
	}

	pthread_mutex_lock(&x11_prim_mu);
	while(x11_prim_done_id < req){
		if(pthread_cond_timedwait(&x11_prim_cond, &x11_prim_mu, &ts) == ETIMEDOUT)
			break;
	}
	if(x11_prim_done_id >= req && x11_prim_buf != NULL && x11_prim_len > 0){
		*out = (char*)malloc(x11_prim_len + 1);
		if(*out != NULL){
			memcpy(*out, x11_prim_buf, x11_prim_len);
			(*out)[x11_prim_len] = '\0';
			*outlen = x11_prim_len;
		}
	}
	pthread_mutex_unlock(&x11_prim_mu);
	return 0;
}

static void
x11_paste_text(void *handle, const char *text, size_t len)
{
	X11Slot *s = (X11Slot*)handle;
	char *copy = NULL;

	Window dbgchild;

	if(s == NULL || !x11_started)
		return;
	if(x11_debug){
		pthread_mutex_lock(&x11_mu);
		dbgchild = s->child;
		pthread_mutex_unlock(&x11_mu);
		fprintf(stderr, "foreign-x11: x11_paste_text child=0x%lx len=%zu\n",
			(unsigned long)dbgchild, len);
	}
	if(text != NULL && len > 0){
		if(len > ACME_CLIP_MAX)
			len = ACME_CLIP_MAX;
		copy = (char*)malloc(len + 1);
		if(copy == NULL)
			return;
		memcpy(copy, text, len);
		copy[len] = '\0';
	}
	pthread_mutex_lock(&x11_mu);
	if(s->child != None){
		free(x11_paste_staged_buf);
		x11_paste_staged_buf = copy;
		x11_paste_staged_len = copy ? len : 0;
		x11_paste_slot = s;
		x11_paste_delete = (copy == NULL || len == 0);
		x11_paste_req = (copy != NULL && len > 0) ? 2 : 1;
	}else
		free(copy);
	pthread_mutex_unlock(&x11_mu);
	x11_wake();
}

static int
x11_notifyfd(void)
{
	return x11_notify_pipe[0];
}

static int
x11_pollstatus(void *handle, char *err, int errsz)
{
	X11Slot *s = (X11Slot*)handle;
	int st;

	if(s == NULL)
		return 0;
	pthread_mutex_lock(&x11_mu);
	st = s->exit_state;
	if(st < 0 && err != NULL && errsz > 0)
		snprintf(err, (size_t)errsz, "%s", s->errbuf);
	pthread_mutex_unlock(&x11_mu);
	return st;
}

static void*
x11_pollnew(char *name, int namesz, int *outpid)
{
	for(;;){
		X11Slot *s;
		int dead;

		pthread_mutex_lock(&x11_mu);
		s = x11_pending_head;
		if(s != NULL){
			x11_pending_head = s->pending_next;
			if(x11_pending_head == NULL)
				x11_pending_tail = NULL;
			s->pending_next = NULL;
		}
		if(s == NULL){
			pthread_mutex_unlock(&x11_mu);
			return NULL;
		}
		dead = (s->exit_state != 0);
		if(!dead && name != NULL && namesz > 0)
			snprintf(name, (size_t)namesz, "%s",
				(s->title != NULL && s->title[0] != '\0') ? s->title : "window");
		if(!dead && outpid != NULL)
			*outpid = s->owns_pid ? (int)s->pid : 0;
		pthread_mutex_unlock(&x11_mu);

		if(dead){
			x11_destroy(s, 0);
			continue;
		}
		return s;
	}
}

static int
x11_launch(const char *cmd, const char *dir, char *err, int errsz)
{
	X11Launch *l;
	pid_t pid;

	if(cmd == NULL)
		return -1;
	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	if(*cmd == '\0'){
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "empty command");
		return -1;
	}

	l = (X11Launch*)calloc(1, sizeof *l);
	if(l == NULL){
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "out of memory");
		return -1;
	}

	pthread_mutex_lock(&x11_mu);
	l->nsnap = collect_windows_locked(&l->snap);
	l->snap_cap = l->nsnap;
	pthread_mutex_unlock(&x11_mu);

	pid = spawn_monitored_child(cmd, dir, 0, 1);
	if(pid < 0){
		free(l->snap);
		free(l);
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "fork failed");
		return -1;
	}

	pthread_mutex_lock(&x11_mu);
	l->pid = pid;
	clock_gettime(CLOCK_MONOTONIC, &l->deadline);
	l->deadline.tv_sec += 15;
	l->next = x11_launches;
	x11_launches = l;
	pthread_mutex_unlock(&x11_mu);

	x11_wake();
	return 0;
}

ForeignBackend foreign_x11_backend = {
	"x11",
	x11_init,
	x11_spawn,
	x11_adopt,
	x11_resize,
	x11_setvisible,
	x11_focus,
	x11_unfocus,
	x11_undock,
	x11_destroy,
	NULL, NULL,
	x11_notifyfd,
	x11_pollstatus,
	x11_getmenu,
	x11_paste,
	x11_get_selection,
	x11_paste_text,
	x11_pollnew,
	x11_launch
};

#else /* !HAVE_X11 */

static int
nox11_init(unsigned long long a, void *b, void *c, double d, double e, char *err, int errsz)
{
	(void)a; (void)b; (void)c; (void)d; (void)e;
	snprintf(err, (size_t)errsz, "built without X11 embedding support");
	return -1;
}

ForeignBackend foreign_x11_backend = {
	"x11", nox11_init, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

void x11_shutdown(void) { }

#endif
