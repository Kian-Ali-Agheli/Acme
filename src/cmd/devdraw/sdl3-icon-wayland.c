/*
 * Wayland app-icon promotion for the SDL3 devdraw window.
 *
 * xdg-toplevel-icon-v1 staging protocol.  Protocol obligations honored
 * (from the vendored XML):
 *
 *   1. set_icon is DOUBLE-BUFFERED: it is applied on the next
 *      wl_surface.commit of the toplevel -- we perform that commit.
 *   2. The wl_backing (buffer, pool, shm) must outlive the icon's
 *      association with the toplevel; premature destruction raises
 *      no_buffer and compositors degrade the icon (observed as a
 *      rendering artifact on KDE).  Everything is therefore allocated
 *      ONCE into statics and never torn down: the app icon lives as
 *      long as the process.
 *   3. "add pixel data for all icon sizes and scales that it can
 *      provide": one pool, three square ARGB8888 buffers -- the same
 *      nominal 32px icon at integer scales 1, 2, 4 (32/64/128 px).
 *
 * MUST run on the graphics thread (owner of SDL's wl_display); the
 * private event queue keeps our roundtrips off SDL's dispatch path.
 */
#include <u.h>
#include <libc.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include "toplevel-icon-protocol.h"

#include "appicon.h"

/* Nominal (logical) icon size; each buffer is this size times its
 * integer scale.  32px is the KDE/GNOME taskbar staple. */
enum { ICON_NOMINAL = 32 };

typedef struct WlIconState WlIconState;
struct WlIconState
{
	int	bound;		/* manager+shm bound */
	int	setup_ok;
	struct wl_event_queue	*q;
	struct wl_registry	*reg;
	struct wl_shm		*shm;
	struct xdg_toplevel_icon_manager_v1	*mgr;
	struct wl_shm_pool	*pool;
	struct wl_buffer	*buf[NAPPICON];	/* indexed by source width */
	int	fd;
};

static WlIconState icon_state;

static const AppIcon *
icon_by_size(int w)
{
	int i;

	for(i = 0; i < NAPPICON; i++)
		if(appicons[i].w == w)
			return &appicons[i];
	return nil;
}

static void
reg_global(void *data, struct wl_registry *reg, uint32_t name,
	const char *iface, uint32_t ver)
{
	WlIconState *st = (WlIconState*)data;

	if(st->bound)
		return;
	if(strcmp(iface, xdg_toplevel_icon_manager_v1_interface.name) == 0){
		st->mgr = wl_registry_bind(reg, name,
			&xdg_toplevel_icon_manager_v1_interface,
			ver < 1 ? ver : 1);
		st->bound |= 1;
	}else if(strcmp(iface, wl_shm_interface.name) == 0){
		st->shm = wl_registry_bind(reg, name, &wl_shm_interface,
			ver < 1 ? ver : 1);
		st->bound |= 2;
	}
}

static void
reg_gone(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener reg_listener = {
	reg_global,
	reg_gone,
};

static void
sync_done(void *data, struct wl_callback *cb, uint32_t t)
{
	int *flag = (int*)data;

	(void)t;
	*flag = 1;
	wl_callback_destroy(cb);
}

static const struct wl_callback_listener sync_listener = {
	sync_done,
};

static int
queue_roundtrip(struct wl_display *dpy, struct wl_event_queue *q, int *flag)
{
	struct wl_callback *sync;

	*flag = 0;
	sync = wl_display_sync(dpy);
	if(sync == nil)
		return -1;
	wl_proxy_set_queue((struct wl_proxy*)sync, q);
	wl_callback_add_listener(sync, &sync_listener, flag);
	while(!*flag)
		if(wl_display_dispatch_queue(dpy, q) < 0)
			return -1;
	return 0;
}

/* One-time pool construction: 3 scales of the nominal icon, one fd,
 * one pool, one buffer per scale.  Kept alive forever (obligation 2). */
static int
icon_setup_payload(void)
{
	const AppIcon *seq[3];
	int nseq, t, i, fd;
	unsigned int need, offs;
	unsigned char *m;
	char path[64];
	struct wl_shm_pool *pool;

	if(icon_state.setup_ok || icon_state.shm == nil)
		return icon_state.setup_ok;

	seq[0] = icon_by_size(32);
	seq[1] = icon_by_size(64);
	seq[2] = icon_by_size(128);
	nseq = 3;

	need = 0;
	for(t = 0; t < nseq; t++)
		if(seq[t] != nil)
			need += (unsigned int)seq[t]->w * seq[t]->h * 4;
	if(need == 0)
		return 0;

	snprintf(path, sizeof path, "/acme-icon-%d", (int)getpid());
	fd = shm_open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	if(fd < 0)
		return 0;
	shm_unlink(path);
	if(ftruncate(fd, (off_t)need) < 0){
		close(fd);
		return 0;
	}
	m = (unsigned char*)mmap(nil, need, PROT_READ | PROT_WRITE,
		MAP_SHARED, fd, 0);
	if(m == MAP_FAILED){
		close(fd);
		return 0;
	}
	pool = wl_shm_create_pool(icon_state.shm, fd, (int32_t)need);
	if(pool == nil){
		munmap(m, need);
		close(fd);
		return 0;
	}
	wl_proxy_set_queue((struct wl_proxy*)pool, icon_state.q);

	offs = 0;
	for(t = 0; t < nseq; t++){
		struct wl_buffer *b;

		if(seq[t] == nil)
			continue;
		memcpy(m + offs, seq[t]->px, (size_t)seq[t]->w * seq[t]->h * 4);
		b = wl_shm_pool_create_buffer(pool, (int32_t)offs,
			seq[t]->w, seq[t]->h, seq[t]->w * 4,
			WL_SHM_FORMAT_ARGB8888);
		if(b == nil)
			goto fail;
		wl_proxy_set_queue((struct wl_proxy*)b, icon_state.q);
		for(i = 0; i < NAPPICON; i++)
			if(appicons[i].w == seq[t]->w)
				icon_state.buf[i] = b;
		offs += (unsigned int)seq[t]->w * seq[t]->h * 4;
	}
	munmap(m, need);
	icon_state.pool = pool;
	icon_state.fd = fd;
	icon_state.setup_ok = 1;
	return 1;

fail:
	munmap(m, need);
	return 0;
}

void
devdraw_wl_set_app_icon(void *vdpy, void *vtoplevel, void *vsurface)
{
	struct wl_display *dpy = (struct wl_display*)vdpy;
	struct wl_proxy *tl = (struct wl_proxy*)vtoplevel;
	struct wl_proxy *surf = (struct wl_proxy*)vsurface;
	struct xdg_toplevel_icon_v1 *icon;
	int flag, i;

	if(dpy == nil || tl == nil || surf == nil)
		return;

	if(icon_state.reg == nil){
		icon_state.q = wl_display_create_queue(dpy);
		if(icon_state.q == nil)
			return;
		icon_state.reg = wl_display_get_registry(dpy);
		if(icon_state.reg == nil)
			return;
		wl_proxy_set_queue((struct wl_proxy*)icon_state.reg,
			icon_state.q);
		wl_registry_add_listener(icon_state.reg, &reg_listener,
			&icon_state);
		if(queue_roundtrip(dpy, icon_state.q, &flag) < 0)
			return;
	}
	if(icon_state.mgr == nil)
		return;	/* compositor lacks the protocol: silent no-op */
	if(!icon_setup_payload())
		return;

	icon = xdg_toplevel_icon_manager_v1_create_icon(icon_state.mgr);
	if(icon == nil)
		return;
	wl_proxy_set_queue((struct wl_proxy*)icon, icon_state.q);
	for(i = 0; i < NAPPICON; i++)
		if(icon_state.buf[i] != nil
		&& appicons[i].w % ICON_NOMINAL == 0)
			xdg_toplevel_icon_v1_add_buffer(icon,
				icon_state.buf[i],
				appicons[i].w / ICON_NOMINAL);
	xdg_toplevel_icon_manager_v1_set_icon(icon_state.mgr,
		(struct xdg_toplevel*)tl, icon);

	/* Obligation 1: apply the double-buffered state NOW. */
	wl_surface_commit((struct wl_surface*)surf);
	queue_roundtrip(dpy, icon_state.q, &flag);

	/* icon object kept too (cheap, and avoids any ambiguity about
	 * post-set_icon destroy semantics across compositors). */
}
