/*
 * Wayland app-icon promotion for the SDL3 devdraw window.
 *
 * Uses the xdg-toplevel-icon-v1 staging protocol (testing phase; needs
 * wayland-protocols >= 1.36 and a compositor that advertises the
 * global): bind the icon manager, upload a prepacked anvil icon via
 * wl_shm, assign it to the xdg_toplevel object SDL owns.  Compositors
 * lacking the global degrade silently -- this is the "where
 * applicable" arm of Wayland icon advertising.
 *
 * MUST run on the graphics thread (the one that called SDL_Init and
 * pumps SDL events): we create libwayland proxies on SDL's display;
 * sharing the thread with SDL's dispatch avoids cross-thread proxy
 * hazards.  A private event queue keeps our roundtrips off SDL's
 * dispatch path.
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

typedef struct WlIconCtx WlIconCtx;
struct WlIconCtx
{
	void	*mgr;		/* bound xdg_toplevel_icon_manager_v1 */
	void	*shm;		/* bound wl_shm */
	int	synced;		/* roundtrip done flag */
};

static const AppIcon *
pick_icon(void)
{
	const AppIcon *best = nil;
	int i;

	/* 64x64 sweet spot: big enough for HIDPI taskbars, modest pool */
	for(i = 0; i < NAPPICON; i++)
		if(appicons[i].w == 64)
			best = &appicons[i];
	return best != nil ? best : &appicons[NAPPICON - 1];
}

static void
reg_global(void *data, struct wl_registry *reg, uint32_t name,
	const char *iface, uint32_t ver)
{
	WlIconCtx *ctx = (WlIconCtx*)data;

	if(strcmp(iface, xdg_toplevel_icon_manager_v1_interface.name) == 0){
		ctx->mgr = wl_registry_bind(reg, name,
			&xdg_toplevel_icon_manager_v1_interface,
			ver < 1 ? ver : 1);
	}else if(strcmp(iface, wl_shm_interface.name) == 0){
		ctx->shm = wl_registry_bind(reg, name,
			&wl_shm_interface, ver < 1 ? ver : 1);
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
	WlIconCtx *ctx = (WlIconCtx*)data;

	(void)t;
	ctx->synced = 1;
	wl_callback_destroy(cb);
}

static const struct wl_callback_listener sync_listener = {
	sync_done,
};

static int
queue_roundtrip(struct wl_display *dpy, struct wl_event_queue *q,
	WlIconCtx *ctx)
{
	struct wl_callback *sync;

	ctx->synced = 0;
	sync = wl_display_sync(dpy);
	if(sync == nil)
		return -1;
	wl_proxy_set_queue((struct wl_proxy*)sync, q);
	wl_callback_add_listener(sync, &sync_listener, ctx);
	while(!ctx->synced)
		if(wl_display_dispatch_queue(dpy, q) < 0)
			return -1;
	return 0;
}

void
devdraw_wl_set_app_icon(void *vdpy, void *vtoplevel)
{
	struct wl_display *dpy = (struct wl_display*)vdpy;
	struct wl_proxy *tl = (struct wl_proxy*)vtoplevel;
	struct wl_event_queue *q;
	struct wl_registry *reg = nil;
	struct wl_shm_pool *pool = nil;
	struct wl_buffer *buf = nil;
	struct xdg_toplevel_icon_v1 *icon = nil;
	const AppIcon *ic;
	WlIconCtx ctx;
	char path[64];
	int fd = -1;
	unsigned int size, *map;

	if(dpy == nil || tl == nil)
		return;
	memset(&ctx, 0, sizeof ctx);
	q = wl_display_create_queue(dpy);
	if(q == nil)
		return;
	reg = wl_display_get_registry(dpy);
	if(reg == nil)
		goto out;
	wl_proxy_set_queue((struct wl_proxy*)reg, q);
	wl_registry_add_listener(reg, &reg_listener, &ctx);
	if(queue_roundtrip(dpy, q, &ctx) < 0)
		goto out;
	if(ctx.mgr == nil || ctx.shm == nil)
		goto out;	/* compositor lacks the protocol or shm */

	ic = pick_icon();
	size = (unsigned int)ic->w * ic->h * 4;
	snprintf(path, sizeof path, "/acme-icon-%d-wl", (int)getpid());
	fd = shm_open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	if(fd >= 0){
		shm_unlink(path);
		if(ftruncate(fd, size) == 0){
			map = (unsigned int*)mmap(nil, size,
				PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			if(map != MAP_FAILED){
				memcpy(map, ic->px, size);
				munmap(map, size);
				pool = wl_shm_create_pool(ctx.shm, fd, size);
				if(pool != nil){
					wl_proxy_set_queue((struct wl_proxy*)pool, q);
					buf = wl_shm_pool_create_buffer(pool, 0,
						ic->w, ic->h, ic->w * 4,
						WL_SHM_FORMAT_ARGB8888);
					if(buf != nil){
						wl_proxy_set_queue((struct wl_proxy*)buf, q);
						icon = xdg_toplevel_icon_manager_v1_create_icon(ctx.mgr);
						if(icon != nil){
							wl_proxy_set_queue((struct wl_proxy*)icon, q);
							xdg_toplevel_icon_v1_add_buffer(icon, buf, 1);
							xdg_toplevel_icon_manager_v1_set_icon(ctx.mgr,
								(struct xdg_toplevel*)tl, icon);
							queue_roundtrip(dpy, q, &ctx);
						}
					}
				}
			}
		}
	}

out:
	if(icon != nil)
		xdg_toplevel_icon_v1_destroy(icon);
	if(buf != nil)
		wl_buffer_destroy(buf);
	if(pool != nil)
		wl_shm_pool_destroy(pool);
	if(ctx.shm != nil)
		wl_shm_destroy(ctx.shm);
	if(ctx.mgr != nil)
		xdg_toplevel_icon_manager_v1_destroy(ctx.mgr);
	if(reg != nil)
		wl_registry_destroy(reg);
	if(fd >= 0)
		close(fd);
	wl_event_queue_destroy(q);
}
