#ifndef FOREIGN_BACKEND_H
#define FOREIGN_BACKEND_H

#include <stddef.h>

typedef struct ForeignBackend ForeignBackend;
struct ForeignBackend
{
	const char *name;
	int	(*init)(unsigned long long x11win, void *wldpy, void *wlsurf,
			double scalex, double scaley, char *err, int errsz);
	void*	(*spawn)(const char *cmd, const char *dir,
			int x, int y, int w, int h, int *outpid, char *err, int errsz);
	void*	(*adopt)(unsigned long winid,
			int x, int y, int w, int h, char *err, int errsz);
	void	(*resize)(void *handle, int x, int y, int w, int h, int visible);
	void	(*setvisible)(void *handle, int visible);
	void	(*focus)(void *handle);
	void	(*unfocus)(void);
	void	(*undock)(void *handle);
	void	(*destroy)(void *handle, int killproc);
	/* Optional hooks for software-composited backends (Wayland) */
	void	(*pointer)(void *handle, int x, int y, int buttons, int wheel, int leave);
	int	(*copyframe)(void *handle, unsigned char **buf, int *cap,
			int *fw, int *fh, int *dx, int *dy, int *dw, int *dh, int force_full);
	int	(*notifyfd)(void);
	/* Returns: 0 = running, 1 = exited cleanly, -1 = failed (fills err) */
	int	(*pollstatus)(void *handle, char *err, int errsz);
	void	*(*getmenu)(void *handle);
	void	(*paste)(void *handle);
	int	(*getselection)(void *handle, char **out, size_t *outlen);
	void	(*pastetext)(void *handle, const char *text, size_t len);
	/* Pop the next auto-adopted toplevel handle created by an embedded
	 * client or headless launch. Returns NULL when the queue is empty. */
	void	*(*pollnew)(char *name, int namesz, int *outpid);
	/* Launch a command in the embedded compositor's environment without
	 * pre-allocating an Embed window; any resulting toplevels arrive via
	 * pollnew(). */
	int	(*launch)(const char *cmd, const char *dir, char *err, int errsz);
};

extern ForeignBackend foreign_x11_backend;
extern ForeignBackend foreign_wayland_backend;
extern ForeignBackend foreign_win32_backend;

typedef int (*SdlKeyIntercept)(int scancode, int pressed, int repeat);

int	sdl3_get_native_window(char *driver, int drvsz, unsigned long long *x11win,
		void **wldpy, void **wlsurf, double *scalex, double *scaley);
void	sdl3_clientscale(double *sx, double *sy);
void	sdl3_set_key_intercept(SdlKeyIntercept fn);
void	sdl3_reset_input_state(void);
int	sdl3_buttons_held(void);
int	sdl3_post_release_active(void);
void	sdl3_host_cursor_shape(int shape);	/* wp_cursor_shape_v1 host side */

/* Wayland clipboard <-> Acme snarf bridges (foreign-wayland.c) */
void	wl_clipboard_push(const char *utf8, size_t len);
char*	wl_clipboard_pull(size_t *out_len);
void	wl_paste(void *handle);
int	wl_get_selection(void *handle, char **out, size_t *outlen);
void	wl_paste_text(void *handle, const char *text, size_t len);
void	wl_shutdown(void);

/* X11 shield teardown (foreign-x11.c) */
void	x11_shutdown(void);

/* Win32 backend teardown (foreign-win32.c) */
void	win32_shutdown(void);

#endif
