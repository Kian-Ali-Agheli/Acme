#define _GNU_SOURCE
#include "foreign-backend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_WAYLAND

#include <wayland-server.h>
#include "xdg-shell-protocol.h"
#include "appmenu-protocol.h"
#include "gtk-shell-protocol.h"
#include "primary-selection-unstable-v1-protocol.h"
#include "cursor-shape-v1-protocol.h"
#include "foreign-menu.h"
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
#include <sys/prctl.h>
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
typedef struct WlRegionOp WlRegionOp;
typedef struct WlRegion WlRegion;

struct WlFrameCb
{
	struct wl_resource	*res;
	WlFrameCb		*next;
};

struct WlRegionOp
{
	int32_t			x, y, w, h;
	int			add;	/* 1 = add, 0 = subtract */
};

struct WlRegion
{
	WlRegionOp		*ops;
	int			nops, cap;
};

struct WlSurface
{
	struct wl_resource	*res;
	struct wl_resource	*xdg_surface;
	struct wl_resource	*xdg_toplevel;
	struct wl_resource	*xdg_popup;
	WlSurface		*popup_parent;
	/* xdg_positioner intent snapshot (popup placement), set at get_popup */
	int32_t			pop_anchor_x, pop_anchor_y, pop_anchor_w, pop_anchor_h;
	uint32_t		pop_anchor, pop_gravity;
	int32_t			pop_off_x, pop_off_y;
	int32_t			pop_w, pop_h;
	int			is_popup;	/* xdg_popup role (vs toplevel base) */
	int32_t			pop_cfg_x, pop_cfg_y;	/* configured popup pos,
						 * PARENT-WINDOW-GEOMETRY-relative
						 * (xdg-shell rule) */
	/* last buffer-space origin of this surface's tree in its slot image
	 * (kept in sync by slot_layer_origin; pointer path shares it) */
	int32_t			stk_x, stk_y;
	int			n_cached_cbs;	/* bound check for cached_frame_cbs */
	struct wl_resource	*pending_buf;
	struct wl_listener	pending_buf_listener;
	int			pending_buf_set;
	int			configured;
	int			mapped;
	int			scale;
	int			dmg_x0, dmg_y0, dmg_x1, dmg_y1;
	int			dmg_full;
	struct wl_resource	*appmenu_res;
	char			*appmenu_service;
	char			*appmenu_path;
	struct wl_resource	*gtk_surf_res;
	char			*gtk_bus_name;
	char			*gtk_menubar_path;
	char			*gtk_appmenu_path;
	char			*gtk_win_path;
	char			*gtk_app_path;
	unsigned char		*pixels;
	int			pix_w, pix_h, pix_cap;
	int			pix_has_alpha;	/* 1 = ARGB8888 (premul), 0 = XRGB8888 */
	/* xdg_surface.set_window_geometry (double-buffered, surface-local) */
	int			geom_set;
	int32_t			geom_x, geom_y, geom_w, geom_h;
	int			fullscreen;	/* xdg_toplevel FULLSCREEN state */
	int			pending_geom_set;
	int32_t			pending_geom_x, pending_geom_y, pending_geom_w, pending_geom_h;
	WlFrameCb		*frame_cbs;
	WlFrameCb		*pending_frame_cbs;
	WlSurface		*tl_parent;
	char			*title;
	char			*app_id;
	/* double-buffered wl_surface.set_input_region */
	int			input_region_set;	/* 0 = infinite (default), 1 = use input_ops */
	WlRegionOp		*input_ops;
	int			ninput_ops;
	int			pending_input_dirty;
	int			pending_input_set;
	WlRegionOp		*pending_input_ops;
	int			pending_ninput_ops;
	/* wl_subsurface hierarchy & state */
	struct wl_resource	*subsurface_res;
	WlSurface		*sub_parent;
	WlSurface		*sub_below;	/* bottom-to-top list linked via sub_next */
	WlSurface		*sub_above;	/* bottom-to-top list linked via sub_next */
	WlSurface		*sub_next;
	int			sub_in_above;
	int32_t			sub_x, sub_y;
	int32_t			pending_sub_x, pending_sub_y;
	int			pending_sub_pos;
	WlSurface		*pending_sub_sibling;
	int			pending_sub_place;	/* 0=none, 1=above, -1=below */
	int			sub_sync;		/* 1=sync (default), 0=desync */
	int			has_cached_state;
	int			cached_buf_set;
	struct wl_resource	*cached_buf;
	struct wl_listener	cached_buf_listener;
	int			cached_dmg_x0, cached_dmg_y0, cached_dmg_x1, cached_dmg_y1;
	int			cached_dmg_full;
	WlFrameCb		*cached_frame_cbs;
	int			cached_input_set;
	int			cached_input_dirty;	/* pending input-state differs from applied */
	WlRegionOp		*cached_input_ops;
	int			n_cached_input_ops;
	WlSlot			*slot;
	WlSurface		*next;
};

struct WlSlot
{
	int			refs;
	pid_t			pid;
	pid_t			pgid;
	pid_t			xwl_pid;
#ifdef HAVE_X11
	Window			win;	/* Xwayland fallback: top mapped window */
	Window			menu_win;
	Window			menu_leader;
	char			*last_menu_sig;
#endif
	pthread_mutex_t		prim_mu;
	pthread_cond_t		prim_cond;
	int			prim_req_id;
	int			prim_done_id;
	char			*prim_buf;
	size_t			prim_len;
	/* Native Wayland primary selection source */
	struct wl_resource	*prim_source;
	char			prim_mime[64];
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
	WlSurface		*surfaces[8];
	int			nsurfaces;
	WlSurface		*grab_surf;	/* popup holding the pointer grab, or NULL */
	int			cursor_shape;	/* wp_cursor_shape_device_v1_shape */
	int			cursor_is_shape;	/* 1 = shape overrides set_cursor */
	ForeignMenu		*menu;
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
	int			auto_adopted;	/* 1 = created on demand for spawned toplevel */
	int			paint_due;	/* coalesced-repaint marker */
	int			ever_mapped;	/* 1 = some toplevel has bound to this slot */
	char			*title;		/* initial name for Acme tag */
	WlSlot			*pending_next;
	WlSlot			*next;
};

struct WlSeatRes
{
	struct wl_client	*client;
	struct wl_resource	*res;
	struct wl_resource	*entered_surf;
	uint32_t		enter_serial;	/* exact serial of the enter above
						 * (set_shape validates THIS) */
	struct wl_resource	*focus_res;	/* surface resource in focus */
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
	CMD_WATCH_SLOT,
	CMD_SET_CLIPBOARD,
	CMD_PASTE,
	CMD_GET_PRIMARY,
	CMD_PASTE_TEXT,
	CMD_SHUTDOWN
};

struct WlCmd
{
	int	type;
	WlSlot	*slot;
	int	a, b, c, d;
	char	*text;
	size_t	len;
	WlCmd	*next;
};

static WlSurface*
slot_top_surface(WlSlot *s)
{
	return (s != NULL && s->nsurfaces > 0) ? s->surfaces[s->nsurfaces - 1] : NULL;
}

static struct wl_display	*wl_dpy;
static struct wl_event_loop	*wl_loop;
static struct wl_event_source	*wl_frame_timer;
static int			wl_timer_armed;
volatile const char	*wl_now_in;	/* diagnostic breadcrumb: set by WL_ENTER */
static unsigned long long wl_now_in_ms;
/* Written on the loop thread, read on the watchdog: relaxed atomics
 * so neither tearing nor optimizer staleness lurks here. */
static uint32_t wl_last_done_send_ms;	/* last frame-done outbound */
static uint32_t wl_last_input_ms;	/* last inbound ptr/key forward */

static inline uint32_t
atomic_get_u32(uint32_t *p)
{
	return __atomic_load_n(p, __ATOMIC_RELAXED);
}

static inline void
atomic_set_u32(uint32_t *p, uint32_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELAXED);
}
#define WL_ENTER(name)	do{ wl_now_in = (name); }while(0)
#define WL_LEAVE()	do{ wl_now_in = NULL; }while(0)

static void wl_teardown_display(void);

static unsigned long long	wl_stat_commits, wl_stat_composites, wl_stat_shmcopies,
				wl_stat_axis, wl_stat_ptrs, wl_cached_cbs_retired,
				wl_cached_cbs_peak, wl_cached_cbs_peak_decay,
				wl_stat_paintdefers;
static char			wl_sock_name[64];
static int			wl_started;
static int			wl_debug;
static int			wl_running = 1;	/* __atomic_* cross-thread */
static int			wl_shutting_down;

static int			cmd_pipe[2] = { -1, -1 };
static int			notify_pipe[2] = { -1, -1 };
static pthread_mutex_t		cmd_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t		slot_mu = PTHREAD_MUTEX_INITIALIZER;
static WlCmd			*cmd_head, *cmd_tail;

static WlSlot			*wl_slots;
static WlSlot			*pending_head, *pending_tail;
static WlSurface		*wl_surfaces;
static WlSeatRes		*wl_pointers;
static WlSeatRes		*wl_keyboards;
static WlSlot			*focused_slot;
static WlSlot			*hovered_slot;

#define ACME_CLIP_MAX (4 * 1024 * 1024)

typedef struct WlDataSource WlDataSource;
typedef struct WlDataDev WlDataDev;
typedef struct WlClipReader WlClipReader;
typedef struct WlClipWriter WlClipWriter;

struct WlDataSource
{
	struct wl_resource	*res;
	struct wl_client	*client;
	char			*best_mime;	/* preferred text MIME offered */
	int			best_prio;	/* 3=utf8, 2=UTF8_STRING, 1=text/plain */
};

struct WlDataDev
{
	struct wl_client	*client;
	struct wl_resource	*res;
	struct wl_resource	*cur_offer;
	WlDataDev		*next;
};

struct WlClipReader
{
	int			fd;
	struct wl_event_source	*src;
	char			*buf;
	size_t			len, cap;
};

struct WlClipWriter
{
	int			fd;
	struct wl_event_source	*src;
	char			*buf;
	size_t			off, len;
};

static WlDataDev		*wl_data_devices;
static WlDataSource		*wl_sel_source;		/* client-owned selection, if any */

static pthread_mutex_t		clip_mu = PTHREAD_MUTEX_INITIALIZER;
static char			*clip_buf;		/* latest UTF-8 clipboard text */
static size_t			clip_len;
static int			clip_from_wl_dirty;	/* 1 = Wayland updated, Acme should pull */
static char			*clip_pending_from_acme;
static size_t			clip_pending_len;
static int			clip_pending_valid;
static uint64_t			clip_gen;

static void
wake_xwl_slots_for_clip(void)
{
	WlSlot *s;
	char c = 'c';

	pthread_mutex_lock(&slot_mu);
	for(s = wl_slots; s != NULL; s = s->next){
		if(!s->destroying && s->xwl_active && s->xwl_stop_pipe[1] >= 0){
			ssize_t r = write(s->xwl_stop_pipe[1], &c, 1);
			(void)r;
		}
	}
	pthread_mutex_unlock(&slot_mu);
}

static char			*clip_saved_buf;
static size_t			clip_saved_len;
static int			clip_saved_valid;
static struct wl_event_source	*clip_restore_timer;

/* Cancel a pending temporary-paste restore; safe from any thread
 * (the restore timer itself simply no-ops when nothing is saved) */
static void
cancel_clip_restore(void)
{
	pthread_mutex_lock(&clip_mu);
	if(clip_saved_valid){
		free(clip_saved_buf);
		clip_saved_buf = NULL;
		clip_saved_len = 0;
		clip_saved_valid = 0;
	}
	pthread_mutex_unlock(&clip_mu);
}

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

static void send_configure_surface(WlSurface *surf);
static void send_kbd_leave(WlSlot *slot);
static void send_kbd_enter(WlSlot *slot);
static void send_ptr_leave_surf(WlSlot *slot, WlSurface *surf);
static void send_selection_to_client(struct wl_client *client);
void sdl3_host_cursor_shape(int shape);	/* devdraw: apply on the host */
struct WlSeatRes;
static void shape_devs_pointer_gone(struct WlSeatRes *pr);
static void slot_complete_primary(WlSlot *s, const char *data, size_t len);
static void slot_finish(WlSlot *s, int state, const char *fallback_err);
static int slot_grace_timer_cb(void *data);
static int pgrp_is_alive(pid_t pgid);
static WlSurface *surface_root(WlSurface *surf);
static void composite_slot(WlSlot *slot, WlSurface *root);
static WlSurface *pick_pointer_surface(WlSurface *root, int x, int y,
	int *out_lx, int *out_ly);
static int surface_needs_composite(WlSurface *root);
static void publish_surface_to_slot(WlSlot *slot, WlSurface *surf,
	int x0, int y0, int x1, int y1, int full);

/*
 * Pop surf off its slot's surface stack.  Shared by wl_surface destroy,
 * xdg_toplevel destroy, xdg_popup destroy, and attach(NULL) commit, so all
 * four unmap paths restore focus/pointer state identically.
 */
static void
slot_detach_surface(WlSurface *surf)
{
	WlSlot *sl;
	int idx = -1, was_top = 0, i;

	if(surf == NULL || surf->slot == NULL)
		return;
	sl = surf->slot;
	for(i = 0; i < sl->nsurfaces; i++){
		if(sl->surfaces[i] == surf){
			idx = i;
			break;
		}
	}
	was_top = (idx >= 0 && idx == sl->nsurfaces - 1);
	if(wl_debug)
		fprintf(stderr, "foreign-wl: detach surf=%p idx=%d/%d was_top=%d\n",
			(void*)surf, idx, sl->nsurfaces, was_top);

	if(idx == 0 && sl->menu != NULL)
		foreign_menu_clear(sl->menu);
	if(was_top){
		if(hovered_slot == sl)
			send_ptr_leave_surf(sl, surf);
		if(focused_slot == sl)
			send_kbd_leave(sl);
	}
	if(idx >= 0){
		memmove(&sl->surfaces[idx], &sl->surfaces[idx + 1],
			(size_t)(sl->nsurfaces - 1 - idx) * sizeof(WlSurface*));
		sl->nsurfaces--;
	}
	surf->slot = NULL;
	surf->mapped = 0;
	if(sl->grab_surf == surf)
		sl->grab_surf = NULL;

	if(sl->nsurfaces > 0 && was_top){
		WlSurface *ntop = slot_top_surface(sl);
		/* Always run the full compositor: publish_surface_to_slot
		 * would stamp the raw top buffer over the slot image with no
		 * geometry crop or layering; composite_slot also repaints any
		 * still-stacked popup beneath/above correctly. */
		composite_slot(sl, ntop);
		send_configure_surface(ntop);
		if(focused_slot == sl)
			send_kbd_enter(sl);
	}else if(sl->nsurfaces == 0){
		if(focused_slot == sl){
			focused_slot = NULL;
			sdl3_set_key_intercept(NULL);
		}
		if(hovered_slot == sl)
			hovered_slot = NULL;
		if(!sl->xwl_active && sl->ever_mapped
		&& !__atomic_load_n(&sl->destroying, __ATOMIC_ACQUIRE)){
			if(sl->auto_adopted){
				slot_finish(sl, 1, NULL);
			}else if(sl->wl_status_fd < 0){
				/* Monitored process already exited (forked/resident
				 * app): give a grace window in case it swaps
				 * toplevels (e.g. Profile Manager -> main window),
				 * then close.  A LIVE launcher (wl_status_fd >= 0)
				 * keeps the slot open. */
				int grace_ms = pgrp_is_alive(sl->pgid) ? 2000 : 300;
				if(sl->wl_grace_timer == NULL)
					sl->wl_grace_timer = wl_event_loop_add_timer(
						wl_loop, slot_grace_timer_cb, sl);
				if(sl->wl_grace_timer != NULL)
					wl_event_source_timer_update(sl->wl_grace_timer, grace_ms);
				else
					slot_finish(sl, 1, NULL);
			}
		}
	}
}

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

/* Grow the env vector; on realloc failure the OLD capacity stays
 * authoritative (never double-advance), and dup() failures shrink the
 * vector to what actually exists so envp is always a valid NULL-
 * terminated array -- build_child_env()'s contract with every caller
 * and with free_child_env(). */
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
				size_t ncap = cap * 2;
				char **ne = (char**)realloc(envp, ncap * sizeof(char*));

				if(ne == NULL)
					break;	/* cap unchanged; keep old envp */
				envp = ne;
				cap = ncap;
			}
			{
				char *dupe = strdup(e);

				if(dupe == NULL)
					break;
				envp[n++] = dupe;
			}
		}
	}

	for(j = 0; set_kv != NULL && set_kv[j] != NULL; j++){
		if(n + 2 >= cap){
			size_t ncap = cap * 2;
			char **ne = (char**)realloc(envp, ncap * sizeof(char*));

			if(ne == NULL)
				break;
			envp = ne;
			cap = ncap;
		}
		{
			char *dupe = strdup(set_kv[j]);

			if(dupe == NULL)
				break;
			envp[n++] = dupe;
		}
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
static volatile sig_atomic_t mon_got_term;

static void
mon_term_handler(int sig)
{
	(void)sig;
	mon_got_term = 1;
}

static int
spawn_monitored_sh(const char *cmd, const char *dir, char *const envp[],
	pid_t *out_pid, int *out_status_fd, int *out_err_fd)
{
	int st_pipe[2] = { -1, -1 };
	int err_pipe[2] = { -1, -1 };
	pid_t mid, gpid = -1;
	pid_t parent_pid = getpid();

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

		/* Own process group so kill(-mid, ...) covers monitor+sh+app */
		setpgid(0, 0);
		/* Terminate the whole group if acme dies (even via kill -9) */
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		if(getppid() != parent_pid)
			_exit(1);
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

			/* Stay in the monitor's process group: group signals from
			 * the monitor must reach sh and its children */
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
		/* Forward SIGTERM (acme exit / PR_SET_PDEATHSIG) to the group */
		{
			struct sigaction sa;

			memset(&sa, 0, sizeof sa);
			sa.sa_handler = mon_term_handler;
			sigemptyset(&sa.sa_mask);
			sa.sa_flags = 0;	/* no SA_RESTART: waitpid must see EINTR */
			sigaction(SIGTERM, &sa, NULL);
		}
		for(;;){
			if(waitpid(grand, &status, 0) >= 0)
				break;
			if(errno == EINTR){
				if(mon_got_term){
					signal(SIGTERM, SIG_IGN);
					kill(-getpid(), SIGTERM);
					usleep(200000);
					kill(-getpid(), SIGKILL);
					_exit(143);
				}
				continue;
			}
			break;
		}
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
	*out_pid = gpid;		/* the APP pid (status reporting) */
	*out_status_fd = st_pipe[0];
	*out_err_fd = err_pipe[0];
	/* RETURN THE MONITOR (mid): it is the process-group leader created
	 * by setpgid(0,0), so callers derive pgid == return value.  Reading
	 * getpgid(grand) from the parent races fast-exiting commands. */
	return mid;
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
	pthread_mutex_destroy(&s->prim_mu);
	pthread_cond_destroy(&s->prim_cond);
	free(s->prim_buf);
	free(s->pixels);
#ifdef HAVE_X11
	free(s->last_menu_sig);		/* menu registry signature heap */
#endif
	free(s->cmd);
	free(s->dir);
	free(s->title);
	if(s->menu != NULL)
		foreign_menu_destroy(s->menu);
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

/* Like post_cmd but carries a heap text payload (ownership transfers) */
static void
post_cmd_text(int type, WlSlot *slot, char *text, size_t len)
{
	WlCmd *cmd;
	char wake = 'c';

	if(!wl_started){
		free(text);
		return;
	}
	cmd = (WlCmd*)calloc(1, sizeof *cmd);
	if(cmd == NULL){
		free(text);
		return;
	}
	if(slot != NULL)
		slot_ref(slot);
	cmd->type = type;
	cmd->slot = slot;
	cmd->text = text;
	cmd->len = len;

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

/* spawn_monitored_sh gives every slot its own process group, so this
 * still matches even if a child double-forks and reparents to PID 1 */
static int
same_pgrp(pid_t candidate, pid_t ancestor)
{
	pid_t cpg, apg;

	if(candidate <= 0 || ancestor <= 0)
		return 0;
	cpg = getpgid(candidate);
	apg = getpgid(ancestor);
	return (cpg > 0 && cpg == apg);
}

static int
same_pgrp_id(pid_t candidate, pid_t pgid)
{
	pid_t cpg;

	if(candidate <= 0 || pgid <= 0)
		return 0;
	cpg = getpgid(candidate);
	return (cpg > 0 && cpg == pgid);
}

static int
pgrp_is_alive(pid_t pgid)
{
	if(pgid <= 0)
		return 0;
	if(kill(-pgid, 0) == 0)
		return 1;
	return (errno == EPERM);
}

static int
pid_matches_slot(pid_t cpid, const WlSlot *s)
{
	if(cpid <= 0 || s == NULL)
		return 0;
	if(s->xwl_pid > 0 && (is_pid_descendant(cpid, s->xwl_pid) || same_pgrp(cpid, s->xwl_pid)))
		return 1;
	if(s->pid > 0 && (is_pid_descendant(cpid, s->pid) || same_pgrp(cpid, s->pid)))
		return 1;
	if(s->pgid > 0 && same_pgrp_id(cpid, s->pgid))
		return 1;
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

/* Focus an Xwayland window, honoring WM_TAKE_FOCUS for apps
 * (e.g. LibreOffice) that manage their own activation */
static void
xwl_focus_window(Display *dpy, Window w)
{
	Atom wm_proto, take_focus;
	Atom *protos = NULL;
	int n = 0, i, wants_take = 0;

	if(w == 0)
		return;
	XSetInputFocus(dpy, w, RevertToParent, CurrentTime);

	wm_proto = XInternAtom(dpy, "WM_PROTOCOLS", False);
	take_focus = XInternAtom(dpy, "WM_TAKE_FOCUS", False);
	if(XGetWMProtocols(dpy, w, &protos, &n) && protos != NULL){
		for(i = 0; i < n; i++){
			if(protos[i] == take_focus){
				wants_take = 1;
				break;
			}
		}
		XFree(protos);
	}
	if(wants_take){
		XEvent cm;
		memset(&cm, 0, sizeof cm);
		cm.xclient.type = ClientMessage;
		cm.xclient.window = w;
		cm.xclient.message_type = wm_proto;
		cm.xclient.format = 32;
		cm.xclient.data.l[0] = (long)take_focus;
		cm.xclient.data.l[1] = CurrentTime;
		XSendEvent(dpy, w, False, NoEventMask, &cm);
	}
	XFlush(dpy);
}

/* ---------- X11 menu property inspection (Xwayland fallback) ---------- */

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
xwl_inspect_window_menu(Display *dpy, WlSlot *s, const X11MenuAtoms *a, Window w)
{
	Window leader;
	char *ksvc, *kpth;
	char *gbus, *gmb, *gam, *gwin, *gapp;
	char sig[1024];

	if(dpy == NULL || s == NULL || w == 0)
		return;

	leader = x11_get_window_prop(dpy, w, a->client_leader);
	if(wl_debug)
		fprintf(stderr, "foreign-xwl: inspect win=0x%lx leader=0x%lx\n",
			(unsigned long)w, (unsigned long)leader);
	XSelectInput(dpy, w, StructureNotifyMask | PropertyChangeMask);
	if(leader != 0 && leader != w)
		XSelectInput(dpy, leader, PropertyChangeMask);

	s->menu_win = w;
	s->menu_leader = leader;
	if(s->menu == NULL)
		return;

	/* 1. Check KDE/Qt/Electron _KDE_NET_WM_APPMENU_* properties */
	ksvc = x11_get_str_prop_with_leader(dpy, w, leader, a->kde_service);
	kpth = x11_get_str_prop_with_leader(dpy, w, leader, a->kde_path);
	if(ksvc != NULL && ksvc[0] != '\0' && kpth != NULL && kpth[0] == '/'){
		snprintf(sig, sizeof sig, "dbus:%s:%s", ksvc, kpth);
		if(s->last_menu_sig == NULL || strcmp(s->last_menu_sig, sig) != 0){
			free(s->last_menu_sig);
			s->last_menu_sig = strdup(sig);
			foreign_menu_set_dbusmenu(s->menu, ksvc, kpth);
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
		if(s->last_menu_sig == NULL || strcmp(s->last_menu_sig, sig) != 0){
			free(s->last_menu_sig);
			s->last_menu_sig = strdup(sig);
			foreign_menu_set_gtk(s->menu, gbus, gmb, gam, gwin, gapp);
			/* Still register the XIDs so the registrar can take over
			 * if the GTK menu tree turns out to be empty */
			foreign_menu_set_x11_window(s->menu,
				(unsigned int)w, (unsigned int)leader);
		}
		free(gbus); free(gmb); free(gam); free(gwin); free(gapp);
		return;
	}
	free(gbus); free(gmb); free(gam); free(gwin); free(gapp);

	/* 3. Register XID with com.canonical.AppMenu.Registrar (Firefox, LibreOffice, etc.) */
	snprintf(sig, sizeof sig, "xid:0x%lx:0x%lx", (unsigned long)w, (unsigned long)leader);
	if(s->last_menu_sig == NULL || strcmp(s->last_menu_sig, sig) != 0){
		free(s->last_menu_sig);
		s->last_menu_sig = strdup(sig);
		foreign_menu_set_x11_window(s->menu,
			(unsigned int)w, (unsigned int)leader);
	}
}

/* ---------- X11 CLIPBOARD bridge for rootful Xwayland ---------- */

typedef struct XwlClip XwlClip;
struct XwlClip
{
	Window		win;
	Atom		clipboard;
	Atom		targets;
	Atom		timestamp;
	Atom		utf8;
	Atom		text_utf8;
	Atom		text_plain;
	Atom		text;
	Atom		prop;
	Atom		incr;
	char		*buf;
	size_t		len;
	uint64_t	seen_gen;
	int		owns;
	int		fetching;
	int		tried_string;
	Window		ignored_owner;
	int		incr_active;
	char		*incr_buf;
	size_t		incr_len, incr_cap;
	Atom		prim_prop;
	int		prim_fetching;
	int		prim_tried_string;
	int		prim_incr_active;
	char		*prim_incr_buf;
	size_t		prim_incr_len, prim_incr_cap;
};

static void
xwl_clip_init(Display *dpy, Window root, XwlClip *xc)
{
	memset(xc, 0, sizeof *xc);
	xc->win        = XCreateSimpleWindow(dpy, root, -10, -10, 1, 1, 0, 0, 0);
	xc->clipboard  = XInternAtom(dpy, "CLIPBOARD", False);
	xc->targets    = XInternAtom(dpy, "TARGETS", False);
	xc->timestamp  = XInternAtom(dpy, "TIMESTAMP", False);
	xc->utf8       = XInternAtom(dpy, "UTF8_STRING", False);
	xc->text_utf8  = XInternAtom(dpy, "text/plain;charset=utf-8", False);
	xc->text_plain = XInternAtom(dpy, "text/plain", False);
	xc->text       = XInternAtom(dpy, "TEXT", False);
	xc->prop       = XInternAtom(dpy, "_ACME_CLIP_DATA", False);
	xc->incr       = XInternAtom(dpy, "INCR", False);
	xc->prim_prop  = XInternAtom(dpy, "_ACME_PRIM_DATA", False);
	XSelectInput(dpy, xc->win, PropertyChangeMask);
}

static void
xwl_clip_free(XwlClip *xc)
{
	free(xc->buf);
	free(xc->incr_buf);
	free(xc->prim_incr_buf);
	memset(xc, 0, sizeof *xc);
}

/* Pull latest Acme/Wayland clip_buf into Xwayland and claim CLIPBOARD */
static void
xwl_clip_sync_from_acme(Display *dpy, XwlClip *xc)
{
	char *copy = NULL;
	size_t len = 0;
	uint64_t gen;

	pthread_mutex_lock(&clip_mu);
	gen = clip_gen;
	if(gen != xc->seen_gen && clip_buf != NULL && clip_len > 0){
		copy = (char*)malloc(clip_len + 1);
		if(copy != NULL){
			memcpy(copy, clip_buf, clip_len);
			copy[clip_len] = '\0';
			len = clip_len;
		}
	}
	pthread_mutex_unlock(&clip_mu);

	if(gen == xc->seen_gen)
		return;
	xc->seen_gen = gen;
	if(copy == NULL || len == 0){
		free(copy);
		return;
	}

	free(xc->buf);
	xc->buf = copy;
	xc->len = len;
	xc->fetching = 0;
	xc->incr_active = 0;
	xc->ignored_owner = None;
	XSetSelectionOwner(dpy, xc->clipboard, xc->win, CurrentTime);
	xc->owns = (XGetSelectionOwner(dpy, xc->clipboard) == xc->win);
	XFlush(dpy);
	if(wl_debug)
		fprintf(stderr, "foreign-xwl: clipboard -> X11 (%zu bytes, owns=%d)\n",
			xc->len, xc->owns);
}

/* Publish text copied in an Xwayland app back to Acme & Wayland */
static void
xwl_clip_commit_to_acme(Display *dpy, XwlClip *xc, const char *data, size_t len)
{
	char *shared, *local;

	if(data == NULL || len == 0)
		return;
	if(len > ACME_CLIP_MAX)
		len = ACME_CLIP_MAX;
	shared = (char*)malloc(len + 1);
	local  = (char*)malloc(len + 1);
	if(shared == NULL || local == NULL){
		free(shared);
		free(local);
		return;
	}
	memcpy(shared, data, len); shared[len] = '\0';
	memcpy(local,  data, len); local[len]  = '\0';

	pthread_mutex_lock(&clip_mu);
	free(clip_buf);
	clip_buf = shared;
	clip_len = len;
	clip_from_wl_dirty = 1;
	clip_gen++;
	xc->seen_gen = clip_gen;
	pthread_mutex_unlock(&clip_mu);

	free(xc->buf);
	xc->buf = local;
	xc->len = len;
	xc->fetching = 0;
	xc->tried_string = 0;
	xc->ignored_owner = None;

	/* Re-claim CLIPBOARD so subsequent Ctrl+C in the same app fires SelectionClear */
	XSetSelectionOwner(dpy, xc->clipboard, xc->win, CurrentTime);
	xc->owns = (XGetSelectionOwner(dpy, xc->clipboard) == xc->win);
	XFlush(dpy);

	if(wl_debug)
		fprintf(stderr, "foreign-xwl: clipboard <- X11 (%zu bytes)\n", len);
	cancel_clip_restore();
	notify_acme();
}

static void
xwl_clip_begin_fetch(Display *dpy, XwlClip *xc, Atom target)
{
	xc->fetching = 1;
	xc->incr_active = 0;
	xc->incr_len = 0;
	XDeleteProperty(dpy, xc->win, xc->prop);
	XConvertSelection(dpy, xc->clipboard, target, xc->prop, xc->win, CurrentTime);
	XFlush(dpy);
}

static void
xwl_clip_handle_request(Display *dpy, XwlClip *xc, XSelectionRequestEvent *req)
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

	if(req->selection == xc->clipboard && xc->buf != NULL){
		if(req->target == xc->targets){
			Atom list[7] = {
				xc->targets, xc->timestamp, xc->utf8,
				xc->text_utf8, xc->text_plain, XA_STRING, xc->text
			};
			XChangeProperty(dpy, req->requestor, prop, XA_ATOM, 32,
				PropModeReplace, (unsigned char*)list, 7);
			reply.xselection.property = prop;
		}else if(req->target == xc->timestamp){
			unsigned long ts = 0;
			XChangeProperty(dpy, req->requestor, prop, XA_INTEGER, 32,
				PropModeReplace, (unsigned char*)&ts, 1);
			reply.xselection.property = prop;
		}else if(req->target == xc->utf8 || req->target == xc->text_utf8
		      || req->target == xc->text_plain || req->target == XA_STRING
		      || req->target == xc->text){
			long maxreq = XExtendedMaxRequestSize(dpy);
			size_t maxb = (maxreq > 0 ? (size_t)maxreq : (size_t)XMaxRequestSize(dpy)) * 4;
			size_t n = xc->len;
			if(maxb > 4096 && n > maxb - 4096)
				n = maxb - 4096;
			XChangeProperty(dpy, req->requestor, prop, req->target, 8,
				PropModeReplace, (unsigned char*)xc->buf, (int)n);
			reply.xselection.property = prop;
		}
	}
	XSendEvent(dpy, req->requestor, False, 0, &reply);
	XFlush(dpy);
}

static void
xwl_clip_handle_notify(Display *dpy, XwlClip *xc, XSelectionEvent *sev)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;

	if(sev->selection != xc->clipboard)
		return;
	if(sev->property == None){
		if(!xc->tried_string){
			xc->tried_string = 1;
			xwl_clip_begin_fetch(dpy, xc, XA_STRING);
		}else{
			xc->fetching = 0;
			xc->tried_string = 0;
			xc->ignored_owner = XGetSelectionOwner(dpy, xc->clipboard);
		}
		return;
	}
	if(XGetWindowProperty(dpy, xc->win, sev->property, 0, ACME_CLIP_MAX / 4,
		True, AnyPropertyType, &actual_type, &actual_format,
		&nitems, &bytes_after, &data) != Success){
		xc->fetching = 0;
		return;
	}
	if(actual_type == xc->incr){
		xc->incr_active = 1;
		xc->incr_len = 0;
		if(data != NULL)
			XFree(data);
		return;
	}
	if(actual_format == 8 && nitems > 0 && data != NULL){
		xwl_clip_commit_to_acme(dpy, xc, (const char*)data, (size_t)nitems);
	}else{
		xc->fetching = 0;
		xc->ignored_owner = XGetSelectionOwner(dpy, xc->clipboard);
	}
	if(data != NULL)
		XFree(data);
}

static void
xwl_clip_handle_incr(Display *dpy, XwlClip *xc)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;

	if(!xc->incr_active)
		return;
	if(XGetWindowProperty(dpy, xc->win, xc->prop, 0, ACME_CLIP_MAX / 4,
		True, AnyPropertyType, &actual_type, &actual_format,
		&nitems, &bytes_after, &data) != Success)
		return;
	if(nitems == 0){
		xc->incr_active = 0;
		if(xc->incr_buf != NULL && xc->incr_len > 0)
			xwl_clip_commit_to_acme(dpy, xc, xc->incr_buf, xc->incr_len);
		else
			xc->fetching = 0;
	}else if(actual_format == 8 && data != NULL){
		size_t add = (size_t)nitems;
		if(xc->incr_len + add > ACME_CLIP_MAX)
			add = (xc->incr_len < ACME_CLIP_MAX) ? (ACME_CLIP_MAX - xc->incr_len) : 0;
		if(add > 0){
			if(xc->incr_len + add + 1 > xc->incr_cap){
				size_t ncap = xc->incr_cap ? xc->incr_cap * 2 : 65536;
				char *nb;
				while(ncap < xc->incr_len + add + 1)
					ncap *= 2;
				nb = (char*)realloc(xc->incr_buf, ncap);
				if(nb != NULL){
					xc->incr_buf = nb;
					xc->incr_cap = ncap;
				}
			}
			if(xc->incr_len + add + 1 <= xc->incr_cap){
				memcpy(xc->incr_buf + xc->incr_len, data, add);
				xc->incr_len += add;
				xc->incr_buf[xc->incr_len] = '\0';
			}
		}
	}
	if(data != NULL)
		XFree(data);
}

/* ---------- On-demand XA_PRIMARY read (middle-click style paste) ---------- */


static void
xwl_prim_begin_fetch(Display *dpy, WlSlot *s, XwlClip *xc, Atom target)
{
	if(XGetSelectionOwner(dpy, XA_PRIMARY) == None){
		xc->prim_fetching = 0;
		slot_complete_primary(s, NULL, 0);
		return;
	}
	xc->prim_fetching = 1;
	xc->prim_incr_active = 0;
	xc->prim_incr_len = 0;
	XDeleteProperty(dpy, xc->win, xc->prim_prop);
	XConvertSelection(dpy, XA_PRIMARY, target, xc->prim_prop, xc->win, CurrentTime);
	XFlush(dpy);
}

static void
xwl_prim_handle_notify(Display *dpy, WlSlot *s, XwlClip *xc, XSelectionEvent *sev)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;

	if(sev->property == None){
		if(!xc->prim_tried_string){
			xc->prim_tried_string = 1;
			xwl_prim_begin_fetch(dpy, s, xc, XA_STRING);
		}else{
			xc->prim_fetching = 0;
			xc->prim_tried_string = 0;
			slot_complete_primary(s, NULL, 0);
		}
		return;
	}
	if(XGetWindowProperty(dpy, xc->win, sev->property, 0, ACME_CLIP_MAX / 4,
		True, AnyPropertyType, &actual_type, &actual_format,
		&nitems, &bytes_after, &data) != Success){
		xc->prim_fetching = 0;
		slot_complete_primary(s, NULL, 0);
		return;
	}
	if(actual_type == xc->incr){
		xc->prim_incr_active = 1;
		xc->prim_incr_len = 0;
		if(data != NULL)
			XFree(data);
		return;
	}
	xc->prim_fetching = 0;
	xc->prim_tried_string = 0;
	if(actual_format == 8 && nitems > 0 && data != NULL)
		slot_complete_primary(s, (const char*)data, (size_t)nitems);
	else
		slot_complete_primary(s, NULL, 0);
	if(data != NULL)
		XFree(data);
}

static void
xwl_prim_handle_incr(Display *dpy, WlSlot *s, XwlClip *xc)
{
	Atom actual_type = None;
	int actual_format = 0;
	unsigned long nitems = 0, bytes_after = 0;
	unsigned char *data = NULL;

	if(!xc->prim_incr_active)
		return;
	if(XGetWindowProperty(dpy, xc->win, xc->prim_prop, 0, ACME_CLIP_MAX / 4,
		True, AnyPropertyType, &actual_type, &actual_format,
		&nitems, &bytes_after, &data) != Success)
		return;
	if(nitems == 0){
		xc->prim_incr_active = 0;
		xc->prim_fetching = 0;
		slot_complete_primary(s, xc->prim_incr_buf, xc->prim_incr_len);
	}else if(actual_format == 8 && data != NULL){
		size_t add = (size_t)nitems;
		if(xc->prim_incr_len + add > ACME_CLIP_MAX)
			add = (xc->prim_incr_len < ACME_CLIP_MAX) ? (ACME_CLIP_MAX - xc->prim_incr_len) : 0;
		if(add > 0){
			if(xc->prim_incr_len + add + 1 > xc->prim_incr_cap){
				size_t ncap = xc->prim_incr_cap ? xc->prim_incr_cap * 2 : 65536;
				char *nb;
				while(ncap < xc->prim_incr_len + add + 1)
					ncap *= 2;
				nb = (char*)realloc(xc->prim_incr_buf, ncap);
				if(nb != NULL){
					xc->prim_incr_buf = nb;
					xc->prim_incr_cap = ncap;
				}
			}
			if(xc->prim_incr_len + add + 1 <= xc->prim_incr_cap){
				memcpy(xc->prim_incr_buf + xc->prim_incr_len, data, add);
				xc->prim_incr_len += add;
				xc->prim_incr_buf[xc->prim_incr_len] = '\0';
			}
		}
	}
	if(data != NULL)
		XFree(data);
}
#endif
/* ---------- On-demand XA_PRIMARY read (middle-click style paste) ----------
 *
 * Lives OUTSIDE #ifdef HAVE_X11: xwl_slot_thread's cleanup path,
 * prim_read_cb and CMD_GET_PRIMARY call it in pure-Wayland builds too
 * (there it just completes the waiter with an empty payload). */

static void
slot_complete_primary(WlSlot *s, const char *data, size_t len)
{
	char *copy = NULL;

	if(data != NULL && len > 0){
		if(len > ACME_CLIP_MAX)
			len = ACME_CLIP_MAX;
		copy = (char*)malloc(len + 1);
		if(copy != NULL){
			memcpy(copy, data, len);
			copy[len] = '\0';
		}else{
			len = 0;
		}
	}else{
		len = 0;
	}

	pthread_mutex_lock(&s->prim_mu);
	free(s->prim_buf);
	s->prim_buf = copy;
	s->prim_len = len;
	s->prim_done_id = s->prim_req_id;
	pthread_cond_broadcast(&s->prim_cond);
	pthread_mutex_unlock(&s->prim_mu);
}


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
		/* SIGKILL delivery is asynchronous: a single WNOHANG shot
		 * right after can still miss the kernel finishing the kill
		 * and strand a zombie.  Sweep up to 200ms. */
		for(i = 0; i < 10; i++){
			if(waitpid(pid, NULL, WNOHANG) != 0)
				return;
			usleep(20000);
		}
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

/* Drain the stop pipe: 'q' (or EOF) shuts Xwayland down, 'c' asks for
 * an Acme->X11 clipboard sync */
static int
xwl_drain_stop_fd(int fd, int *want_clip, int *want_prim)
{
	char tmp[64];
	ssize_t n;
	int stop = 0;

	for(;;){
		n = read(fd, tmp, sizeof tmp);
		if(n > 0){
			for(ssize_t i = 0; i < n; i++){
				if(tmp[i] == 'q')
					stop = 1;
				else if(tmp[i] == 'c' && want_clip != NULL)
					*want_clip = 1;
				else if(tmp[i] == 'p' && want_prim != NULL)
					*want_prim = 1;
			}
			continue;
		}
		if(n == 0)
			stop = 1;
		else if(errno == EINTR)
			continue;
		break;
	}
	return stop;
}

/* Terminate a process group: SIGTERM, bounded grace, then SIGKILL */
static void
reap_pg_bounded(pid_t pid, int grace_ms)
{
	int st;

	if(pid <= 0)
		return;
	kill(-pid, SIGTERM);
	kill(pid, SIGTERM);
	for(int ms = 0; ms < grace_ms; ms += 10){
		pid_t r = waitpid(pid, &st, WNOHANG);
		if(r == pid || (r < 0 && errno == ECHILD))
			return;
		usleep(10000);
	}
	kill(-pid, SIGKILL);
	kill(pid, SIGKILL);
	for(int ms = 0; ms < 200; ms += 10){
		pid_t r = waitpid(pid, &st, WNOHANG);
		if(r == pid || (r < 0 && errno == ECHILD))
			return;
		usleep(10000);
	}
}

static void*
xwl_slot_thread(void *arg)
{
	WlSlot *s = (WlSlot*)arg;
	int disp_pipe[2] = { -1, -1 };
	volatile pid_t xwl_pid = -1, app_pid = -1;
	volatile int app_st_fd = -1, app_err_fd = -1;
	int init_w, init_h, stop_fd;
	pid_t mon_pgid = -1;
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
	X11MenuAtoms matoms;
	XwlClip xclip;			/* _ASM volatile: modified between sigsetjmp/siglongjmp */
	int volatile xclip_inited = 0;
	int root_w = 640, root_h = 480;
	Window managed[32];
	int nmanaged = 0, ever_mapped = 0;
	int app_exited_ok = 0;
	int empty_pending = 0;
	struct timespec app_exit_ts;
	struct timespec empty_since;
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
		setpgid(0, 0);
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
		if(nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP))){
			if(xwl_drain_stop_fd(stop_fd, NULL, NULL))
				break;
		}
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

	{
		int attempt;
		for(attempt = 0; attempt < 100; attempt++){
			xdpy = XOpenDisplay(dispname);
			if(xdpy != NULL)
				break;
			usleep(10000); /* 10 ms, up to 1 s total */
		}
	}
	if(xdpy == NULL){
		fprintf(stderr, "Embed: Failed to open display '%s'\n",
			dispname[0] != '\0' ? dispname : "(null)");
		goto xwl_cleanup;
	}
	{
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
		{
			Atom sup, fs;
			Atom supported[6];
			int nsup = 0;

			atom_wm_proto = XInternAtom(xdpy, "WM_PROTOCOLS", False);
			atom_wm_del = XInternAtom(xdpy, "WM_DELETE_WINDOW", False);
			/* GTK3 DISABLES its fullscreen menu item unless the
			 * root advertises support -- without this line the
			 * ClientMessage below never even gets sent. */
			sup = XInternAtom(xdpy, "_NET_SUPPORTED", False);
			fs = XInternAtom(xdpy, "_NET_WM_STATE_FULLSCREEN", False);
			supported[nsup++] = fs;
			supported[nsup++] = XInternAtom(xdpy, "_NET_WM_STATE", False);
			supported[nsup++] = XInternAtom(xdpy, "_NET_WM_STATE_FOCUSED", False);
			supported[nsup++] = atom_wm_proto;
			supported[nsup++] = atom_wm_del;
			XChangeProperty(xdpy, xroot, sup, XA_ATOM, 32,
				PropModeReplace, (unsigned char*)supported, nsup);
			(void)sup; (void)fs;
		}
		x11_init_menu_atoms(xdpy, &matoms);
		xwl_clip_init(xdpy, xroot, &xclip);
		xclip_inited = 1;
		xwl_clip_sync_from_acme(xdpy, &xclip);
		XSelectInput(xdpy, xroot,
			SubstructureRedirectMask | SubstructureNotifyMask | StructureNotifyMask);
		XSync(xdpy, False);
	}
#endif

	{
		char dpyenv[64];
		const char *set_kv[8];
		const char *unset_k[] = { "WAYLAND_DISPLAY", "WAYLAND_SOCKET", NULL };
		pid_t pid_out = -1, mon_pid = -1;
		int st_fd = -1, er_fd = -1;

		snprintf(dpyenv, sizeof dpyenv, "DISPLAY=%s", dispname);
		set_kv[0] = dpyenv;
		set_kv[1] = "GDK_BACKEND=x11";
		set_kv[2] = "QT_QPA_PLATFORM=xcb";
		set_kv[3] = "SDL_VIDEODRIVER=x11";
		set_kv[4] = "SDL_VIDEO_DRIVER=x11";
		set_kv[5] = "LIBGL_ALWAYS_SOFTWARE=1";
		set_kv[6] = "UBUNTU_MENUPROXY=1";
		set_kv[7] = NULL;
		app_envp = build_child_env(set_kv, unset_k);
		if(app_envp != NULL && (mon_pid = spawn_monitored_sh(s->cmd ? s->cmd : "", s->dir,
			app_envp, &pid_out, &st_fd, &er_fd)) > 0){
			mon_pgid = mon_pid;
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
	/* pgid == monitor's pid (group leader from setpgid(0,0)); NEVER
	 * getpgid(app_pid), which races fast exits and is a grandchild
	 * anyway -- kill(-pgid, ...) is meaningless against it. */
	s->pgid = (mon_pgid > 0) ? mon_pgid : 0;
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
			if(idx_stop >= 0 && (pfds[idx_stop].revents & (POLLIN | POLLHUP))){
				int want_clip = 0, want_prim = 0;
				if(xwl_drain_stop_fd(stop_fd, &want_clip, &want_prim))
					break;
				if(want_clip)
					xwl_clip_sync_from_acme(xdpy, &xclip);
				if(want_prim){
					xclip.prim_tried_string = 0;
					xwl_prim_begin_fetch(xdpy, s, &xclip, xclip.utf8);
				}
			}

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
					/* Launcher gone and windows gone: (re)start the
					 * empty countdown on EVERY sighting, so each state
					 * change gets its own full grace window; pgrp
					 * liveness decides the grace duration */
					empty_pending = 1;
					clock_gettime(CLOCK_MONOTONIC, &empty_since);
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

			/* Only finish an empty slot whose launcher already exited;
			 * a live process group (window-swap handoff) earns a wider
			 * grace than a fully-dead one. */
			if(ever_mapped && nmanaged == 0 && app_pid <= 0 && empty_pending){
				int grace_ms = pgrp_is_alive(s->pgid) ? 2000 : 500;
				if(elapsed_ms(&empty_since) >= grace_ms){
					pthread_mutex_lock(&slot_mu);
					s->errlen = 0;
					s->errbuf[0] = '\0';
					pthread_mutex_unlock(&slot_mu);
					slot_finish(s, 1, NULL);
					break;
				}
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

			xwl_clip_sync_from_acme(xdpy, &xclip);
			if(!xclip.owns && !xclip.fetching){
				Window own = XGetSelectionOwner(xdpy, xclip.clipboard);
				if(own != None && own != xclip.win && own != xclip.ignored_owner){
					xclip.tried_string = 0;
					xwl_clip_begin_fetch(xdpy, &xclip, xclip.utf8);
				}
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
					empty_pending = 0;
					transient = xwl_is_transient(xdpy, w);
					XSetWindowBorderWidth(xdpy, w, 0);
					if(!transient){
						XMoveResizeWindow(xdpy, w, 0, 0,
							(unsigned int)root_w, (unsigned int)root_h);
						xwl_send_configure(xdpy, w, 0, 0, root_w, root_h);
					}else{
						/* Secondary/transient windows anchor at (0,0) */
						int dw = wa.width > 0 ? wa.width : root_w / 2;
						int dh = wa.height > 0 ? wa.height : root_h / 2;
						if(dw > root_w) dw = root_w;
						if(dh > root_h) dh = root_h;
						XMoveResizeWindow(xdpy, w, 0, 0,
							(unsigned int)dw, (unsigned int)dh);
						xwl_send_configure(xdpy, w, 0, 0, dw, dh);
					}
					for(i = 0; i < nmanaged; i++)
						if(managed[i] == w) found = 1;
					if(!found && nmanaged < (int)(sizeof managed / sizeof managed[0]))
						managed[nmanaged++] = w;
					s->win = w;
					/* Raised above the previous window; WM_TAKE_FOCUS
					 * honored so apps like LibreOffice activate */
					XMapRaised(xdpy, w);
					xwl_focus_window(xdpy, w);
					/* Inspect menu properties of top-level windows */
					if(!transient || s->menu_win == 0)
						xwl_inspect_window_menu(xdpy, s, &matoms, w);
					break;
				}

				case ConfigureRequest: {
					XConfigureRequestEvent *cr = &ev.xconfigurerequest;
					if(!xwl_is_transient(xdpy, cr->window)){
						XMoveResizeWindow(xdpy, cr->window, 0, 0,
							(unsigned int)root_w, (unsigned int)root_h);
						xwl_send_configure(xdpy, cr->window, 0, 0, root_w, root_h);
					}else{
						/* Secondary/transient windows: pin at (0,0),
						 * keep requested size, stack above the primary */
						XWindowChanges wc;
						memset(&wc, 0, sizeof wc);
						wc.x = 0;
						wc.y = 0;
						wc.width = cr->width > root_w ? root_w : cr->width;
						wc.height = cr->height > root_h ? root_h : cr->height;
						wc.stack_mode = Above;
						XConfigureWindow(xdpy, cr->window,
							(cr->value_mask & (CWWidth | CWHeight))
								| CWX | CWY | CWStackMode,
							&wc);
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

				case PropertyNotify:
					if(ev.xproperty.window == xclip.win && ev.xproperty.atom == xclip.prim_prop
					&& ev.xproperty.state == PropertyNewValue){
						xwl_prim_handle_incr(xdpy, s, &xclip);
						break;
					}
					if(ev.xproperty.window == xclip.win && ev.xproperty.atom == xclip.prop
					&& ev.xproperty.state == PropertyNewValue){
						xwl_clip_handle_incr(xdpy, &xclip);
						break;
					}
					if(x11_is_menu_atom(&matoms, ev.xproperty.atom)
					&& (ev.xproperty.window == s->menu_win
					|| (s->menu_leader != 0 && ev.xproperty.window == s->menu_leader)))
						xwl_inspect_window_menu(xdpy, s, &matoms, s->menu_win);
					break;

				case SelectionRequest:
					xwl_clip_handle_request(xdpy, &xclip, &ev.xselectionrequest);
					break;

				case ClientMessage: {
					Atom wm_state, fs, st1;
					Window w = ev.xclient.window;
					Atom actual;
					int fmt;
					unsigned long n, after;
					unsigned char *pd = NULL;
					Atom *lst = NULL;
					int i, have = 0, want;
					Atom *upd;
					int nu;

					st1 = XInternAtom(xdpy, "_NET_WM_STATE", False);

					if(ev.xclient.message_type != st1
					|| ev.xclient.format != 32)
						break;
					fs = XInternAtom(xdpy, "_NET_WM_STATE_FULLSCREEN", False);
					if((Atom)ev.xclient.data.l[1] != fs
					&& (Atom)ev.xclient.data.l[2] != fs)
						break;
					/* Our WM: track managed windows only
					 * (membership in the managed[] set). */
					{
						int f2 = 0, i2;

						for(i2 = 0; i2 < nmanaged; i2++)
							if(managed[i2] == w)
								f2 = 1;
						if(!f2)
							break;
					}
					wm_state = st1;
					if(XGetWindowProperty(xdpy, w, wm_state, 0, 64, False,
						XA_ATOM, &actual, &fmt, &n, &after, &pd) == Success
					&& pd != NULL && fmt == 32){
						lst = (Atom*)pd;
						for(i = 0; (unsigned long)i < n; i++)
							if(lst[i] == fs)
								have = 1;
					}
					want = have;
					switch(ev.xclient.data.l[0]){
					case 0: want = 0; break;
					case 1: want = 1; break;
					case 2: want = !have; break;
					}
					if(want != have){
						upd = (Atom*)malloc(((n > 0 ? n : 0) + 1) * sizeof(Atom));
						nu = 0;
						if(pd != NULL)
							for(i = 0; (unsigned long)i < n; i++)
								if(lst[i] != fs)
									upd[nu++] = lst[i];
						if(want)
							upd[nu++] = fs;
						if(nu > 0)
							XChangeProperty(xdpy, w, wm_state, XA_ATOM, 32,
								PropModeReplace, (unsigned char*)upd, nu);
						else
							XDeleteProperty(xdpy, w, wm_state);
						free(upd);
						if(wl_debug)
							fprintf(stderr, "foreign-xwl: fullscreen %s win=0x%lx\n",
								want ? "ON" : "OFF", (unsigned long)w);
					}
					if(pd != NULL)
						XFree(pd);
					break;
				}
				case SelectionClear:
					if(ev.xselectionclear.selection == xclip.clipboard){
						xclip.owns = 0;
						xclip.ignored_owner = None;
						xclip.tried_string = 0;
						xwl_clip_begin_fetch(xdpy, &xclip, xclip.utf8);
					}
					break;
				case SelectionNotify:
					if(ev.xselection.selection == XA_PRIMARY)
						xwl_prim_handle_notify(xdpy, s, &xclip, &ev.xselection);
					else
						xwl_clip_handle_notify(xdpy, &xclip, &ev.xselection);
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
					/* Refocus the previous window in the stack */
					s->win = (nmanaged > 0) ? managed[nmanaged - 1] : None;
					if(s->win != None){
						XRaiseWindow(xdpy, s->win);
						xwl_focus_window(xdpy, s->win);
					}
					/* Menu window (or whole app) went away */
					if(w == s->menu_win || nmanaged == 0){
						s->menu_win = 0;
						s->menu_leader = 0;
						free(s->last_menu_sig);
						s->last_menu_sig = NULL;
						if(s->menu != NULL)
							foreign_menu_clear(s->menu);
					}
					/* Last window gone after launcher exited:
					 * start countdown.  While the launcher is
					 * alive the slot stays open -- it will map
					 * its next window (window-swap) or exit. */
					if(ever_mapped && nmanaged == 0 && app_pid <= 0 && !empty_pending){
						empty_pending = 1;
						clock_gettime(CLOCK_MONOTONIC, &empty_since);
					}
					break;
				}
				}
			}
			XFlush(xdpy);
		}

		if(x_alive && xdpy != NULL){
			int kproc;

			pthread_mutex_lock(&slot_mu);
			kproc = s->xwl_killproc;
			pthread_mutex_unlock(&slot_mu);
			if(!kproc && nmanaged > 0){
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
	/*
	 * Arrival paths reach here BEFORE the app launched (sigsetjmp
	 * XIOError, XOpenDisplay exhaustion, launch failure) or AFTER a
	 * normal serving life.  Distinguish them: if the app never got a
	 * status handshake (app_st_fd still open) and nothing was ever
	 * mapped, this is a SETUP FAILURE -> exit_state -1, not a clean 1.
	 */
	{
		int setup_failed;

#ifdef HAVE_X11
		setup_failed = (app_st_fd >= 0 && !ever_mapped && !app_exited_ok);
#else
		/* Without the X11 WM layer the app is spawned but no handler
		 * runs: status fd still open == the handshake never came. */
		setup_failed = (app_st_fd >= 0);
#endif
		if(setup_failed && !__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE))
			slot_finish(s, -1, "Xwayland display setup failed");
	}

	/* 1. Wake any thread blocked in wl_get_selection() */
	slot_complete_primary(s, NULL, 0);

	/* 2. Terminate the embedded app (entire process group) with SIGKILL
	 *    fallback while Xwayland and wl_loop still service events.
	 *    Group-id is the MONITOR, not the app pid (a grandchild:
	 *    kill(-app_pid,...) hit a nonexistent pgrp and waitpid returned
	 *    ECHILD instantly). */
	if(mon_pgid > 0){
		reap_pg_bounded(mon_pgid, 300);
		mon_pgid = -1;
	}

#ifdef HAVE_X11
	xwl_io_armed = 0;
	if(xclip_inited)
		xwl_clip_free(&xclip);

	/* 3. Only XCloseDisplay if Xwayland is alive and wl_loop is running;
	 *    otherwise it either blocks forever or triggers fatal XIOError.
	 *    NOTE the ORDER: xwl_io_armed must remain 1 THROUGH
	 *    XCloseDisplay so a dying Xwayland mid-close longjmps back
	 *    here (returning 1 from the IO error handler lets libXlib
	 *    unwind instead of calling exit(1)); disarm only afterwards. */
	if(xdpy != NULL){
		int xwl_alive = (xwl_pid > 0 && waitpid(xwl_pid, NULL, WNOHANG) == 0);

		if(sigsetjmp(xwl_io_jmp, 0) == 0){
			xwl_io_armed = 1;
			if(xwl_alive && !__atomic_load_n(&wl_shutting_down, __ATOMIC_ACQUIRE))
				XCloseDisplay(xdpy);
			else
				close(ConnectionNumber(xdpy));
		}
		xwl_io_armed = 0;
		xdpy = NULL;
	}
#endif

	/* 4. Terminate Xwayland with SIGKILL fallback */
	if(xwl_pid > 0){
		reap_pg_bounded(xwl_pid, 200);
		xwl_pid = -1;
	}

	if(app_st_fd >= 0)
		close(app_st_fd);
	if(app_err_fd >= 0){
		slot_drain_err_fd(s, app_err_fd);
		close(app_err_fd);
	}
	pthread_mutex_lock(&slot_mu);
	s->xwl_active = 0;
	s->xwl_killproc = 0;
	pthread_mutex_unlock(&slot_mu);
	/* Guarantee the slot never orphans with exit_state == 0 on an
	 * abnormal exit (XIOError, Xwayland crash, XOpenDisplay failure);
	 * slot_finish() itself only fills exit_state==0, so a setup
	 * failure recorded above survives this call. */
	if(!__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE))
		slot_finish(s, 1, NULL);
	slot_unref(s);
	return NULL;
}

static void
start_xwayland_for_slot(WlSlot *s)
{
	int xactive;

	pthread_mutex_lock(&slot_mu);
	xactive = s->xwl_active;
	pthread_mutex_unlock(&slot_mu);
	if(s == NULL || __atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE) || xactive)
		return;
	if(pipe(s->xwl_stop_pipe) < 0){
		s->xwl_stop_pipe[0] = s->xwl_stop_pipe[1] = -1;
		return;
	}
	set_nonblock_cloexec(s->xwl_stop_pipe[0]);
	set_nonblock_cloexec(s->xwl_stop_pipe[1]);

	pthread_mutex_lock(&slot_mu);
	s->xwl_active = 1;
	pthread_mutex_unlock(&slot_mu);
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
	if(__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE)
	|| slot_top_surface(s) != NULL
	|| s->wl_status_fd >= 0)
		return 0;
	pthread_mutex_lock(&slot_mu);
	if(s->ever_mapped){
		s->errlen = 0;
		s->errbuf[0] = '\0';
		has_err = 0;
	}else{
		has_err = (s->errlen > 0);
	}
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

	if(slot_top_surface(s) != NULL){
		/* Launcher exited while a window is still mapped (forked
		 * app).  unwatch_slot_srv() cleared wl_status_fd, so
		 * slot_detach_surface() will close the slot once the window
		 * unmaps -- killing the window here would drop e.g. a
		 * browser that is mid-handoff. */
		pthread_mutex_lock(&slot_mu);
		s->errlen = 0;
		s->errbuf[0] = '\0';
		s->pid = 0;
		pthread_mutex_unlock(&slot_mu);
		return 0;
	}

	if(s->ever_mapped){
		/* Process exited or was killed after mapping a window:
		 * close cleanly, without falling back to Xwayland or
		 * dumping client stderr into +Errors. */
		pthread_mutex_lock(&slot_mu);
		s->errlen = 0;
		s->errbuf[0] = '\0';
		s->pid = 0;
		pthread_mutex_unlock(&slot_mu);
		if(code == 0 && pgrp_is_alive(s->pgid)){
			/* Forked child in the same process group is still alive
			 * (e.g. Profile Manager handing off to main browser):
			 * keep the slot alive across the grace window. */
			if(s->wl_grace_timer == NULL)
				s->wl_grace_timer = wl_event_loop_add_timer(
					wl_loop, slot_grace_timer_cb, s);
			if(s->wl_grace_timer != NULL){
				wl_event_source_timer_update(s->wl_grace_timer, 2000);
				return 0;
			}
		}
		slot_finish(s, 1, NULL);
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

static WlSeatRes*
find_seat_res(WlSeatRes *list, struct wl_resource *res)
{
	WlSeatRes *n;

	if(res == NULL)
		return NULL;
	for(n = list; n != NULL; n = n->next)
		if(n->res == res)
			return n;
	return NULL;
}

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
			shape_devs_pointer_gone(rm);	/* inert its devices */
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
	/* EVERY configure must carry FULLSCREEN while the client asked
	 * for it -- one omitted flag (focus change, pane resize) and
	 * Firefox drops DOM fullscreen instantly.  While fullscreen,
	 * MAXIMIZED/TILED stay OFF (mutually exclusive presentation). */
	if(surf->fullscreen){
		st = wl_array_add(&states, sizeof *st);
		if(st) *st = XDG_TOPLEVEL_STATE_FULLSCREEN;
	}else if(wl_resource_get_version(surf->xdg_toplevel) >= XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION){
		st = wl_array_add(&states, sizeof *st);
		if(st) *st = XDG_TOPLEVEL_STATE_TILED_LEFT;
		st = wl_array_add(&states, sizeof *st);
		if(st) *st = XDG_TOPLEVEL_STATE_TILED_RIGHT;
		st = wl_array_add(&states, sizeof *st);
		if(st) *st = XDG_TOPLEVEL_STATE_TILED_TOP;
		st = wl_array_add(&states, sizeof *st);
		if(st) *st = XDG_TOPLEVEL_STATE_TILED_BOTTOM;
	}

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

	if(slot == NULL || slot_top_surface(slot) == NULL)
		return;
	client = wl_resource_get_client(slot_top_surface(slot)->res);
	serial = wl_display_next_serial(wl_dpy);
	for(kr = wl_keyboards; kr != NULL; kr = kr->next){
		if(kr->client == client)
			wl_keyboard_send_leave(kr->res, serial, slot_top_surface(slot)->res);
	}
}

static void
send_kbd_enter(WlSlot *slot)
{
	struct wl_client *client;
	struct wl_array keys;
	uint32_t serial;
	WlSeatRes *kr;

	if(slot == NULL || slot_top_surface(slot) == NULL)
		return;
	client = wl_resource_get_client(slot_top_surface(slot)->res);
	/* Deliver the selection before wl_keyboard.enter (spec order), but
	 * never replace the focused client's own active selection source */
	if(wl_sel_source == NULL || wl_sel_source->client != client)
		send_selection_to_client(client);
	serial = wl_display_next_serial(wl_dpy);
	wl_array_init(&keys);
	for(kr = wl_keyboards; kr != NULL; kr = kr->next){
		if(kr->client == client)
			wl_keyboard_send_enter(kr->res, serial, slot_top_surface(slot)->res, &keys);
	}
	wl_array_release(&keys);
	send_modifiers_to_client(client);
}

/* ---------- wp_cursor_shape_v1 (nested-compositor side) ----------
 *
 * Embedded clients tell us WHICH CURSOR they want over their pane
 * (text beams in form fields, resize arrows, pointers over buttons)
 * without shipping pixel cursors.  We validate strictly per spec:
 *   - shape within [1, 35] (version 1) or [1, 36] (version 2);
 *   - the serial MUST equal the pointer's latest enter serial;
 *   - the device goes INERT (no use-after-free) when its wl_pointer
 *     dies.
 * Accepted shapes update the slot state and are relayed to devdraw's
 * host side, which paints the matching system cursor over the pane.
 */
typedef struct WlCursorShapeDev WlCursorShapeDev;
struct WlCursorShapeDev
{
	struct wl_resource	*res;
	WlSeatRes		*ptr;		/* NULL once pointer died: inert */
	struct WlCursorShapeDev *res_next;	/* registry linkage */
};

static WlCursorShapeDev	*wl_shape_devs;

static void
shape_dev_destroy_cb(struct wl_resource *res)
{
	WlCursorShapeDev **pp, *d;

	d = (WlCursorShapeDev*)wl_resource_get_user_data(res);
	for(pp = &wl_shape_devs; *pp != NULL; pp = &(*pp)->res_next)
		if(*pp == d){
			*pp = d->res_next;
			break;
		}
	free(d);
}

static void
shape_dev_set_shape(struct wl_client *client, struct wl_resource *res,
	uint32_t serial, uint32_t shape)
{
	WlCursorShapeDev *d = (WlCursorShapeDev*)wl_resource_get_user_data(res);
	uint32_t ver = wl_resource_get_version(res);
	uint32_t max_shape = (ver >= 2) ? 36 : 35;
	WlSeatRes *pr;
	WlSurface *focus;
	WlSlot *slot;

	(void)client;
	if(shape < WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT
	|| shape > max_shape){
		wl_resource_post_error(res,
			WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
			"invalid cursor shape %u", shape);
		return;
	}
	if(d == NULL || d->ptr == NULL)
		return;		/* wl_pointer destroyed: inert device */
	pr = d->ptr;

	/* Spec: apply only while the client holds pointer focus AND the
	 * serial matches the latest enter.  Comparing against anything
	 * broader (button/keyboard serials) admits stale overrides. */
	if(pr->focus_res == NULL || serial != pr->enter_serial)
		return;
	focus = (WlSurface*)wl_resource_get_user_data(pr->focus_res);
	if(focus == NULL || focus->slot == NULL)
		return;
	slot = focus->slot;

	slot->cursor_shape = (int)shape;
	slot->cursor_is_shape = 1;
	sdl3_host_cursor_shape((int)shape);
}

static void
shape_dev_release(struct wl_client *client, struct wl_resource *res)
{ (void)client; wl_resource_destroy(res); }

static const struct wp_cursor_shape_device_v1_interface shape_dev_impl = {
	shape_dev_release,	/* destroy */
	shape_dev_set_shape
};

static void
shape_mgr_destroy(struct wl_client *client, struct wl_resource *res)
{ (void)client; wl_resource_destroy(res); }

static void
shape_mgr_get_pointer(struct wl_client *client, struct wl_resource *res,
	uint32_t id, struct wl_resource *pointer_res)
{
	WlCursorShapeDev *d;
	struct wl_resource *dres;

	d = (WlCursorShapeDev*)calloc(1, sizeof *d);
	if(d == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	dres = wl_resource_create(client,
		&wp_cursor_shape_device_v1_interface,
		wl_resource_get_version(res), id);
	if(dres == NULL){
		free(d);
		wl_client_post_no_memory(client);
		return;
	}
	d->res = dres;
	/* pointer_res user_data is &wl_pointers (the list head for
	 * seat_res_destroy), NOT the WlSeatRes node itself -- look up the
	 * real node in wl_pointers. */
	d->ptr = find_seat_res(wl_pointers, pointer_res);
	/* device heads the flat list; pointer death sweeps it (inert) */
	d->res_next = wl_shape_devs;
	wl_shape_devs = d;
	wl_resource_set_implementation(dres, &shape_dev_impl, d,
		shape_dev_destroy_cb);
}

static const struct wp_cursor_shape_manager_v1_interface shape_mgr_impl = {
	shape_mgr_destroy,
	shape_mgr_get_pointer
};

static void
cursor_shape_mgr_bind(struct wl_client *client, void *data,
	uint32_t version, uint32_t id)
{
	struct wl_resource *res;

	(void)data;
	if(version > 2)
		version = 2;
	res = wl_resource_create(client,
		&wp_cursor_shape_manager_v1_interface, version, id);
	if(res == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(res, &shape_mgr_impl, NULL, NULL);
}

/* wl_seat pointer-node destruction: every shape device bound to it
 * becomes inert per spec (rather than dereferencing freed memory). */
static void
shape_devs_pointer_gone(WlSeatRes *pr)
{
	WlCursorShapeDev *d;

	for(d = wl_shape_devs; d != NULL; d = d->res_next)
		if(d->ptr == pr)
			d->ptr = NULL;
}

static void
send_ptr_leave_res(WlSeatRes *pr)
{
	if(pr == NULL || pr->entered_surf == NULL)
		return;
	if(wl_debug)
		fprintf(stderr, "foreign-wl: ptr leave cl=%p surf=%p\n",
			(void*)pr->client, (void*)pr->entered_surf);
	wl_pointer_send_leave(pr->res, wl_display_next_serial(wl_dpy), pr->entered_surf);
	pr->entered_surf = NULL;
	pr->focus_res = NULL;
	pr->enter_serial = 0;
	/* Pointer left every surface of this client: back to the default
	 * so Acme chrome/text never keeps an embed's caret shape. */
	sdl3_host_cursor_shape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
	if(wl_resource_get_version(pr->res) >= WL_POINTER_FRAME_SINCE_VERSION)
		wl_pointer_send_frame(pr->res);
}

static int
surface_is_descendant_or_self(WlSurface *node, WlSurface *ancestor)
{
	WlSurface *p;

	for(p = node; p != NULL; p = p->sub_parent){
		if(p == ancestor)
			return 1;
	}
	return 0;
}

static void
send_ptr_leave_surf(WlSlot *slot, WlSurface *surf)
{
	static const uint32_t p9_to_btn[3] = { BTN_LEFT, BTN_MIDDLE, BTN_RIGHT };
	static const int p9_bits[3] = { 1, 2, 4 };
	struct wl_client *client;
	WlSeatRes *pr;
	uint32_t t;
	int b;

	if(slot == NULL || surf == NULL)
		return;
	client = wl_resource_get_client(surf->res);
	t = now_ms();
	for(pr = wl_pointers; pr != NULL; pr = pr->next){
		WlSurface *entered = pr->entered_surf
			? (WlSurface*)wl_resource_get_user_data(pr->entered_surf)
			: NULL;
		if(pr->client == client && pr->entered_surf != NULL
		&& (pr->entered_surf == surf->res
		    || (entered != NULL && surface_is_descendant_or_self(entered, surf)))){
			if(slot->last_buttons != 0){
				for(b = 0; b < 3; b++){
					if(slot->last_buttons & p9_bits[b])
						wl_pointer_send_button(pr->res, wl_display_next_serial(wl_dpy),
							t, p9_to_btn[b], WL_POINTER_BUTTON_STATE_RELEASED);
				}
				if(wl_resource_get_version(pr->res) >= WL_POINTER_FRAME_SINCE_VERSION)
					wl_pointer_send_frame(pr->res);
			}
			send_ptr_leave_res(pr);
		}
	}
	slot->last_buttons = 0;
	slot->has_last_xy = 0;
}

static void
send_ptr_leave(WlSlot *slot)
{
	int i;

	/* Pointer state is PER-SURFACE: a popup stacked at surfaces[1]
	 * doesn't stop the base (surfaces[0]) having received enter().
	 * Leaving only the top strand the base in 'entered' state and the
	 * client believes the pointer still hovers it (ghost hover). */
	for(i = slot->nsurfaces - 1; i >= 0; i--)
		send_ptr_leave_surf(slot, slot->surfaces[i]);
}

static void
ensure_ptr_enter_res(WlSeatRes *pr, struct wl_resource *surf_res, int x, int y)
{
	if(pr->entered_surf == surf_res)
		return;
	if(pr->entered_surf != NULL)
		send_ptr_leave_res(pr);
	if(wl_debug)
		fprintf(stderr, "foreign-wl: ptr enter cl=%p surf=%p at=(%d,%d)\n",
			(void*)pr->client, (void*)surf_res, x, y);
	{
		uint32_t ser = wl_display_next_serial(wl_dpy);

		wl_pointer_send_enter(pr->res, ser, surf_res,
			wl_fixed_from_int(x), wl_fixed_from_int(y));
		pr->enter_serial = ser;
		pr->focus_res = surf_res;
	}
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
		if(slot_top_surface(old) != NULL)
			send_configure_surface(slot_top_surface(old));
	}
	focused_slot = slot;
	if(slot != NULL && slot->visible && slot_top_surface(slot) != NULL){
		send_configure_surface(slot_top_surface(slot));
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
	static int nfired, acc;
	static uint32_t last_log;

	(void)data;
	wl_timer_armed = 0;
	atomic_set_u32(&wl_last_done_send_ms, t);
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
			acc++;
		}
	}
	/* Presentation heartbeat: does the client keep asking for frames? */
	nfired++;
	if(wl_debug && t - last_log >= 2000){
		if(acc != 0 || (nfired & 7) == 0)
			fprintf(stderr,
				"foreign-wl: frames done=%d in ~%.1fs beats=%d\n",
				acc, (t - last_log) / 1000.0, nfired);
		acc = 0;
		last_log = t;
	}
	return 0;	/* one-shot; wl_event_loop_add_timer does NOT
			 * re-arm on nonzero return -- arm_frame_timer()
			 * re-updates the timerfd when new frame_cbs land */
}

static void
arm_frame_timer(void)
{
	if(!wl_timer_armed && wl_frame_timer != NULL){
		wl_event_source_timer_update(wl_frame_timer, 16);
		wl_timer_armed = 1;
	}
}

/* ---------- coalesced repaint ----------
 * Surface_commit storms (heavy scroll: 200-500 commits/s) each paying a
 * full composite+blend+publish starve the client of CPU and its frame
 * clock collapses (observed: 1.2-1.6s dispatches, then 4-fps droughts).
 * Commits now just mark the slot paint_due; an 8ms loop timer composites
 * freshest state -- last commit wins, and per-second composite count is
 * bounded regardless of commit rate.  Structural paths (popup push,
 * detach) still paint immediately. */
static struct wl_event_source	*wl_paint_timer;
static int			wl_paint_armed;

static void
slot_request_paint(WlSlot *sl)
{
	if(sl == NULL)
		return;
	sl->paint_due = 1;
	wl_stat_paintdefers++;
	if(wl_paint_timer == NULL){
		/* No loop timer (init ordering): fall back to immediate. */
		WlSurface *r = sl->nsurfaces > 0 ? sl->surfaces[0] : NULL;

		sl->paint_due = 0;
		if(r != NULL && r->slot == sl && sl->visible)
			composite_slot(sl, r);
		return;
	}
	if(!wl_paint_armed){
		wl_event_source_timer_update(wl_paint_timer, 8);
		wl_paint_armed = 1;
	}
}

static int
paint_timer_cb(void *data)
{
	WlSlot *sl;
	int n = 0;

	(void)data;
	wl_paint_armed = 0;
	for(sl = wl_slots; sl != NULL; sl = sl->next){
		if(!sl->paint_due)
			continue;
		sl->paint_due = 0;
		if(sl->visible && sl->nsurfaces > 0
		&& sl->surfaces[0] != NULL && sl->surfaces[0]->slot == sl){
			composite_slot(sl, sl->surfaces[0]);
			n++;
		}
	}
	return 0;	/* one-shot: nonzero return does NOT re-arm;
			 * next slot_request_paint() re-updates the timer */
}

/* ---------- wl_region ---------- */

static void region_append(WlRegion *reg, int add, int32_t x, int32_t y, int32_t w, int32_t h);
static void region_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }
static void region_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c; region_append((WlRegion*)wl_resource_get_user_data(r), 1, x, y, w, h); }
static void region_subtract(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c; region_append((WlRegion*)wl_resource_get_user_data(r), 0, x, y, w, h); }

static void
region_destroy_cb(struct wl_resource *res)
{
	WlRegion *reg = (WlRegion*)wl_resource_get_user_data(res);
	if(reg != NULL){
		free(reg->ops);
		free(reg);
	}
}

static void
region_append(WlRegion *reg, int add, int32_t x, int32_t y, int32_t w, int32_t h)
{
	if(reg == NULL || w <= 0 || h <= 0)
		return;
	if(reg->nops == reg->cap){
		int ncap = reg->cap ? reg->cap * 2 : 4;
		WlRegionOp *nops = (WlRegionOp*)realloc(reg->ops, (size_t)ncap * sizeof(*nops));
		if(nops == NULL)
			return;
		reg->ops = nops;
		reg->cap = ncap;
	}
	reg->ops[reg->nops].add = add;
	reg->ops[reg->nops].x = x;
	reg->ops[reg->nops].y = y;
	reg->ops[reg->nops].w = w;
	reg->ops[reg->nops].h = h;
	reg->nops++;
}

static const struct wl_region_interface region_iface = {
	region_destroy,
	region_add,
	region_subtract
};

/* ---------- wl_subcompositor & wl_subsurface (v1) ---------- */

static WlSurface*
surface_root(WlSurface *surf)
{
	while(surf != NULL && surf->sub_parent != NULL)
		surf = surf->sub_parent;
	return surf;
}

static int
surface_is_effectively_sync(WlSurface *surf)
{
	WlSurface *p;

	if(surf == NULL || surf->sub_parent == NULL)
		return 0;
	if(surf->sub_sync)
		return 1;
	for(p = surf->sub_parent; p != NULL; p = p->sub_parent){
		if(p->sub_parent != NULL && p->sub_sync)
			return 1;
	}
	return 0;
}

static void
sub_list_remove(WlSurface **head, WlSurface *node)
{
	WlSurface **pp;
	for(pp = head; *pp != NULL; pp = &(*pp)->sub_next){
		if(*pp == node){
			*pp = node->sub_next;
			node->sub_next = NULL;
			return;
		}
	}
}

static void
sub_list_append(WlSurface **head, WlSurface *node)
{
	WlSurface **pp = head;
	node->sub_next = NULL;
	while(*pp != NULL)
		pp = &(*pp)->sub_next;
	*pp = node;
}

static void
sub_detach_from_parent(WlSurface *child)
{
	WlSurface *p, *s;

	if(child == NULL || child->sub_parent == NULL)
		return;
	p = child->sub_parent;
	sub_list_remove(&p->sub_below, child);
	sub_list_remove(&p->sub_above, child);
	for(s = wl_surfaces; s != NULL; s = s->next){
		if(s->pending_sub_sibling == child){
			s->pending_sub_sibling = NULL;
			s->pending_sub_place = 0;
		}
	}
	child->sub_parent = NULL;
	child->sub_in_above = 0;
	child->pending_sub_sibling = NULL;
	child->pending_sub_place = 0;
}

static void
sub_apply_place(WlSurface *parent, WlSurface *child)
{
	WlSurface *sib = child->pending_sub_sibling;
	int dir = child->pending_sub_place;
	WlSurface **list, **pp;

	child->pending_sub_sibling = NULL;
	child->pending_sub_place = 0;
	if(sib == NULL || sib == child || dir == 0)
		return;

	sub_list_remove(&parent->sub_below, child);
	sub_list_remove(&parent->sub_above, child);

	if(sib == parent){
		if(dir > 0){
			child->sub_next = parent->sub_above;
			parent->sub_above = child;
			child->sub_in_above = 1;
		}else{
			sub_list_append(&parent->sub_below, child);
			child->sub_in_above = 0;
		}
		return;
	}

	if(sib->sub_parent != parent){
		sub_list_append(&parent->sub_above, child);
		child->sub_in_above = 1;
		return;
	}

	list = sib->sub_in_above ? &parent->sub_above : &parent->sub_below;
	child->sub_in_above = sib->sub_in_above;
	if(dir > 0){
		child->sub_next = sib->sub_next;
		sib->sub_next = child;
	}else{
		for(pp = list; *pp != NULL; pp = &(*pp)->sub_next){
			if(*pp == sib){
				child->sub_next = sib;
				*pp = child;
				return;
			}
		}
		sub_list_append(list, child);
	}
}

static int
surface_input_contains(WlSurface *surf, int lx, int ly)
{
	int inside = 0;

	if(surf == NULL)
		return 0;
	/* Size gate is applied by callers; region semantics stand alone so
	 * an empty region (set, nops==0) blocks input at ANY coordinate. */
	if(!surf->input_region_set)
		return 1;
	for(int i = 0; i < surf->ninput_ops; i++){
		const WlRegionOp *op = &surf->input_ops[i];
		if((int64_t)lx >= (int64_t)op->x && (int64_t)lx < (int64_t)op->x + (int64_t)op->w
		&& (int64_t)ly >= (int64_t)op->y && (int64_t)ly < (int64_t)op->y + (int64_t)op->h)
			inside = op->add;
	}
	return inside;
}

static WlSurface*
pick_pointer_list_rev(WlSurface *list, int ox, int oy, int x, int y,
	int *out_lx, int *out_ly)
{
	WlSurface *kids[64];
	int n = 0, i;

	for(WlSurface *c = list; c != NULL && n < 64; c = c->sub_next)
		kids[n++] = c;
	for(i = n - 1; i >= 0; i--){
		WlSurface *c = kids[i];
		WlSurface *hit = pick_pointer_surface(c, x - (ox + c->sub_x),
			y - (oy + c->sub_y), out_lx, out_ly);
		if(hit != NULL)
			return hit;
	}
	return NULL;
}

static WlSurface*
pick_pointer_surface(WlSurface *surf, int x, int y, int *out_lx, int *out_ly)
{
	int sc, sw, sh;
	WlSurface *hit;

	if(surf == NULL)
		return NULL;
	hit = pick_pointer_list_rev(surf->sub_above, 0, 0, x, y, out_lx, out_ly);
	if(hit != NULL)
		return hit;
	sc = surf->scale > 0 ? surf->scale : 1;
	sw = surf->pix_w / sc;
	sh = surf->pix_h / sc;
	if(x >= 0 && y >= 0 && x < sw && y < sh && surface_input_contains(surf, x, y)){
		if(out_lx != NULL) *out_lx = x;
		if(out_ly != NULL) *out_ly = y;
		return surf;
	}
	return pick_pointer_list_rev(surf->sub_below, 0, 0, x, y, out_lx, out_ly);
}

static int subsurface_apply_cached(WlSurface *surf, int *armed_frames);
static void subsurface_flush_desync_tree(WlSurface *surf, int *armed_frames);
static void cached_buf_clear(WlSurface *surf);
static void frame_cb_free_list(WlFrameCb **list);

static void
subsurface_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	WlSurface *root;

	if(surf == NULL || surf->subsurface_res != res)
		return;
	root = surface_root(surf);
	surf->subsurface_res = NULL;
	/* Break back-links from OTHER surfaces into us: popup_parent (used
	 * by surface_commit's push-on-map and xdgp_grab) and the various
	 * pending siblings otherwise dangle once our WlSurface is freed. */
	for(WlSurface *it = wl_surfaces; it != NULL; it = it->next){
		if(it->popup_parent == surf)
			it->popup_parent = NULL;
	}
	sub_detach_from_parent(surf);
	if(surf->cached_buf != NULL){
		struct wl_resource *old = surf->cached_buf;
		cached_buf_clear(surf);
		wl_buffer_send_release(old);
	}
	surf->cached_buf_set = 0;
	surf->has_cached_state = 0;
	frame_cb_free_list(&surf->cached_frame_cbs);
	free(surf->cached_input_ops);
	surf->cached_input_ops = NULL;
	surf->n_cached_input_ops = 0;
	surf->cached_input_set = 0;
	surf->cached_input_dirty = 0;
	if(root != NULL && root != surf && root->slot != NULL
	&& root == slot_top_surface(root->slot))
		composite_slot(root->slot, root);
}

static void
subsurface_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static void
subsurface_set_position(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	if(surf == NULL)
		return;
	surf->pending_sub_x = x;
	surf->pending_sub_y = y;
	surf->pending_sub_pos = 1;
}

static void
subsurface_place(struct wl_resource *r, struct wl_resource *sib_res, int dir)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	WlSurface *sib = sib_res ? (WlSurface*)wl_resource_get_user_data(sib_res) : NULL;

	if(surf == NULL || surf->sub_parent == NULL)
		return;
	if(sib == NULL || (sib != surf->sub_parent && sib->sub_parent != surf->sub_parent)){
		wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE,
			"sibling is not parent or sibling subsurface");
		return;
	}
	surf->pending_sub_sibling = sib;
	surf->pending_sub_place = dir;
}

static void
subsurface_place_above(struct wl_client *c, struct wl_resource *r, struct wl_resource *sib)
{ (void)c; subsurface_place(r, sib, 1); }

static void
subsurface_place_below(struct wl_client *c, struct wl_resource *r, struct wl_resource *sib)
{ (void)c; subsurface_place(r, sib, -1); }

static void
subsurface_set_sync(struct wl_client *c, struct wl_resource *r)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	if(surf != NULL)
		surf->sub_sync = 1;
}

static void
subsurface_set_desync(struct wl_client *c, struct wl_resource *r)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	if(surf == NULL)
		return;
	surf->sub_sync = 0;
	if(!surface_is_effectively_sync(surf)){
		int armed = 0;
		WlSurface *root = surface_root(surf);

		if(surf->has_cached_state){
			if(subsurface_apply_cached(surf, &armed)
			&& root != NULL && root->slot != NULL
			&& root == slot_top_surface(root->slot))
				composite_slot(root->slot, root);
		}
		/* New descendants becoming effectively-desync must flush too */
		subsurface_flush_desync_tree(surf, &armed);
		if(armed)
			arm_frame_timer();
	}
}

static const struct wl_subsurface_interface subsurface_impl = {
	subsurface_destroy,
	subsurface_set_position,
	subsurface_place_above,
	subsurface_place_below,
	subsurface_set_sync,
	subsurface_set_desync
};

static void
subcompositor_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static void
subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *res,
	uint32_t id, struct wl_resource *surface_res, struct wl_resource *parent_res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(surface_res);
	WlSurface *parent = (WlSurface*)wl_resource_get_user_data(parent_res);
	struct wl_resource *sres;

	if(surf == NULL || parent == NULL || surf == parent
	|| surf->subsurface_res != NULL || surface_is_descendant_or_self(parent, surf)){
		wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
			"invalid subsurface or parent");
		return;
	}
	sres = wl_resource_create(client, &wl_subsurface_interface,
		wl_resource_get_version(res), id);
	if(sres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	surf->subsurface_res = sres;
	surf->sub_parent = parent;
	surf->sub_sync = 1;
	surf->sub_in_above = 1;
	sub_list_append(&parent->sub_above, surf);
	wl_resource_set_implementation(sres, &subsurface_impl, surf, subsurface_destroy_cb);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
	subcompositor_destroy,
	subcompositor_get_subsurface
};

static void
bind_subcompositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res;
	(void)data;
	if(version > 1)
		version = 1;
	res = wl_resource_create(client, &wl_subcompositor_interface, version, id);
	if(res != NULL)
		wl_resource_set_implementation(res, &subcompositor_impl, NULL, NULL);
}

/* ---------- wl_surface ---------- */

static WlSlot*
match_slot_for_client(struct wl_client *client)
{
	pid_t cpid = 0;
	WlSlot *s, *same_client = NULL, *fallback = NULL;

	/* Prefer the focused slot: primary-selection / popup requests from
	 * a multi-window client should target the active window. */
	if(focused_slot != NULL && !focused_slot->destroying
	&& focused_slot->nsurfaces > 0
	&& wl_resource_get_client(focused_slot->surfaces[0]->res) == client)
		return focused_slot;

	wl_client_get_credentials(client, &cpid, NULL, NULL);
	pthread_mutex_lock(&slot_mu);
	for(s = wl_slots; s != NULL; s = s->next){
		if(s->destroying)
			continue;
		if(s->nsurfaces > 0){
			if(wl_resource_get_client(s->surfaces[0]->res) == client)
				same_client = s;
			continue;
		}
		if(pid_matches_slot(cpid, s)){
			pthread_mutex_unlock(&slot_mu);
			return s;
		}
		if(fallback == NULL)
			fallback = s;
	}
	pthread_mutex_unlock(&slot_mu);
	return same_client != NULL ? same_client : fallback;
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
publish_surface_to_slot(WlSlot *slot, WlSurface *surf,
	int x0, int y0, int x1, int y1, int full)
{
	int w = surf->pix_w, h = surf->pix_h, resized, y;
	size_t need;

	if(slot == NULL || surf->pixels == NULL || w <= 0 || h <= 0)
		return;
	if((int64_t)w * h > (int64_t)(ACME_CLIP_MAX / 4 + 1024 * 1024))
		return;		/* absurd dimensions: client misbehaving */
	need = (size_t)w * h * 4;
	pthread_mutex_lock(&slot->pix_mu);
	resized = (slot->pixels == NULL || slot->pix_w != w || slot->pix_h != h);
	if(need > slot->pix_cap){
		unsigned char *nb = (unsigned char*)realloc(slot->pixels, (size_t)need);
		if(nb == NULL){
			pthread_mutex_unlock(&slot->pix_mu);
			return;
		}
		slot->pixels = nb;
		slot->pix_cap = need;
	}
	if(resized || full){
		x0 = 0; y0 = 0; x1 = w; y1 = h;
		memcpy(slot->pixels, surf->pixels, (size_t)need);
		slot->pix_w = w;
		slot->pix_h = h;
	}else{
		for(y = y0; y < y1; y++){
			memcpy(slot->pixels + ((size_t)y * w + (size_t)x0) * 4,
				surf->pixels + ((size_t)y * w + (size_t)x0) * 4,
				(size_t)(x1 - x0) * 4);
		}
	}
	if(!slot->dirty || resized || full){
		slot->dirty_x0 = x0; slot->dirty_y0 = y0;
		slot->dirty_x1 = x1; slot->dirty_y1 = y1;
		slot->dirty = 1;
	}else{
		if(x0 < slot->dirty_x0) slot->dirty_x0 = x0;
		if(y0 < slot->dirty_y0) slot->dirty_y0 = y0;
		if(x1 > slot->dirty_x1) slot->dirty_x1 = x1;
		if(y1 > slot->dirty_y1) slot->dirty_y1 = y1;
	}
	pthread_mutex_unlock(&slot->pix_mu);
	notify_acme();
}

static inline uint32_t
blend_premul_over(uint32_t dst, uint32_t src)
{
	uint32_t a = src >> 24;
	if(a == 255u)
		return src | 0xFF000000u;
	if(a == 0u)
		return dst;
	{
		uint32_t inv = 255u - a;
		uint32_t sr = (src >> 16) & 0xFFu;
		uint32_t sg = (src >> 8) & 0xFFu;
		uint32_t sb = src & 0xFFu;
		uint32_t dr = (dst >> 16) & 0xFFu;
		uint32_t dg = (dst >> 8) & 0xFFu;
		uint32_t db = dst & 0xFFu;
		uint32_t r = sr + ((dr * inv + 127u) / 255u);
		uint32_t g = sg + ((dg * inv + 127u) / 255u);
		uint32_t b = sb + ((db * inv + 127u) / 255u);
		if(r > 255u) r = 255u;
		if(g > 255u) g = 255u;
		if(b > 255u) b = 255u;
		return 0xFF000000u | (r << 16) | (g << 8) | b;
	}
}

static void
sub_tree_bounds(WlSurface *surf, int ox, int oy, int *maxw, int *maxh)
{
	int sc;
	if(surf == NULL)
		return;
	sc = surf->scale > 0 ? surf->scale : 1;
	if(surf->pixels != NULL && surf->pix_w > 0 && surf->pix_h > 0){
		if(ox + surf->pix_w > *maxw) *maxw = ox + surf->pix_w;
		if(oy + surf->pix_h > *maxh) *maxh = oy + surf->pix_h;
	}
	for(WlSurface *c = surf->sub_below; c != NULL; c = c->sub_next)
		sub_tree_bounds(c, ox + c->sub_x * sc, oy + c->sub_y * sc, maxw, maxh);
	for(WlSurface *c = surf->sub_above; c != NULL; c = c->sub_next)
		sub_tree_bounds(c, ox + c->sub_x * sc, oy + c->sub_y * sc, maxw, maxh);
}

static void
composite_surface_rec(uint32_t *dst, int cw, int ch, WlSurface *surf, int ox, int oy)
{
	int sc;
	if(surf == NULL)
		return;
	sc = surf->scale > 0 ? surf->scale : 1;

	for(WlSurface *c = surf->sub_below; c != NULL; c = c->sub_next)
		composite_surface_rec(dst, cw, ch, c, ox + c->sub_x * sc, oy + c->sub_y * sc);

	if(surf->pixels != NULL && surf->pix_w > 0 && surf->pix_h > 0){
		int x0 = ox < 0 ? 0 : ox;
		int y0 = oy < 0 ? 0 : oy;
		int x1 = ox + surf->pix_w > cw ? cw : ox + surf->pix_w;
		int y1 = oy + surf->pix_h > ch ? ch : oy + surf->pix_h;
		if(x0 < x1 && y0 < y1){
			int len = x1 - x0;
			for(int y = y0; y < y1; y++){
				const uint32_t *srow = (const uint32_t*)surf->pixels
					+ (size_t)(y - oy) * (size_t)surf->pix_w + (size_t)(x0 - ox);
				uint32_t *drow = dst + (size_t)y * (size_t)cw + (size_t)x0;
				if(!surf->pix_has_alpha){
					memcpy(drow, srow, (size_t)len * sizeof(uint32_t));
				}else{
					for(int i = 0; i < len; i++)
						drow[i] = blend_premul_over(drow[i], srow[i]);
				}
			}
		}
	}

	for(WlSurface *c = surf->sub_above; c != NULL; c = c->sub_next)
		composite_surface_rec(dst, cw, ch, c, ox + c->sub_x * sc, oy + c->sub_y * sc);
}

/* Scale a client-supplied geometry dimension, saturating instead of
 * overflowing int (malicious client: INT32_MAX dims x scale 4). */
static int
geom_dim_clamp(int dim, int sc)
{
	int64_t v = (int64_t)dim * (sc > 0 ? sc : 1);

	if(v < 0)
		return 0;
	if(v > ACME_CLIP_MAX / 4 + 1024 * 1024)
		return ACME_CLIP_MAX / 4 + 1024 * 1024;
	return (int)v;
}

static int
surface_needs_composite(WlSurface *root)
{
	int sc;

	if(root == NULL)
		return 0;
	/* A POPUP stacked above means the slot image is root + overlay:
	 * publishing only the root buffer would blank the popup. */
	if(root->slot != NULL && root->slot->nsurfaces > 1)
		return 1;
	if(root->sub_below != NULL || root->sub_above != NULL || root->pix_has_alpha)
		return 1;
	if(root->geom_set){
		sc = root->scale > 0 ? root->scale : 1;
		if(root->geom_x != 0 || root->geom_y != 0
		|| geom_dim_clamp(root->geom_w, sc) != root->pix_w
		|| geom_dim_clamp(root->geom_h, sc) != root->pix_h)
			return 1;
	}
	return 0;
}

/* Logical placement of a stacked popup within the slot image, honouring
 * the positioner snapshot captured at get_popup(): the anchor selects a
 * point on the anchor rect, gravity which popup edge hugs that point,
 * then positioner offset, finally clamped to stay on the pane. */
static void
popup_place_logical(WlSurface *pop, int slot_lw, int slot_lh, int *plx, int *ply)
{
	int w = pop->pop_w, h = pop->pop_h;
	int ax, ay, x, y;

	if(w <= 0 || h <= 0){
		int s = pop->scale > 0 ? pop->scale : 1;

		w = pop->pix_w / s;
		h = pop->pix_h / s;
	}
	if(w <= 0 || h <= 0){
		if(plx != NULL) *plx = 0;
		if(ply != NULL) *ply = 0;
		return;
	}
	switch(pop->pop_anchor){
	case XDG_POSITIONER_ANCHOR_LEFT:
	case XDG_POSITIONER_ANCHOR_TOP_LEFT:
	case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
		ax = pop->pop_anchor_x;
		break;
	case XDG_POSITIONER_ANCHOR_RIGHT:
	case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
	case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
		ax = pop->pop_anchor_x + pop->pop_anchor_w;
		break;
	default:
		ax = pop->pop_anchor_x + pop->pop_anchor_w / 2;
		break;
	}
	switch(pop->pop_anchor){
	case XDG_POSITIONER_ANCHOR_TOP:
	case XDG_POSITIONER_ANCHOR_TOP_LEFT:
	case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
		ay = pop->pop_anchor_y;
		break;
	case XDG_POSITIONER_ANCHOR_BOTTOM:
	case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
	case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
		ay = pop->pop_anchor_y + pop->pop_anchor_h;
		break;
	default:
		ay = pop->pop_anchor_y + pop->pop_anchor_h / 2;
		break;
	}
	switch(pop->pop_gravity){
	case XDG_POSITIONER_GRAVITY_LEFT:
	case XDG_POSITIONER_GRAVITY_TOP_LEFT:
	case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
		x = ax - w;
		break;
	case XDG_POSITIONER_GRAVITY_RIGHT:
	case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
	case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
		x = ax;
		break;
	default:
		x = ax - w / 2;
		break;
	}
	switch(pop->pop_gravity){
	case XDG_POSITIONER_GRAVITY_TOP:
	case XDG_POSITIONER_GRAVITY_TOP_LEFT:
	case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
		y = ay - h;
		break;
	case XDG_POSITIONER_GRAVITY_BOTTOM:
	case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
	case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
		y = ay;
		break;
	default:
		y = ay - h / 2;
		break;
	}
	x += pop->pop_off_x;
	y += pop->pop_off_y;
	if(x < 0)
		x = 0;
	if(y < 0)
		y = 0;
	if(slot_lw > w && x > slot_lw - w)
		x = slot_lw - w;
	if(slot_lh > h && y > slot_lh - h)
		y = slot_lh - h;
	if(plx != NULL) *plx = x;
	if(ply != NULL) *ply = y;
}

/*
 * ============ popup_buffer_origin: THE one origin ============
 *
 * Returns the logical position of surf's BUFFER (0,0) in ROOT-TOPLEVEL
 * window-geometry coordinates (i.e. pane coordinates: pane (0,0) is the
 * toplevel's xdg_window_geometry origin).
 *
 * xdg-shell contract assembled link by link:
 *   - xdg_popup.configure(cfg_x, cfg_y) positions the popup's window
 *     geometry relative to the PARENT's window geometry;
 *   - a surface's buffer (0,0) sits at its window-geometry origin
 *     MINUS its own geom_x/geom_y (shadows pour out up-left).
 *
 *   origin(pop) = origin(parent) + parent.geom + cfg - pop.geom
 *
 * Single source of truth: composite_slot and handle_pointer_srv both
 * call this, so a shadow margin added on one side can never be
 * forgotten on the other (the "hits register up-left of the menu" bug
 * family).  Submenus accumulate through every popup_parent link.
 */
static void
popup_buffer_origin(WlSlot *sl, WlSurface *surf, int *ox, int *oy)
{
	int x = 0, y = 0;
	int depth = 0;
	WlSurface *s;

	if(ox != NULL) *ox = 0;
	if(oy != NULL) *oy = 0;
	if(sl == NULL || surf == NULL || sl->nsurfaces <= 0)
		return;

	/*
	 * Base toplevel's window geometry sits at pane (0,0), so its
	 * buffer (0,0) is at -base.geom.  For any popup chain
	 * base -> pop1 -> ... -> popK:
	 *   origin(pop1) = origin(base) + base.geom + cfg1 - pop1.geom
	 *                = cfg1 - pop1.geom
	 *   origin(popK) = cfg1 + ... + cfgK - popK.geom
	 * (each intermediate parent.geom cancels its own -geom).
	 */
	if(surf->is_popup){
		for(s = surf; s != NULL && s->is_popup && depth < 32; s = s->popup_parent, depth++){
			x += s->pop_cfg_x;
			y += s->pop_cfg_y;
			if(s->popup_parent == NULL || s->popup_parent == s
			|| s->popup_parent == sl->surfaces[0])
				break;
		}
	}
	if(surf->geom_set){
		x -= surf->geom_x;
		y -= surf->geom_y;
	}
	if(ox != NULL) *ox = x;
	if(oy != NULL) *oy = y;
}

/*
 * Compute + CACHE the configured popup position (parent-geometry-
 * relative) at get_popup/grab/map time: popup_place_logical already
 * yields exactly that (anchor_rect is parent-geometry-relative per
 * spec), clamped to the pane -- and xdg_popup.configure must send the
 * SAME clamped values (clamp at configure, never in draw).
 */
static void
popup_assign_place(WlSlot *sl, WlSurface *pop)
{
	int lw, lh, lx, ly;

	if(sl == NULL || pop == NULL)
		return;
	lw = sl->w > 0 ? sl->w : 800;
	lh = sl->h > 0 ? sl->h : 600;
	popup_place_logical(pop, lw, lh, &lx, &ly);
	pop->pop_cfg_x = lx;
	pop->pop_cfg_y = ly;
}

/*
 * Compatibility shim: buffer origin in BASE-PIXEL units (the unit
 * composite_slot blends in).  Signature unchanged so existing call
 * sites keep compiling; every caller still shares ONE origin.
 */
static void
slot_layer_origin(WlSlot *sl, WlSurface *m, int *ox, int *oy)
{
	WlSurface *base;
	int sc;

	if(ox != NULL) *ox = 0;
	if(oy != NULL) *oy = 0;
	if(sl == NULL || m == NULL || sl->nsurfaces <= 0)
		return;
	base = sl->surfaces[0];
	sc = (base != NULL && base->scale > 0) ? base->scale : 1;
	{
		int lgx, lgy;

		popup_buffer_origin(sl, m, &lgx, &lgy);
		if(ox != NULL) *ox = lgx * sc;
		if(oy != NULL) *oy = lgy * sc;
	}
	m->stk_x = (ox != NULL) ? *ox : m->stk_x;
	m->stk_y = (oy != NULL) ? *oy : m->stk_y;
}

static void
composite_slot(WlSlot *slot, WlSurface *root)
{
	int sc, cw, ch, need;
	WlSurface *base;
	int nlay, i;

	if(slot == NULL || root == NULL)
		return;
	wl_stat_composites++;
	base = (slot->nsurfaces > 0 && slot->surfaces[0] != NULL)
		? slot->surfaces[0] : root;
	sc = base->scale > 0 ? base->scale : 1;
	if(base->geom_set && base->geom_w > 0 && base->geom_h > 0){
		cw = geom_dim_clamp(base->geom_w, sc);
		ch = geom_dim_clamp(base->geom_h, sc);
	}else{
		cw = base->pix_w;
		ch = base->pix_h;
		if(cw <= 1 || ch <= 1){
			int bw = 0, bh = 0;

			sub_tree_bounds(base, 0, 0, &bw, &bh);
			if(bw > cw) cw = bw;
			if(bh > ch) ch = bh;
		}
	}
	if(cw <= 0 || ch <= 0)
		return;
	if((int64_t)cw * ch > (int64_t)(ACME_CLIP_MAX / 4 + 1024 * 1024))
		return;		/* absurd dimensions: client misbehaving */
	need = (size_t)cw * ch * 4;
	pthread_mutex_lock(&slot->pix_mu);
	if(need > slot->pix_cap){
		unsigned char *nb = (unsigned char*)realloc(slot->pixels, (size_t)need);
		if(nb == NULL){
			pthread_mutex_unlock(&slot->pix_mu);
			return;
		}
		slot->pixels = nb;
		slot->pix_cap = need;
	}
	slot->pix_w = cw;
	slot->pix_h = ch;
	nlay = 0;
	if(wl_debug)
		fprintf(stderr,
			"foreign-wl: composite slot=%p buf=(%d,%d) scale=%d"
			" geom=(%d,%d,%d,%d) bufsz=(%d,%d) sub=(%d,%d) trig=%p\n",
			(void*)slot, cw, ch, sc,
			base->geom_set ? base->geom_x : 0,
			base->geom_set ? base->geom_y : 0,
			base->geom_set ? base->geom_w : 0,
			base->geom_set ? base->geom_h : 0,
			base->pix_w, base->pix_h,
			base->sub_below != NULL, base->sub_above != NULL,
			(void*)root);
	{
		uint32_t *dst = (uint32_t*)slot->pixels;
		size_t npix = (size_t)cw * (size_t)ch;

		for(size_t k = 0; k < npix; k++)
			dst[k] = 0xFF000000u;
		/* Paint the ENTIRE stack bottom-up: base tree first, then any
		 * mapped popups blended over it at their placed origins.  A
		 * popup-triggered recomposite must never REPLACE the window
		 * image (that turned the pane black with a lone menu box). */
		for(i = 0; i < slot->nsurfaces; i++){
			WlSurface *m = slot->surfaces[i];
			int mox = 0, moy = 0;

			if(m == NULL || !m->mapped || (m->pix_w <= 0 &&
			!(m->geom_set && m->geom_w > 0)))
				continue;
			slot_layer_origin(slot, m, &mox, &moy);
			if(i > 0 && wl_debug)
				fprintf(stderr,
					"foreign-wl: popup paint surf=%p at=(%d,%d)"
					" sz=(%d,%d)\n",
					(void*)m, mox, moy,
					m->geom_set ? m->geom_w : m->pix_w,
					m->geom_set ? m->geom_h : m->pix_h);
			composite_surface_rec(dst, cw, ch, m, mox, moy);
			nlay++;
		}
		if(nlay == 0)
			composite_surface_rec(dst, cw, ch, root, 0, 0);
	}
	slot->dirty_x0 = 0;
	slot->dirty_y0 = 0;
	slot->dirty_x1 = cw;
	slot->dirty_y1 = ch;
	slot->dirty = 1;
	pthread_mutex_unlock(&slot->pix_mu);
	notify_acme();
}

/* Copies shm buffer into surf->pixels (preserving premul alpha for
 * ARGB8888, forcing opaque for XRGB8888).  Returns 1 if changed. */
static int
copy_shm_to_surface(WlSurface *surf, struct wl_shm_buffer *shm,
	int dx0, int dy0, int dx1, int dy1, int full,
	int *out_resized, int *out_x0, int *out_y0, int *out_x1, int *out_y1)
{
	int w, h, stride, y, resized;
	size_t need;
	int rx0, ry0, rx1, ry1;
	int minx, miny, maxx, maxy;
	uint32_t fmt;
	int has_alpha;
	const unsigned char *src;

	wl_stat_shmcopies++;
	WL_ENTER("shm_copy");
	w = wl_shm_buffer_get_width(shm);
	h = wl_shm_buffer_get_height(shm);
	stride = wl_shm_buffer_get_stride(shm);
	fmt = wl_shm_buffer_get_format(shm);
	if(w <= 0 || h <= 0 || stride < w * 4){
		WL_LEAVE();
		return 0;
	}
	if(fmt != WL_SHM_FORMAT_XRGB8888 && fmt != WL_SHM_FORMAT_ARGB8888){
		WL_LEAVE();
		return 0;
	}
	has_alpha = (fmt == WL_SHM_FORMAT_ARGB8888);
	if((int64_t)w * h > (int64_t)(ACME_CLIP_MAX / 4 + 1024 * 1024)){
		WL_LEAVE();
		return 0;	/* malicious/oversized: refuse rather than overflow */
	}

	need = (size_t)w * h * 4;
	wl_shm_buffer_begin_access(shm);
	src = (const unsigned char*)wl_shm_buffer_get_data(shm);

	resized = (surf->pixels == NULL || surf->pix_w != w || surf->pix_h != h
		|| surf->pix_has_alpha != has_alpha);
	if(need > surf->pix_cap){
		unsigned char *nb = (unsigned char*)realloc(surf->pixels, need);
		if(nb == NULL){
			wl_shm_buffer_end_access(shm);
			WL_LEAVE();
			return 0;
		}
		surf->pixels = nb;
		surf->pix_cap = need;
	}

	if(resized || full){
		rx0 = 0; ry0 = 0; rx1 = w; ry1 = h;
	}else{
		rx0 = dx0 < 0 ? 0 : dx0;
		ry0 = dy0 < 0 ? 0 : dy0;
		rx1 = dx1 > w ? w : dx1;
		ry1 = dy1 > h ? h : dy1;
		if(rx0 >= rx1 || ry0 >= ry1){
			wl_shm_buffer_end_access(shm);
			WL_LEAVE();
			return 0;
		}
	}

	minx = w; miny = h; maxx = 0; maxy = 0;
	for(y = ry0; y < ry1; y++){
		const uint32_t *srow = (const uint32_t*)(src + (size_t)y * stride);
		uint32_t *drow = (uint32_t*)(surf->pixels + (size_t)y * w * 4);
		if(resized){
			if(has_alpha)
				memcpy(drow, srow, (size_t)w * sizeof(uint32_t));
			else
				for(int x = 0; x < w; x++)
					drow[x] = srow[x] | 0xFF000000u;
			minx = 0; miny = 0; maxx = w; maxy = h;
		}else{
			int row_hit = 0;
			for(int x = rx0; x < rx1; x++){
				uint32_t px = has_alpha ? srow[x] : (srow[x] | 0xFF000000u);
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
		surf->pix_w = w;
		surf->pix_h = h;
		surf->pix_has_alpha = has_alpha;
	}
	wl_shm_buffer_end_access(shm);
	WL_LEAVE();

	if(out_resized) *out_resized = resized;
	if(out_x0) *out_x0 = minx;
	if(out_y0) *out_y0 = miny;
	if(out_x1) *out_x1 = maxx;
	if(out_y1) *out_y1 = maxy;
	return resized || (minx < maxx && miny < maxy);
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
cached_buf_clear(WlSurface *surf)
{
	if(surf->cached_buf != NULL){
		wl_list_remove(&surf->cached_buf_listener.link);
		surf->cached_buf = NULL;
	}
}

static void
cached_buf_destroy_cb(struct wl_listener *listener, void *data)
{
	WlSurface *surf = wl_container_of(listener, surf, cached_buf_listener);
	(void)data;
	wl_list_remove(&surf->cached_buf_listener.link);
	surf->cached_buf = NULL;
	surf->cached_buf_set = 0;
}

static void
frame_cb_append_list(WlFrameCb **dst, WlFrameCb **src)
{
	WlFrameCb **tail;
	if(*src == NULL)
		return;
	for(tail = dst; *tail != NULL; tail = &(*tail)->next)
		;
	*tail = *src;
	*src = NULL;
}

static int
frame_cb_count(WlFrameCb *l)
{
	int n = 0;

	for(; l != NULL; l = l->next)
		n++;
	return n;
}

static void
frame_cb_free_list(WlFrameCb **list)
{
	WlFrameCb *cb = *list;
	*list = NULL;
	while(cb != NULL){
		WlFrameCb *next = cb->next;
		if(cb->res != NULL)
			wl_resource_set_user_data(cb->res, NULL);
		free(cb);
		cb = next;
	}
}

static void
frame_cb_destroy_cb(struct wl_resource *res)
{
	WlFrameCb *node = (WlFrameCb*)wl_resource_get_user_data(res);
	if(node != NULL)
		node->res = NULL;
}

static void free_surf_gtk_props(WlSurface *surf);
static void attach_surf_gtk_menu(WlSurface *surf);

static void
surface_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	WlSurface **pp;
	WlSurface *root;
	WlSeatRes *pr;

	if(surf == NULL)
		return;
	root = surface_root(surf);
	pending_buf_clear(surf);
	if(surf->cached_buf != NULL){
		struct wl_resource *old = surf->cached_buf;
		cached_buf_clear(surf);
		wl_buffer_send_release(old);
	}
	if(surf->subsurface_res != NULL){
		wl_resource_set_user_data(surf->subsurface_res, NULL);
		surf->subsurface_res = NULL;
	}
	sub_detach_from_parent(surf);
	while(surf->sub_below != NULL){
		WlSurface *c = surf->sub_below;
		surf->sub_below = c->sub_next;
		c->sub_parent = NULL;
		c->sub_next = NULL;
		c->sub_in_above = 0;
	}
	while(surf->sub_above != NULL){
		WlSurface *c = surf->sub_above;
		surf->sub_above = c->sub_next;
		c->sub_parent = NULL;
		c->sub_next = NULL;
		c->sub_in_above = 0;
	}
	if(surf->xdg_toplevel != NULL){
		wl_resource_set_user_data(surf->xdg_toplevel, NULL);
		surf->xdg_toplevel = NULL;
	}
	if(surf->xdg_surface != NULL){
		wl_resource_set_user_data(surf->xdg_surface, NULL);
		surf->xdg_surface = NULL;
	}
	if(surf->xdg_popup != NULL){
		wl_resource_set_user_data(surf->xdg_popup, NULL);
		xdg_popup_send_popup_done(surf->xdg_popup);
		surf->xdg_popup = NULL;
	}
	if(surf->appmenu_res != NULL){
		wl_resource_set_user_data(surf->appmenu_res, NULL);
		surf->appmenu_res = NULL;
	}
	if(surf->gtk_surf_res != NULL){
		wl_resource_set_user_data(surf->gtk_surf_res, NULL);
		surf->gtk_surf_res = NULL;
	}
	free_surf_gtk_props(surf);
	if(surf->slot != NULL && surf->slot->nsurfaces > 0
	&& surf->slot->surfaces[0] == surf && surf->slot->menu != NULL)
		foreign_menu_clear(surf->slot->menu);
	free(surf->appmenu_service);
	free(surf->appmenu_path);
	surf->appmenu_service = NULL;
	surf->appmenu_path = NULL;
	free(surf->title);
	free(surf->app_id);
	surf->title = NULL;
	surf->app_id = NULL;
	for(WlSurface *s = wl_surfaces; s != NULL; s = s->next){
		if(s->tl_parent == surf)
			s->tl_parent = NULL;
		if(s->popup_parent == surf)
			s->popup_parent = NULL;
		if(s->pending_sub_sibling == surf){
			s->pending_sub_sibling = NULL;
			s->pending_sub_place = 0;
		}
	}
	for(pr = wl_pointers; pr != NULL; pr = pr->next){
		if(pr->entered_surf == res)
			pr->entered_surf = NULL;
		if(pr->focus_res == res){
			pr->focus_res = NULL;
			pr->enter_serial = 0;
		}
	}
	for(pp = &wl_surfaces; *pp != NULL; pp = &(*pp)->next){
		if(*pp == surf){
			*pp = surf->next;
			break;
		}
	}
	if(surf->slot != NULL)
		slot_detach_surface(surf);
	if(root != NULL && root != surf && root->slot != NULL
	&& root == slot_top_surface(root->slot))
		composite_slot(root->slot, root);
	free(surf->input_ops);
	free(surf->pending_input_ops);
	free(surf->cached_input_ops);
	free(surf->pixels);
	frame_cb_free_list(&surf->frame_cbs);
	frame_cb_free_list(&surf->pending_frame_cbs);
	frame_cb_free_list(&surf->cached_frame_cbs);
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
	node->next = surf->pending_frame_cbs;
	surf->pending_frame_cbs = node;
	wl_resource_set_implementation(cbres, NULL, node, frame_cb_destroy_cb);
}

static void surface_set_opaque(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg)
{ (void)c; (void)r; (void)reg; }
static void
surface_set_input_region(struct wl_client *c, struct wl_resource *r,
	struct wl_resource *region_res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	if(surf == NULL)
		return;
	/* Snapshot immediately: Firefox destroys the wl_region right
	 * after this call, before committing. */
	free(surf->pending_input_ops);
	surf->pending_input_ops = NULL;
	surf->pending_ninput_ops = 0;
	surf->pending_input_dirty = 1;
	if(region_res == NULL){
		surf->pending_input_set = 0;	/* infinite */
		return;
	}
	surf->pending_input_set = 1;
	{
		WlRegion *reg = (WlRegion*)wl_resource_get_user_data(region_res);
		if(reg != NULL && reg->nops > 0){
			surf->pending_input_ops = (WlRegionOp*)malloc(
				(size_t)reg->nops * sizeof(*surf->pending_input_ops));
			if(surf->pending_input_ops != NULL){
				memcpy(surf->pending_input_ops, reg->ops,
					(size_t)reg->nops * sizeof(*surf->pending_input_ops));
				surf->pending_ninput_ops = reg->nops;
			}
		}
	}
}

/* ---------- toplevel adoption ---------- */

static void
pick_surface_name(WlSurface *surf, pid_t cpid, char *out, size_t outsz)
{
	const char *name = NULL;
	char comm[64];
	size_t i;

	if(surf->app_id != NULL && surf->app_id[0] != '\0')
		name = surf->app_id;
	else if(surf->title != NULL && surf->title[0] != '\0')
		name = surf->title;
	if(name == NULL && cpid > 0){
		char path[64];
		FILE *fp;
		snprintf(path, sizeof path, "/proc/%d/comm", (int)cpid);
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
		unsigned char ch = (unsigned char)name[i];
		out[i] = (ch <= ' ' || ch == 0x7f) ? '-' : (char)ch;
	}
	out[i] = '\0';
}

static WlSlot*
alloc_adopted_slot(WlSurface *surf, pid_t cpid)
{
	WlSlot *s;
	char name[128];

	s = (WlSlot*)calloc(1, sizeof *s);
	if(s == NULL)
		return NULL;
	pthread_mutex_init(&s->prim_mu, NULL);
	pthread_cond_init(&s->prim_cond, NULL);
	pthread_mutex_init(&s->pix_mu, NULL);
	s->refs = 1;	/* transferred to Acme via wl_pollnew() */
	s->wl_status_fd = -1;
	s->wl_err_fd = -1;
	s->xwl_stop_pipe[0] = -1;
	s->xwl_stop_pipe[1] = -1;
	s->w = 640;
	s->h = 480;
	s->visible = 1;
	s->auto_adopted = 1;
	s->menu = foreign_menu_create();
	pick_surface_name(surf, cpid, name, sizeof name);
	s->title = strdup(name);
	return s;
}

/*
 * Attach an xdg_toplevel surface to an Embed window.  Order of
 * preference: explicit child/modal dialogs (set_parent) allocate their
 * own auto-adopted Acme panes; a pre-allocated empty Embed slot matching
 * the client's pid/pgrp adopts it; otherwise the surface gets a fresh
 * auto-adopted window queued for Acme.
 */
static void
bind_toplevel_surface(WlSurface *surf)
{
	struct wl_client *client;
	pid_t cpid = 0;
	WlSlot *slot = NULL, *s, *empty_pid = NULL, *empty_any = NULL;
	int from_bound_app = 0, is_new = 0;

	if(surf == NULL || surf->xdg_toplevel == NULL || surf->slot != NULL)
		return;
	client = wl_resource_get_client(surf->res);
	wl_client_get_credentials(client, &cpid, NULL, NULL);

	/* 1. Child/modal dialogs get their own auto-adopted Acme pane */
	if(surf->tl_parent != NULL){
		slot = alloc_adopted_slot(surf, cpid);
		is_new = (slot != NULL);
	}

	/* 2. Match a pre-allocated empty Embed slot, or create a new Embed window */
	if(slot == NULL){
		pthread_mutex_lock(&slot_mu);
		for(s = wl_slots; s != NULL; s = s->next){
			if(s->destroying)
				continue;
			if(s->nsurfaces == 0){
				if(pid_matches_slot(cpid, s)){
					empty_pid = s;
					break;
				}
				/* A virgin pre-allocated Embed, or one whose app is
				 * STILL RUNNING (wl_status_fd >= 0) after handing off:
				 * the incoming main window must adopt it rather than
				 * spawning an auto-adopted duplicate beside a blank
				 * original pane. */
				if(empty_any == NULL && !s->auto_adopted && !s->xwl_active
				&& (!s->ever_mapped || s->wl_status_fd >= 0))
					empty_any = s;
			}else{
				if(wl_resource_get_client(s->surfaces[0]->res) == client
				|| pid_matches_slot(cpid, s))
					from_bound_app = 1;
			}
		}
		pthread_mutex_unlock(&slot_mu);

		if(empty_pid != NULL){
			slot = empty_pid;
		}else if(from_bound_app || empty_any == NULL){
			slot = alloc_adopted_slot(surf, cpid);
			is_new = (slot != NULL);
		}else{
			slot = empty_any;
		}
	}

	if(slot == NULL || slot->nsurfaces >= 8)
		return;

	{
		WlSurface *prev = slot_top_surface(slot);
		int was_focused = (focused_slot == slot);
		if(prev != NULL){
			if(was_focused)
				send_kbd_leave(slot);
			if(hovered_slot == slot)
				send_ptr_leave_surf(slot, prev);
		}
		slot->surfaces[slot->nsurfaces++] = surf;
		surf->slot = slot;
		slot->ever_mapped = 1;
		send_configure_surface(surf);
		if(slot->wl_grace_timer != NULL){
			wl_event_source_remove(slot->wl_grace_timer);
			slot->wl_grace_timer = NULL;
		}
		if(slot->nsurfaces == 1 && surf->appmenu_service != NULL
		&& surf->appmenu_path != NULL && slot->menu != NULL)
			foreign_menu_set_dbusmenu(slot->menu,
				surf->appmenu_service, surf->appmenu_path);
		if(slot->nsurfaces == 1)
			attach_surf_gtk_menu(surf);
		if(was_focused)
			send_kbd_enter(slot);
	}

	if(is_new){
		pthread_mutex_lock(&slot_mu);
		slot->next = wl_slots;
		wl_slots = slot;
		if(pending_tail != NULL)
			pending_tail->pending_next = slot;
		else
			pending_head = slot;
		pending_tail = slot;
		pthread_mutex_unlock(&slot_mu);
		notify_acme();
	}

	if(wl_debug)
		fprintf(stderr, "foreign-wl: bound surf=%p slot=%p auto=%d pid=%d cpid=%d (%dx%d) nsurf=%d\n",
			(void*)surf, (void*)slot, slot->auto_adopted,
			(int)slot->pid, (int)cpid, slot->w, slot->h, slot->nsurfaces);
}

/* Adopt a freshly-committed pending input region (ops ownership
 * transfers); 'set' false means infinite/full-surface input. */
static void
apply_input_region_state(WlSurface *surf, int set,
	WlRegionOp **ops_src, int *nops_src)
{
	free(surf->input_ops);
	surf->input_ops = NULL;
	surf->ninput_ops = 0;
	if(!set){
		surf->input_region_set = 0;
		free(*ops_src);
		*ops_src = NULL;
		*nops_src = 0;
		return;
	}
	surf->input_region_set = 1;
	surf->input_ops = *ops_src;
	surf->ninput_ops = *nops_src;
	*ops_src = NULL;
	*nops_src = 0;
}

static int subsurface_apply_parent_commit(WlSurface *parent, int *armed_frames);

static int
subsurface_apply_cached(WlSurface *surf, int *armed_frames)
{
	int changed = 0;

	if(surf == NULL)
		return 0;
	if(surf->has_cached_state){
		surf->has_cached_state = 0;
		wl_cached_cbs_peak_decay += surf->n_cached_cbs;
		if(surf->cached_input_dirty){
			/* Flag (not cached_input_set == 1) drives this: a synced
			 * subsurface resetting its region to INFINITE via
			 * set_input_region(NULL) clears cached_input_set, and
			 * testing THAT skipped the apply forever. */
			surf->cached_input_dirty = 0;
			apply_input_region_state(surf, surf->cached_input_set,
				&surf->cached_input_ops, &surf->n_cached_input_ops);
			surf->cached_input_set = 0;
		}
		if(surf->cached_buf_set){
			struct wl_resource *buf = surf->cached_buf;
			cached_buf_clear(surf);
			surf->cached_buf_set = 0;
			if(buf != NULL){
				struct wl_shm_buffer *shm = wl_shm_buffer_get(buf);
				if(shm != NULL){
					if(copy_shm_to_surface(surf, shm,
						surf->cached_dmg_x0, surf->cached_dmg_y0,
						surf->cached_dmg_x1, surf->cached_dmg_y1,
						surf->cached_dmg_full,
						NULL, NULL, NULL, NULL, NULL)){
						changed = 1;
						surf->mapped = 1;
					}
				}
				wl_buffer_send_release(buf);
			}else{
				if(surf->pix_w > 0 || surf->pix_h > 0)
					changed = 1;
				surf->pix_w = 0;
				surf->pix_h = 0;
				surf->mapped = 0;
			}
		}
		surf->cached_dmg_x0 = 0x7fffffff;
		surf->cached_dmg_y0 = 0x7fffffff;
		surf->cached_dmg_x1 = 0;
		surf->cached_dmg_y1 = 0;
		surf->cached_dmg_full = 0;
		if(surf->cached_frame_cbs != NULL){
			frame_cb_append_list(&surf->frame_cbs, &surf->cached_frame_cbs);
			if(armed_frames != NULL)
				*armed_frames = 1;
		}
		surf->n_cached_cbs = 0;
	}
	return changed;
}

/* Flush any newly-effectively-desync descendants: a desync child of a
 * node that just became desync must not stay blocked on cached state */
static void
subsurface_flush_desync_tree(WlSurface *surf, int *armed_frames)
{
	int i;
	WlSurface *kids[64];
	int nkids = 0;

	if(surf == NULL)
		return;
	for(WlSurface *c = surf->sub_below; c != NULL && nkids < 64; c = c->sub_next)
		kids[nkids++] = c;
	for(WlSurface *c = surf->sub_above; c != NULL && nkids < 64; c = c->sub_next)
		kids[nkids++] = c;

	for(i = 0; i < nkids; i++){
		WlSurface *c = kids[i];

		if(!surface_is_effectively_sync(c) && subsurface_apply_cached(c, armed_frames)){
			WlSurface *root = surface_root(c);
			if(root != NULL && root->slot != NULL
			&& root == slot_top_surface(root->slot))
				composite_slot(root->slot, root);
		}
		subsurface_flush_desync_tree(c, armed_frames);
	}
}

static int
subsurface_apply_parent_commit(WlSurface *parent, int *armed_frames)
{
	WlSurface *kids[64];
	int nkids = 0, i, changed = 0;

	for(WlSurface *c = parent->sub_below; c != NULL && nkids < 64; c = c->sub_next)
		kids[nkids++] = c;
	for(WlSurface *c = parent->sub_above; c != NULL && nkids < 64; c = c->sub_next)
		kids[nkids++] = c;

	for(i = 0; i < nkids; i++){
		WlSurface *c = kids[i];
		if(c->pending_sub_pos){
			if(c->sub_x != c->pending_sub_x || c->sub_y != c->pending_sub_y)
				changed = 1;
			c->sub_x = c->pending_sub_x;
			c->sub_y = c->pending_sub_y;
			c->pending_sub_pos = 0;
		}
		if(c->pending_sub_place != 0){
			sub_apply_place(parent, c);
			changed = 1;
		}
		if(subsurface_apply_cached(c, armed_frames))
			changed = 1;
		/* Recurse: a SYNCED intermediate parent makes ITS children
		 * sync too (effectively-sync chain), so grandchildren cache
		 * their own commits and must flush when the ancestor's
		 * parent commits -- depth-1-only left them painted-once-then-
		 * frozen. */
		if(subsurface_apply_parent_commit(c, armed_frames))
			changed = 1;
	}
	return changed;
}

static void
surface_commit(struct wl_client *c, struct wl_resource *r)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	int dx0, dy0, dx1, dy1, full;
	int null_attach = 0, pix_changed = 0, resized = 0;
	int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
	int child_changed = 0, armed_frames = 0;
	int detached = 0;
	int geom_changed = 0;
	(void)c;

	wl_stat_commits++;
	if(surf == NULL)
		return;
	if(surf->xdg_toplevel != NULL && surf->slot == NULL)
		bind_toplevel_surface(surf);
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

	if(surface_is_effectively_sync(surf)){
		/* Cache state until the parent commits */
		if(full)
			surf->cached_dmg_full = 1;
		else if(dx0 < dx1 && dy0 < dy1){
			if(dx0 < surf->cached_dmg_x0) surf->cached_dmg_x0 = dx0;
			if(dy0 < surf->cached_dmg_y0) surf->cached_dmg_y0 = dy0;
			if(dx1 > surf->cached_dmg_x1) surf->cached_dmg_x1 = dx1;
			if(dy1 > surf->cached_dmg_y1) surf->cached_dmg_y1 = dy1;
		}
		if(surf->pending_buf_set){
			struct wl_resource *buf = surf->pending_buf;

			pending_buf_clear(surf);
			surf->pending_buf_set = 0;
			if(surf->cached_buf != NULL && surf->cached_buf != buf){
				struct wl_resource *old = surf->cached_buf;
				cached_buf_clear(surf);
				wl_buffer_send_release(old);
			}else{
				cached_buf_clear(surf);
			}
			surf->cached_buf = buf;
			surf->cached_buf_set = 1;
			if(buf != NULL){
				surf->cached_buf_listener.notify = cached_buf_destroy_cb;
				wl_resource_add_destroy_listener(buf, &surf->cached_buf_listener);
			}
		}
		if(surf->pending_input_dirty){
			free(surf->cached_input_ops);
			surf->cached_input_ops = surf->pending_input_ops;
			surf->n_cached_input_ops = surf->pending_ninput_ops;
			surf->cached_input_dirty = 1;
			surf->cached_input_set = surf->pending_input_set;
			surf->pending_input_ops = NULL;
			surf->pending_ninput_ops = 0;
			surf->pending_input_dirty = 0;
		}
		frame_cb_append_list(&surf->cached_frame_cbs, &surf->pending_frame_cbs);
		{
			/* Bound the cached frame-callback list: while a synced
			 * subsurface outruns its parent (WebRender every scroll
			 * tick, parent momentarily quiescent) callbacks piled up
			 * without limit; the eventual promote paid O(n) and the
			 * pacing degrade collapsed GTK's frame clock (progressive
			 * 250->570ms dispatch stalls, then presentation stop).
			 * Clients pace fine on a handful of dones, so retire the
			 * surplus immediately. */
			WlFrameCb **pp;
			int excess;

			surf->n_cached_cbs = frame_cb_count(surf->cached_frame_cbs);
			excess = surf->n_cached_cbs - 4;
			if(excess > 0){
				pp = &surf->cached_frame_cbs;
				while(excess > 0 && *pp != NULL){
					WlFrameCb *cb = *pp;

					*pp = cb->next;
					if(cb->res != NULL){
						wl_callback_send_done(cb->res, now_ms());
						wl_resource_set_user_data(cb->res, NULL);
						wl_resource_destroy(cb->res);
					}
					free(cb);
					wl_cached_cbs_retired++;
					surf->n_cached_cbs--;
					excess--;
				}
				surf->n_cached_cbs = frame_cb_count(surf->cached_frame_cbs);
			}
			if(surf->n_cached_cbs > wl_cached_cbs_peak)
				wl_cached_cbs_peak = surf->n_cached_cbs;
		}
		surf->has_cached_state = 1;
		return;
	}

	if(surf->pending_geom_set){
		if(!surf->geom_set
		|| surf->geom_x != surf->pending_geom_x
		|| surf->geom_y != surf->pending_geom_y
		|| surf->geom_w != surf->pending_geom_w
		|| surf->geom_h != surf->pending_geom_h)
			geom_changed = 1;
		surf->geom_set = 1;
		surf->geom_x = surf->pending_geom_x;
		surf->geom_y = surf->pending_geom_y;
		surf->geom_w = surf->pending_geom_w;
		surf->geom_h = surf->pending_geom_h;
		surf->pending_geom_set = 0;
	}

	if(surf->pending_input_dirty){
		apply_input_region_state(surf, surf->pending_input_set,
			&surf->pending_input_ops, &surf->pending_ninput_ops);
		surf->pending_input_dirty = 0;
	}

	if(surf->pending_buf_set){
		struct wl_resource *buf = surf->pending_buf;

		pending_buf_clear(surf);
		surf->pending_buf_set = 0;
		null_attach = (buf == NULL);
		if(buf != NULL){
			struct wl_shm_buffer *shm = wl_shm_buffer_get(buf);
			if(shm != NULL){
				pix_changed = copy_shm_to_surface(surf, shm,
					dx0, dy0, dx1, dy1, full,
					&resized, &cx0, &cy0, &cx1, &cy1);
				/* mapped ONLY when the pixels really landed:
				 * format/refusal paths previously lit 'mapped'
				 * with an unpainted surface behind it. */
				if(pix_changed)
					surf->mapped = 1;
			}
			wl_buffer_send_release(buf);
		}else{
			if(surf->pix_w > 0 || surf->pix_h > 0)
				pix_changed = 1;
			surf->pix_w = 0;
			surf->pix_h = 0;
		}
	}

	child_changed = subsurface_apply_parent_commit(surf, &armed_frames);
	if(surf->pending_frame_cbs != NULL){
		frame_cb_append_list(&surf->frame_cbs, &surf->pending_frame_cbs);
		armed_frames = 1;
	}

	/* Unmap on attach(NULL) + commit for secondary surfaces and mapped
	 * auto-adopted single-surface panes (e.g. modal dialogs) */
	if(null_attach && surf->slot != NULL){
		if(surf->slot->nsurfaces > 1
		|| (surf->slot->auto_adopted && surf->mapped)){
			surf->mapped = 0;
			slot_detach_surface(surf);
			detached = 1;
		}else{
			surf->mapped = 0;
		}
	}
	if(!detached){
		/* Push-on-map: a popup that commits a buffer while unstacked		 * joins the slot stack WITHOUT stealing pointer/keyboard
		 * focus.  Only xdg_popup.grab() (arriving later or never)
		 * adds focus side effects -- this branch merely makes the
		 * menu VISIBLE.  Covers GTK/Firefox paths where grab is
		 * withheld or delayed past the first commit. */
		if(surf->xdg_popup != NULL && surf->slot == NULL && surf->mapped
		&& surf->pix_w > 0 && surf->popup_parent != NULL
		&& surf->popup_parent->slot != NULL){
			WlSlot *pslot = surf->popup_parent->slot;

			if(pslot->nsurfaces < 8){
				pslot->surfaces[pslot->nsurfaces++] = surf;
				surf->slot = pslot;
				popup_assign_place(pslot, surf);
				if(wl_debug)
					fprintf(stderr,
						"foreign-wl: popup map push surf=%p"
						" buf=(%d,%d) at=(%d,%d) n=%d\n",
						(void*)surf, surf->pix_w, surf->pix_h,
						surf->pop_cfg_x, surf->pop_cfg_y,
						pslot->nsurfaces);
				composite_slot(pslot, slot_top_surface(pslot));
			}
		}
		WlSurface *root = surface_root(surf);
		/* Painting must not hinge on being TOP: while a popup sits at
		 * surfaces[1], root (surfaces[0]) commits used to be dropped
		 * and the base window froze underneath the menu.  Instead:
		 * single-surface roots keep the cheap publish path; stacked
		 * roots repaint (fast path publishes only the base layer and
		 * is CROPPED to the pane, so compositing is required to blend
		 * the popup over it). */
		if(root != NULL && root->slot != NULL){
			if(surface_needs_composite(root) || child_changed || geom_changed || surf != root){
				if(pix_changed || child_changed || geom_changed || null_attach)
					slot_request_paint(root->slot);
			}else if(pix_changed){
				if(resized)
					publish_surface_to_slot(root->slot, root, 0, 0,
						root->pix_w, root->pix_h, 1);
				else
					publish_surface_to_slot(root->slot, root,
						cx0, cy0, cx1, cy1, 0);
			}
		}
	}

	if(armed_frames || surf->frame_cbs != NULL)
		arm_frame_timer();
	WL_LEAVE();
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
	surface_set_input_region,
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
	surf->cached_dmg_x0 = 0x7fffffff;
	surf->cached_dmg_y0 = 0x7fffffff;
	surf->cached_dmg_full = 1;
	surf->next = wl_surfaces;
	wl_surfaces = surf;
	wl_resource_set_implementation(sres, &surface_impl, surf, surface_destroy_cb);
}

static void
compositor_create_region(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	WlRegion *reg = (WlRegion*)calloc(1, sizeof *reg);
	struct wl_resource *rres;

	if(reg == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	rres = wl_resource_create(client, &wl_region_interface,
		wl_resource_get_version(res), id);
	if(rres == NULL){
		free(reg);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(rres, &region_iface, reg, region_destroy_cb);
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

static void pos_destroy(struct wl_client *c, struct wl_resource *r);
static void pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h);
static void pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h);
static void pos_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a);
static void pos_set_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g);
static void pos_set_constraint(struct wl_client *c, struct wl_resource *r, uint32_t ca);
static void pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y);

/* Placement intent captured from xdg_positioner; handed to the popup
 * at get_popup so the compositor can honour where the client WANTS
 * the menu (anchor rect + gravity + offset are parent-surface-local). */
typedef struct WlPosIntent {
	int32_t		w, h;		/* requested menu size */
	int32_t		ar_x, ar_y, ar_w, ar_h;	/* anchor rect (parent-local) */
	uint32_t	anchor, gravity, constraint;
	int32_t		off_x, off_y;
} WlPosIntent;

/* Runs however the positioner ends: explicit destroy OR client going
 * away without destroying it (the leak path: pi was only reachable via
 * the request handler before). */
static void
pos_intent_destroy_cb(struct wl_resource *res)
{
	free(wl_resource_get_user_data(res));
}

static void
pos_destroy(struct wl_client *c, struct wl_resource *r)
{
	WlPosIntent *pi = (WlPosIntent*)wl_resource_get_user_data(r);

	(void)c;
	free(pi);
	wl_resource_set_user_data(r, NULL);	/* cb frees, not twice */
	wl_resource_destroy(r);
}

static void
pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
	WlPosIntent *pi = (WlPosIntent*)wl_resource_get_user_data(r);
	(void)c;
	if(pi != NULL){
		pi->w = w;
		pi->h = h;
	}
}

static void
pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r,
	int32_t x, int32_t y, int32_t w, int32_t h)
{
	WlPosIntent *pi = (WlPosIntent*)wl_resource_get_user_data(r);
	(void)c;
	if(pi != NULL){
		pi->ar_x = x;
		pi->ar_y = y;
		pi->ar_w = w;
		pi->ar_h = h;
	}
}

static void
pos_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a)
{
	WlPosIntent *pi = (WlPosIntent*)wl_resource_get_user_data(r);
	(void)c;
	if(pi != NULL)
		pi->anchor = a;
}

static void
pos_set_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g)
{
	WlPosIntent *pi = (WlPosIntent*)wl_resource_get_user_data(r);
	(void)c;
	if(pi != NULL)
		pi->gravity = g;
}

static void
pos_set_constraint(struct wl_client *c, struct wl_resource *r, uint32_t ca)
{
	WlPosIntent *pi = (WlPosIntent*)wl_resource_get_user_data(r);
	(void)c;
	if(pi != NULL)
		pi->constraint = ca;
}

static void
pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
	WlPosIntent *pi = (WlPosIntent*)wl_resource_get_user_data(r);
	(void)c;
	if(pi != NULL){
		pi->off_x = x;
		pi->off_y = y;
	}
}

static const struct xdg_positioner_interface positioner_impl = {
	pos_destroy,
	pos_set_size,
	pos_set_anchor_rect,
	pos_set_anchor,
	pos_set_gravity,
	pos_set_constraint,
	pos_set_offset
};

static void
xdgp_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	if(surf != NULL && surf->xdg_popup == res){
		surf->xdg_popup = NULL;
		slot_detach_surface(surf);
	}
}

static void
toplevel_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	if(surf != NULL && surf->xdg_toplevel == res){
		WlSurface *s;
		for(s = wl_surfaces; s != NULL; s = s->next)
			if(s->tl_parent == surf)
				s->tl_parent = NULL;
		surf->xdg_toplevel = NULL;
		surf->configured = 0;	/* a reused wl_surface needs a fresh xdg_surface.configure */
		surf->geom_set = 0;
		surf->pending_geom_set = 0;
		surf->mapped = 0;
		slot_detach_surface(surf);
	}
}

static void tl_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }

static void
tl_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	WlSurface *psurf = p ? (WlSurface*)wl_resource_get_user_data(p) : NULL;
	(void)c;
	if(surf != NULL)
		surf->tl_parent = psurf;
}

static void
tl_set_title(struct wl_client *c, struct wl_resource *r, const char *t)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	if(surf == NULL)
		return;
	free(surf->title);
	surf->title = (t != NULL && t[0] != '\0') ? strdup(t) : NULL;
}

static void
tl_set_app_id(struct wl_client *c, struct wl_resource *r, const char *a)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	if(surf == NULL)
		return;
	free(surf->app_id);
	surf->app_id = (a != NULL && a[0] != '\0') ? strdup(a) : NULL;
}

static void tl_show_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, int32_t x, int32_t y) { (void)c;(void)r;(void)s;(void)ser;(void)x;(void)y; }
static void tl_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) { (void)c;(void)r;(void)s;(void)ser; }
static void tl_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, uint32_t e) { (void)c;(void)r;(void)s;(void)ser;(void)e; }
static void tl_set_max(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c;(void)r;(void)w;(void)h; }
static void tl_set_min(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c;(void)r;(void)w;(void)h; }
static void tl_set_maximized(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void tl_unset_maximized(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }

/* Pane-local fullscreen: flag the surface and IMMEDIATELY re-configure
 * with the same (non-zero!) pane dims -- the client learns its
 * fullscreen target size is exactly the Embed pane. */
static void
tl_set_fullscreen(struct wl_client *c, struct wl_resource *r,
	struct wl_resource *output)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);

	(void)c;
	(void)output;
	if(surf == NULL || surf->slot == NULL)
		return;
	surf->fullscreen = 1;
	if(wl_debug)
		fprintf(stderr, "foreign-wl: toplevel fullscreen ON surf=%p\n", (void*)surf);
	send_configure_surface(surf);
	slot_request_paint(surf->slot);
}

static void
tl_unset_fullscreen(struct wl_client *c, struct wl_resource *r)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);

	(void)c;
	if(surf == NULL || surf->slot == NULL)
		return;
	surf->fullscreen = 0;
	if(wl_debug)
		fprintf(stderr, "foreign-wl: toplevel fullscreen OFF surf=%p\n", (void*)surf);
	send_configure_surface(surf);
	slot_request_paint(surf->slot);
}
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
	if(surf != NULL && surf->xdg_surface == res){
		surf->xdg_surface = NULL;
		surf->configured = 0;	/* fresh configure on re-create */
		surf->geom_set = 0;
		surf->pending_geom_set = 0;
	}
}

static void xdgs_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static void
xdgs_get_toplevel(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	struct wl_resource *tres;

	(void)client;
	tres = wl_resource_create(client, &xdg_toplevel_interface,
		wl_resource_get_version(res), id);
	if(tres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(tres, &toplevel_impl, surf, toplevel_destroy_cb);
	if(surf != NULL)
		surf->xdg_toplevel = tres;
}

static void
xdgp_destroy(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static void
xdgp_grab(struct wl_client *client, struct wl_resource *res,
	struct wl_resource *seat, uint32_t serial)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	WlSlot *slot;
	(void)seat; (void)serial;

	if(surf == NULL){
		if(wl_debug)
			fprintf(stderr, "foreign-wl: popup grab rejected: no surf\n");
		return;
	}
	slot = (surf->popup_parent != NULL && surf->popup_parent->slot != NULL)
		? surf->popup_parent->slot : match_slot_for_client(client);
	if(slot == NULL || slot->nsurfaces >= 8){
		if(wl_debug)
			fprintf(stderr,
				"foreign-wl: popup grab rejected: slot=%p n=%d\n",
				(void*)slot, slot != NULL ? slot->nsurfaces : -1);
		return;
	}
	/* Two legitimate arrivals:
	 *  - unstacked popup: grab pushes it onto the slot stack AND
	 *    transfers pointer/keyboard focus into it;
	 *  - push-on-map beat us here (client committed a buffer before
	 *    calling grab): the popup is already visible via surfaces[];
	 *    this call now only INSTALLS THE GRAB (grab_surf + focus
	 *    transfer).  Early-returning meant no grab Surf at all --
	 *    click-outside dismissal and item hover never routed. */
	if(surf->slot == slot){
		if(wl_debug)
			fprintf(stderr,
				"foreign-wl: popup grab (already stacked) surf=%p\n",
				(void*)surf);
		slot->grab_surf = surf;
		if(focused_slot == slot && surf != slot_top_surface(slot)){
			send_kbd_leave(slot);
			send_kbd_enter(slot);	/* enter goes to new top (the popup) */
		}
		if(hovered_slot == slot)
			hovered_slot = NULL;	/* re-hit-test next motion */
		return;
	}
	if(wl_debug)
		fprintf(stderr, "foreign-wl: popup grab accepted surf=%p parent=%p\n",
			(void*)surf, (void*)surf->popup_parent);
	popup_assign_place(slot, surf);
	slot->grab_surf = surf;

	{
		WlSurface *prev = slot_top_surface(slot);
		int was_focused = (focused_slot == slot);
		if(prev != NULL){
			if(was_focused)
				send_kbd_leave(slot);
			if(hovered_slot == slot)
				send_ptr_leave_surf(slot, prev);
		}
		slot->surfaces[slot->nsurfaces++] = surf;
		surf->slot = slot;
		if(wl_debug)
			fprintf(stderr, "foreign-wl: popup grab push surf=%p n=%d\n",
				(void*)surf, slot->nsurfaces);
		if(was_focused)
			send_kbd_enter(slot);
	}
}

static void
xdgp_reposition(struct wl_client *client, struct wl_resource *res,
	struct wl_resource *pos, uint32_t token)
{
	(void)client; (void)res; (void)pos; (void)token;
}

static const struct xdg_popup_interface xdg_popup_impl = {
	xdgp_destroy,
	xdgp_grab,
	xdgp_reposition
};

static void
xdgs_get_popup(struct wl_client *client, struct wl_resource *res,
	uint32_t id, struct wl_resource *parent_res, struct wl_resource *pos_res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	WlSurface *psurf = parent_res ? (WlSurface*)wl_resource_get_user_data(parent_res) : NULL;
	struct wl_resource *pres;
	(void)pos_res;

	pres = wl_resource_create(client, &xdg_popup_interface,
		wl_resource_get_version(res), id);
	if(pres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	WlPosIntent *pi = (pos_res != NULL)
		? (WlPosIntent*)wl_resource_get_user_data(pos_res) : NULL;

	if(surf != NULL){
		WlSlot *slot = (psurf != NULL && psurf->slot != NULL)
			? psurf->slot : match_slot_for_client(client);
		surf->xdg_popup = pres;
		surf->popup_parent = psurf;
		surf->is_popup = 1;
		if(pi != NULL){
			if(pi != NULL){
				surf->pop_w = pi->w;
				surf->pop_h = pi->h;
				surf->pop_anchor_x = pi->ar_x;
				surf->pop_anchor_y = pi->ar_y;
				surf->pop_anchor_w = pi->ar_w;
				surf->pop_anchor_h = pi->ar_h;
				surf->pop_anchor = pi->anchor;
				surf->pop_gravity = pi->gravity;
				surf->pop_off_x = pi->off_x;
				surf->pop_off_y = pi->off_y;
			}
		}
		if(wl_debug)
			fprintf(stderr,
				"foreign-wl: get_popup surf=%p parent=%p slot=%p"
				" size=(%d,%d) anchor_rect=(%d,%d,%d,%d)"
				" anchor=%u gravity=%u adj=%u off=(%d,%d)\n",
				(void*)surf, (void*)psurf, (void*)slot,
				surf->pop_w, surf->pop_h,
				surf->pop_anchor_x, surf->pop_anchor_y,
				surf->pop_anchor_w, surf->pop_anchor_h,
				surf->pop_anchor, surf->pop_gravity,
				pi != NULL ? pi->constraint : 0,
				surf->pop_off_x, surf->pop_off_y);
		if(slot != NULL){
			/* Advertise the CLIENT'S OWN requested size (clamped to
			 * the pane), not the slot size: configuring slot-sized
			 * made Firefox map a full-window popup surface before
			 * shrinking to the menu.  Configure immediately so GTK3
			 * doesn't stall, but do NOT push onto the slot stack
			 * here: only grab()/map-push admit it, so tooltips
			 * never steal pointer or keyboard focus. */
			int pw = surf->pop_w > 0 ? surf->pop_w
				: (slot->w > 0 ? slot->w : 400);
			int ph = surf->pop_h > 0 ? surf->pop_h
				: (slot->h > 0 ? slot->h : 300);

			if(slot->w > 0 && pw > slot->w)
				pw = slot->w;
			if(slot->h > 0 && ph > slot->h)
				ph = slot->h;
			/* Position ONCE, here, clamped to the pane; the very
			 * same numbers are drawn and hit-tested (via
			 * popup_buffer_origin) and re-sent verbatim to the
			 * client.  xdg_popup.configure coordinates are
			 * PARENT-GEOMETRY-relative; positioner inputs are
			 * already logical -- no scale factor touches them. */
			popup_assign_place(slot, surf);
			xdg_popup_send_configure(pres,
				surf->pop_cfg_x, surf->pop_cfg_y, pw, ph);
			xdg_surface_send_configure(res, wl_display_next_serial(wl_dpy));
		}
	}
	wl_resource_set_implementation(pres, &xdg_popup_impl, surf, xdgp_destroy_cb);
}

static void
xdgs_set_geom(struct wl_client *c, struct wl_resource *r,
	int32_t x, int32_t y, int32_t w, int32_t h)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(r);
	(void)c;
	if(surf == NULL || w <= 0 || h <= 0)
		return;
	surf->pending_geom_x = x;
	surf->pending_geom_y = y;
	surf->pending_geom_w = w;
	surf->pending_geom_h = h;
	surf->pending_geom_set = 1;
}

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
	WlPosIntent *pi = (WlPosIntent*)calloc(1, sizeof *pi);
	struct wl_resource *pres = wl_resource_create(client, &xdg_positioner_interface,
		wl_resource_get_version(res), id);
	if(pi == NULL || pres == NULL){
		free(pi);
		if(pres != NULL)
			wl_resource_destroy(pres);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(pres, &positioner_impl, pi, pos_intent_destroy_cb);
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

/* ---------- org_kde_kwin_appmenu_manager (v2) ---------- */

static void
appmenu_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	if(surf != NULL && surf->appmenu_res == res){
		surf->appmenu_res = NULL;
		free(surf->appmenu_service);
		free(surf->appmenu_path);
		surf->appmenu_service = NULL;
		surf->appmenu_path = NULL;
		if(surf->slot != NULL && surf->slot->nsurfaces > 0
		&& surf->slot->surfaces[0] == surf && surf->slot->menu != NULL)
			foreign_menu_clear(surf->slot->menu);
	}
}

static void
appmenu_set_address(struct wl_client *client, struct wl_resource *res,
	const char *service_name, const char *object_path)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	(void)client;
	if(surf == NULL)
		return;
	free(surf->appmenu_service);
	free(surf->appmenu_path);
	surf->appmenu_service = service_name ? strdup(service_name) : NULL;
	surf->appmenu_path = object_path ? strdup(object_path) : NULL;
	if(wl_debug)
		fprintf(stderr, "foreign-wl: appmenu set_address(%s, %s)\n",
			service_name ? service_name : "", object_path ? object_path : "");
	if(surf->slot != NULL && surf->slot->nsurfaces > 0
	&& surf->slot->surfaces[0] == surf && surf->slot->menu != NULL
	&& surf->appmenu_service != NULL && surf->appmenu_path != NULL)
		foreign_menu_set_dbusmenu(surf->slot->menu,
			surf->appmenu_service, surf->appmenu_path);
}

static void
appmenu_release(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static const struct org_kde_kwin_appmenu_interface appmenu_impl = {
	appmenu_set_address,
	appmenu_release
};

static void
appmenu_mgr_create(struct wl_client *client, struct wl_resource *res,
	uint32_t id, struct wl_resource *surface_res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(surface_res);
	struct wl_resource *ares;

	ares = wl_resource_create(client, &org_kde_kwin_appmenu_interface,
		wl_resource_get_version(res), id);
	if(ares == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	if(surf != NULL){
		if(surf->appmenu_res != NULL)
			wl_resource_set_user_data(surf->appmenu_res, NULL);
		surf->appmenu_res = ares;
	}
	wl_resource_set_implementation(ares, &appmenu_impl, surf, appmenu_destroy_cb);
}

static void
appmenu_mgr_release(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static const struct org_kde_kwin_appmenu_manager_interface appmenu_mgr_impl = {
	appmenu_mgr_create,
	appmenu_mgr_release
};

static void
bind_appmenu_mgr(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res;
	(void)data;
	if(version > 2)
		version = 2;
	res = wl_resource_create(client, &org_kde_kwin_appmenu_manager_interface, version, id);
	if(res != NULL)
		wl_resource_set_implementation(res, &appmenu_mgr_impl, NULL, NULL);
}

/* ---------- gtk_shell1 / gtk_surface1 (v4) ---------- */

static void
free_surf_gtk_props(WlSurface *surf)
{
	free(surf->gtk_bus_name);     surf->gtk_bus_name = NULL;
	free(surf->gtk_menubar_path); surf->gtk_menubar_path = NULL;
	free(surf->gtk_appmenu_path); surf->gtk_appmenu_path = NULL;
	free(surf->gtk_win_path);     surf->gtk_win_path = NULL;
	free(surf->gtk_app_path);     surf->gtk_app_path = NULL;
}

static void
attach_surf_gtk_menu(WlSurface *surf)
{
	if(surf == NULL || surf->slot == NULL || surf->slot->menu == NULL)
		return;
	if(surf->slot->nsurfaces == 0 || surf->slot->surfaces[0] != surf)
		return;
	if(surf->gtk_bus_name == NULL)
		return;
	if(surf->gtk_menubar_path == NULL && surf->gtk_appmenu_path == NULL)
		return;
	foreign_menu_set_gtk(surf->slot->menu,
		surf->gtk_bus_name,
		surf->gtk_menubar_path,
		surf->gtk_appmenu_path,
		surf->gtk_win_path,
		surf->gtk_app_path);
}

static void
gtk_surface_destroy_cb(struct wl_resource *res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	if(surf != NULL && surf->gtk_surf_res == res){
		surf->gtk_surf_res = NULL;
		free_surf_gtk_props(surf);
		if(surf->slot != NULL && surf->slot->nsurfaces > 0
		&& surf->slot->surfaces[0] == surf && surf->slot->menu != NULL)
			foreign_menu_clear(surf->slot->menu);
	}
}

static void
gtk_surf_set_dbus_properties(struct wl_client *client, struct wl_resource *res,
	const char *application_id, const char *app_menu_path,
	const char *menubar_path, const char *window_object_path,
	const char *application_object_path, const char *unique_bus_name)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(res);
	(void)client; (void)application_id;
	if(surf == NULL)
		return;
	free_surf_gtk_props(surf);
	if(unique_bus_name != NULL && unique_bus_name[0] != '\0')
		surf->gtk_bus_name = strdup(unique_bus_name);
	if(menubar_path != NULL && menubar_path[0] == '/')
		surf->gtk_menubar_path = strdup(menubar_path);
	if(app_menu_path != NULL && app_menu_path[0] == '/')
		surf->gtk_appmenu_path = strdup(app_menu_path);
	if(window_object_path != NULL && window_object_path[0] == '/')
		surf->gtk_win_path = strdup(window_object_path);
	if(application_object_path != NULL && application_object_path[0] == '/')
		surf->gtk_app_path = strdup(application_object_path);

	if(wl_debug)
		fprintf(stderr, "foreign-wl: gtk_surface set_dbus_properties(bus=%s mb=%s am=%s win=%s app=%s)\n",
			surf->gtk_bus_name ? surf->gtk_bus_name : "",
			surf->gtk_menubar_path ? surf->gtk_menubar_path : "",
			surf->gtk_appmenu_path ? surf->gtk_appmenu_path : "",
			surf->gtk_win_path ? surf->gtk_win_path : "",
			surf->gtk_app_path ? surf->gtk_app_path : "");

	attach_surf_gtk_menu(surf);
}

static void gtk_surf_set_modal(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void gtk_surf_unset_modal(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void gtk_surf_present(struct wl_client *c, struct wl_resource *r, uint32_t t) { (void)c; (void)r; (void)t; }
static void gtk_surf_request_focus(struct wl_client *c, struct wl_resource *r, const char *s) { (void)c; (void)r; (void)s; }
static void gtk_surf_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }

static const struct gtk_surface1_interface gtk_surface_impl = {
	gtk_surf_set_dbus_properties,
	gtk_surf_set_modal,
	gtk_surf_unset_modal,
	gtk_surf_present,
	gtk_surf_request_focus,
	gtk_surf_release
};

static void
gtk_shell_get_gtk_surface(struct wl_client *client, struct wl_resource *res,
	uint32_t id, struct wl_resource *surface_res)
{
	WlSurface *surf = (WlSurface*)wl_resource_get_user_data(surface_res);
	struct wl_resource *gres;

	gres = wl_resource_create(client, &gtk_surface1_interface,
		wl_resource_get_version(res), id);
	if(gres == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	if(surf != NULL){
		if(surf->gtk_surf_res != NULL)
			wl_resource_set_user_data(surf->gtk_surf_res, NULL);
		surf->gtk_surf_res = gres;
	}
	wl_resource_set_implementation(gres, &gtk_surface_impl, surf, gtk_surface_destroy_cb);
}

static void gtk_shell_set_startup_id(struct wl_client *c, struct wl_resource *r, const char *s) { (void)c; (void)r; (void)s; }
static void gtk_shell_system_bell(struct wl_client *c, struct wl_resource *r, struct wl_resource *s) { (void)c; (void)r; (void)s; }
static void gtk_shell_notify_launch(struct wl_client *c, struct wl_resource *r, const char *s) { (void)c; (void)r; (void)s; }

static const struct gtk_shell1_interface gtk_shell_impl = {
	gtk_shell_get_gtk_surface,
	gtk_shell_set_startup_id,
	gtk_shell_system_bell,
	gtk_shell_notify_launch
};

static void
bind_gtk_shell(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res;
	(void)data;
	if(version > 4)
		version = 4;
	res = wl_resource_create(client, &gtk_shell1_interface, version, id);
	if(res != NULL){
		wl_resource_set_implementation(res, &gtk_shell_impl, NULL, NULL);
		gtk_shell1_send_capabilities(res,
			GTK_SHELL1_CAPABILITY_GLOBAL_APP_MENU |
			GTK_SHELL1_CAPABILITY_GLOBAL_MENU_BAR);
	}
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
		"Acme", "Embed", WL_OUTPUT_TRANSFORM_NORMAL);
	wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
		1920, 1080, 60000);
	if(version >= WL_OUTPUT_SCALE_SINCE_VERSION)
		wl_output_send_scale(res, 1);
	if(version >= WL_OUTPUT_DONE_SINCE_VERSION)
		wl_output_send_done(res);
}

/* ---------- wl_data_device_manager (v3) + clipboard sync ---------- */

static int
mime_text_prio(const char *mime)
{
	if(mime == NULL)
		return 0;
	if(strcmp(mime, "text/plain;charset=utf-8") == 0)
		return 3;
	if(strcmp(mime, "UTF8_STRING") == 0)
		return 2;
	if(strcmp(mime, "text/plain") == 0)
		return 1;
	if(strcmp(mime, "STRING") == 0 || strcmp(mime, "TEXT") == 0)
		return 1;
	return 0;
}

static int
clip_writer_cb(int fd, uint32_t mask, void *data)
{
	WlClipWriter *w = (WlClipWriter*)data;
	ssize_t n;

	if(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
		goto done;
	while(w->off < w->len){
		n = write(fd, w->buf + w->off, w->len - w->off);
		if(n > 0){
			w->off += (size_t)n;
			continue;
		}
		if(n < 0 && errno == EINTR)
			continue;
		if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return 0;
		break;
	}
done:
	if(w->src != NULL)
		wl_event_source_remove(w->src);
	close(w->fd);
	free(w->buf);
	free(w);
	return 0;
}

static void
send_clip_to_fd(int fd)
{
	char *copy = NULL;
	size_t len = 0, off = 0;

	pthread_mutex_lock(&clip_mu);
	if(clip_buf != NULL && clip_len > 0){
		copy = (char*)malloc(clip_len);
		if(copy != NULL){
			memcpy(copy, clip_buf, clip_len);
			len = clip_len;
		}
	}
	pthread_mutex_unlock(&clip_mu);

	if(copy == NULL || len == 0){
		close(fd);
		return;
	}

	set_nonblock_cloexec(fd);
	while(off < len){
		ssize_t n = write(fd, copy + off, len - off);
		if(n > 0){
			off += (size_t)n;
			continue;
		}
		if(n < 0 && errno == EINTR)
			continue;
		if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)){
			WlClipWriter *w = (WlClipWriter*)calloc(1, sizeof *w);
			if(w != NULL){
				w->fd = fd;
				w->buf = copy;
				w->off = off;
				w->len = len;
				w->src = wl_event_loop_add_fd(wl_loop, fd,
					WL_EVENT_WRITABLE, clip_writer_cb, w);
				if(w->src != NULL)
					return;
				free(w);
			}
		}
		break;
	}
	free(copy);
	close(fd);
}

/* ---------- wl_data_offer ---------- */

/* The offer's user data IS its owning device, but a device can create
 * several offers over its lifetime: each new offer DETACHES the old one
 * first (set user data NULL), so a still-alive older offer can never
 * dereference a freed WlDataDev after data_device_destroy_cb. */
static void
data_offer_destroy_cb(struct wl_resource *res)
{
	WlDataDev *d = (WlDataDev*)wl_resource_get_user_data(res);
	if(d != NULL && d->cur_offer == res)
		d->cur_offer = NULL;
	wl_resource_set_user_data(res, NULL);
}

static void
data_offer_accept(struct wl_client *c, struct wl_resource *r,
	uint32_t ser, const char *mime)
{ (void)c; (void)r; (void)ser; (void)mime; }

static void
data_offer_receive(struct wl_client *c, struct wl_resource *r,
	const char *mime, int32_t fd)
{
	(void)c; (void)r;
	if(wl_debug)
		fprintf(stderr, "foreign-wl: data_offer.receive mime='%s'\n",
			mime ? mime : "");
	if(mime_text_prio(mime) == 0){
		close(fd);
		return;
	}
	send_clip_to_fd(fd);
}

static void
data_offer_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static void
data_offer_finish(struct wl_client *c, struct wl_resource *r)
{ (void)c; (void)r; }

static void
data_offer_set_actions(struct wl_client *c, struct wl_resource *r,
	uint32_t dnd_actions, uint32_t pref)
{ (void)c; (void)r; (void)dnd_actions; (void)pref; }

static const struct wl_data_offer_interface data_offer_impl = {
	data_offer_accept,
	data_offer_receive,
	data_offer_destroy,
	data_offer_finish,
	data_offer_set_actions
};

/* Deliver the current clipboard selection to a specific client's wl_data_device(s) */
static void
send_selection_to_client(struct wl_client *client)
{
	WlDataDev *d;
	int has_clip;

	if(client == NULL)
		return;
	pthread_mutex_lock(&clip_mu);
	has_clip = (clip_buf != NULL && clip_len > 0);
	pthread_mutex_unlock(&clip_mu);
	if(wl_debug)
		fprintf(stderr, "foreign-wl: send_selection client=%p has_clip=%d\n",
			(void*)client, has_clip);

	for(d = wl_data_devices; d != NULL; d = d->next){
		struct wl_resource *offer;
		if(d->client != client)
			continue;
		if(!has_clip){
			wl_data_device_send_selection(d->res, NULL);
			d->cur_offer = NULL;
			continue;
		}
		offer = wl_resource_create(client, &wl_data_offer_interface,
			wl_resource_get_version(d->res), 0);
		if(offer == NULL)
			continue;
		/* Detach any previous offer pointing back at us before it is
		 * replaced: otherwise its destroy callback would poke a
		 * device that may already be freed. */
		if(d->cur_offer != NULL)
			wl_resource_set_user_data(d->cur_offer, NULL);
		wl_resource_set_implementation(offer, &data_offer_impl, d, data_offer_destroy_cb);
		d->cur_offer = offer;
		wl_data_device_send_data_offer(d->res, offer);
		wl_data_offer_send_offer(offer, "text/plain;charset=utf-8");
		wl_data_offer_send_offer(offer, "UTF8_STRING");
		wl_data_offer_send_offer(offer, "text/plain");
		wl_data_device_send_selection(d->res, offer);
	}
}

/* ---------- Async reader for Wayland client -> Acme clipboard ---------- */

static int
clip_read_cb(int fd, uint32_t mask, void *data)
{
	WlClipReader *r = (WlClipReader*)data;
	char tmp[4096];
	ssize_t n;

	for(;;){
		n = read(fd, tmp, sizeof tmp);
		if(n > 0){
			size_t add = (size_t)n;
			if(r->len + add > ACME_CLIP_MAX)
				add = (r->len < ACME_CLIP_MAX) ? (ACME_CLIP_MAX - r->len) : 0;
			if(add > 0){
				if(r->len + add + 1 > r->cap){
					size_t ncap = r->cap ? r->cap * 2 : 4096;
					char *nb;
					while(ncap < r->len + add + 1)
						ncap *= 2;
					nb = (char*)realloc(r->buf, ncap);
					if(nb == NULL)
						goto finish;
					r->buf = nb;
					r->cap = ncap;
				}
				memcpy(r->buf + r->len, tmp, add);
				r->len += add;
				r->buf[r->len] = '\0';
			}
			continue;
		}
		if(n < 0 && errno == EINTR)
			continue;
		if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)){
			if(!(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
				return 0;
		}
		break;
	}

finish:
	if(r->src != NULL)
		wl_event_source_remove(r->src);
	close(r->fd);

	if(r->buf != NULL && r->len > 0){
		pthread_mutex_lock(&clip_mu);
		free(clip_buf);
		clip_buf = r->buf;
		clip_len = r->len;
		clip_from_wl_dirty = 1;
		clip_gen++;
		pthread_mutex_unlock(&clip_mu);
		r->buf = NULL;
		wake_xwl_slots_for_clip();
		cancel_clip_restore();
		if(clip_restore_timer != NULL){
			wl_event_source_remove(clip_restore_timer);
			clip_restore_timer = NULL;
		}
		if(wl_debug)
			fprintf(stderr, "foreign-wl: clipboard <- client (%zu bytes)\n", clip_len);
		notify_acme();
		if(focused_slot != NULL && slot_top_surface(focused_slot) != NULL){
			struct wl_client *fc = wl_resource_get_client(slot_top_surface(focused_slot)->res);
			if(wl_sel_source == NULL || wl_sel_source->client != fc)
				send_selection_to_client(fc);
		}
	}
	free(r->buf);
	free(r);
	return 0;
}

static void
request_selection_from_source(WlDataSource *src)
{
	int pfd[2];
	WlClipReader *r;

	if(src == NULL || src->res == NULL || src->best_mime == NULL)
		return;
	if(pipe(pfd) < 0)
		return;
	set_nonblock_cloexec(pfd[0]);
	fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

	r = (WlClipReader*)calloc(1, sizeof *r);
	if(r == NULL){
		close(pfd[0]);
		close(pfd[1]);
		return;
	}
	r->fd = pfd[0];
	r->src = wl_event_loop_add_fd(wl_loop, pfd[0], WL_EVENT_READABLE, clip_read_cb, r);
	if(r->src == NULL){
		close(pfd[0]);
		close(pfd[1]);
		free(r);
		return;
	}

	wl_data_source_send_send(src->res, src->best_mime, pfd[1]);
	close(pfd[1]); /* client owns its dup'd fd; close ours so EOF arrives */
}

/* ---------- wl_data_source ---------- */

static void
data_source_destroy_cb(struct wl_resource *res)
{
	WlDataSource *src = (WlDataSource*)wl_resource_get_user_data(res);
	if(src == NULL)
		return;
	if(wl_sel_source == src)
		wl_sel_source = NULL;
	free(src->best_mime);
	free(src);
}

static void
data_source_offer(struct wl_client *client, struct wl_resource *res, const char *mime)
{
	WlDataSource *src = (WlDataSource*)wl_resource_get_user_data(res);
	int prio = mime_text_prio(mime);
	(void)client;
	if(src == NULL || prio <= src->best_prio)
		return;
	free(src->best_mime);
	src->best_mime = strdup(mime);
	src->best_prio = prio;
}

static void
data_source_destroy(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static void
data_source_set_actions(struct wl_client *client, struct wl_resource *res, uint32_t actions)
{ (void)client; (void)res; (void)actions; }

static const struct wl_data_source_interface data_source_impl = {
	data_source_offer,
	data_source_destroy,
	data_source_set_actions
};

/* ---------- wl_data_device ---------- */

static void
data_device_destroy_cb(struct wl_resource *res)
{
	WlDataDev *d = (WlDataDev*)wl_resource_get_user_data(res);
	WlDataDev **pp;
	if(d == NULL)
		return;
	if(d->cur_offer != NULL)
		wl_resource_set_user_data(d->cur_offer, NULL);
	for(pp = &wl_data_devices; *pp != NULL; pp = &(*pp)->next){
		if(*pp == d){
			*pp = d->next;
			break;
		}
	}
	free(d);
}

static void
data_device_start_drag(struct wl_client *c, struct wl_resource *r,
	struct wl_resource *s, struct wl_resource *o, struct wl_resource *i, uint32_t ser)
{ (void)c; (void)r; (void)s; (void)o; (void)i; (void)ser; }

static void
data_device_set_selection(struct wl_client *client, struct wl_resource *res,
	struct wl_resource *source_res, uint32_t serial)
{
	WlDataSource *src = source_res ? (WlDataSource*)wl_resource_get_user_data(source_res) : NULL;
	(void)client; (void)res; (void)serial;

	if(wl_sel_source != NULL && wl_sel_source != src){
		wl_data_source_send_cancelled(wl_sel_source->res);
		wl_sel_source = NULL;
	}
	wl_sel_source = src;
	if(src != NULL)
		request_selection_from_source(src);
}

static void
data_device_release(struct wl_client *client, struct wl_resource *res)
{ (void)client; wl_resource_destroy(res); }

static const struct wl_data_device_interface data_device_impl = {
	data_device_start_drag,
	data_device_set_selection,
	data_device_release
};

static void
data_mgr_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	WlDataSource *src = (WlDataSource*)calloc(1, sizeof *src);
	struct wl_resource *sres;
	if(src == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	sres = wl_resource_create(client, &wl_data_source_interface,
		wl_resource_get_version(res), id);
	if(sres == NULL){
		free(src);
		wl_client_post_no_memory(client);
		return;
	}
	src->res = sres;
	src->client = client;
	wl_resource_set_implementation(sres, &data_source_impl, src, data_source_destroy_cb);
}

static void
data_mgr_get_device(struct wl_client *client, struct wl_resource *res,
	uint32_t id, struct wl_resource *seat_res)
{
	WlDataDev *d = (WlDataDev*)calloc(1, sizeof *d);
	struct wl_resource *dres;
	(void)seat_res;
	if(d == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	dres = wl_resource_create(client, &wl_data_device_interface,
		wl_resource_get_version(res), id);
	if(dres == NULL){
		free(d);
		wl_client_post_no_memory(client);
		return;
	}
	d->client = client;
	d->res = dres;
	d->next = wl_data_devices;
	wl_data_devices = d;
	wl_resource_set_implementation(dres, &data_device_impl, d, data_device_destroy_cb);

	/* If this client already has keyboard focus, deliver current selection immediately */
	if(focused_slot != NULL && slot_top_surface(focused_slot) != NULL
	&& wl_resource_get_client(slot_top_surface(focused_slot)->res) == client)
		send_selection_to_client(client);
}

static const struct wl_data_device_manager_interface data_mgr_impl = {
	data_mgr_create_source,
	data_mgr_get_device
};

static void
bind_data_device_mgr(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *res;
	(void)data;
	if(version > 3)
		version = 3;
	res = wl_resource_create(client, &wl_data_device_manager_interface, version, id);
	if(res != NULL)
		wl_resource_set_implementation(res, &data_mgr_impl, NULL, NULL);
}

/* ---------- zwp_primary_selection_device_manager_v1 ---------- */

typedef struct WlPrimSource WlPrimSource;
struct WlPrimSource
{
	struct wl_resource	*res;
	WlSlot			*slot;
	char			mime[64];
	int			mime_rank; /* 3=utf8, 2=UTF8_STRING, 1=text/plain */
};

static void
prim_source_offer(struct wl_client *client, struct wl_resource *res, const char *mime)
{
	WlPrimSource *ps = (WlPrimSource*)wl_resource_get_user_data(res);
	int rank = 0;

	(void)client;
	if(ps == NULL || mime == NULL)
		return;
	if(strcmp(mime, "text/plain;charset=utf-8") == 0)
		rank = 3;
	else if(strcmp(mime, "UTF8_STRING") == 0)
		rank = 2;
	else if(strcmp(mime, "text/plain") == 0)
		rank = 1;
	if(rank > ps->mime_rank){
		ps->mime_rank = rank;
		snprintf(ps->mime, sizeof ps->mime, "%s", mime);
	}
}

static void
prim_source_destroy_req(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static const struct zwp_primary_selection_source_v1_interface prim_source_impl = {
	prim_source_offer,
	prim_source_destroy_req,
};

static void
prim_source_res_destroy(struct wl_resource *res)
{
	WlPrimSource *ps = (WlPrimSource*)wl_resource_get_user_data(res);
	if(ps != NULL){
		if(ps->slot != NULL){
			if(ps->slot->prim_source == res){
				ps->slot->prim_source = NULL;
				ps->slot->prim_mime[0] = '\0';
			}
			slot_unref(ps->slot);
		}
		free(ps);
	}
}

static void
prim_dev_set_selection(struct wl_client *client, struct wl_resource *res,
	struct wl_resource *source, uint32_t serial)
{
	WlSlot *s = match_slot_for_client(client);

	(void)res; (void)serial;
	if(s == NULL)
		return;
	if(source == NULL){
		s->prim_source = NULL;
		s->prim_mime[0] = '\0';
		return;
	}else{
		WlPrimSource *ps = (WlPrimSource*)wl_resource_get_user_data(source);
		if(ps != NULL && ps->mime_rank > 0){
			if(ps->slot != s){
				if(ps->slot != NULL)
					slot_unref(ps->slot);
				ps->slot = s;
				slot_ref(s);
			}
			s->prim_source = source;
			snprintf(s->prim_mime, sizeof s->prim_mime, "%s", ps->mime);
		}
	}
}

static void
prim_dev_destroy(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static const struct zwp_primary_selection_device_v1_interface prim_dev_impl = {
	prim_dev_set_selection,
	prim_dev_destroy,
};

static void
prim_mgr_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
	struct wl_resource *r;
	WlPrimSource *ps;

	r = wl_resource_create(client, &zwp_primary_selection_source_v1_interface,
		wl_resource_get_version(res), id);
	if(r == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	ps = (WlPrimSource*)calloc(1, sizeof *ps);
	if(ps == NULL){
		wl_resource_destroy(r);
		wl_client_post_no_memory(client);
		return;
	}
	ps->res = r;
	wl_resource_set_implementation(r, &prim_source_impl, ps, prim_source_res_destroy);
}

static void
prim_mgr_get_device(struct wl_client *client, struct wl_resource *res,
	uint32_t id, struct wl_resource *seat)
{
	struct wl_resource *r;

	(void)seat;
	r = wl_resource_create(client, &zwp_primary_selection_device_v1_interface,
		wl_resource_get_version(res), id);
	if(r == NULL){
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &prim_dev_impl, NULL, NULL);
}

static void
prim_mgr_destroy(struct wl_client *client, struct wl_resource *res)
{
	(void)client;
	wl_resource_destroy(res);
}

static const struct zwp_primary_selection_device_manager_v1_interface prim_mgr_impl = {
	prim_mgr_create_source,
	prim_mgr_get_device,
	prim_mgr_destroy,
};

static void
bind_primary_selection_mgr(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *r;
	(void)data;
	r = wl_resource_create(client, &zwp_primary_selection_device_manager_v1_interface,
		version < 1 ? version : 1, id);
	if(r != NULL)
		wl_resource_set_implementation(r, &prim_mgr_impl, NULL, NULL);
}

/* ---------- wl_seat / wl_pointer / wl_keyboard ---------- */

static ulong n_set_cursor;
static struct wl_resource *last_cur_surf;

static void
ptr_set_cursor(struct wl_client *c, struct wl_resource *r,
	uint32_t ser, struct wl_resource *s, int32_t hx, int32_t hy)
{
	WlSeatRes *pr;

	/* Clients MAY mix set_cursor and set_shape.  A set_cursor(NULL)
	 * is a HIDE (e.g. Konsole hiding the mouse cursor on every
	 * keystroke!) so s is legitimately NULL and must never be passed
	 * to wl_resource_get_user_data().  Also, even when s != NULL, s
	 * is the cursor surface (no slot) -- clear cursor_is_shape on the
	 * pointer's focused pane surface via pr->focus_res. */
	pr = find_seat_res(wl_pointers, r);
	if(pr != NULL && pr->focus_res != NULL){
		WlSurface *focus = (WlSurface*)wl_resource_get_user_data(pr->focus_res);

		if(focus != NULL && focus->slot != NULL)
			focus->slot->cursor_is_shape = 0;
	}
	(void)c; (void)ser;
	/* Rate-limit: surface changes plus every 64th sample.  GTK emits
	 * set_cursor as a REACTION to enter/motion -- it is the cheapest
	 * proof that the client's input stack is consuming our events. */
	n_set_cursor++;
	if(wl_debug && (s != last_cur_surf || (n_set_cursor & 63) == 1)){
		last_cur_surf = s;
		fprintf(stderr,
			"foreign-wl: set_cursor cl=%p res=%p n=%lu surf=%p hotspot=(%d,%d)\n",
			(void*)c, (void*)r, n_set_cursor, (void*)s, hx, hy);
	}
}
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
	/* NOTE: a client may legitimately bind wl_pointer several times
	 * (GDK's device vs. in-process co-consumers), each at its own
	 * negotiated version.  The objects are INDEPENDENT proxies and
	 * destruction of one is INVISIBLE to the client -- destroying the
	 * "duplicate" severs whichever consumer lost the race and leaves
	 * the client expecting input through a dead proxy (observed:
	 * enter/button streamed flawlessly, client utterly inert, zero
	 * set_cursor acks).  So: never destroy on rebind; append and let
	 * event delivery fan out to every proxy of this client. */
	node = (WlSeatRes*)calloc(1, sizeof *node);
	if(node == NULL){
		wl_resource_destroy(pres);
		wl_client_post_no_memory(client);
		return;
	}
	node->client = client;
	node->res = pres;
	node->next = wl_pointers;
	wl_pointers = node;
	wl_resource_set_implementation(pres, &pointer_impl, &wl_pointers, seat_res_destroy);
	if(wl_debug)
		fprintf(stderr, "foreign-wl: seat.get_pointer cl=%p res=%p ver=%u\n",
			(void*)client, (void*)pres, wl_resource_get_version(pres));

	if(hovered_slot != NULL && hovered_slot->visible && slot_top_surface(hovered_slot) != NULL
	&& wl_resource_get_client(slot_top_surface(hovered_slot)->res) == client){
		WlSurface *top = slot_top_surface(hovered_slot);
		int px = (hovered_slot->has_last_xy ? hovered_slot->last_x : 0)
			+ (top->geom_set ? top->geom_x : 0);
		int py = (hovered_slot->has_last_xy ? hovered_slot->last_y : 0)
			+ (top->geom_set ? top->geom_y : 0);
		int lx = px, ly = py;
		WlSurface *target = pick_pointer_surface(top, px, py, &lx, &ly);

		if(target == NULL){
			target = top;
			lx = px; ly = py;
		}
		ensure_ptr_enter_res(node, target->res, lx, ly);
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
	if(node == NULL){
		wl_resource_destroy(kres);
		wl_client_post_no_memory(client);
		return;
	}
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

	/* Late-bound keyboard: if we already hold keyboard focus on this
	 * client, deliver wl_keyboard.enter + modifiers right away */
	if(focused_slot != NULL && slot_top_surface(focused_slot) != NULL
	&& wl_resource_get_client(slot_top_surface(focused_slot)->res) == client){
		struct wl_array keys;

		wl_array_init(&keys);
		wl_keyboard_send_enter(kres, wl_display_next_serial(wl_dpy),
			slot_top_surface(focused_slot)->res, &keys);
		wl_array_release(&keys);
		send_modifiers_to_client(client);
	}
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
	WL_ENTER("handle_key");
	atomic_set_u32(&wl_last_input_ms, now_ms());
	uint32_t evdev, t, serial;
	struct wl_client *client;
	WlSeatRes *kr;
	int i;

	if(pressed < 0){
		t = now_ms();
		client = (focused_slot != NULL && slot_top_surface(focused_slot) != NULL)
			? wl_resource_get_client(slot_top_surface(focused_slot)->res) : NULL;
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
		WL_LEAVE();
		return;
	}

	evdev = sdl_scancode_to_evdev(scancode);
	if(evdev == 0){
		WL_LEAVE();
		return;
	}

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

	if(focused_slot == NULL || slot_top_surface(focused_slot) == NULL){
		WL_LEAVE();
		return;
	}
	client = wl_resource_get_client(slot_top_surface(focused_slot)->res);
	if(wl_debug)
		fprintf(stderr, "foreign-wl: key surf=%p n=%d code=%u %s\n",
			(void*)slot_top_surface(focused_slot),
			focused_slot->nsurfaces, evdev, pressed ? "down" : "up");
	t = now_ms();
	serial = wl_display_next_serial(wl_dpy);
	for(kr = wl_keyboards; kr != NULL; kr = kr->next){
		if(kr->client == client)
			wl_keyboard_send_key(kr->res, serial, t, evdev,
				pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
	}
	send_modifiers_to_client(client);
	WL_LEAVE();
}

static void
handle_pointer_srv(WlSlot *slot, int x, int y, int buttons, int wheel)
{
	WL_ENTER("handle_pointer");
	struct wl_client *client;
	WlSurface *top, *target;
	int lx = x, ly = y;
	int mox = 0, moy = 0;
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
		WL_LEAVE();
		return;
	}
	top = slot_top_surface(slot);
	if(!slot->visible || top == NULL){
		WL_LEAVE();
		return;
	}
	{
		/* Layered hit-test, top-down through the slot stack: popups
		 * accept pointers only inside their placed rect (their local
		 * origin comes from the SAME slot_layer_origin used when
		 * painting), the base layer covers the whole pane.  Legacy
		 * behaviour (single-layer slots) is exactly layer 0. */
		int i, sc0;

		sc0 = (slot->nsurfaces > 0 && slot->surfaces[0] != NULL
			&& slot->surfaces[0]->scale > 0)
			? slot->surfaces[0]->scale : 1;
		target = NULL;
		for(i = slot->nsurfaces - 1; i >= 0 && target == NULL; i--){
			WlSurface *m = slot->surfaces[i];
			int msc = m->scale > 0 ? m->scale : 1;
			int lw, lh, tbx, tby, tx, ty, rx, ry;
			WlSurface *leaf;

			if(m == NULL || !m->mapped || (m->pix_w <= 0 &&
			!(m->geom_set && m->geom_w > 0)))
				continue;
			slot_layer_origin(slot, m, &mox, &moy);
			if(m == slot->grab_surf){
				/* Active xdg_popup.grab(): the popup OWNS the
				 * pointer wherever it roams -- this mirrors real
				 * compositor grab semantics and GTK's expectation.
				 * Locals may lie outside the menu rect (legal);
				 * Firefox uses exactly those to detect dismiss
				 * gestures and suspend item hover.  Routing
				 * outside-hover to the base instead made the menu
				 * hallucinate a pointer while the user hovered
				 * left/above it. */
				target = m;
				lx = x - mox / sc0;
				ly = y - moy / sc0;
				if(wl_debug)
					fprintf(stderr,
						"foreign-wl: popwalk surf=%p GRAB-route"
						" local=(%d,%d)\n", (void*)m, lx, ly);
				break;
			}
			/* Hit-test against the BUFFER rect (origin from the
			 * shared helper, extents = mapped pixels/logical
			 * scale).  The old [geom_x, geom_x+gw) window-
			 * geometry intersection REJECTED buffer areas
			 * left/above geom (shadow) even though the shadow
			 * is visible & often interactive, and let the
			 * up-left hit bias through when geom != 0.  Input
			 * restrictions stay with surface_input_contains. */
			lw = m->pix_w / msc;
			lh = m->pix_h / msc;
			tbx = 0;
			tby = 0;
			if(lw <= 0 || lh <= 0)
				continue;
			tx = x - mox / sc0;
			ty = y - moy / sc0;
			if(tx < tbx || ty < tby || tx >= tbx + lw || ty >= tby + lh){
				if(wl_debug && slot->nsurfaces > 1)
					fprintf(stderr,
						"foreign-wl: popwalk surf=%p SKIP rect-out"
						" origin=(%d,%d) rect=(%d,%d,%d,%d) xy=(%d,%d)\n",
						(void*)m, mox, moy, tbx, tby, lw, lh, x, y);
				continue;
			}
			rx = tx;
			ry = ty;
			leaf = pick_pointer_surface(m, tx, ty, &rx, &ry);
			if(leaf != NULL){
				target = leaf;
				lx = rx;
				ly = ry;
			}else if(m->xdg_popup != NULL){
				/* Popup subtrees can yield no leaf while their state
				 * settles (input-region churn on the menu surface,
				 * resizes).  A mapped popup occupying its placed
				 * rect IS the pointer target there -- menus are
				 * opaque interactive overlays; letting the point
				 * fall through to the base delivered events in
				 * PAGE coordinates while the menu was visibly
				 * under the cursor (client saw the pointer
				 * "down-right of where it appears"). */
				if(wl_debug && slot->nsurfaces > 1)
					fprintf(stderr,
						"foreign-wl: popwalk surf=%p fallback-self"
						" local=(%d,%d)\n", (void*)m, tx, ty);
				target = m;
				lx = tx;
				ly = ty;
			}else if(wl_debug && slot->nsurfaces > 1){
				fprintf(stderr,
					"foreign-wl: popwalk surf=%p no-leaf inreg=(%d,%d)"
					" pix=(%d,%d) local=(%d,%d)\n",
					(void*)m, m->input_region_set, m->ninput_ops,
					m->pix_w, m->pix_h, tx, ty);
			}
		}
		if(target == NULL){
			/* Nobody claimed: the BASE layer receives the point --
			 * origin AND target both come from the BASE
			 * (surfaces[0]); delivering base-relative coords to
			 * `top' (possibly an open popup at a different origin)
			 * scrambled pointer routing. */
			WlSurface *b0 = (slot->nsurfaces > 0
				&& slot->surfaces[0] != NULL) ? slot->surfaces[0] : top;

			slot_layer_origin(slot, b0, &mox, &moy);
			target = b0;
			lx = x - mox / sc0;
			ly = y - moy / sc0;
		}
	}

	if(hovered_slot != slot){
		if(hovered_slot != NULL)
			send_ptr_leave(hovered_slot);
		hovered_slot = slot;
		slot->has_last_xy = 0;
	}

	moved = (!slot->has_last_xy || slot->last_x != x || slot->last_y != y);
	changed = slot->last_buttons ^ (buttons & 7);
	wl_stat_ptrs++;
	atomic_set_u32(&wl_last_input_ms, now_ms());
	if(wheel != 0)
		wl_stat_axis++;
	client = wl_resource_get_client(target->res);
	t = now_ms();
	if(wl_debug)
		fprintf(stderr,
			"foreign-wl: pointer slot=%p top=%p target=%p xy=(%d,%d) local=(%d,%d)"
			" btns=%d geom_set=%d layer=(%d,%d)\n",
			(void*)slot, (void*)top, (void*)target, x, y, lx, ly,
			buttons & 7, top->geom_set, mox, moy);

	for(pr = wl_pointers; pr != NULL; pr = pr->next){
		uint32_t ver;
		int just_entered;

		if(pr->client != client)
			continue;
		ver = wl_resource_get_version(pr->res);
		just_entered = (pr->entered_surf != target->res);
		if(just_entered)
			ensure_ptr_enter_res(pr, target->res, lx, ly);

		if(moved && !just_entered){
			wl_pointer_send_motion(pr->res, t,
				wl_fixed_from_int(lx), wl_fixed_from_int(ly));
			if(ver >= WL_POINTER_FRAME_SINCE_VERSION)
				wl_pointer_send_frame(pr->res);
		}

		if(changed != 0){
			for(b = 0; b < 3; b++){
				uint32_t state;

				if(!(changed & p9_bits[b]))
					continue;
				state = (buttons & p9_bits[b])
					? WL_POINTER_BUTTON_STATE_PRESSED
					: WL_POINTER_BUTTON_STATE_RELEASED;
				if(wl_debug)
					fprintf(stderr,
						"foreign-wl: button cl=%p pres=%p surf=%p n=%d"
						" btn=%u %s\n",
						(void*)client, (void*)pr->res,
						(void*)target, slot->nsurfaces,
						p9_to_btn[b],
						state == WL_POINTER_BUTTON_STATE_PRESSED
							? "press" : "release");
				wl_pointer_send_button(pr->res, wl_display_next_serial(wl_dpy),
					t, p9_to_btn[b], state);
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
	WL_LEAVE();
}

static struct wl_event_source	*wl_paste_timer;
static WlSlot			*wl_paste_slot;
static void cancel_pending_paste(void);

static void
destroy_slot_srv(WlSlot *slot, int killproc)
{
	WlSlot **pp;
	pid_t pid = 0, pgid = 0;
	struct wl_client *sclient = NULL;
	int is_xwl;

	if(slot == NULL)
		return;

	/* Drop a pending one-shot paste targeting this window */
	if(wl_paste_slot == slot)
		cancel_pending_paste();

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
	if(!is_xwl){
		pid = slot->pid;
		pgid = slot->pgid;
	}else
		pgid = slot->xwl_pid;	/* Xwayland itself leads ITS group */
	(void)pgid;
	/* Capture this slot's client BEFORE surfaces are detached, so we
	 * can tell whether sibling slots of the same app survive us. */
	sclient = (slot->nsurfaces > 0 && slot->surfaces[0] != NULL)
		? wl_resource_get_client(slot->surfaces[0]->res) : NULL;
	pthread_mutex_unlock(&slot_mu);

	if(focused_slot == slot)
		set_focus_slot_srv(NULL);
	if(hovered_slot == slot){
		send_ptr_leave(slot);
		hovered_slot = NULL;
	}
	{
		int si;
		for(si = slot->nsurfaces - 1; si >= 0; si--){
			if(!is_xwl && slot->surfaces[si]->xdg_toplevel != NULL)
				xdg_toplevel_send_close(slot->surfaces[si]->xdg_toplevel);
			slot->surfaces[si]->slot = NULL;
		}
		slot->nsurfaces = 0;
	}
	if(is_xwl){
		if(slot->xwl_stop_pipe[1] >= 0){
			char q = 'q';
			ssize_t r = write(slot->xwl_stop_pipe[1], &q, 1);
			(void)r;
		}
	}else if(killproc){
		/* Graceful-first: the xdg_toplevel.close events above let the
		 * app close per-window and exit itself when its last window
		 * goes.  Only SIGTERM when no OTHER slot is still bound to
		 * the same client -- killing the shared process would take
		 * every remaining window of e.g. Firefox down with it. */
		int others = 0;
		WlSlot *s2;

		pthread_mutex_lock(&slot_mu);
		for(s2 = wl_slots; s2 != NULL; s2 = s2->next){
			if(s2 == slot || s2->destroying || s2->nsurfaces == 0
			|| s2->surfaces[0] == NULL)
				continue;
			if(sclient != NULL
			&& wl_resource_get_client(s2->surfaces[0]->res) == sclient){
				others = 1;
				break;
			}
		}
		pthread_mutex_unlock(&slot_mu);

		if(others){
			if(wl_debug)
				fprintf(stderr,
					"foreign-wl: teardown pid=%d skipped:"
					" sibling slots of same client remain\n", (int)pid);
		}else{
			if(pgid > 0)
				kill(-pgid, SIGTERM);
			if(pid > 0){
				if(pid != pgid)
					kill(-pid, SIGTERM);
				kill(pid, SIGTERM);
			}
		}
	}

	/* Drop the primary ref held by Acme */
	slot_unref(slot);
}

static struct wl_event_source	*wl_paste_timer;
static WlSlot			*wl_paste_slot;
static int			wl_paste_delete;	/* 1 = send DELETE instead of Ctrl+V */

static void
cancel_pending_paste(void)
{
	if(wl_paste_timer != NULL){
		wl_event_source_remove(wl_paste_timer);
		wl_paste_timer = NULL;
	}
	if(wl_paste_slot != NULL){
		slot_unref(wl_paste_slot);
		wl_paste_slot = NULL;
	}
	wl_paste_delete = 0;
}

static int
paste_timer_cb(void *data)
{
	WlSlot *s = (WlSlot*)data;

	if(wl_paste_timer != NULL){
		wl_event_source_remove(wl_paste_timer);
		wl_paste_timer = NULL;
	}
	wl_paste_slot = NULL;

	if(s != NULL && !__atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE)
	&& focused_slot == s && slot_top_surface(s) != NULL){
		if(wl_debug)
			fprintf(stderr, "foreign-wl: paste timer -> sending %s\n",
				wl_paste_delete ? "Delete" : "Ctrl+V");
		if(wl_paste_delete){
			handle_key_srv(SDL_SCANCODE_DELETE, 1);
			handle_key_srv(SDL_SCANCODE_DELETE, 0);
		}else{
			handle_key_srv(SDL_SCANCODE_LCTRL, 1);
			handle_key_srv(SDL_SCANCODE_V, 1);
			handle_key_srv(SDL_SCANCODE_V, 0);
			handle_key_srv(SDL_SCANCODE_LCTRL, 0);
		}
	}
	wl_paste_delete = 0;
	if(s != NULL)
		slot_unref(s);
	return 0;
}

/* Focus the slot and arm the one-shot paste timer */
static void
arm_paste_timer(WlSlot *s, int delete_mode)
{
	cancel_pending_paste();
	set_focus_slot_srv(s);
	slot_ref(s);
	wl_paste_slot = s;
	wl_paste_delete = delete_mode;
	wl_paste_timer = wl_event_loop_add_timer(wl_loop, paste_timer_cb, s);
	if(wl_paste_timer != NULL)
		wl_event_source_timer_update(wl_paste_timer, 35);
	else
		paste_timer_cb(s);
}

/* Restore the clipboard saved before a temporary CMD_PASTE_TEXT paste */
static int
clip_restore_cb(void *data)
{
	(void)data;
	if(clip_restore_timer != NULL){
		wl_event_source_remove(clip_restore_timer);
		clip_restore_timer = NULL;
	}
	pthread_mutex_lock(&clip_mu);
	if(clip_saved_valid){
		free(clip_buf);
		clip_buf = clip_saved_buf;
		clip_len = clip_saved_len;
		clip_saved_buf = NULL;
		clip_saved_len = 0;
		clip_saved_valid = 0;
		clip_gen++;
	}
	pthread_mutex_unlock(&clip_mu);
	wake_xwl_slots_for_clip();
	return 0;
}

/* Async reader for a native Wayland primary-selection transfer */
typedef struct WlPrimReader WlPrimReader;
struct WlPrimReader
{
	int			fd;
	struct wl_event_source	*src;
	WlSlot			*slot;
	char			*buf;
	size_t			len, cap;
};

static int
prim_read_cb(int fd, uint32_t mask, void *data)
{
	WlPrimReader *r = (WlPrimReader*)data;
	char tmp[4096];
	ssize_t n;

	for(;;){
		n = read(fd, tmp, sizeof tmp);
		if(n > 0){
			size_t add = (size_t)n;
			if(r->len + add > ACME_CLIP_MAX)
				add = (r->len < ACME_CLIP_MAX) ? (ACME_CLIP_MAX - r->len) : 0;
			if(add > 0){
				if(r->len + add + 1 > r->cap){
					size_t ncap = r->cap ? r->cap * 2 : 4096;
					char *nb;
					while(ncap < r->len + add + 1)
						ncap *= 2;
					nb = (char*)realloc(r->buf, ncap);
					if(nb == NULL)
						goto finish;
					r->buf = nb;
					r->cap = ncap;
				}
				memcpy(r->buf + r->len, tmp, add);
				r->len += add;
				r->buf[r->len] = '\0';
			}
			continue;
		}
		if(n < 0 && errno == EINTR)
			continue;
		if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)){
			if(!(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
				return 0;
		}
		break;
	}

finish:
	if(r->src != NULL)
		wl_event_source_remove(r->src);
	close(r->fd);
	slot_complete_primary(r->slot, r->buf, r->len);
	free(r->buf);
	slot_unref(r->slot);
	free(r);
	return 0;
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
				if(cmd->a > 0 && cmd->b > 0){
					int si;
					for(si = 0; si < cmd->slot->nsurfaces; si++)
						send_configure_surface(cmd->slot->surfaces[si]);
				}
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
			WL_ENTER("handle_key");
			handle_key_srv(cmd->a, cmd->b);
			WL_LEAVE();
			break;
		case CMD_DESTROY:
			WL_ENTER("destroy_slot");
			destroy_slot_srv(cmd->slot, cmd->a);
			WL_LEAVE();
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
		case CMD_SET_CLIPBOARD: {
			int changed = 0;
			pthread_mutex_lock(&clip_mu);
			if(clip_pending_valid){
				char *nb = clip_pending_from_acme;
				size_t nl = clip_pending_len;
				clip_pending_from_acme = NULL;
				clip_pending_len = 0;
				clip_pending_valid = 0;
				if(nl != clip_len
				|| (nl > 0 && (clip_buf == NULL || nb == NULL || memcmp(clip_buf, nb, nl) != 0))){
					free(clip_buf);
					clip_buf = nb;
					clip_len = nl;
					clip_from_wl_dirty = 0;
					clip_gen++;
					changed = 1;
				}else{
					free(nb);
				}
			}
			pthread_mutex_unlock(&clip_mu);
			if(!changed)
				break;
			wake_xwl_slots_for_clip();
			cancel_clip_restore();
			if(clip_restore_timer != NULL){
				wl_event_source_remove(clip_restore_timer);
				clip_restore_timer = NULL;
			}
			if(wl_debug){
				size_t dbglen;

				pthread_mutex_lock(&clip_mu);
				dbglen = clip_len;
				pthread_mutex_unlock(&clip_mu);
				fprintf(stderr, "foreign-wl: clipboard <- acme (%zu bytes)\n", dbglen);
			}
			if(wl_sel_source != NULL){
				wl_data_source_send_cancelled(wl_sel_source->res);
				wl_sel_source = NULL;
			}
			if(focused_slot != NULL && slot_top_surface(focused_slot) != NULL)
				send_selection_to_client(wl_resource_get_client(slot_top_surface(focused_slot)->res));
			break;
		}
		case CMD_SHUTDOWN:
			__atomic_store_n(&wl_running, 0, __ATOMIC_RELEASE);
			wl_teardown_display();
			break;
		case CMD_PASTE:
			if(cmd->slot != NULL && !dead)
				arm_paste_timer(cmd->slot, 0);
			break;
		case CMD_GET_PRIMARY: {
			WlSlot *s = cmd->slot;
			WlPrimReader *r;
			int pfd[2];

			if(s == NULL)
				break;
			if(s->prim_source == NULL || s->prim_mime[0] == '\0'){
				slot_complete_primary(s, NULL, 0);
				break;
			}
			if(pipe(pfd) < 0){
				slot_complete_primary(s, NULL, 0);
				break;
			}
			set_nonblock_cloexec(pfd[0]);
			fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
			r = (WlPrimReader*)calloc(1, sizeof *r);
			if(r == NULL){
				close(pfd[0]);
				close(pfd[1]);
				slot_complete_primary(s, NULL, 0);
				break;
			}
			r->fd = pfd[0];
			r->slot = s;
			slot_ref(s);	/* reader outlives this command */
			r->src = wl_event_loop_add_fd(wl_loop, pfd[0],
				WL_EVENT_READABLE, prim_read_cb, r);
			if(r->src == NULL){
				slot_unref(s);
				close(pfd[0]);
				close(pfd[1]);
				free(r);
				slot_complete_primary(s, NULL, 0);
				break;
			}
			zwp_primary_selection_source_v1_send_send(s->prim_source,
				s->prim_mime, pfd[1]);
			close(pfd[1]); /* client owns its dup'd fd; close ours so EOF arrives */
			break;
		}
		case CMD_PASTE_TEXT: {
			WlSlot *s = cmd->slot;

			if(s == NULL)
				break;
			if(cmd->len == 0 || cmd->text == NULL){
				/* Empty paste: DELETE removes the current selection */
				if(!dead)
					arm_paste_timer(s, 1);
				break;
			}
			{
				char *nt = cmd->text;
				size_t nl = cmd->len;
				int saved = 0;
				WlSlot *prev_focused = focused_slot;

				cmd->text = NULL;
				/* Order matters here:
				 *  1. Retire any PRIOR restore timer first (its
				 *     payload is about to be superseded).
				 *  2. Save current clipboard, swap in the staged
				 *     text.
				 *  3. Notify the CURRENT focus's client (before
				 *     arm_paste_timer moves focus to s).
				 *  4. Arm the paste keystroke.
				 *  5. LAST, arm the restore timer that puts the
				 *     saved payload back -- cancelling it AFTER
				 *     this point would wipe our own save. */
				cancel_clip_restore();
				pthread_mutex_lock(&clip_mu);
				if(!clip_saved_valid && clip_buf != NULL && clip_len > 0){
					clip_saved_buf = (char*)malloc(clip_len);
					if(clip_saved_buf != NULL){
						memcpy(clip_saved_buf, clip_buf, clip_len);
						clip_saved_len = clip_len;
						clip_saved_valid = 1;
						saved = 1;
					}
				}
				free(clip_buf);
				clip_buf = nt;
				clip_len = nl;
				clip_from_wl_dirty = 0;
				clip_gen++;
				pthread_mutex_unlock(&clip_mu);
				wake_xwl_slots_for_clip();
				if(prev_focused != NULL && slot_top_surface(prev_focused) != NULL)
					send_selection_to_client(wl_resource_get_client(slot_top_surface(prev_focused)->res));
				if(!dead){
					arm_paste_timer(s, 0);
					if(saved){
						if(clip_restore_timer != NULL){
							wl_event_source_remove(clip_restore_timer);
							clip_restore_timer = NULL;
						}
						clip_restore_timer = wl_event_loop_add_timer(wl_loop,
							clip_restore_cb, NULL);
						if(clip_restore_timer != NULL)
							wl_event_source_timer_update(clip_restore_timer, 350);
					}
				}
			}
			break;
		}
		}
		if(cmd->slot != NULL)
			slot_unref(cmd->slot);
		free(cmd->text);
		free(cmd);
	}
	return 0;
}

/* Called on Acme's thread when Acme snarfs new text */
void
wl_clipboard_push(const char *utf8, size_t len)
{
	char *copy = (len > 0 && utf8 != NULL) ? (char*)malloc(len + 1) : NULL;
	if(copy != NULL){
		memcpy(copy, utf8, len);
		copy[len] = '\0';
	}
	pthread_mutex_lock(&clip_mu);
	free(clip_pending_from_acme);
	clip_pending_from_acme = copy;
	clip_pending_len = copy ? len : 0;
	clip_pending_valid = 1;
	pthread_mutex_unlock(&clip_mu);
	post_cmd(CMD_SET_CLIPBOARD, NULL, 0, 0, 0, 0);
}

/* Called on Acme's thread when notify_pipe wakes it; returns heap UTF-8 or NULL */
char*
wl_clipboard_pull(size_t *out_len)
{
	char *res = NULL;
	pthread_mutex_lock(&clip_mu);
	if(clip_from_wl_dirty && clip_buf != NULL){
		res = (char*)malloc(clip_len + 1);
		if(res != NULL){
			memcpy(res, clip_buf, clip_len);
			res[clip_len] = '\0';
			if(out_len != NULL)
				*out_len = clip_len;
		}
		clip_from_wl_dirty = 0;
	}
	pthread_mutex_unlock(&clip_mu);
	return res;
}

/* Enqueue a one-shot paste: the server focuses the slot (configure
 * ACTIVATED + selection + wl_keyboard.enter) and a 35 ms timer then
 * sends Ctrl+V, giving the client time to process the enter/selection */
void
wl_paste(void *handle)
{
	WlSlot *s = (WlSlot*)handle;
	if(s == NULL || __atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE))
		return;
	post_cmd(CMD_PASTE, s, 0, 0, 0, 0);
}

/* Blocking (500 ms) primary-selection read: wakes the Xwayland WM for an
 * XA_PRIMARY fetch, or asks the native Wayland primary source via
 * CMD_GET_PRIMARY; result is heap UTF-8 or NULL */
int
wl_get_selection(void *handle, char **out, size_t *outlen)
{
	WlSlot *s = (WlSlot*)handle;
	struct timespec ts;
	int req;
	int ok_pipe = 0, wrote = 0;

	*out = NULL;
	*outlen = 0;
	if(s == NULL || __atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE))
		return -1;

	pthread_mutex_lock(&s->prim_mu);
	req = ++s->prim_req_id;
	pthread_mutex_unlock(&s->prim_mu);

#ifdef HAVE_X11
	/* xwl_stop_pipe[1] is CLOSED under slot_mu (wl_destroy/wl_shutdown);
	 * touch the pair only while holding it, or we can write 'p' into a
	 * closed-or-recycled descriptor. */
	pthread_mutex_lock(&slot_mu);
	ok_pipe = (s->xwl_active && s->xwl_stop_pipe[1] >= 0);
	if(ok_pipe){
		char c = 'p';

		if(write(s->xwl_stop_pipe[1], &c, 1) != 1)
			wrote = -1;
	}
	pthread_mutex_unlock(&slot_mu);
	if(ok_pipe && wrote < 0)
		return -1;
	if(!ok_pipe)
#endif
	{
		post_cmd(CMD_GET_PRIMARY, s, 0, 0, 0, 0);
	}

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 500000000L; /* 500 ms timeout */
	if(ts.tv_nsec >= 1000000000L){
		ts.tv_sec += 1;
		ts.tv_nsec -= 1000000000L;
	}

	pthread_mutex_lock(&s->prim_mu);
	while(s->prim_done_id < req){
		if(pthread_cond_timedwait(&s->prim_cond, &s->prim_mu, &ts) == ETIMEDOUT)
			break;
	}
	if(s->prim_done_id >= req && s->prim_buf != NULL && s->prim_len > 0){
		*out = (char*)malloc(s->prim_len + 1);
		if(*out != NULL){
			memcpy(*out, s->prim_buf, s->prim_len);
			(*out)[s->prim_len] = '\0';
			*outlen = s->prim_len;
		}
	}
	pthread_mutex_unlock(&s->prim_mu);
	return 0;
}

/* Temporary clipboard swap + paste; len == 0 sends DELETE instead */
void
wl_paste_text(void *handle, const char *text, size_t len)
{
	WlSlot *s = (WlSlot*)handle;
	char *copy = NULL;

	if(s == NULL || __atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE))
		return;
	if(text != NULL && len > 0){
		copy = (char*)malloc(len + 1);
		if(copy == NULL)
			return;
		memcpy(copy, text, len);
		copy[len] = '\0';
	}
	post_cmd_text(CMD_PASTE_TEXT, s, copy, copy ? len : 0);
}

void
wl_shutdown(void)
{
	WlSlot *s;

	if(__atomic_exchange_n(&wl_shutting_down, 1, __ATOMIC_ACQ_REL))
		return;

	/* 1. Signal every slot's child pgid, Xwayland pgid, and stop pipe */
	pthread_mutex_lock(&slot_mu);
	for(s = wl_slots; s != NULL; s = s->next){
		__atomic_store_n(&s->destroying, 1, __ATOMIC_RELEASE);
		/* pgid NEVER equals pid (monitor vs app); a pid==0 from
		 * slot_status_cb means "launcher exited, app lives on in the
		 * GROUP" -- so key everything off pgid. */
		if(s->pgid > 0)
			kill(-s->pgid, SIGTERM);
		if(s->pid > 0)
			kill(s->pid, SIGTERM);
		if(s->xwl_pid > 0){
			kill(-s->xwl_pid, SIGTERM);
			kill(s->xwl_pid, SIGTERM);
		}
		if(s->xwl_stop_pipe[1] >= 0){
			char q = 'q';
			ssize_t r = write(s->xwl_stop_pipe[1], &q, 1);
			(void)r;
			close(s->xwl_stop_pipe[1]);
			s->xwl_stop_pipe[1] = -1;
		}
	}
	pthread_mutex_unlock(&slot_mu);

	/* 2. Short grace period so Firefox & Xwayland can exit while wl_loop still runs */
	usleep(250000);

	/* 3. Hard-kill any stubborn process groups (e.g. Firefox content/GPU children) */
	pthread_mutex_lock(&slot_mu);
	for(s = wl_slots; s != NULL; s = s->next){
		if(s->pgid > 0)
			kill(-s->pgid, SIGKILL);
		if(s->pid > 0)
			kill(s->pid, SIGKILL);
		if(s->xwl_pid > 0){
			kill(-s->xwl_pid, SIGKILL);
			kill(s->xwl_pid, SIGKILL);
		}
	}
	pthread_mutex_unlock(&slot_mu);

	/* 4. Wake wl_loop to break out of wl_event_loop_dispatch(-1) */
	post_cmd(CMD_SHUTDOWN, NULL, 0, 0, 0, 0);
	/* 5. After the loop drains, tear the display down completely:
	 *    removes the unix socket and its .lock in XDG_RUNTIME_DIR
	 *    (a leaked socket denies the NEXT acme a predictable name). */
	wl_teardown_display();
}

static unsigned long long	wl_stat_flushslow, wl_stat_flushworst_us;

/* Runs on the SERVER thread after CMD_SHUTDOWN drains: the loop must
 * be idle when the display is destroyed (drops socket + .lock). */
static void
wl_teardown_display(void)
{
	if(wl_dpy == NULL)
		return;
	wl_display_destroy(wl_dpy);
	wl_dpy = NULL;
	wl_loop = NULL;
}

static long
us_since(struct timespec *t0)
{
	struct timespec t1;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	return (t1.tv_sec - t0->tv_sec) * 1000000L
		+ (t1.tv_nsec - t0->tv_nsec) / 1000L;
}

static void
flush_clients_timed(void)
{
	struct timespec t0;
	long us;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	wl_display_flush_clients(wl_dpy);
	us = us_since(&t0);
	if(us > wl_stat_flushworst_us)
		wl_stat_flushworst_us = us;
	if(us > 15000)
		wl_stat_flushslow++;
	if(us > 15000 && wl_debug)
		fprintf(stderr,
			"foreign-wl: flush_clients SLOW %.1fms"
			" (client not reading? sockq backed up)\n",
			us / 1000.0);
}


static void wl_watchdog_tick(void);

static void
wl_watchdog_tick(void)
{
	static uint32_t last_done_ms, last_in_ms, last_report;
	uint32_t now;

	now = now_ms();
	if(last_done_ms == 0){
		last_done_ms = now;
		last_in_ms = now;
		return;
	}
	{ uint32_t cur = atomic_get_u32(&wl_last_done_send_ms);

	if(cur > last_done_ms)
		last_done_ms = cur; }
	{ uint32_t cur = atomic_get_u32(&wl_last_input_ms);

	if(cur > last_in_ms)
		last_in_ms = cur; }
	/* Client gone quiet while we keep forwarding its input: the felt
	 * freeze lives inside the client (Gecko main thread), not here. */
	if(now - last_done_ms > 1200 && now - last_in_ms < 500
	&& now - last_report > 3000 && wl_debug){
		fprintf(stderr,
			"foreign-wl: CLIENT QUIET %.1fs while input flowing"
			" (gecko main-thread pause suspected)\n",
			(now - last_done_ms) / 1000.0);
		last_report = now;
	}
}

static void*
wl_watchdog_thread(void *arg)
{
	(void)arg;
	while(__atomic_load_n(&wl_running, __ATOMIC_ACQUIRE)){
		sleep(1);
		if(wl_now_in != NULL){
			wl_now_in_ms++;
			if(wl_now_in_ms == 1 || wl_now_in_ms == 5
			|| (wl_now_in_ms > 5 && wl_now_in_ms % 5 == 0))
				fprintf(stderr,
					"foreign-wl: handler '%s' resident %.1fs\n",
					wl_now_in, (double)wl_now_in_ms);
		}else
			wl_now_in_ms = 0;
		wl_watchdog_tick();
	}
	return NULL;
}

static void*
wl_server_thread(void *arg)
{
	(void)arg;
	while(__atomic_load_n(&wl_running, __ATOMIC_ACQUIRE)){
		struct timespec t0, t1;
		long dt;
		const char *kind;
		unsigned long long c0, cp0, s0, p0, a0;

		c0 = wl_stat_commits;
		cp0 = wl_stat_composites;
		s0 = wl_stat_shmcopies;
		p0 = wl_stat_ptrs;
		a0 = wl_stat_axis;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		flush_clients_timed();
		if(wl_event_loop_dispatch(wl_loop, -1) < 0 && errno != EINTR)
			break;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		dt = (t1.tv_sec - t0.tv_sec) * 1000L
			+ (t1.tv_nsec - t0.tv_nsec) / 1000000L;
		if(dt > 250){
			/* Classified STRICTLY over THIS dispatch window:
			 * work-attributable deltas distinguish a handler stall
			 * from client-induced idle (Gecko main-thread pauses
			 * mid-scroll/menu-build). */
			if(c0 == wl_stat_commits && cp0 == wl_stat_composites
			&& s0 == wl_stat_shmcopies && p0 == wl_stat_ptrs
			&& a0 == wl_stat_axis)
				kind = "IDLE";
			else
				kind = "STALL";
			fprintf(stderr,
				"foreign-wl: wlloop %s %.3fs:"
				" commits=%llu composites=%llu shmcopies=%llu"
				" ptrs=%llu axis=%llu cbsretired=%llu"
				" peakcachedcbs=%llu(+decay %llu)"
				" flushslow=%llu worst=%lluus"
				" paintdefers=%llu\n",
				kind, dt / 1000.0,
				wl_stat_commits - c0,
				wl_stat_composites - cp0,
				wl_stat_shmcopies - s0,
				wl_stat_ptrs - p0,
				wl_stat_axis - a0,
				wl_cached_cbs_retired, wl_cached_cbs_peak,
				wl_cached_cbs_peak_decay,
				wl_stat_flushslow, wl_stat_flushworst_us,
				wl_stat_paintdefers);
			wl_stat_flushslow = 0;
			wl_stat_flushworst_us = 0;
		}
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
#define WL_FAIL(msg_) do{ \
		snprintf(err, (size_t)errsz, "%s", msg_); \
		if(wl_frame_timer != NULL) wl_event_source_remove(wl_frame_timer); \
		if(wl_paint_timer != NULL) wl_event_source_remove(wl_paint_timer); \
		wl_frame_timer = wl_paint_timer = NULL; \
		wl_display_destroy(wl_dpy); \
		wl_dpy = NULL; \
		close(notify_pipe[0]); close(notify_pipe[1]); \
		close(cmd_pipe[0]); close(cmd_pipe[1]); \
		cmd_pipe[0]=cmd_pipe[1]=notify_pipe[0]=notify_pipe[1]=-1; \
		return -1; \
	}while(0)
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
	wl_global_create(wl_dpy, &wl_subcompositor_interface, 1, NULL, bind_subcompositor);
	wl_global_create(wl_dpy, &wl_compositor_interface, 4, NULL, bind_compositor);
	wl_global_create(wl_dpy, &xdg_wm_base_interface, 2, NULL, bind_wm_base);
	wl_global_create(wl_dpy, &wl_output_interface, 2, NULL, bind_output);
	wl_global_create(wl_dpy, &wl_data_device_manager_interface, 3, NULL, bind_data_device_mgr);
	wl_global_create(wl_dpy, &zwp_primary_selection_device_manager_v1_interface,
		1, NULL, bind_primary_selection_mgr);
	wl_global_create(wl_dpy, &wl_seat_interface, ACME_WL_SEAT_VER, NULL, bind_seat);
	wl_global_create(wl_dpy, &wp_cursor_shape_manager_v1_interface, 2,
		NULL, cursor_shape_mgr_bind);
	foreign_menu_init(notify_acme);
	wl_global_create(wl_dpy, &org_kde_kwin_appmenu_manager_interface, 2, NULL, bind_appmenu_mgr);
	wl_global_create(wl_dpy, &gtk_shell1_interface, 4, NULL, bind_gtk_shell);

	wl_loop = wl_display_get_event_loop(wl_dpy);
	wl_event_loop_add_fd(wl_loop, cmd_pipe[0], WL_EVENT_READABLE, cmd_pipe_cb, NULL);
	wl_frame_timer = wl_event_loop_add_timer(wl_loop, frame_timer_cb, NULL);
	wl_paint_timer = wl_event_loop_add_timer(wl_loop, paint_timer_cb, NULL);
	if(wl_frame_timer == NULL || wl_paint_timer == NULL)
		WL_FAIL("event loop setup failed");

	/* Promote any snarf pushed before the first Embed window started */
	pthread_mutex_lock(&clip_mu);
	if(clip_pending_valid){
		free(clip_buf);
		clip_buf = clip_pending_from_acme;
		clip_len = clip_pending_len;
		clip_pending_from_acme = NULL;
		clip_pending_len = 0;
		clip_pending_valid = 0;
		clip_gen++;
	}
	pthread_mutex_unlock(&clip_mu);
	wake_xwl_slots_for_clip();

	wl_started = 1;
	if(wl_debug)
		fprintf(stderr, "foreign-wl: listening on WAYLAND_DISPLAY=%s\n", wl_sock_name);

	spawn_masked_thread(wl_server_thread, NULL);
	/* Watchdog also starts with the process signal mask blocked: an
	 * unmasked SIGWINCH/CHLD on this sleeper thread would otherwise
	 * consume/redirect notifications unpredictably. */
	spawn_masked_thread(wl_watchdog_thread, NULL);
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
	if(cmd == NULL){
		snprintf(err, (size_t)errsz, "nil command");
		return NULL;
	}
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
	pthread_mutex_init(&s->prim_mu, NULL);
	pthread_cond_init(&s->prim_cond, NULL);
	s->refs = 1;
	s->wl_status_fd = -1;
	s->wl_err_fd = -1;
	s->xwl_stop_pipe[0] = -1;
	s->xwl_stop_pipe[1] = -1;
	pthread_mutex_init(&s->pix_mu, NULL);
	s->w = w > 0 ? w : 640;
	s->h = h > 0 ? h : 480;
	s->visible = 1;
	s->menu = foreign_menu_create();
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
			"MOZ_ENABLE_WAYLAND=1",
			"ELECTRON_OZONE_PLATFORM_HINT=wayland",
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
	/* spawn_monitored_sh returns the MONITOR == group leader. */
	s->pgid = pid;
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
	/* Wake xwl_slot_thread first so it starts tearing down while the
	 * wl_loop still services events; close the pipe fd under slot_mu so
	 * concurrent clipboard wakes never write to a closed fd */
	pthread_mutex_lock(&slot_mu);
	if(s->xwl_stop_pipe[1] >= 0){
		char q = 'q';
		ssize_t r = write(s->xwl_stop_pipe[1], &q, 1);
		(void)r;
		close(s->xwl_stop_pipe[1]);
		s->xwl_stop_pipe[1] = -1;
	}
	pthread_mutex_unlock(&slot_mu);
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
	int x0, y0, x1, y1, rw, rh, y;
	size_t need;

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
	if((int64_t)rw * rh > (int64_t)(ACME_CLIP_MAX / 4 + 1024 * 1024)){
		/* Cannot happen given slot caps, but keep the clamp honest */
		rw = ACME_CLIP_MAX / 8 / (rh > 0 ? rh : 1);
		if(rw <= 0){
			s->dirty = 0;
			pthread_mutex_unlock(&s->pix_mu);
			return 0;
		}
	}
	need = (size_t)rw * rh * 4;
	if(need > *cap){
		unsigned char *nb = (unsigned char*)realloc(*buf, need);
		if(nb == NULL){
			pthread_mutex_unlock(&s->pix_mu);
			return 0;
		}
		*buf = nb;
		*cap = (int)need;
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

static void*
wl_getmenu(void *handle)
{
	WlSlot *s = (WlSlot*)handle;
	return s != NULL ? s->menu : NULL;
}

static void*
wl_pollnew(char *name, int namesz, int *outpid)
{
	for(;;){
		WlSlot *s;
		int dead;

		pthread_mutex_lock(&slot_mu);
		s = pending_head;
		if(s != NULL){
			pending_head = s->pending_next;
			if(pending_head == NULL)
				pending_tail = NULL;
			s->pending_next = NULL;
		}
		if(s == NULL){
			pthread_mutex_unlock(&slot_mu);
			return NULL;
		}
		dead = (s->exit_state != 0 || __atomic_load_n(&s->destroying, __ATOMIC_ACQUIRE));
		if(!dead && name != NULL && namesz > 0)
			snprintf(name, (size_t)namesz, "%s",
				(s->title != NULL && s->title[0] != '\0') ? s->title : "window");
		if(!dead && outpid != NULL)
			*outpid = 0;
		pthread_mutex_unlock(&slot_mu);

		if(dead){
			wl_destroy(s, 0);
			continue;
		}
		return s;
	}
}

static int
wl_launch(const char *cmd, const char *dir, char *err, int errsz)
{
	char wlenv[96];
	char **envp;
	pid_t mid, parent_pid;

	if(cmd == NULL)
		return -1;
	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	if(*cmd == '\0'){
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "empty command");
		return -1;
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
			"MOZ_ENABLE_WAYLAND=1",
			"ELECTRON_OZONE_PLATFORM_HINT=wayland",
			NULL
		};
		const char *unset_k[] = {
			"WAYLAND_SOCKET",
			"DISPLAY",
			"XDG_CURRENT_DESKTOP",
			"DESKTOP_SESSION",
			"KDE_FULL_SESSION",
			"GNOME_DESKTOP_SESSION_ID",
			"GIO_LAUNCHED_DESKTOP_FILE",
			"DESKTOP_STARTUP_ID",
			NULL
		};
		envp = build_child_env(set_kv, unset_k);
	}
	if(envp == NULL){
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "out of memory");
		return -1;
	}

	parent_pid = getpid();
	mid = fork();
	if(mid < 0){
		free_child_env(envp);
		if(err != NULL && errsz > 0)
			snprintf(err, (size_t)errsz, "fork failed");
		return -1;
	}
	if(mid == 0){
		pid_t grand;

		setpgid(0, 0);
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		if(getppid() != parent_pid)
			_exit(1);
		reset_child_signals();

		grand = fork();
		if(grand < 0)
			_exit(127);
		if(grand == 0){
			int devnull;
			char *argv[4];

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
			argv[0] = "sh";
			argv[1] = "-c";
			argv[2] = (char*)cmd;
			argv[3] = NULL;
			execve("/bin/sh", argv, envp);
			_exit(127);
		}

		{
			struct sigaction sa;
			memset(&sa, 0, sizeof sa);
			sa.sa_handler = mon_term_handler;
			sigemptyset(&sa.sa_mask);
			sigaction(SIGTERM, &sa, NULL);
		}
		for(;;){
			if(waitpid(grand, NULL, 0) >= 0)
				break;
			if(errno == EINTR){
				if(mon_got_term){
					signal(SIGTERM, SIG_IGN);
					kill(-getpid(), SIGTERM);
					usleep(200000);
					kill(-getpid(), SIGKILL);
					_exit(143);
				}
				continue;
			}
			break;
		}
		_exit(0);
	}

	free_child_env(envp);
	return 0;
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
	wl_pollstatus,
	wl_getmenu,
	wl_paste,
	wl_get_selection,
	wl_paste_text,
	wl_pollnew,
	wl_launch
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
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

void wl_clipboard_push(const char *utf8, size_t len) { (void)utf8; (void)len; }
char *wl_clipboard_pull(size_t *out_len) { if(out_len) *out_len = 0; return NULL; }
void wl_paste(void *handle) { (void)handle; }
int wl_get_selection(void *handle, char **out, size_t *outlen)
{ (void)handle; if(out) *out = NULL; if(outlen) *outlen = 0; return -1; }
void wl_paste_text(void *handle, const char *text, size_t len) { (void)handle; (void)text; (void)len; }
void wl_shutdown(void) { }

#endif
