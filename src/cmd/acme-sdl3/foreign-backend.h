#ifndef FOREIGN_BACKEND_H
#define FOREIGN_BACKEND_H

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
};

extern ForeignBackend foreign_x11_backend;
extern ForeignBackend foreign_wayland_backend;

typedef int (*SdlKeyIntercept)(int scancode, int pressed, int repeat);

int	sdl3_get_native_window(char *driver, int drvsz, unsigned long long *x11win,
		void **wldpy, void **wlsurf, double *scalex, double *scaley);
void	sdl3_set_key_intercept(SdlKeyIntercept fn);

#endif
