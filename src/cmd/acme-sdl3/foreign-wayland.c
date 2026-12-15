#define _GNU_SOURCE
#include "foreign-backend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_WAYLAND

#include <wayland-server.h>
#include "xdg-shell-protocol.h"
#include <xkbcommon/xkbcommon.h>
#include <SDL3/SDL_scancode.h>
#include <linux/input-event-codes.h>
#include <pthread.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <time.h>
#include <errno.h>

#ifdef HAVE_X11
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#endif

#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
#define ACME_WL_SEAT_VER 8
#else
#define ACME_WL_SEAT_VER 5
#endif

extern char **environ;

typedef struct WlSlot WlSlot;
typedef struct WlSurface WlSurface;
typedef struct WlFrameCb WlFrameCb;
typedef struct WlSeatRes WlSeatRes;
typedef struct WlCmd WlCmd;

struct WlFrameCb
{
	struct wl_resource	*res;
	WlFrameCb		*next;
};

struct WlSurface
{
	struct wl_resource	*res;
	struct wl_resource	*xdg_surface;
	struct wl_resource	*xdg_toplevel;
	struct wl_resource	*pending_buf;
	struct wl_listener	pending_buf_listener;
	int			pending_buf_set;
	int			configured;
	int			scale;
	int			dmg_x0, dmg_y0, dmg_x1, dmg_y1;
	int			dmg_full;
	WlFrameCb		*frame_cbs;
	WlSlot			*slot;
	WlSurface		*next;
};

struct WlSlot
{
	int			refs;
	pid_t			pid;
	pid_t			xwl_pid;
	char			*cmd;
	char			*dir;
	int			wl_status_fd;
	int			wl_err_fd;
	struct wl_event_source	*wl_status_src;
	struct wl_event_source	*wl_err_src;
	struct wl_event_source	*wl_grace_timer;
	int			xwl_tried;
	int			xwl_active;
	int			xwl_killproc;
	int			xwl_stop_pipe[2];
	char			errbuf[512];
	size_t			errlen;
	int			exit_state; /* 0=running, 1=exited ok, -1=failed */
	int			w, h;
	int			visible;
	WlSurface		*surface;
	int			last_buttons;
	int			last_x, last_y;
	int			has_last_xy;
	/* Pixel transfer buffer (XRGB32: B,G,R,X) shared with Acme */
	pthread_mutex_t		pix_mu;
	unsigned char		*pixels;
	int			pix_w, pix_h, pix_cap;
	int			dirty;
	int			dirty_x0, dirty_y0, dirty_x1, dirty_y1;
	int			destroying;
	WlSlot			*next;
};

struct WlSeatRes
{
	struct wl_client	*client;
	struct wl_resource	*res;
	struct wl_resource	*entered_surf;
	WlSeatRes		*next;
};

enum {
	CMD_RESIZE = 1,
	CMD_VISIBLE,
	CMD_FOCUS,
	CMD_UNFOCUS,
	CMD_POINTER,
	CMD_KEY,
	CMD_DESTROY,
	CMD_WATCH_SLOT
};

struct WlCmd
{
	int	type;
	WlSlot	*slot;
	int	a, b, c, d;
	WlCmd	*next;
};

static struct wl_display	*wl_dpy;
static struct wl_event_loop	*wl_loop;
static struct wl_event_source	*wl_frame_timer;
static int			wl_timer_armed;
static char			wl_sock_name[64];
static int			wl_started;
static int			wl_debug;

static int			cmd_pipe[2] = { -1, -1 };
static int			notify_pipe[2] = { -1, -1 };
static pthread_mutex_t		cmd_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t		slot_mu = PTHREAD_MUTEX_INITIALIZER;
static WlCmd			*cmd_head, *cmd_tail;

static WlSlot			*wl_slots;
static WlSurface		*wl_surfaces;
static WlSeatRes		*wl_pointers;
static WlSeatRes		*wl_keyboards;
static WlSlot			*focused_slot;
static WlSlot			*hovered_slot;

static struct xkb_context	*xkb_ctx;
static struct xkb_keymap	*xkb_map;
static struct xkb_state		*xkb_st;
static int			xkb_keymap_fd = -1;
static uint32_t			xkb_keymap_size;
static uint32_t			held_keys[32];
static int			n_held_keys;

#ifdef HAVE_X11
static _Thread_local sigjmp_buf	xwl_io_jmp;
static _Thread_local int	xwl_io_armed;
#endif

static uint32_t
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

static long
elapsed_ms(const struct timespec *since)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - since->tv_sec) * 1000L
		+ (now.tv_nsec - since->tv_nsec) / 1000000L;
}

static void
set_nonblock_cloexec(int fd)
{
	int fl = fcntl(fd, F_GETFL, 0);
	if(fl >= 0)
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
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

static char**
build_child_env(const char *const *set_kv, const char *const *unset_k)
{
	size_t n = 0, cap = 64, i, j;
	char **envp = (char**)malloc(cap * sizeof(char*));
	if(envp == NULL)
		return NULL;

	if(environ != NULL){
		for(i = 0; environ[i] != NULL; i++){
			const char *e = environ[i];
			const char *eq = strchr(e, '=');
			size_t klen = eq ? (size_t)(eq - e) : strlen(e);
			int skip = 0;

			for(j = 0; unset_k != NULL && unset_k[j] != NULL; j++){
				if(strlen(unset_k[j]) == klen && strncmp(e, unset_k[j], klen) == 0){
					skip = 1;
					break;
				}
			}
			for(j = 0; !skip && set_kv != NULL && set_kv[j] != NULL; j++){
				const char *seq = strchr(set_kv[j], '=');
				size_t sklen = seq ? (size_t)(seq - set_kv[j]) : strlen(set_kv[j]);
				if(sklen == klen && strncmp(e, set_kv[j], klen) == 0){
					skip = 1;
					break;
				}
			}
			if(skip)
				continue;
			if(n + 2 >= cap){
				cap *= 2;
				char **ne = (char**)realloc(envp, cap * sizeof(char*));
				if(ne == NULL)
					break;
				envp = ne;
			}
			envp[n++] = strdup(e);
		}
	}

	for(j = 0; set_kv != NULL && set_kv[j] != NULL; j++){
		if(n + 2 >= cap){
			cap *= 2;
			char **ne = (char**)realloc(envp, cap * sizeof(char*));
			if(ne == NULL)
				break;
			envp = ne;
		}
		envp[n++] = strdup(set_kv[j]);
	}
	envp[n] = NULL;
	return envp;
}

static void
free_child_env(char **envp)
{
	size_t i;
	if(envp == NULL)
		return;
	for(i = 0; envp[i] != NULL; i++)
		free(envp[i]);
	free(envp);
}

static int
find_in_path(const char *prog, char *out, size_t outsz)
{
	const char *path, *p, *colon;

	if(strchr(prog, '/') != NULL){
		if(access(prog, X_OK) == 0){
			snprintf(out, outsz, "%s", prog);
			return 0;
		}
		return -1;
	}
	path = getenv("PATH");
	if(path == NULL || path[0] == '\0')
		path = "/usr/bin:/bin";
	p = path;
	while(*p != '\0'){
		size_t dlen;
		colon = strchr(p, ':');
		dlen = colon ? (size_t)(colon - p) : strlen(p);
		if(dlen == 0)
			snprintf(out, outsz, "./%s", prog);
		else
			snprintf(out, outsz, "%.*s/%s", (int)dlen, p, prog);
		if(access(out, X_OK) == 0)
			return 0;
		if(colon == NULL)
			break;
		p = colon + 1;
	}
	return -1;
}

/*
 * Spawn `sh -c cmd` via a monitor child so we always receive the exact exit
 * status and stderr without racing libthread's waitpid(-1) proc.
 */
static int
spawn_monitored_sh(const char *cmd, const char *dir, char *const envp[],
	pid_t *out_pid, int *out_status_fd, int *out_err_fd)
{
	int st_pipe[2] = { -1, -1 };
	int err_pipe[2] = { -1, -1 };
	pid_t mid, gpid = -1;

	if(pipe(st_pipe) < 0)
		return -1;
	if(pipe(err_pipe) < 0){
		close(st_pipe[0]);
		close(st_pipe[1]);
		return -1;
	}
	fcntl(st_pipe[0], F_SETFD, FD_CLOEXEC);
	fcntl(st_pipe[1], F_SETFD, FD_CLOEXEC);
	fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);
	fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC);

	mid = fork();
	if(mid < 0){
		close(st_pipe[0]); close(st_pipe[1]);
		close(err_pipe[0]); close(err_pipe[1]);
		return -1;
	}
	if(mid == 0){
		pid_t grand;
		int status = 0;

		reset_child_signals();
		close(st_pipe[0]);
		close(err_pipe[0]);

		grand = fork();
		if(grand < 0){
			pid_t neg = -1;
			ssize_t r = write(st_pipe[1], &neg, sizeof neg);
			(void)r;
			_exit(127);
		}
		if(grand == 0){
			int devnull;
			char *argv[4];

			setsid();
			reset_child_signals();
			close(st_pipe[1]);
			devnull = open("/dev/null", O_RDONLY);
			if(devnull >= 0){
				dup2(devnull, 0);
				if(devnull > 2)
					close(devnull);
			}
			dup2(err_pipe[1], 2);
			close(err_pipe[1]);
			if(dir != NULL && dir[0] != '\0')
				if(chdir(dir) != 0)
					(void)0;
			argv[0] = "sh";
			argv[1] = "-c";
			argv[2] = (char*)cmd;
			argv[3] = NULL;
			execve("/bin/sh", argv, envp);
			_exit(127);
		}

		close(err_pipe[1]);
		{
			ssize_t r = write(st_pipe[1], &grand, sizeof grand);
			(void)r;
		}
		while(waitpid(grand, &status, 0) < 0 && errno == EINTR)
			;
		{
			ssize_t r = write(st_pipe[1], &status, sizeof status);
			(void)r;
		}
		close(st_pipe[1]);
		_exit(0);
	}

	close(st_pipe[1]);
	close(err_pipe[1]);

	{
		size_t got = 0;
		char *p = (char*)&gpid;
		while(got < sizeof gpid){
			ssize_t n = read(st_pipe[0], p + got, sizeof gpid - got);
			if(n < 0 && errno == EINTR)
				continue;
			if(n <= 0)
				break;
			got += (size_t)n;
		}
		if(got != sizeof gpid || gpid <= 0){
			close(st_pipe[0]);
			close(err_pipe[0]);
			return -1;
		}
	}

	set_nonblock_cloexec(st_pipe[0]);
	set_nonblock_cloexec(err_pipe[0]);
	*out_pid = gpid;
	*out_status_fd = st_pipe[0];
	*out_err_fd = err_pipe[0];
	return 0;
}

static void
slot_ref(WlSlot *s)
{
	pthread_mutex_lock(&slot_mu);
	s->refs++;
	pthread_mutex_unlock(&slot_mu);
}

static void
slot_unref(WlSlot *s)
{
	int drop;

	pthread_mutex_lock(&slot_mu);
	s->refs--;
	drop = (s->refs <= 0);
	pthread_mutex_unlock(&slot_mu);
	if(!drop)
		return;

	if(s->wl_status_fd >= 0)
		close(s->wl_status_fd);
	if(s->wl_err_fd >= 0)
		close(s->wl_err_fd);
	if(s->xwl_stop_pipe[0] >= 0)
		close(s->xwl_stop_pipe[0]);
	if(s->xwl_stop_pipe[1] >= 0)
		close(s->xwl_stop_pipe[1]);
	pthread_mutex_destroy(&s->pix_mu);
	free(s->pixels);
	free(s->cmd);
	free(s->dir);
	free(s);
}

static void
slot_append_err(WlSlot *s, const char *buf, size_t n)
{
	size_t room;

	if(s == NULL || buf == NULL || n == 0)
		return;
	pthread_mutex_lock(&slot_mu);
	room = sizeof(s->errbuf) - 1 - s->errlen;
	if(n > room)
		n = room;
	if(n > 0){
		memcpy(s->errbuf + s->errlen, buf, n);
		s->errlen += n;
		s->errbuf[s->errlen] = '\0';
	}
	pthread_mutex_unlock(&slot_mu);
}

static void
slot_drain_err_fd(WlSlot *s, int fd)
{
	char tmp[256];
	ssize_t n;

	if(fd < 0)
		return;
	while((n = read(fd, tmp, sizeof tmp)) > 0)
		slot_append_err(s, tmp, (size_t)n);
}

static void
notify_acme(void)
{
	char b = 'f';
	if(notify_pipe[1] >= 0){
		ssize_t r = write(notify_pipe[1], &b, 1);
		(void)r;
	}
}

static void
post_cmd(int type, WlSlot *slot, int a, int b, int c, int d)
{
	WlCmd *cmd;
	char wake = 'c';

	if(!wl_started)
		return;
	cmd = (WlCmd*)calloc(1, sizeof *cmd);
	if(cmd == NULL)
		return;
	if(slot != NULL)
		slot_ref(slot);
	cmd->type = type;
	cmd->slot = slot;
	cmd->a = a;
	cmd->b = b;
	cmd->c = c;
	cmd->d = d;

	pthread_mutex_lock(&cmd_mu);
	if(cmd_tail != NULL)
		cmd_tail->next = cmd;
	else
		cmd_head = cmd;
	cmd_tail = cmd;
	pthread_mutex_unlock(&cmd_mu);

	if(cmd_pipe[1] >= 0){
		ssize_t r = write(cmd_pipe[1], &wake, 1);
		(void)r;
	}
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

static uint32_t
sdl_scancode_to_evdev(int sc)
{
	switch(sc){
	case SDL_SCANCODE_A: return KEY_A;
	case SDL_SCANCODE_B: return KEY_B;
	case SDL_SCANCODE_C: return KEY_C;
	case SDL_SCANCODE_D: return KEY_D;
	case SDL_SCANCODE_E: return KEY_E;
	case SDL_SCANCODE_F: return KEY_F;
	case SDL_SCANCODE_G: return KEY_G;
	case SDL_SCANCODE_H: return KEY_H;
	case SDL_SCANCODE_I: return KEY_I;
	case SDL_SCANCODE_J: return KEY_J;
	case SDL_SCANCODE_K: return KEY_K;
	case SDL_SCANCODE_L: return KEY_L;
	case SDL_SCANCODE_M: return KEY_M;
	case SDL_SCANCODE_N: return KEY_N;
	case SDL_SCANCODE_O: return KEY_O;
	case SDL_SCANCODE_P: return KEY_P;
	case SDL_SCANCODE_Q: return KEY_Q;
	case SDL_SCANCODE_R: return KEY_R;
	case SDL_SCANCODE_S: return KEY_S;
	case SDL_SCANCODE_T: return KEY_T;
	case SDL_SCANCODE_U: return KEY_U;
	case SDL_SCANCODE_V: return KEY_V;
	case SDL_SCANCODE_W: return KEY_W;
	case SDL_SCANCODE_X: return KEY_X;
	case SDL_SCANCODE_Y: return KEY_Y;
	case SDL_SCANCODE_Z: return KEY_Z;
	case SDL_SCANCODE_1: return KEY_1;
	case SDL_SCANCODE_2: return KEY_2;
	case SDL_SCANCODE_3: return KEY_3;
	case SDL_SCANCODE_4: return KEY_4;
	case SDL_SCANCODE_5: return KEY_5;
	case SDL_SCANCODE_6: return KEY_6;
	case SDL_SCANCODE_7: return KEY_7;
	case SDL_SCANCODE_8: return KEY_8;
	case SDL_SCANCODE_9: return KEY_9;
	case SDL_SCANCODE_0: return KEY_0;
	case SDL_SCANCODE_RETURN: return KEY_ENTER;
	case SDL_SCANCODE_ESCAPE: return KEY_ESC;
	case SDL_SCANCODE_BACKSPACE: return KEY_BACKSPACE;
	case SDL_SCANCODE_TAB: return KEY_TAB;
	case SDL_SCANCODE_SPACE: return KEY_SPACE;
	case SDL_SCANCODE_MINUS: return KEY_MINUS;
	case SDL_SCANCODE_EQUALS: return KEY_EQUAL;
	case SDL_SCANCODE_LEFTBRACKET: return KEY_LEFTBRACE;
	case SDL_SCANCODE_RIGHTBRACKET: return KEY_RIGHTBRACE;
	case SDL_SCANCODE_BACKSLASH: return KEY_BACKSLASH;
	case SDL_SCANCODE_SEMICOLON: return KEY_SEMICOLON;
	case SDL_SCANCODE_APOSTROPHE: return KEY_APOSTROPHE;
	case SDL_SCANCODE_GRAVE: return KEY_GRAVE;
	case SDL_SCANCODE_COMMA: return KEY_COMMA;
	case SDL_SCANCODE_PERIOD: return KEY_DOT;
	case SDL_SCANCODE_SLASH: return KEY_SLASH;
	case SDL_SCANCODE_CAPSLOCK: return KEY_CAPSLOCK;
	case SDL_SCANCODE_F1: return KEY_F1;
	case SDL_SCANCODE_F2: return KEY_F2;
	case SDL_SCANCODE_F3: return KEY_F3;
	case SDL_SCANCODE_F4: return KEY_F4;
	case SDL_SCANCODE_F5: return KEY_F5;
	case SDL_SCANCODE_F6: return KEY_F6;
	case SDL_SCANCODE_F7: return KEY_F7;
	case SDL_SCANCODE_F8: return KEY_F8;
	case SDL_SCANCODE_F9: return KEY_F9;
	case SDL_SCANCODE_F10: return KEY_F10;
	case SDL_SCANCODE_F11: return KEY_F11;
	case SDL_SCANCODE_F12: return KEY_F12;
	case SDL_SCANCODE_PRINTSCREEN: return KEY_SYSRQ;
	case SDL_SCANCODE_SCROLLLOCK: return KEY_SCROLLLOCK;
	case SDL_SCANCODE_PAUSE: return KEY_PAUSE;
	case SDL_SCANCODE_INSERT: return KEY_INSERT;
	case SDL_SCANCODE_HOME: return KEY_HOME;
	case SDL_SCANCODE_PAGEUP: return KEY_PAGEUP;
	case SDL_SCANCODE_DELETE: return KEY_DELETE;
	case SDL_SCANCODE_END: return KEY_END;
	case SDL_SCANCODE_PAGEDOWN: return KEY_PAGEDOWN;
	case SDL_SCANCODE_RIGHT: return KEY_RIGHT;
	case SDL_SCANCODE_LEFT: return KEY_LEFT;
	case SDL_SCANCODE_DOWN: return KEY_DOWN;
	case SDL_SCANCODE_UP: return KEY_UP;
	case SDL_SCANCODE_NUMLOCKCLEAR: return KEY_NUMLOCK;
	case SDL_SCANCODE_KP_DIVIDE: return KEY_KPSLASH;
	case SDL_SCANCODE_KP_MULTIPLY: return KEY_KPASTERISK;
	case SDL_SCANCODE_KP_MINUS: return KEY_KPMINUS;
	case SDL_SCANCODE_KP_PLUS: return KEY_KPPLUS;
	case SDL_SCANCODE_KP_ENTER: return KEY_KPENTER;
	case SDL_SCANCODE_KP_1: return KEY_KP1;
	case SDL_SCANCODE_KP_2: return KEY_KP2;
	case SDL_SCANCODE_KP_3: return KEY_KP3;
	case SDL_SCANCODE_KP_4: return KEY_KP4;
	case SDL_SCANCODE_KP_5: return KEY_KP5;
	case SDL_SCANCODE_KP_6: return KEY_KP6;
	case SDL_SCANCODE_KP_7: return KEY_KP7;
	case SDL_SCANCODE_KP_8: return KEY_KP8;
	case SDL_SCANCODE_KP_9: return KEY_KP9;
	case SDL_SCANCODE_KP_0: return KEY_KP0;
	case SDL_SCANCODE_KP_PERIOD: return KEY_KPDOT;
	case SDL_SCANCODE_NONUSBACKSLASH: return KEY_102ND;
	case SDL_SCANCODE_APPLICATION: return KEY_COMPOSE;
	case SDL_SCANCODE_LCTRL: return KEY_LEFTCTRL;
	case SDL_SCANCODE_LSHIFT: return KEY_LEFTSHIFT;
	case SDL_SCANCODE_LALT: return KEY_LEFTALT;
	case SDL_SCANCODE_LGUI: return KEY_LEFTMETA;
	case SDL_SCANCODE_RCTRL: return KEY_RIGHTCTRL;
	case SDL_SCANCODE_RSHIFT: return KEY_RIGHTSHIFT;
	case SDL_SCANCODE_RALT: return KEY_RIGHTALT;
	case SDL_SCANCODE_RGUI: return KEY_RIGHTMETA;
	default: return 0;
	}
}

/* Called on SDL graphics thread when a Wayland WBForeign pane is focused */
static int
wl_key_intercept(int scancode, int pressed, int repeat)
{
	if(pressed < 0){
		post_cmd(CMD_KEY, NULL, 0, -1, 0, 0);
		return 0;
	}
	if(repeat)
		return 1;
	post_cmd(CMD_KEY, NULL, scancode, pressed, 0, 0);
	return 1;
}

/* ---------- Rootful Xwayland fallback + minimal X11 tiling WM ---------- */

#ifdef HAVE_X11
static int
xwl_x11_err(Display *dpy, XErrorEvent *ev)
{
	if(wl_debug){
		char buf[128];
		XGetErrorText(dpy, ev->error_code, buf, sizeof buf);
		fprintf(stderr, "foreign-xwl: X error req=%d err=%d (%s) res=0x%lx\n",
			ev->request_code, ev->error_code, buf, ev->resourceid);
	}
	return 0;
}

static int
xwl_x11_io_err(Display *dpy)
{
	(void)dpy;
	if(xwl_io_armed)
		siglongjmp(xwl_io_jmp, 1);
	return 0;
}

static int
xwl_is_transient(Display *dpy, Window w)
{
	Window owner = None;
	return XGetTransientForHint(dpy, w, &owner) && owner != None;
}

static void
xwl_send_configure(Display *dpy, Window w, int x, int y, int width, int height)
{
	XEvent ev;

	memset(&ev, 0, sizeof ev);
	ev.xconfigure.type = ConfigureNotify;
	ev.xconfigure.event = w;
	ev.xconfigure.window = w;
	ev.xconfigure.x = x;
	ev.xconfigure.y = y;
	ev.xconfigure.width = width;
	ev.xconfigure.height = height;
	ev.xconfigure.border_width = 0;
	ev.xconfigure.above = None;
	ev.xconfigure.override_redirect = False;
	XSendEvent(dpy, w, False, StructureNotifyMask, &ev);
}

static void
xwl_send_wm_delete(Display *dpy, Atom wm_proto, Atom wm_del, Window w)
{
	XEvent ev;

	if(wm_proto == None || wm_del == None || w == None)
		return;
	memset(&ev, 0, sizeof ev);
	ev.xclient.type = ClientMessage;
	ev.xclient.window = w;
	ev.xclient.message_type = wm_proto;
	ev.xclient.format = 32;
	ev.xclient.data.l[0] = (long)wm_del;
	ev.xclient.data.l[1] = CurrentTime;
	XSendEvent(dpy, w, False, NoEventMask, &ev);
}
#endif

static void
reap_pid(pid_t pid, int send_sig, int pgrp)
{
	int i;

	if(pid <= 0)
		return;
	if(send_sig)
		kill(pgrp ? -pid : pid, SIGTERM);
	for(i = 0; i < 10; i++){
		if(waitpid(pid, NULL, WNOHANG) != 0)
			return;
		usleep(20000);
	}
	if(send_sig){
		kill(pgrp ? -pid : pid, SIGKILL);
		waitpid(pid, NULL, WNOHANG);
	}
}

static void
slot_finish(WlSlot *s, int state, const char *fallback_err)
{
	pthread_mutex_lock(&slot_mu);
	if(s->exit_state == 0){
		if(s->errlen == 0 && fallback_err != NULL && fallback_err[0] != '\0'){
			snprintf(s->errbuf, sizeof s->errbuf, "%s", fallback_err);
			s->errlen = strlen(s->errbuf);
		}
		s->exit_state = state;
	}
	pthread_mutex_unlock(&slot_mu);
	notify_acme();
}

static void*
xwl_slot_thread(void *arg)
{
	WlSlot *s = (WlSlot*)arg;
	int disp_pipe[2] = { -1, -1 };
	volatile pid_t xwl_pid = -1, app_pid = -1;
	volatile int app_st_fd = -1, app_err_fd = -1;
	int init_w, init_h, stop_fd;
	char xwl_bin[256], geom[32], fdstr[16], dispbuf[64], dispname[32], wlenv[96];
	char **xwl_envp = NULL, **app_envp = NULL;
	size_t dpos = 0;
	int got_disp = 0;
	struct timespec start_ts;
#ifdef HAVE_X11
	Display * volatile xdpy = NULL;
	int volatile x_alive = 0;
	Window xroot = None;
	Atom atom_wm_proto = None, atom_wm_del = None;
	int root_w = 640, root_h = 480;
	Window managed[32];
	int nmanaged = 0, ever_mapped = 0;
	int app_exited_ok = 0;
	struct timespec app_exit_ts;
#endif

	pthread_mutex_lock(&slot_mu);
	init_w = s->w > 64 ? s->w : 640;
	init_h = s->h > 64 ? s->h : 480;
	stop_fd = s->xwl_stop_pipe[0];
	pthread_mutex_unlock(&slot_mu);

	if(find_in_path("Xwayland", xwl_bin, sizeof xwl_bin) < 0){
		slot_finish(s, -1, "Xwayland not found in PATH");
		slot_unref(s);
		return NULL;
	}

	if(pipe(disp_pipe) < 0){
		slot_finish(s, -1, "pipe failed");
		slot_unref(s);
		return NULL;
	}
	fcntl(disp_pipe[0], F_SETFD, FD_CLOEXEC);

	snprintf(wlenv, sizeof wlenv, "WAYLAND_DISPLAY=%s", wl_sock_name);
	snprintf(geom, sizeof geom, "%dx%d", init_w, init_h);
	snprintf(fdstr, sizeof fdstr, "%d", disp_pipe[1]);
	{
		const char *set_kv[] = { wlenv, "XWAYLAND_NO_GLAMOR=1", NULL };
		const char *unset_k[] = { "WAYLAND_SOCKET", "DISPLAY", NULL };
		xwl_envp = build_child_env(set_kv, unset_k);
	}
	if(xwl_envp == NULL){
		close(disp_pipe[0]);
		close(disp_pipe[1]);
		slot_finish(s, -1, "out of memory");
		slot_unref(s);
		return NULL;
	}

	xwl_pid = fork();
	if(xwl_pid < 0){
		free_child_env(xwl_envp);
		close(disp_pipe[0]);
		close(disp_pipe[1]);
		slot_finish(s, -1, "fork Xwayland failed");
		slot_unref(s);
		return NULL;
	}
	if(xwl_pid == 0){
		int devnull;
		char *argv[12];
		int argc = 0;

		setsid();
		reset_child_signals();
		close(disp_pipe[0]);
		devnull = open("/dev/null", O_RDWR);
		if(devnull >= 0){
			dup2(devnull, 0);
			if(!wl_debug){
				dup2(devnull, 1);
				dup2(devnull, 2);
			}
			if(devnull > 2)
				close(devnull);
		}
		argv[argc++] = "Xwayland";
		argv[argc++] = "-shm";
		argv[argc++] = "-noreset";
		argv[argc++] = "-nolisten";
		argv[argc++] = "tcp";
		argv[argc++] = "-geometry";
		argv[argc++] = geom;
		argv[argc++] = "-displayfd";
		argv[argc++] = fdstr;
		argv[argc] = NULL;
		execve(xwl_bin, argv, xwl_envp);
		_exit(127);
	}
	free_child_env(xwl_envp);
	close(disp_pipe[1]);

	pthread_mutex_lock(&slot_mu);
	s->xwl_pid = xwl_pid;
	pthread_mutex_unlock(&slot_mu);

	if(wl_debug)
		fprintf(stderr, "foreign-xwl: started Xwayland pid=%d (%dx%d) for '%s'\n",
			(int)xwl_pid, init_w, init_h, s->cmd ? s->cmd : "");

	clock_gettime(CLOCK_MONOTONIC, &start_ts);
	while(elapsed_ms(&start_ts) < 5000 && !__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE)){
		struct pollfd pfds[2];
		int nfds = 1, pr;

		pfds[0].fd = disp_pipe[0];
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		if(stop_fd >= 0){
			pfds[1].fd = stop_fd;
			pfds[1].events = POLLIN;
			pfds[1].revents = 0;
			nfds = 2;
		}
		pr = poll(pfds, (nfds_t)nfds, 100);
		if(pr < 0 && errno != EINTR)
			break;
		if(nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP)))
			break;
		if(pfds[0].revents & POLLIN){
			ssize_t n = read(disp_pipe[0], dispbuf + dpos, sizeof dispbuf - 1 - dpos);
			if(n <= 0)
				break;
			dpos += (size_t)n;
			dispbuf[dpos] = '\0';
			if(strchr(dispbuf, '\n') != NULL){
				got_disp = 1;
				break;
			}
		}else if(pfds[0].revents & (POLLHUP | POLLERR)){
			break;
		}
	}
	close(disp_pipe[0]);

	if(!got_disp || __atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE)){
		if(!__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE))
			slot_finish(s, -1, "Xwayland failed to start");
		reap_pid(xwl_pid, 1, 0);
		slot_unref(s);
		return NULL;
	}

	snprintf(dispname, sizeof dispname, ":%d", atoi(dispbuf));
	if(wl_debug)
		fprintf(stderr, "foreign-xwl: Xwayland ready on DISPLAY=%s\n", dispname);

#ifdef HAVE_X11
	if(sigsetjmp(xwl_io_jmp, 0) != 0){
		xwl_io_armed = 0;
		xdpy = NULL;
		x_alive = 0;
		goto xwl_cleanup;
	}
	xwl_io_armed = 1;

	xdpy = XOpenDisplay(dispname);
	if(xdpy != NULL){
		XWindowAttributes rwa;
		x_alive = 1;
		xroot = DefaultRootWindow(xdpy);
		if(XGetWindowAttributes(xdpy, xroot, &rwa)){
			root_w = rwa.width > 0 ? rwa.width : init_w;
			root_h = rwa.height > 0 ? rwa.height : init_h;
		}else{
			root_w = init_w;
			root_h = init_h;
		}
		atom_wm_proto = XInternAtom(xdpy, "WM_PROTOCOLS", False);
		atom_wm_del = XInternAtom(xdpy, "WM_DELETE_WINDOW", False);
		XSelectInput(xdpy, xroot,
			SubstructureRedirectMask | SubstructureNotifyMask | StructureNotifyMask);
		XSync(xdpy, False);
	}
#endif

	{
		char dpyenv[64];
		const char *set_kv[7];
		const char *unset_k[] = { "WAYLAND_DISPLAY", "WAYLAND_SOCKET", NULL };
		pid_t pid_out = -1;
		int st_fd = -1, er_fd = -1;

		snprintf(dpyenv, sizeof dpyenv, "DISPLAY=%s", dispname);
		set_kv[0] = dpyenv;
		set_kv[1] = "GDK_BACKEND=x11";
		set_kv[2] = "QT_QPA_PLATFORM=xcb";
		set_kv[3] = "SDL_VIDEODRIVER=x11";
		set_kv[4] = "SDL_VIDEO_DRIVER=x11";
		set_kv[5] = "LIBGL_ALWAYS_SOFTWARE=1";
		set_kv[6] = NULL;
		app_envp = build_child_env(set_kv, unset_k);
		if(app_envp != NULL && spawn_monitored_sh(s->cmd ? s->cmd : "", s->dir,
			app_envp, &pid_out, &st_fd, &er_fd) == 0){
			app_pid = pid_out;
			app_st_fd = st_fd;
			app_err_fd = er_fd;
		}else{
			free_child_env(app_envp);
			slot_finish(s, -1, "failed to launch command under Xwayland");
			goto xwl_cleanup;
		}
		free_child_env(app_envp);
	}

	pthread_mutex_lock(&slot_mu);
	s->pid = app_pid;
	pthread_mutex_unlock(&slot_mu);

#ifdef HAVE_X11
	if(xdpy != NULL){
		int xfd = ConnectionNumber(xdpy);

		while(!__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE)){
			struct pollfd pfds[4];
			int idx_x = -1, idx_stop = -1, idx_st = -1, idx_err = -1;
			int nfds = 0, pr;

			idx_x = nfds;
			pfds[nfds].fd = xfd;
			pfds[nfds].events = POLLIN;
			pfds[nfds++].revents = 0;
			if(stop_fd >= 0){
				idx_stop = nfds;
				pfds[nfds].fd = stop_fd;
				pfds[nfds].events = POLLIN;
				pfds[nfds++].revents = 0;
			}
			if(app_st_fd >= 0){
				idx_st = nfds;
				pfds[nfds].fd = app_st_fd;
				pfds[nfds].events = POLLIN;
				pfds[nfds++].revents = 0;
			}
			if(app_err_fd >= 0){
				idx_err = nfds;
				pfds[nfds].fd = app_err_fd;
				pfds[nfds].events = POLLIN;
				pfds[nfds++].revents = 0;
			}

			pr = poll(pfds, (nfds_t)nfds, 100);
			if(pr < 0 && errno != EINTR)
				break;
			if(idx_stop >= 0 && (pfds[idx_stop].revents & (POLLIN | POLLHUP)))
				break;

			if(idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP))){
				slot_drain_err_fd(s, app_err_fd);
				if(pfds[idx_err].revents & POLLHUP){
					close(app_err_fd);
					app_err_fd = -1;
				}
			}

			if(idx_st >= 0 && (pfds[idx_st].revents & (POLLIN | POLLHUP))){
				int status = 0;
				ssize_t rn = read(app_st_fd, &status, sizeof status);
				if(app_err_fd >= 0){
					slot_drain_err_fd(s, app_err_fd);
					close(app_err_fd);
					app_err_fd = -1;
				}
				close(app_st_fd);
				app_st_fd = -1;
				app_pid = -1;

				if(rn == (ssize_t)sizeof status && !ever_mapped){
					int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
					if(code != 0){
						char msg[128];
						snprintf(msg, sizeof msg, "command exited with status %d", code);
						slot_finish(s, -1, msg);
						break;
					}
					app_exited_ok = 1;
					clock_gettime(CLOCK_MONOTONIC, &app_exit_ts);
				}else if(ever_mapped && nmanaged == 0){
					slot_finish(s, 1, NULL);
					break;
				}
			}

			if(app_exited_ok && !ever_mapped && elapsed_ms(&app_exit_ts) >= 500){
				int has_err;
				pthread_mutex_lock(&slot_mu);
				has_err = (s->errlen > 0);
				pthread_mutex_unlock(&slot_mu);
				slot_finish(s, has_err ? -1 : 1, NULL);
				break;
			}

			if(pfds[idx_x].revents & (POLLHUP | POLLERR)){
				x_alive = 0;
				break;
			}
			if(pfds[idx_x].revents & POLLIN){
				char peek;
				ssize_t pk = recv(xfd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
				if(pk == 0 || (pk < 0 && errno != EAGAIN && errno != EWOULDBLOCK)){
					x_alive = 0;
					break;
				}
			}
			if(waitpid(xwl_pid, NULL, WNOHANG) == xwl_pid){
				xwl_pid = -1;
				x_alive = 0;
				break;
			}

			while(XPending(xdpy) > 0){
				XEvent ev;
				XNextEvent(xdpy, &ev);

				switch(ev.type){
				case MapRequest: {
					Window w = ev.xmaprequest.window;
					XWindowAttributes wa;
					int transient = 0, found = 0, i;

					if(!XGetWindowAttributes(xdpy, w, &wa) || wa.override_redirect)
						break;
					ever_mapped = 1;
					transient = xwl_is_transient(xdpy, w);
					XSetWindowBorderWidth(xdpy, w, 0);
					if(!transient){
						XMoveResizeWindow(xdpy, w, 0, 0,
							(unsigned int)root_w, (unsigned int)root_h);
						xwl_send_configure(xdpy, w, 0, 0, root_w, root_h);
					}else{
						int dw = wa.width > 0 ? wa.width : root_w / 2;
						int dh = wa.height > 0 ? wa.height : root_h / 2;
						int dx, dy;
						if(dw > root_w) dw = root_w;
						if(dh > root_h) dh = root_h;
						dx = (root_w - dw) / 2;
						dy = (root_h - dh) / 2;
						XMoveResizeWindow(xdpy, w, dx, dy,
							(unsigned int)dw, (unsigned int)dh);
						xwl_send_configure(xdpy, w, dx, dy, dw, dh);
					}
					for(i = 0; i < nmanaged; i++)
						if(managed[i] == w) found = 1;
					if(!found && nmanaged < (int)(sizeof managed / sizeof managed[0]))
						managed[nmanaged++] = w;
					XMapRaised(xdpy, w);
					XSetInputFocus(xdpy, w, RevertToPointerRoot, CurrentTime);
					break;
				}

				case ConfigureRequest: {
					XConfigureRequestEvent *cr = &ev.xconfigurerequest;
					if(!xwl_is_transient(xdpy, cr->window)){
						XMoveResizeWindow(xdpy, cr->window, 0, 0,
							(unsigned int)root_w, (unsigned int)root_h);
						xwl_send_configure(xdpy, cr->window, 0, 0, root_w, root_h);
					}else{
						XWindowChanges wc;
						wc.x = cr->x;
						wc.y = cr->y;
						wc.width = cr->width > root_w ? root_w : cr->width;
						wc.height = cr->height > root_h ? root_h : cr->height;
						wc.border_width = 0;
						wc.sibling = cr->above;
						wc.stack_mode = cr->detail;
						XConfigureWindow(xdpy, cr->window,
							cr->value_mask & ~(unsigned int)CWBorderWidth, &wc);
					}
					break;
				}

				case ConfigureNotify:
					if(ev.xconfigure.window == xroot){
						int nw = ev.xconfigure.width;
						int nh = ev.xconfigure.height;
						if(nw > 0 && nh > 0 && (nw != root_w || nh != root_h)){
							int i;
							root_w = nw;
							root_h = nh;
							for(i = 0; i < nmanaged; i++){
								if(!xwl_is_transient(xdpy, managed[i])){
									XMoveResizeWindow(xdpy, managed[i], 0, 0,
										(unsigned int)root_w, (unsigned int)root_h);
									xwl_send_configure(xdpy, managed[i], 0, 0, root_w, root_h);
								}
							}
						}
					}
					break;

				case DestroyNotify:
				case UnmapNotify: {
					Window w = (ev.type == DestroyNotify)
						? ev.xdestroywindow.window
						: ev.xunmap.window;
					int i;
					for(i = 0; i < nmanaged; i++){
						if(managed[i] == w){
							memmove(managed + i, managed + i + 1,
								(size_t)(nmanaged - 1 - i) * sizeof(Window));
							nmanaged--;
							break;
						}
					}
					if(nmanaged > 0)
						XSetInputFocus(xdpy, managed[nmanaged - 1],
							RevertToPointerRoot, CurrentTime);
					break;
				}
				}
			}
			XFlush(xdpy);

			if(ever_mapped && nmanaged == 0 && app_pid <= 0){
				slot_finish(s, 1, NULL);
				break;
			}
		}

		if(x_alive && xdpy != NULL){
			if(!s->xwl_killproc && nmanaged > 0){
				int i;
				for(i = 0; i < nmanaged; i++)
					xwl_send_wm_delete(xdpy, atom_wm_proto, atom_wm_del, managed[i]);
				XFlush(xdpy);
				usleep(100000);
			}
			XCloseDisplay(xdpy);
			xdpy = NULL;
		}
	}
#endif

xwl_cleanup:
#ifdef HAVE_X11
	xwl_io_armed = 0;
#endif
	if(app_st_fd >= 0)
		close(app_st_fd);
	if(app_err_fd >= 0){
		slot_drain_err_fd(s, app_err_fd);
		close(app_err_fd);
	}
	reap_pid(app_pid, 1, 1);
	reap_pid(xwl_pid, 1, 0);
	slot_unref(s);
	return NULL;
}

static void
start_xwayland_for_slot(WlSlot *s)
{
	if(s == NULL || __atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE) || s->xwl_active)
		return;
	if(pipe(s->xwl_stop_pipe) < 0){
		s->xwl_stop_pipe[0] = s->xwl_stop_pipe[1] = -1;
		return;
	}
	set_nonblock_cloexec(s->xwl_stop_pipe[0]);
	set_nonblock_cloexec(s->xwl_stop_pipe[1]);

	s->xwl_active = 1;
	s->xwl_tried = 1;
	slot_ref(s);
	if(spawn_masked_thread(xwl_slot_thread, s) != 0){
		s->xwl_active = 0;
		slot_unref(s);
	}
}

/* ---------- Native Wayland child monitoring (on wl_server_thread) ---------- */

static void
unwatch_slot_srv(WlSlot *s)
{
	if(s->wl_status_src != NULL){
		wl_event_source_remove(s->wl_status_src);
		s->wl_status_src = NULL;
	}
	if(s->wl_err_src != NULL){
		wl_event_source_remove(s->wl_err_src);
		s->wl_err_src = NULL;
	}
	if(s->wl_grace_timer != NULL){
		wl_event_source_remove(s->wl_grace_timer);
		s->wl_grace_timer = NULL;
	}
	if(s->wl_status_fd >= 0){
		close(s->wl_status_fd);
		s->wl_status_fd = -1;
	}
	if(s->wl_err_fd >= 0){
		close(s->wl_err_fd);
		s->wl_err_fd = -1;
	}
}

static int
slot_grace_timer_cb(void *data)
{
	WlSlot *s = (WlSlot*)data;
	int has_err;

	if(s->wl_grace_timer != NULL){
		wl_event_source_remove(s->wl_grace_timer);
		s->wl_grace_timer = NULL;
	}
	if(__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE) || s->surface != NULL)
		return 0;
	pthread_mutex_lock(&slot_mu);
	has_err = (s->errlen > 0);
	pthread_mutex_unlock(&slot_mu);
	slot_finish(s, has_err ? -1 : 1, NULL);
	return 0;
}

static int
slot_err_cb(int fd, uint32_t mask, void *data)
{
	WlSlot *s = (WlSlot*)data;

	slot_drain_err_fd(s, fd);
	if(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)){
		if(s->wl_err_src != NULL){
			wl_event_source_remove(s->wl_err_src);
			s->wl_err_src = NULL;
		}
		if(s->wl_err_fd >= 0){
			close(s->wl_err_fd);
			s->wl_err_fd = -1;
		}
	}
	return 0;
}

static int
slot_status_cb(int fd, uint32_t mask, void *data)
{
	WlSlot *s = (WlSlot*)data;
	int status = 0;
	ssize_t rn;
	int code;

	(void)mask;
	rn = read(fd, &status, sizeof status);
	if(s->wl_err_fd >= 0)
		slot_drain_err_fd(s, s->wl_err_fd);
	unwatch_slot_srv(s);

	if(__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE))
		return 0;

	code = (rn == (ssize_t)sizeof status && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;

	if(s->surface != NULL){
		/* Native Wayland client exited after mapping a window */
		int has_err;
		pthread_mutex_lock(&slot_mu);
		has_err = (s->errlen > 0);
		pthread_mutex_unlock(&slot_mu);
		slot_finish(s, (code != 0 || has_err) ? -1 : 1, NULL);
		return 0;
	}

	if(!s->xwl_tried && code != 0 && code != 126 && code != 127){
		if(wl_debug)
			fprintf(stderr, "foreign-wl: '%s' exited (%d) without Wayland surface; falling back to Xwayland\n",
				s->cmd ? s->cmd : "", code);
		pthread_mutex_lock(&slot_mu);
		s->errlen = 0;
		s->errbuf[0] = '\0';
		s->pid = 0;
		pthread_mutex_unlock(&slot_mu);
		start_xwayland_for_slot(s);
		return 0;
	}

	if(code != 0){
		char msg[128];
		snprintf(msg, sizeof msg, "command exited with status %d", code);
		slot_finish(s, -1, msg);
		return 0;
	}

	/* Exited 0 with no surface yet (may have forked): wait 2s before closing */
	s->wl_grace_timer = wl_event_loop_add_timer(wl_loop, slot_grace_timer_cb, s);
	if(s->wl_grace_timer != NULL)
		wl_event_source_timer_update(s->wl_grace_timer, 2000);
	else
		slot_finish(s, 1, NULL);
	return 0;
}

/* ---------- XKB keymap setup ---------- */

static int
init_xkb(char *err, int errsz)
{
	char *mapstr;
	size_t len;
	int fd;

	xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if(xkb_ctx == NULL){
		snprintf(err, (size_t)errsz, "xkb_context_new failed");
		return -1;
	}
	xkb_map = xkb_keymap_new_from_names(xkb_ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if(xkb_map == NULL){
		snprintf(err, (size_t)errsz, "xkb_keymap_new_from_names failed");
		return -1;
	}
	xkb_st = xkb_state_new(xkb_map);
	if(xkb_st == NULL){
		snprintf(err, (size_t)errsz, "xkb_state_new failed");
		return -1;
	}
	mapstr = xkb_keymap_get_as_string(xkb_map, XKB_KEYMAP_FORMAT_TEXT_V1);
	if(mapstr == NULL){
		snprintf(err, (size_t)errsz, "xkb_keymap_get_as_string failed");
		return -1;
	}
	len = strlen(mapstr) + 1;
	fd = memfd_create("acme-xkb-keymap", MFD_CLOEXEC);
	if(fd < 0){
		free(mapstr);
		snprintf(err, (size_t)errsz, "memfd_create failed");
		return -1;
	}
	if(write(fd, mapstr, len) != (ssize_t)len){
		close(fd);
		free(mapstr);
		snprintf(err, (size_t)errsz, "write keymap failed");
		return -1;
	}
	lseek(fd, 0, SEEK_SET);
	free(mapstr);
	xkb_keymap_fd = fd;
	xkb_keymap_size = (uint32_t)len;
	return 0;
}

/* ---------- Seat resource helpers ---------- */

static void
seat_res_destroy(struct wl_resource *res)
{
	WlSeatRes **list = (WlSeatRes**)wl_resource_get_user_data(res);
	WlSeatRes **pp;

	if(list == NULL)
		return;
	for(pp = list; *pp != NULL; pp = &(*pp)->next){
		if((*pp)->res == res){
			WlSeatRes *rm = *pp;
			*pp = rm->next;
			free(rm);
			break;
		}
	}
}

static void
send_configure_surface(WlSurface *surf)
{
	struct wl_array states;
	uint32_t *st;
	int w, h;

	if(surf == NULL || surf->xdg_surface == NULL || surf->xdg_toplevel == NULL)
		return;
	w = (surf->slot != NULL && surf->slot->w > 0) ? surf->slot->w : 640;
	h = (surf->slot != NULL && surf->slot->h > 0) ? surf->slot->h : 480;

	wl_array_init(&states);
	if(surf->slot != NULL && surf->slot == focused_slot){
		st = wl_array_add(&states, sizeof *st);
		if(st) *st = XDG_TOPLEVEL_STATE_ACTIVATED;
	}
	st = wl_array_add(&states, sizeof *st);
	if(st) *st = XDG_TOPLEVEL_STATE_TILED_LEFT;
	st = wl_array_add(&states, sizeof *st);
	if(st) *st = XDG_TOPLEVEL_STATE_TILED_RIGHT;
	st = wl_array_add(&states, sizeof *st);
	if(st) *st = XDG_TOPLEVEL_STATE_TILED_TOP;
	st = wl_array_add(&states, sizeof *st);
	if(st) *st = XDG_TOPLEVEL_STATE_TILED_BOTTOM;

	xdg_toplevel_send_configure(surf->xdg_toplevel, w, h, &states);
	wl_array_release(&states);
	xdg_surface_send_configure(surf->xdg_surface, wl_display_next_serial(wl_dpy));
	surf->configured = 1;
}

static void
send_modifiers_to_client(struct wl_client *client)
{
	uint32_t dep, lat, lck, grp, serial;
	WlSeatRes *kr;

	if(client == NULL || xkb_st == NULL)
		return;
	dep = xkb_state_serialize_mods(xkb_st, XKB_STATE_MODS_DEPRESSED);
	lat = xkb_state_serialize_mods(xkb_st, XKB_STATE_MODS_LATCHED);
	lck = xkb_state_serialize_mods(xkb_st, XKB_STATE_MODS_LOCKED);
	grp = xkb_state_serialize_layout(xkb_st, XKB_STATE_LAYOUT_EFFECTIVE);
	serial = wl_display_next_serial(wl_dpy);

	for(kr = wl_keyboards; kr != NULL; kr = kr->next){
		if(kr->client == client)
			wl_keyboard_send_modifiers(kr->res, serial, dep, lat, lck, grp);
	}
}

static void
send_kbd_leave(WlSlot *slot)
{
	struct wl_client *client;
	uint32_t serial;
	WlSeatRes *kr;

	if(slot == NULL || slot->surface == NULL)
		return;
	client = wl_resource_get_client(slot->surface->res);
	serial = wl_display_next_serial(wl_dpy);
	for(kr = wl_keyboards; kr != NULL; kr = kr->next){
		if(kr->client == client)
			wl_keyboard_send_leave(kr->res, serial, slot->surface->res);
	}
}

static void
send_kbd_enter(WlSlot *slot)
{
	struct wl_client *client;
	struct wl_array keys;
	uint32_t serial;
	WlSeatRes *kr;

	if(slot == NULL || slot->surface == NULL)
		return;
	client = wl_resource_get_client(slot->surface->res);
	serial = wl_display_next_serial(wl_dpy);
	wl_array_init(&keys);
	for(kr = wl_keyboards; kr != NULL; kr = kr->next){
		if(kr->client == client)
			wl_keyboard_send_enter(kr->res, serial, slot->surface->res, &keys);
	}
	wl_array_release(&keys);
	send_modifiers_to_client(client);
}

static void
send_ptr_leave_res(WlSeatRes *pr)
{
	if(pr == NULL || pr->entered_surf == NULL)
		return;
	wl_pointer_send_leave(pr->res, wl_display_next_serial(wl_dpy), pr->entered_surf);
	pr->entered_surf = NULL;
	if(wl_resource_get_version(pr->res) >= WL_POINTER_FRAME_SINCE_VERSION)
		wl_pointer_send_frame(pr->res);
}

static void
send_ptr_leave(WlSlot *slot)
{
	struct wl_client *client;
	WlSeatRes *pr;

	if(slot == NULL || slot->surface == NULL)
		return;
	client = wl_resource_get_client(slot->surface->res);
	for(pr = wl_pointers; pr != NULL; pr = pr->next){
		if(pr->client == client && pr->entered_surf == slot->surface->res)
			send_ptr_leave_res(pr);
	}
}

static void
ensure_ptr_enter_res(WlSeatRes *pr, struct wl_resource *surf_res, int x, int y)
{
	if(pr->entered_surf == surf_res)
		return;
	if(pr->entered_surf != NULL)
		send_ptr_leave_res(pr);
	wl_pointer_send_enter(pr->res, wl_display_next_serial(wl_dpy), surf_res,
		wl_fixed_from_int(x), wl_fixed_from_int(y));
	pr->entered_surf = surf_res;
	if(wl_resource_get_version(pr->res) >= WL_POINTER_FRAME_SINCE_VERSION)
		wl_pointer_send_frame(pr->res);
}

static void
set_focus_slot_srv(WlSlot *slot)
{
	WlSlot *old = focused_slot;

	if(old == slot)
		return;
	if(old != NULL){
		send_kbd_leave(old);
		for(int i = 0; i < n_held_keys; i++){
			if(xkb_st != NULL)
				xkb_state_update_key(xkb_st, held_keys[i] + 8, XKB_KEY_UP);
		}
		n_held_keys = 0;
		focused_slot = NULL;
		if(old->surface != NULL)
			send_configure_surface(old->surface);
	}
	focused_slot = slot;
	if(slot != NULL && slot->visible && slot->surface != NULL){
		send_configure_surface(slot->surface);
		send_kbd_enter(slot);
		sdl3_set_key_intercept(wl_key_intercept);
	}else{
		focused_slot = NULL;
		sdl3_set_key_intercept(NULL);
	}
}

/* ---------- 60Hz frame callback timer ---------- */

static int
frame_timer_cb(void *data)
{
	WlSurface *s;
	uint32_t t = now_ms();

	(void)data;
	wl_timer_armed = 0;
	for(s = wl_surfaces; s != NULL; s = s->next){
		WlFrameCb *cb = s->frame_cbs;
		s->frame_cbs = NULL;
		while(cb != NULL){
			WlFrameCb *next = cb->next;
			if(cb->res != NULL){
				wl_callback_send_done(cb->res, t);
				wl_resource_set_user_data(cb->res, NULL);
				wl_resource_destroy(cb->res);
			}
			free(cb);
			cb = next;
		}
	}
	return 0;
}

static void
arm_frame_timer(void)
{
	if(!wl_timer_armed && wl_frame_timer != NULL){
		wl_event_source_timer_update(wl_frame_timer, 16);
		wl_timer_armed = 1;
	}
}

/* ---------- wl_region ---------- */

static void region_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }
static void region_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c; (void)r; (void)x; (void)y; (void)w; (void)h; }
static void region_subtract(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c; (void)r; (void)x; (void)y; (void)w; (void)h; }

static const struct wl_region_interface region_impl = {
	region_destroy,
	region_add,
	region_subtract
};

/* ---------- wl_surface ---------- */

static WlSlot*
match_slot_for_client(struct wl_client *client)
{
	pid_t cpid = 0;
	WlSlot *s, *fallback = NULL;

	wl_client_get_credentials(client, &cpid, NULL, NULL);
	pthread_mutex_lock(&slot_mu);
	for(s = wl_slots; s != NULL; s = s->next){
		if(s->surface != NULL || s->destroying)
			continue;
		if((s->xwl_pid > 0 && is_pid_descendant(cpid, s->xwl_pid))
		|| (s->pid > 0 && is_pid_descendant(cpid, s->pid))){
			pthread_mutex_unlock(&slot_mu);
			return s;
		}
		if(fallback == NULL)
			fallback = s;
	}
	pthread_mutex_unlock(&slot_mu);
	return fallback;
}

static void
add_surface_damage(WlSurface *surf, int64_t x, int64_t y, int64_t w, int64_t h)
{
	int64_t x1, y1;

	if(surf == NULL || w <= 0 || h <= 0)
		return;
	if(x < 0){ w += x; x = 0; }
	if(y < 0){ h += y; y = 0; }
	if(w <= 0 || h <= 0)
		return;
	if(w >= 0x3fffffff || h >= 0x3fffffff){
		surf->dmg_full = 1;
		return;
	}
	x1 = x + w;
	y1 = y + h;
	if(x1 > 0x3fffffff) x1 = 0x3fffffff;
	if(y1 > 0x3fffffff) y1 = 0x3fffffff;
	if((int)x < surf->dmg_x0) surf->dmg_x0 = (int)x;
	if((int)y < surf->dmg_y0) surf->dmg_y0 = (int)y;
	if((int)x1 > surf->dmg_x1) surf->dmg_x1 = (int)x1;
	if((int)y1 > surf->dmg_y1) surf->dmg_y1 = (int)y1;
}

static void
copy_shm_to_slot(WlSlot *slot, struct wl_shm_buffer *shm,
	int dx0, int dy0, int dx1, int dy1, int full)
{
	int w, h, stride, y, need, resized;
	int rx0, ry0, rx1, ry1;
	int minx, miny, maxx, maxy;
	uint32_t fmt;
	const unsigned char *src;

	w = wl_shm_buffer_get_width(shm);
	h = wl_shm_buffer_get_height(shm);
	stride = wl_shm_buffer_get_stride(shm);
	fmt = wl_shm_buffer_get_format(shm);
	if(w <= 0 || h <= 0 || stride < w * 4)
		return;
	if(fmt != WL_SHM_FORMAT_XRGB8888 && fmt != WL_SHM_FORMAT_ARGB8888)
		return;

	need = w * h * 4;
	wl_shm_buffer_begin_access(shm);
	src = (const unsigned char*)wl_shm_buffer_get_data(shm);

	pthread_mutex_lock(&slot->pix_mu);
	resized = (slot->pixels == NULL || slot->pix_w != w || slot->pix_h != h);
	if(need > slot->pix_cap){
		unsigned char *nb = (unsigned char*)realloc(slot->pixels, (size_t)need);
		if(nb == NULL){
			pthread_mutex_unlock(&slot->pix_mu);
			wl_shm_buffer_end_access(shm);
			return;
		}
		slot->pixels = nb;
		slot->pix_cap = need;
	}

	if(resized || full){
		rx0 = 0; ry0 = 0; rx1 = w; ry1 = h;
	}else{
		rx0 = dx0 < 0 ? 0 : dx0;
		ry0 = dy0 < 0 ? 0 : dy0;
		rx1 = dx1 > w ? w : dx1;
		ry1 = dy1 > h ? h : dy1;
		if(rx0 >= rx1 || ry0 >= ry1){
			pthread_mutex_unlock(&slot->pix_mu);
			wl_shm_buffer_end_access(shm);
			return;
		}
	}

	minx = w; miny = h; maxx = 0; maxy = 0;
	for(y = ry0; y < ry1; y++){
		const uint32_t *srow = (const uint32_t*)(src + (size_t)y * stride);
		uint32_t *drow = (uint32_t*)(slot->pixels + (size_t)y * w * 4);
		if(resized){
			for(int x = 0; x < w; x++)
				drow[x] = srow[x] | 0xFF000000u;
		}else{
			int row_hit = 0;
			for(int x = rx0; x < rx1; x++){
				uint32_t px = srow[x] | 0xFF000000u;
				if(drow[x] != px){
					drow[x] = px;
					if(x < minx) minx = x;
					if(x + 1 > maxx) maxx = x + 1;
					row_hit = 1;
				}
			}
			if(row_hit){
				if(y < miny) miny = y;
				if(y + 1 > maxy) maxy = y + 1;
			}
		}
	}

	if(resized){
		slot->pix_w = w;
		slot->pix_h = h;
		slot->dirty_x0 = 0;
		slot->dirty_y0 = 0;
		slot->dirty_x1 = w;
		slot->dirty_y1 = h;
		slot->dirty = 1;
	}else if(minx < maxx && miny < maxy){
		if(!slot->dirty){
			slot->dirty_x0 = minx;
			slot->dirty_y0 = miny;
			slot->dirty_x1 = maxx;
			slot->dirty_y1 = maxy;
			slot->dirty = 1;
		}else{
			if(minx < slot->dirty_x0) slot->dirty_x0 = minx;
			if(miny < slot->dirty_y0) slot->dirty_y0 = miny;
			if(maxx > slot->dirty_x1) slot->dirty_x1 = maxx;
			if(maxy > slot->dirty_y1) slot->dirty_y1 = maxy;
		}
	}else{
		pthread_mutex_unlock(&slot->pix_mu);
		wl_shm_buffer_end_access(shm);
		return;
	}
	pthread_mutex_unlock(&slot->pix_mu);

	wl_shm_buffer_end_access(shm);
	notify_acme();
}

static void
pending_buf_clear(WlSurface *surf)
{
	if(surf->pending_buf != NULL){
		wl_list_remove(&surf->pending_buf_listener.link);
		surf->pending_buf = NULL;
	}
}

static void
pending_buf_destroy_cb(struct wl_listener *listener, void *data)
{
	WlSurface *surf = wl_container_of(listener, surf, pending_buf_listener);
	(void)data;
	wl_list_remove(&surf->pending_buf_listener.link);
	surf->pending_buf = NULL;
	surf->pending_buf_set = 0;
}

static void
frame_cb_destroy_cb(struct wl_resource *res)
{
	WlFrameCb *node = (WlFrameCb*)wl_resource_get_user_data(res);
	if(node != NULL)
		node->res = NULL;
}

static void
surface_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	WlSurface **pp;
	WlFrameCb *cb;
	WlSeatRes *pr;

	if(surf == NULL)
		return;
	pending_buf_clear(surf);
	if(surf->xdg_toplevel != NULL){
		wl_resource_set_user_data(surf->xdg_toplevel, NULL);
		surf->xdg_toplevel = NULL;
	}
	if(surf->xdg_surface != NULL){
		wl_resource_set_user_data(surf->xdg_surface, NULL);
		surf->xdg_surface = NULL;
	}
	for(pr = wl_pointers; pr != NULL; pr = pr->next){
		if(pr->entered_surf == res)
			pr->entered_surf = NULL;
	}
	for(pp = &wl_surfaces; *pp != NULL; pp = &(*pp)->next){
		if(*pp == surf){
			*pp = surf->next;
			break;
		}
	}
	if(surf->slot != NULL){
		if(focused_slot == surf->slot){
			focused_slot = NULL;
			sdl3_set_key_intercept(NULL);
		}
		if(hovered_slot == surf->slot)
			hovered_slot = NULL;
		if(surf->slot->surface == surf)
			surf->slot->surface = NULL;
	}
	cb = surf->frame_cbs;
	while(cb != NULL){
		WlFrameCb *next = cb->next;
		if(cb->res != NULL)
			wl_resource_set_user_data(cb->res, NULL);
		free(cb);
		cb = next;
	}
	free(surf);
}

static void surface_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static void
surface_attach(struct wl_client *c, struct wl_resource *r,
	struct wl_resource *buffer, int32_t x, int32_t y)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c; (void)x; (void)y;
	if(surf == NULL)
		return;
	pending_buf_clear(surf);
	surf->pending_buf = buffer;
	surf->pending_buf_set = 1;
	if(buffer != NULL){
		surf->pending_buf_listener.notify = pending_buf_destroy_cb;
		wl_resource_add_destroy_listener(buffer, &surf->pending_buf_listener);
	}
}

static void
surface_damage(struct wl_client *c, struct wl_resource *r,
	int32_t x, int32_t y, int32_t w, int32_t h)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	int sc = (surf != NULL && surf->scale > 0) ? surf->scale : 1;
	(void)c;
	add_surface_damage(surf, (int64_t)x * sc, (int64_t)y * sc,
		(int64_t)w * sc, (int64_t)h * sc);
}

static void
surface_frame(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	struct wl_resource *cbres;
	WlFrameCb *node;

	cbres = wl_resource_create(c, &wl_callback_interface, 1, id);
	if(cbres == NULL){
		wl_client_post_no_memory(c);
		return;
	}
	if(surf == NULL)
		return;
	node = (WlFrameCb*)calloc(1, sizeof *node);
	if(node == NULL){
		wl_resource_destroy(cbres);
		return;
	}
	node->res = cbres;
	node->next = surf->frame_cbs;
	surf->frame_cbs = node;
	wl_resource_set_implementation(cbres, NULL, node, frame_cb_destroy_cb);
}

static void surface_set_opaque(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg)
{ (void)c; (void)r; (void)reg; }
static void surface_set_input(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg)
{ (void)c; (void)r; (void)reg; }

static void
surface_commit(struct wl_client *c, struct wl_resource *r)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	int dx0, dy0, dx1, dy1, full;
	(void)c;

	if(surf == NULL)
		return;
	if(surf->xdg_toplevel != NULL && !surf->configured)
		send_configure_surface(surf);

	dx0 = surf->dmg_x0; dy0 = surf->dmg_y0;
	dx1 = surf->dmg_x1; dy1 = surf->dmg_y1;
	full = surf->dmg_full;
	surf->dmg_x0 = 0x7fffffff;
	surf->dmg_y0 = 0x7fffffff;
	surf->dmg_x1 = 0;
	surf->dmg_y1 = 0;
	surf->dmg_full = 0;

	if(surf->pending_buf_set){
		struct wl_resource *buf = surf->pending_buf;
		pending_buf_clear(surf);
		surf->pending_buf_set = 0;
		if(buf != NULL){
			struct wl_shm_buffer *shm = wl_shm_buffer_get(buf);
			if(shm != NULL && surf->slot != NULL)
				copy_shm_to_slot(surf->slot, shm, dx0, dy0, dx1, dy1, full);
			wl_buffer_send_release(buf);
		}
	}

	if(surf->frame_cbs != NULL)
		arm_frame_timer();
}

static void surface_set_transform(struct wl_client *c, struct wl_resource *r, int32_t t)
{ (void)c; (void)r; (void)t; }

static void
surface_set_scale(struct wl_client *c, struct wl_resource *r, int32_t s)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	if(surf != NULL && s > 0)
		surf->scale = s;
}

static void
surface_damage_buffer(struct wl_client *c, struct wl_resource *r,
	int32_t x, int32_t y, int32_t w, int32_t h)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	add_surface_damage(surf, x, y, w, h);
}

static const struct wl_surface_interface surface_impl = {
	surface_destroy,
	surface_attach,
	surface_damage,
	surface_frame,
	surface_set_opaque,
	surface_set_input,
	surface_commit,
	surface_set_transform,
	surface_set_scale,
	surface_damage_buffer
};

/* ---------- wl_compositor ---------- */

static void
compositor_create_surface(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	WlSurface *surf;
	struct wl_resource *sres;

	surf = (WlSurface*)calloc(1, sizeof *surf);
	if(surf == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	sres = wl_resource_create(client, &wl_surface_interface,
		wl_resource_get_version(res), id);
	if(sres == NULL){
		free(surf);
		wl_client_post_no_memory(client);
		return;
	}
	surf->res = sres;
	surf->scale = 1;
	surf->dmg_x0 = 0x7fffffff;
	surf->dmg_y0 = 0x7fffffff;
	surf->dmg_full = 1;
	surf->next = wl_surfaces;
	wl_surfaces = surf;
	wl_resource_set_implementation(sres, &surface_impl, surf, surface_destroy_cb);
}

static void
compositor_create_region(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	struct wl_resource *rres = wl_resource_create(client, &wl_region_interface,
		wl_resource_get_version(res), id);
	if(rres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(rres, &region_impl, NULL, NULL);
}

static const struct wl_compositor_interface compositor_impl = {
	compositor_create_surface,
	compositor_create_region
};

static void
bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res;
	(void)data;
	if(version > 4)
		version = 4;
	res = wl_resource_create(client, &wl_compositor_interface, version, id);
	if(res != NULL)
		wl_resource_set_implementation(res, &compositor_impl, NULL, NULL);
}

/* ---------- xdg-shell (v2) ---------- */

static void pos_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c;(void)r;(void)w;(void)h; }
static void pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static void pos_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a) { (void)c;(void)r;(void)a; }
static void pos_set_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g) { (void)c;(void)r;(void)g; }
static void pos_set_constraint(struct wl_client *c, struct wl_resource *r, uint32_t ca) { (void)c;(void)r;(void)ca; }
static void pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) { (void)c;(void)r;(void)x;(void)y; }

static const struct xdg_positioner_interface positioner_impl = {
	pos_destroy,
	pos_set_size,
	pos_set_anchor_rect,
	pos_set_anchor,
	pos_set_gravity,
	pos_set_constraint,
	pos_set_offset
};

static void popup_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void popup_grab(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) { (void)c;(void)r;(void)s;(void)ser; }

static const struct xdg_popup_interface popup_impl = {
	popup_destroy,
	popup_grab
};

static void
toplevel_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	if(surf != NULL && surf->xdg_toplevel == res)
		surf->xdg_toplevel = NULL;
}

static void tl_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void tl_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) { (void)c;(void)r;(void)p; }
static void tl_set_title(struct wl_client *c, struct wl_resource *r, const char *t) { (void)c;(void)r;(void)t; }
static void tl_set_app_id(struct wl_client *c, struct wl_resource *r, const char *a) { (void)c;(void)r;(void)a; }
static void tl_show_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, int32_t x, int32_t y) { (void)c;(void)r;(void)s;(void)ser;(void)x;(void)y; }
static void tl_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) { (void)c;(void)r;(void)s;(void)ser; }
static void tl_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, uint32_t e) { (void)c;(void)r;(void)s;(void)ser;(void)e; }
static void tl_set_max(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c;(void)r;(void)w;(void)h; }
static void tl_set_min(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c;(void)r;(void)w;(void)h; }
static void tl_set_maximized(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void tl_unset_maximized(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void tl_set_fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) { (void)c;(void)r;(void)o; }
static void tl_unset_fullscreen(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void tl_set_minimized(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }

static const struct xdg_toplevel_interface toplevel_impl = {
	tl_destroy,
	tl_set_parent,
	tl_set_title,
	tl_set_app_id,
	tl_show_menu,
	tl_move,
	tl_resize,
	tl_set_max,
	tl_set_min,
	tl_set_maximized,
	tl_unset_maximized,
	tl_set_fullscreen,
	tl_unset_fullscreen,
	tl_set_minimized
};

static void
xdg_surface_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	if(surf != NULL && surf->xdg_surface == res)
		surf->xdg_surface = NULL;
}

static void xdgs_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static void
xdgs_get_toplevel(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	struct wl_resource *tres;

	tres = wl_resource_create(client, &xdg_toplevel_interface,
		wl_resource_get_version(res), id);
	if(tres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(tres, &toplevel_impl, surf, toplevel_destroy_cb);
	if(surf != NULL){
		surf->xdg_toplevel = tres;
		if(surf->slot == NULL){
			WlSlot *slot = match_slot_for_client(client);
			if(slot != NULL){
				slot->surface = surf;
				surf->slot = slot;
				if(slot->wl_grace_timer != NULL){
					wl_event_source_remove(slot->wl_grace_timer);
					slot->wl_grace_timer = NULL;
				}
				if(wl_debug)
					fprintf(stderr, "foreign-wl: bound client to slot pid=%d xwl=%d (%dx%d)\n",
						(int)slot->pid, (int)slot->xwl_pid, slot->w, slot->h);
			}
		}
	}
}

static void
xdgs_get_popup(struct wl_client *client, struct wl_resource *res, uint32_t id,
	struct wl_resource *parent, struct wl_resource *positioner)
{
	struct wl_resource *pres;
	(void)parent; (void)positioner;
	pres = wl_resource_create(client, &xdg_popup_interface,
		wl_resource_get_version(res), id);
	if(pres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(pres, &popup_impl, NULL, NULL);
	xdg_popup_send_popup_done(pres);
}

static void xdgs_set_geom(struct wl_client *c, struct wl_resource *r,
	int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c; (void)r; (void)x; (void)y; (void)w; (void)h; }

static void xdgs_ack_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{ (void)c; (void)r; (void)serial; }

static const struct xdg_surface_interface xdg_surface_impl = {
	xdgs_destroy,
	xdgs_get_toplevel,
	xdgs_get_popup,
	xdgs_set_geom,
	xdgs_ack_configure
};

static void wm_base_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static void
wm_base_create_positioner(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	struct wl_resource *pres = wl_resource_create(client, &xdg_positioner_interface,
		wl_resource_get_version(res), id);
	if(pres != NULL)
		wl_resource_set_implementation(pres, &positioner_impl, NULL, NULL);
}

static void
wm_base_get_xdg_surface(struct wl_client *client, struct wl_resource *res,
	uint32_t id, struct wl_resource *surface_res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(surface_res);
	struct wl_resource *xres;

	xres = wl_resource_create(client, &xdg_surface_interface,
		wl_resource_get_version(res), id);
	if(xres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	if(surf != NULL)
		surf->xdg_surface = xres;
	wl_resource_set_implementation(xres, &xdg_surface_impl, surf, xdg_surface_destroy_cb);
}

static void wm_base_pong(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{ (void)c; (void)r; (void)serial; }

static const struct xdg_wm_base_interface wm_base_impl = {
	wm_base_destroy,
	wm_base_create_positioner,
	wm_base_get_xdg_surface,
	wm_base_pong
};

static void
bind_wm_base(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res;
	(void)data;
	if(version > 2)
		version = 2;
	res = wl_resource_create(client, &xdg_wm_base_interface, version, id);
	if(res != NULL)
		wl_resource_set_implementation(res, &wm_base_impl, NULL, NULL);
}

/* ---------- wl_output (v2) ---------- */

static void
bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res;
	(void)data;
	if(version > 2)
		version = 2;
	res = wl_resource_create(client, &wl_output_interface, version, id);
	if(res == NULL)
		return;
	wl_output_send_geometry(res, 0, 0, 340, 190, WL_OUTPUT_SUBPIXEL_UNKNOWN,
		"acme", "embed", WL_OUTPUT_TRANSFORM_NORMAL);
	wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
		1920, 1080, 60000);
	if(version >= WL_OUTPUT_SCALE_SINCE_VERSION)
		wl_output_send_scale(res, 1);
	if(version >= WL_OUTPUT_DONE_SINCE_VERSION)
		wl_output_send_done(res);
}

/* ---------- wl_seat / wl_pointer / wl_keyboard ---------- */

static void ptr_set_cursor(struct wl_client *c, struct wl_resource *r,
	uint32_t ser, struct wl_resource *s, int32_t hx, int32_t hy)
{ (void)c; (void)r; (void)ser; (void)s; (void)hx; (void)hy; }
static void ptr_release(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static const struct wl_pointer_interface pointer_impl = {
	ptr_set_cursor,
	ptr_release
};

static void kbd_release(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static const struct wl_keyboard_interface keyboard_impl = {
	kbd_release
};

static void
seat_get_pointer(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	struct wl_resource *pres;
	WlSeatRes *node;

	pres = wl_resource_create(client, &wl_pointer_interface,
		wl_resource_get_version(res), id);
	if(pres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	node = (WlSeatRes*)calloc(1, sizeof *node);
	node->client = client;
	node->res = pres;
	node->next = wl_pointers;
	wl_pointers = node;
	wl_resource_set_implementation(pres, &pointer_impl, &wl_pointers, seat_res_destroy);

	if(hovered_slot != NULL && hovered_slot->visible && hovered_slot->surface != NULL
	&& wl_resource_get_client(hovered_slot->surface->res) == client){
		ensure_ptr_enter_res(node, hovered_slot->surface->res,
			hovered_slot->has_last_xy ? hovered_slot->last_x : 0,
			hovered_slot->has_last_xy ? hovered_slot->last_y : 0);
	}
}

static void
seat_get_keyboard(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	struct wl_resource *kres;
	WlSeatRes *node;

	kres = wl_resource_create(client, &wl_keyboard_interface,
		wl_resource_get_version(res), id);
	if(kres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	node = (WlSeatRes*)calloc(1, sizeof *node);
	node->client = client;
	node->res = kres;
	node->next = wl_keyboards;
	wl_keyboards = node;
	wl_resource_set_implementation(kres, &keyboard_impl, &wl_keyboards, seat_res_destroy);

	if(xkb_keymap_fd >= 0)
		wl_keyboard_send_keymap(kres, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
			xkb_keymap_fd, xkb_keymap_size);
	if(wl_resource_get_version(kres) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
		wl_keyboard_send_repeat_info(kres, 25, 400);
}

static void seat_get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id)
{ (void)c; (void)r; (void)id; }
static void seat_release(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static const struct wl_seat_interface seat_impl = {
	seat_get_pointer,
	seat_get_keyboard,
	seat_get_touch,
	seat_release
};

static void
bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res;
	(void)data;
	if(version > ACME_WL_SEAT_VER)
		version = ACME_WL_SEAT_VER;
	res = wl_resource_create(client, &wl_seat_interface, version, id);
	if(res == NULL)
		return;
	wl_resource_set_implementation(res, &seat_impl, NULL, NULL);
	wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
	if(version >= WL_SEAT_NAME_SINCE_VERSION)
		wl_seat_send_name(res, "seat0");
}

/* ---------- Server command dispatch ---------- */

static void
handle_key_srv(int scancode, int pressed)
{
	uint32_t evdev, t, serial;
	struct wl_client *client;
	WlSeatRes *kr;
	int i;

	if(pressed < 0){
		t = now_ms();
		client = (focused_slot && focused_slot->surface)
			? wl_resource_get_client(focused_slot->surface->res) : NULL;
		for(i = 0; i < n_held_keys; i++){
			evdev = held_keys[i];
			if(xkb_st != NULL)
				xkb_state_update_key(xkb_st, evdev + 8, XKB_KEY_UP);
			if(client != NULL){
				serial = wl_display_next_serial(wl_dpy);
				for(kr = wl_keyboards; kr != NULL; kr = kr->next)
					if(kr->client == client)
						wl_keyboard_send_key(kr->res, serial, t, evdev,
							WL_KEYBOARD_KEY_STATE_RELEASED);
			}
		}
		n_held_keys = 0;
		if(client != NULL)
			send_modifiers_to_client(client);
		return;
	}

	evdev = sdl_scancode_to_evdev(scancode);
	if(evdev == 0)
		return;

	if(pressed){
		int found = 0;
		for(i = 0; i < n_held_keys; i++)
			if(held_keys[i] == evdev) found = 1;
		if(!found && n_held_keys < (int)(sizeof held_keys / sizeof held_keys[0]))
			held_keys[n_held_keys++] = evdev;
	}else{
		for(i = 0; i < n_held_keys; i++){
			if(held_keys[i] == evdev){
				held_keys[i] = held_keys[--n_held_keys];
				break;
			}
		}
	}

	if(xkb_st != NULL)
		xkb_state_update_key(xkb_st, evdev + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);

	if(focused_slot == NULL || focused_slot->surface == NULL)
		return;
	client = wl_resource_get_client(focused_slot->surface->res);
	t = now_ms();
	serial = wl_display_next_serial(wl_dpy);
	for(kr = wl_keyboards; kr != NULL; kr = kr->next){
		if(kr->client == client)
			wl_keyboard_send_key(kr->res, serial, t, evdev,
				pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
	}
	send_modifiers_to_client(client);
}

static void
handle_pointer_srv(WlSlot *slot, int x, int y, int buttons, int wheel)
{
	struct wl_client *client;
	WlSeatRes *pr;
	uint32_t t;
	int changed, b, moved;
	static const uint32_t p9_to_btn[3] = { BTN_LEFT, BTN_MIDDLE, BTN_RIGHT };
	static const int p9_bits[3] = { 1, 2, 4 };

	if(slot == NULL || wheel == -999){
		if(hovered_slot != NULL){
			send_ptr_leave(hovered_slot);
			hovered_slot = NULL;
		}
		return;
	}
	if(!slot->visible || slot->surface == NULL)
		return;

	if(hovered_slot != slot){
		if(hovered_slot != NULL)
			send_ptr_leave(hovered_slot);
		hovered_slot = slot;
		slot->has_last_xy = 0;
	}

	moved = (!slot->has_last_xy || slot->last_x != x || slot->last_y != y);
	changed = slot->last_buttons ^ (buttons & 7);
	client = wl_resource_get_client(slot->surface->res);
	t = now_ms();

	for(pr = wl_pointers; pr != NULL; pr = pr->next){
		uint32_t ver;
		int just_entered;

		if(pr->client != client)
			continue;
		ver = wl_resource_get_version(pr->res);
		just_entered = (pr->entered_surf != slot->surface->res);
		if(just_entered)
			ensure_ptr_enter_res(pr, slot->surface->res, x, y);

		if(moved && !just_entered){
			wl_pointer_send_motion(pr->res, t,
				wl_fixed_from_int(x), wl_fixed_from_int(y));
			if(ver >= WL_POINTER_FRAME_SINCE_VERSION)
				wl_pointer_send_frame(pr->res);
		}

		if(changed != 0){
			for(b = 0; b < 3; b++){
				if(changed & p9_bits[b]){
					uint32_t state = (buttons & p9_bits[b])
						? WL_POINTER_BUTTON_STATE_PRESSED
						: WL_POINTER_BUTTON_STATE_RELEASED;
					wl_pointer_send_button(pr->res, wl_display_next_serial(wl_dpy),
						t, p9_to_btn[b], state);
				}
			}
			if(ver >= WL_POINTER_FRAME_SINCE_VERSION)
				wl_pointer_send_frame(pr->res);
		}

		if(wheel != 0){
			int32_t step = (wheel > 0) ? -1 : 1;
			wl_fixed_t val = wl_fixed_from_double(step * 15.0);

			if(ver >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
				wl_pointer_send_axis_source(pr->res, WL_POINTER_AXIS_SOURCE_WHEEL);
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
			if(ver >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
				wl_pointer_send_axis_value120(pr->res,
					WL_POINTER_AXIS_VERTICAL_SCROLL, step * 120);
			else
#endif
			if(ver >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION)
				wl_pointer_send_axis_discrete(pr->res,
					WL_POINTER_AXIS_VERTICAL_SCROLL, step);
			wl_pointer_send_axis(pr->res, t, WL_POINTER_AXIS_VERTICAL_SCROLL, val);
			if(ver >= WL_POINTER_FRAME_SINCE_VERSION)
				wl_pointer_send_frame(pr->res);
		}
	}

	slot->last_x = x;
	slot->last_y = y;
	slot->has_last_xy = 1;
	slot->last_buttons = buttons & 7;
}

static void
destroy_slot_srv(WlSlot *slot, int killproc)
{
	WlSlot **pp;
	pid_t pid = 0;
	int is_xwl;

	if(slot == NULL)
		return;

	unwatch_slot_srv(slot);

	pthread_mutex_lock(&slot_mu);
	for(pp = &wl_slots; *pp != NULL; pp = &(*pp)->next){
		if(*pp == slot){
			*pp = slot->next;
			break;
		}
	}
	is_xwl = slot->xwl_active;
	slot->xwl_killproc = killproc;
	if(!is_xwl)
		pid = slot->pid;
	pthread_mutex_unlock(&slot_mu);

	if(focused_slot == slot)
		set_focus_slot_srv(NULL);
	if(hovered_slot == slot){
		send_ptr_leave(slot);
		hovered_slot = NULL;
	}
	if(slot->surface != NULL){
		if(!is_xwl && slot->surface->xdg_toplevel != NULL)
			xdg_toplevel_send_close(slot->surface->xdg_toplevel);
		slot->surface->slot = NULL;
		slot->surface = NULL;
	}

	if(is_xwl){
		if(slot->xwl_stop_pipe[1] >= 0){
			char q = 'q';
			ssize_t r = write(slot->xwl_stop_pipe[1], &q, 1);
			(void)r;
		}
	}else if(pid > 0 && killproc){
		kill(-pid, SIGTERM);
	}

	/* Drop the primary ref held by Acme */
	slot_unref(slot);
}

static int
cmd_pipe_cb(int fd, uint32_t mask, void *data)
{
	char drain[64];
	WlCmd *list, *cmd;

	(void)mask; (void)data;
	while(read(fd, drain, sizeof drain) > 0)
		;

	pthread_mutex_lock(&cmd_mu);
	list = cmd_head;
	cmd_head = cmd_tail = NULL;
	pthread_mutex_unlock(&cmd_mu);

	while(list != NULL){
		int dead;
		cmd = list;
		list = cmd->next;

		dead = (cmd->slot != NULL && __atomic_load_n(&cmd->slot->destroying, __ATOMIC_ACQUIRE));

		switch(cmd->type){
		case CMD_RESIZE:
			if(cmd->slot != NULL && !dead){
				cmd->slot->w = cmd->a;
				cmd->slot->h = cmd->b;
				cmd->slot->visible = cmd->c;
				if(!cmd->c && focused_slot == cmd->slot)
					set_focus_slot_srv(NULL);
				if(cmd->slot->surface != NULL && cmd->a > 0 && cmd->b > 0)
					send_configure_surface(cmd->slot->surface);
			}
			break;
		case CMD_VISIBLE:
			if(cmd->slot != NULL && !dead){
				cmd->slot->visible = cmd->a;
				if(!cmd->a && focused_slot == cmd->slot)
					set_focus_slot_srv(NULL);
				if(!cmd->a && hovered_slot == cmd->slot){
					send_ptr_leave(cmd->slot);
					hovered_slot = NULL;
				}
			}
			break;
		case CMD_FOCUS:
			if(!dead)
				set_focus_slot_srv(cmd->slot);
			break;
		case CMD_UNFOCUS:
			set_focus_slot_srv(NULL);
			break;
		case CMD_POINTER:
			if(!dead)
				handle_pointer_srv(cmd->slot, cmd->a, cmd->b, cmd->c, cmd->d);
			break;
		case CMD_KEY:
			handle_key_srv(cmd->a, cmd->b);
			break;
		case CMD_DESTROY:
			destroy_slot_srv(cmd->slot, cmd->a);
			break;
		case CMD_WATCH_SLOT:
			if(cmd->slot != NULL && !dead){
				if(cmd->slot->wl_err_fd >= 0)
					cmd->slot->wl_err_src = wl_event_loop_add_fd(wl_loop,
						cmd->slot->wl_err_fd, WL_EVENT_READABLE, slot_err_cb, cmd->slot);
				if(cmd->slot->wl_status_fd >= 0)
					cmd->slot->wl_status_src = wl_event_loop_add_fd(wl_loop,
						cmd->slot->wl_status_fd, WL_EVENT_READABLE, slot_status_cb, cmd->slot);
			}
			break;
		}
		if(cmd->slot != NULL)
			slot_unref(cmd->slot);
		free(cmd);
	}
	return 0;
}

static void*
wl_server_thread(void *arg)
{
	(void)arg;
	for(;;){
		wl_display_flush_clients(wl_dpy);
		if(wl_event_loop_dispatch(wl_loop, -1) < 0 && errno != EINTR)
			break;
	}
	return NULL;
}

/* ---------- ForeignBackend interface ---------- */

static int
wl_init(unsigned long long x11win, void *wldpy, void *wlsurf,
	double scalex, double scaley, char *err, int errsz)
{
	(void)x11win; (void)wldpy; (void)wlsurf; (void)scalex; (void)scaley;
	if(wl_started)
		return 0;

	wl_debug = getenv("ACME_DEBUG_FOREIGN") != NULL;
#ifdef HAVE_X11
	XInitThreads();
	XSetErrorHandler(xwl_x11_err);
	XSetIOErrorHandler(xwl_x11_io_err);
#endif
	if(init_xkb(err, errsz) < 0)
		return -1;

	if(pipe(cmd_pipe) < 0 || pipe(notify_pipe) < 0){
		snprintf(err, (size_t)errsz, "pipe failed");
		return -1;
	}
	set_nonblock_cloexec(cmd_pipe[0]);
	set_nonblock_cloexec(cmd_pipe[1]);
	fcntl(notify_pipe[0], F_SETFD, FD_CLOEXEC);
	set_nonblock_cloexec(notify_pipe[1]);

	wl_dpy = wl_display_create();
	if(wl_dpy == NULL){
		snprintf(err, (size_t)errsz, "wl_display_create failed");
		return -1;
	}
	snprintf(wl_sock_name, sizeof wl_sock_name, "acme-embed-%d", (int)getpid());
	if(wl_display_add_socket(wl_dpy, wl_sock_name) < 0){
		const char *auto_name = wl_display_add_socket_auto(wl_dpy);
		if(auto_name == NULL){
			wl_display_destroy(wl_dpy);
			wl_dpy = NULL;
			snprintf(err, (size_t)errsz, "wl_display_add_socket failed (is XDG_RUNTIME_DIR set?)");
			return -1;
		}
		snprintf(wl_sock_name, sizeof wl_sock_name, "%s", auto_name);
	}

	wl_display_init_shm(wl_dpy);
	wl_global_create(wl_dpy, &wl_compositor_interface, 4, NULL, bind_compositor);
	wl_global_create(wl_dpy, &xdg_wm_base_interface, 2, NULL, bind_wm_base);
	wl_global_create(wl_dpy, &wl_output_interface, 2, NULL, bind_output);
	wl_global_create(wl_dpy, &wl_seat_interface, ACME_WL_SEAT_VER, NULL, bind_seat);

	wl_loop = wl_display_get_event_loop(wl_dpy);
	wl_event_loop_add_fd(wl_loop, cmd_pipe[0], WL_EVENT_READABLE, cmd_pipe_cb, NULL);
	wl_frame_timer = wl_event_loop_add_timer(wl_loop, frame_timer_cb, NULL);

	wl_started = 1;
	if(wl_debug)
		fprintf(stderr, "foreign-wl: listening on WAYLAND_DISPLAY=%s\n", wl_sock_name);

	spawn_masked_thread(wl_server_thread, NULL);
	return 0;
}

static void*
wl_spawn(const char *cmd, const char *dir, int x, int y, int w, int h,
	int *outpid, char *err, int errsz)
{
	WlSlot *s;
	pid_t pid = -1;
	int st_fd = -1, er_fd = -1;
	int force_x11 = 0;
	char wlenv[96];
	char **envp;

	(void)x; (void)y;
	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	if(strncmp(cmd, "-x11", 4) == 0 && (cmd[4] == ' ' || cmd[4] == '\t')){
		force_x11 = 1;
		cmd += 4;
		while(*cmd == ' ' || *cmd == '\t')
			cmd++;
	}
	if(*cmd == '\0'){
		snprintf(err, (size_t)errsz, "empty command");
		return NULL;
	}

	s = (WlSlot*)calloc(1, sizeof *s);
	if(s == NULL){
		snprintf(err, (size_t)errsz, "out of memory");
		return NULL;
	}
	s->refs = 1;
	s->wl_status_fd = -1;
	s->wl_err_fd = -1;
	s->xwl_stop_pipe[0] = -1;
	s->xwl_stop_pipe[1] = -1;
	pthread_mutex_init(&s->pix_mu, NULL);
	s->w = w > 0 ? w : 640;
	s->h = h > 0 ? h : 480;
	s->visible = 1;
	s->cmd = strdup(cmd);
	s->dir = (dir != NULL && dir[0] != '\0') ? strdup(dir) : NULL;

	pthread_mutex_lock(&slot_mu);
	s->next = wl_slots;
	wl_slots = s;
	pthread_mutex_unlock(&slot_mu);

	if(force_x11){
		start_xwayland_for_slot(s);
		if(outpid != NULL)
			*outpid = 0;
		return s;
	}

	snprintf(wlenv, sizeof wlenv, "WAYLAND_DISPLAY=%s", wl_sock_name);
	{
		const char *set_kv[] = {
			wlenv,
			"GDK_BACKEND=wayland",
			"QT_QPA_PLATFORM=wayland",
			"SDL_VIDEODRIVER=wayland",
			"SDL_VIDEO_DRIVER=wayland",
			"LIBGL_ALWAYS_SOFTWARE=1",
			NULL
		};
		const char *unset_k[] = { "WAYLAND_SOCKET", "DISPLAY", NULL };
		envp = build_child_env(set_kv, unset_k);
	}
	if(envp == NULL || spawn_monitored_sh(cmd, dir, envp, &pid, &st_fd, &er_fd) < 0){
		free_child_env(envp);
		__atomic_store_n(&s->destroying, 1, __ATOMIC_RELEASE);
		post_cmd(CMD_DESTROY, s, 0, 0, 0, 0);
		snprintf(err, (size_t)errsz, "fork failed");
		return NULL;
	}
	free_child_env(envp);

	pthread_mutex_lock(&slot_mu);
	s->pid = pid;
	s->wl_status_fd = st_fd;
	s->wl_err_fd = er_fd;
	pthread_mutex_unlock(&slot_mu);

	post_cmd(CMD_WATCH_SLOT, s, 0, 0, 0, 0);

	if(outpid != NULL)
		*outpid = (int)pid;
	return s;
}

static void*
wl_adopt(unsigned long winid, int x, int y, int w, int h, char *err, int errsz)
{
	(void)winid; (void)x; (void)y; (void)w; (void)h;
	snprintf(err, (size_t)errsz, "adopting external windows (-id) is not supported on Wayland");
	return NULL;
}

static void
wl_resize(void *handle, int x, int y, int w, int h, int visible)
{
	(void)x; (void)y;
	post_cmd(CMD_RESIZE, (WlSlot*)handle, w, h, visible, 0);
}

static void
wl_setvisible(void *handle, int visible)
{
	post_cmd(CMD_VISIBLE, (WlSlot*)handle, visible, 0, 0, 0);
}

static void
wl_focus(void *handle)
{
	post_cmd(CMD_FOCUS, (WlSlot*)handle, 0, 0, 0, 0);
}

static void
wl_unfocus(void)
{
	sdl3_set_key_intercept(NULL);
	post_cmd(CMD_UNFOCUS, NULL, 0, 0, 0, 0);
}

static void
wl_destroy(void *handle, int killproc)
{
	WlSlot *s = (WlSlot*)handle;
	if(s == NULL)
		return;
	__atomic_store_n(&s->destroying, 1, __ATOMIC_RELEASE);
	post_cmd(CMD_DESTROY, s, killproc, 0, 0, 0);
}

static void
wl_pointer(void *handle, int x, int y, int buttons, int wheel, int leave)
{
	if(leave)
		post_cmd(CMD_POINTER, NULL, 0, 0, 0, -999);
	else
		post_cmd(CMD_POINTER, (WlSlot*)handle, x, y, buttons, wheel);
}

static int
wl_copyframe(void *handle, unsigned char **buf, int *cap,
	int *fw, int *fh, int *dx, int *dy, int *dw, int *dh, int force_full)
{
	WlSlot *s = (WlSlot*)handle;
	int x0, y0, x1, y1, rw, rh, need, y;

	if(s == NULL || __atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE))
		return 0;
	pthread_mutex_lock(&s->pix_mu);
	if((!s->dirty && !force_full) || s->pixels == NULL || s->pix_w <= 0 || s->pix_h <= 0){
		pthread_mutex_unlock(&s->pix_mu);
		return 0;
	}
	if(force_full){
		x0 = 0; y0 = 0; x1 = s->pix_w; y1 = s->pix_h;
	}else{
		x0 = s->dirty_x0 < 0 ? 0 : s->dirty_x0;
		y0 = s->dirty_y0 < 0 ? 0 : s->dirty_y0;
		x1 = s->dirty_x1 > s->pix_w ? s->pix_w : s->dirty_x1;
		y1 = s->dirty_y1 > s->pix_h ? s->pix_h : s->dirty_y1;
	}
	rw = x1 - x0;
	rh = y1 - y0;
	if(rw <= 0 || rh <= 0){
		s->dirty = 0;
		pthread_mutex_unlock(&s->pix_mu);
		return 0;
	}
	need = rw * rh * 4;
	if(need > *cap){
		unsigned char *nb = (unsigned char*)realloc(*buf, (size_t)need);
		if(nb == NULL){
			pthread_mutex_unlock(&s->pix_mu);
			return 0;
		}
		*buf = nb;
		*cap = need;
	}
	for(y = 0; y < rh; y++){
		memcpy(*buf + (size_t)y * rw * 4,
			s->pixels + ((size_t)(y0 + y) * s->pix_w + (size_t)x0) * 4,
			(size_t)rw * 4);
	}
	*fw = s->pix_w;
	*fh = s->pix_h;
	*dx = x0;
	*dy = y0;
	*dw = rw;
	*dh = rh;
	s->dirty = 0;
	pthread_mutex_unlock(&s->pix_mu);
	return 1;
}

static int
wl_notifyfd(void)
{
	return notify_pipe[0];
}

static int
wl_pollstatus(void *handle, char *err, int errsz)
{
	WlSlot *s = (WlSlot*)handle;
	int st;

	if(s == NULL)
		return 0;
	pthread_mutex_lock(&slot_mu);
	st = s->exit_state;
	if(st != 0 && err != NULL && errsz > 0){
		size_t n = s->errlen;
		while(n > 0 && (s->errbuf[n - 1] == '\n' || s->errbuf[n - 1] == '\r'))
			n--;
		if(n >= (size_t)errsz)
			n = (size_t)errsz - 1;
		memcpy(err, s->errbuf, n);
		err[n] = '\0';
	}
	pthread_mutex_unlock(&slot_mu);
	return st;
}

ForeignBackend foreign_wayland_backend = {
	"wayland",
	wl_init,
	wl_spawn,
	wl_adopt,
	wl_resize,
	wl_setvisible,
	wl_focus,
	wl_unfocus,
	NULL,
	wl_destroy,
	wl_pointer,
	wl_copyframe,
	wl_notifyfd,
	wl_pollstatus
};

#else /* !HAVE_WAYLAND */

static int
nowl_init(unsigned long long a, void *b, void *c, double d, double e, char *err, int errsz)
{
	(void)a; (void)b; (void)c; (void)d; (void)e;
	snprintf(err, (size_t)errsz, "built without Wayland embedding support");
	return -1;
}

ForeignBackend foreign_wayland_backend = {
	"wayland", nowl_init, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	NULL, NULL, NULL, NULL
};

#endif
