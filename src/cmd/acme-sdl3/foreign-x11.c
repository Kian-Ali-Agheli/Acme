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
#include <pthread.h>
#include <poll.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>

#define XEMBED_VERSION		0
#define XEMBED_EMBEDDED_NOTIFY	0
#define XEMBED_WINDOW_ACTIVATE	1
#define XEMBED_FOCUS_IN		4
#define XEMBED_FOCUS_CURRENT	0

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
static Atom		atom_wm_state;
static X11Slot		*x11_slots;
static int		x11_started;
static int		x11_debug;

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

	for(s = x11_slots; s != NULL; s = s->next)
		if(s->container == w || s->child == w)
			return 1;
	return 0;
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

	for(i = 0; i < 30; i++){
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
		usleep(10000);
	}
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

static void
attach_child_locked(X11Slot *s, Window child, int do_reparent)
{
	int sx, sy, sw, sh;

	s->child = child;
	scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
	if(x11_debug)
		fprintf(stderr, "foreign-x11: attach child=0x%lx -> container=0x%lx reparent=%d geom=%dx%d\n",
			(unsigned long)child, (unsigned long)s->container, do_reparent, sw, sh);

	XSelectInput(x11_dpy, child, StructureNotifyMask);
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

	XMoveResizeWindow(x11_dpy, child, 0, 0, (unsigned int)sw, (unsigned int)sh);
	if(s->visible && s->w > 0 && s->h > 0)
		send_configure_and_expose_locked(child, sw, sh);

	XGrabButton(x11_dpy, AnyButton, AnyModifier, s->container, True,
		ButtonPressMask, GrabModeSync, GrabModeAsync, None, None);

	send_xembed(child, XEMBED_EMBEDDED_NOTIFY, 0, (long)s->container, XEMBED_VERSION);
	send_xembed(child, XEMBED_WINDOW_ACTIVATE, 0, 0, 0);
	XFlush(x11_dpy);

	s->poke_pending = 1;
	clock_gettime(CLOCK_MONOTONIC, &s->poke_at);
	timespec_add_ms(&s->poke_at, 150);
}

static Window
find_window_for_pid_locked(pid_t target_pid)
{
	Window root = DefaultRootWindow(x11_dpy);
	Window rroot, rparent, *children = NULL;
	unsigned int nchildren = 0, i;
	Atom actual_type;
	int actual_fmt;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *prop = NULL;
	Window found = None;

	/* First try EWMH _NET_CLIENT_LIST (fast, skips WM frames) */
	if(atom_net_client_list != None
	&& XGetWindowProperty(x11_dpy, root, atom_net_client_list, 0, 4096, False,
		XA_WINDOW, &actual_type, &actual_fmt, &nitems, &bytes_after, &prop) == Success
	&& prop != NULL && actual_fmt == 32){
		Window *list = (Window*)prop;
		for(unsigned long j = 0; j < nitems; j++){
			Window w = list[j];
			if(w == x11_host || slot_owns_window(w))
				continue;
			if(is_pid_descendant(window_pid(w), target_pid)){
				found = w;
				break;
			}
		}
		XFree(prop);
		if(found != None)
			return found;
	}

	/* Fallback: scan root's direct children (for minimal/no-EWMH WMs) */
	if(XQueryTree(x11_dpy, root, &rroot, &rparent, &children, &nchildren)){
		for(i = 0; i < nchildren; i++){
			Window w = children[i];
			XWindowAttributes wa;
			if(w == x11_host || slot_owns_window(w))
				continue;
			if(!XGetWindowAttributes(x11_dpy, w, &wa))
				continue;
			if(wa.override_redirect || wa.map_state != IsViewable)
				continue;
			if(is_pid_descendant(window_pid(w), target_pid)){
				found = w;
				break;
			}
		}
		if(children != NULL)
			XFree(children);
	}
	return found;
}

static void
focus_slot_locked(X11Slot *s)
{
	if(s == NULL || s->child == None || !s->visible)
		return;
	XSetInputFocus(x11_dpy, s->child, RevertToParent, CurrentTime);
	send_xembed(s->child, XEMBED_WINDOW_ACTIVATE, 0, 0, 0);
	send_xembed(s->child, XEMBED_FOCUS_IN, XEMBED_FOCUS_CURRENT, 0, 0);
	XFlush(x11_dpy);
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
	XSelectInput(dpy, w, StructureNotifyMask | PropertyChangeMask);
	if(leader != 0 && leader != w)
		XSelectInput(dpy, leader, PropertyChangeMask);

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

static void*
x11_watcher_thread(void *arg)
{
	(void)arg;
	for(;;){
		struct pollfd pfd;
		struct timespec now;

		pfd.fd = ConnectionNumber(x11_dpy);
		pfd.events = POLLIN;
		pfd.revents = 0;
		poll(&pfd, 1, 50);

		pthread_mutex_lock(&x11_mu);
		while(XPending(x11_dpy) > 0){
			XEvent ev;
			X11Slot *s;

			XNextEvent(x11_dpy, &ev);
			switch(ev.type){
			case ButtonPress:
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->container == ev.xbutton.window){
						focus_slot_locked(s);
						break;
					}
				}
				XAllowEvents(x11_dpy, ReplayPointer, ev.xbutton.time);
				XFlush(x11_dpy);
				break;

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
				break;

			case PropertyNotify:
				for(s = x11_slots; s != NULL; s = s->next){
					if(!x11_is_menu_atom(&x11_matoms, ev.xproperty.atom))
						break;
					if(ev.xproperty.window == s->menu_win
					|| (s->menu_leader != 0 && ev.xproperty.window == s->menu_leader))
						x11_inspect_window_menu(x11_dpy, s, &x11_matoms, s->menu_win);
				}
				break;

			case DestroyNotify:
				for(s = x11_slots; s != NULL; s = s->next){
					if(s->child == ev.xdestroywindow.window){
						s->child = None;
						XUnmapWindow(x11_dpy, s->container);
						XFlush(x11_dpy);
						if(ev.xdestroywindow.window == s->menu_win){
							s->menu_win = 0;
							s->menu_leader = 0;
							free(s->last_menu_sig);
							s->last_menu_sig = NULL;
							if(s->menu != NULL)
								foreign_menu_clear(s->menu);
						}
						break;
					}
				}
				break;
			}
		}

		/* Poll for newly mapped windows matching pending spawned PIDs */
		clock_gettime(CLOCK_MONOTONIC, &now);
		for(X11Slot *s = x11_slots; s != NULL; s = s->next){
			if(s->poke_pending && s->child != None && timespec_reached(&now, &s->poke_at)){
				s->poke_pending = 0;
				if(s->visible && s->w > 0 && s->h > 0){
					int sx, sy, sw, sh;
					scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
					XMoveResizeWindow(x11_dpy, s->container, sx, sy, (unsigned int)sw, (unsigned int)sh);
					XMapRaised(x11_dpy, s->container);
					XMapWindow(x11_dpy, s->child);
					XMoveResizeWindow(x11_dpy, s->child, 0, 0, (unsigned int)sw, (unsigned int)sh);
					send_configure_and_expose_locked(s->child, sw, sh);
					XFlush(x11_dpy);
				}
			}
			if(s->child == None && s->pid > 0 && !s->adopted){
				if(now.tv_sec < s->deadline.tv_sec
				|| (now.tv_sec == s->deadline.tv_sec && now.tv_nsec < s->deadline.tv_nsec)){
					Window w = find_window_for_pid_locked(s->pid);
					if(w != None)
						attach_child_locked(s, w, 1);
				}
			}
		}
		pthread_mutex_unlock(&x11_mu);
	}
	return NULL;
}

static int
spawn_masked_thread(void *(*fn)(void*), void *arg)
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
	if(rc == 0)
		pthread_detach(tid);
	return rc;
}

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
	x11_debug = getenv("ACME_EMBED_DEBUG") != NULL;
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
	x11_sx = scalex > 0 ? scalex : 1.0;
	x11_sy = scaley > 0 ? scaley : 1.0;

	atom_net_wm_pid = XInternAtom(x11_dpy, "_NET_WM_PID", False);
	atom_net_client_list = XInternAtom(x11_dpy, "_NET_CLIENT_LIST", False);
	atom_wm_protocols = XInternAtom(x11_dpy, "WM_PROTOCOLS", False);
	atom_wm_delete_window = XInternAtom(x11_dpy, "WM_DELETE_WINDOW", False);
	atom_xembed = XInternAtom(x11_dpy, "_XEMBED", False);
	atom_wm_state = XInternAtom(x11_dpy, "WM_STATE", False);
	x11_init_menu_atoms(x11_dpy, &x11_matoms);

	/* Menu worker (no wake pipe in the X11 backend; tags are polled
	 * by foreignsynctag on pointer activity) */
	foreign_menu_init(NULL);

	x11_started = 1;
	pthread_mutex_unlock(&x11_mu);

	spawn_masked_thread(x11_watcher_thread, NULL);
	return 0;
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
	s->container = XCreateWindow(x11_dpy, x11_host, sx, sy,
		(unsigned int)sw, (unsigned int)sh, 0,
		CopyFromParent, InputOutput, CopyFromParent,
		CWBackPixel | CWEventMask, &attr);
	s->x = x;
	s->y = y;
	s->w = w;
	s->h = h;
	s->visible = 1;
	s->next = x11_slots;
	x11_slots = s;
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
	s->menu = foreign_menu_create();
	s->owns_menu = 1;
	cid = (unsigned long)s->container;
	clock_gettime(CLOCK_MONOTONIC, &s->deadline);
	s->deadline.tv_sec += 10;
	pthread_mutex_unlock(&x11_mu);

	expanded = expand_cmd_wid(cmd, cid);
	if(expanded == NULL){
		snprintf(err, (size_t)errsz, "out of memory");
		return NULL;
	}

	pid = fork();
	if(pid < 0){
		free(expanded);
		snprintf(err, (size_t)errsz, "fork failed");
		return NULL;
	}
	if(pid == 0){
		char hexid[32], decid[32];
		setsid();
		reset_child_signals();
		if(dir != NULL && dir[0] != '\0')
			if(chdir(dir) != 0)
				(void)0;
		snprintf(hexid, sizeof hexid, "0x%lx", cid);
		snprintf(decid, sizeof decid, "%lu", cid);
		setenv("ACME_EMBED_ID", hexid, 1);
		setenv("ACME_EMBED_DEC", decid, 1);
		execl("/bin/sh", "sh", "-c", expanded, (char*)NULL);
		_exit(127);
	}
	free(expanded);

	pthread_mutex_lock(&x11_mu);
	s->pid = pid;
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
	s = create_slot_locked(x, y, w, h);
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

	if(s == NULL)
		return;
	pthread_mutex_lock(&x11_mu);
	s->x = x;
	s->y = y;
	s->w = w;
	s->h = h;
	s->visible = visible;
	if(!visible || w <= 0 || h <= 0){
		XUnmapWindow(x11_dpy, s->container);
		XFlush(x11_dpy);
		pthread_mutex_unlock(&x11_mu);
		return;
	}
	scale_rect(x, y, w, h, &sx, &sy, &sw, &sh);
	XMoveResizeWindow(x11_dpy, s->container, sx, sy, (unsigned int)sw, (unsigned int)sh);
	if(s->child != None){
		XMoveResizeWindow(x11_dpy, s->child, 0, 0, (unsigned int)sw, (unsigned int)sh);
		XMapWindow(x11_dpy, s->container);
		XMapWindow(x11_dpy, s->child);
	}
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
	focus_slot_locked(s);
	pthread_mutex_unlock(&x11_mu);
}

static void
x11_unfocus(void)
{
	if(!x11_started)
		return;
	pthread_mutex_lock(&x11_mu);
	if(x11_host != None){
		XSetInputFocus(x11_dpy, x11_host, RevertToParent, CurrentTime);
		XFlush(x11_dpy);
	}
	pthread_mutex_unlock(&x11_mu);
}

static void
undock_locked(X11Slot *s)
{
	Window root, dummy;
	int rx = 64, ry = 64, sx, sy, sw, sh;

	if(s->child == None)
		return;
	root = DefaultRootWindow(x11_dpy);
	scale_rect(s->x, s->y, s->w, s->h, &sx, &sy, &sw, &sh);
	XTranslateCoordinates(x11_dpy, x11_host, root, sx, sy, &rx, &ry, &dummy);
	XUngrabButton(x11_dpy, AnyButton, AnyModifier, s->container);
	XUnmapWindow(x11_dpy, s->container);
	XReparentWindow(x11_dpy, s->child, root, rx, ry);
	XMapWindow(x11_dpy, s->child);
	s->child = None;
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

	if(s == NULL)
		return;
	pthread_mutex_lock(&x11_mu);
	for(pp = &x11_slots; *pp != NULL; pp = &(*pp)->next){
		if(*pp == s){
			*pp = s->next;
			break;
		}
	}
	pid = s->pid;
	if(s->child != None){
		if(s->adopted && !killproc)
			undock_locked(s);
		else{
			send_wm_delete(s->child);
			XFlush(x11_dpy);
		}
	}
	if(s->container != None){
		XUnmapWindow(x11_dpy, s->container);
		XDestroyWindow(x11_dpy, s->container);
		XFlush(x11_dpy);
	}
	pthread_mutex_unlock(&x11_mu);

	if(pid > 0){
		if(killproc)
			kill(-pid, SIGTERM);
		waitpid(pid, NULL, WNOHANG);
	}
	if(s->owns_menu && s->menu != NULL)
		foreign_menu_destroy(s->menu);
	free(s->last_menu_sig);
	free(s);
}

static void*
x11_getmenu(void *handle)
{
	X11Slot *s = (X11Slot*)handle;
	return (s != NULL) ? s->menu : NULL;
}

void
foreign_x11_set_slot_menu(void *xwl_handle, void *menu)
{
	X11Slot *s = (X11Slot*)xwl_handle;
	if(s == NULL)
		return;
	s->menu = (ForeignMenu*)menu;
	s->owns_menu = 0;
	free(s->last_menu_sig);
	s->last_menu_sig = NULL;
	if(s->menu != NULL && (s->menu_win != 0 || s->menu_leader != 0))
		foreign_menu_set_x11_window(s->menu,
			(unsigned int)s->menu_win, (unsigned int)s->menu_leader);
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
	NULL, NULL, NULL, NULL, x11_getmenu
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
	NULL, NULL, NULL, NULL, NULL
};

#endif
