#ifndef ACME_FOREIGN_MENU_H
#define ACME_FOREIGN_MENU_H

#include <stddef.h>

typedef struct ForeignMenu ForeignMenu;

/* Initialize the D-Bus menu worker thread; notify_cb wakes Acme on updates. */
int		foreign_menu_init(void (*notify_cb)(void));

/* Per-pane menu lifecycle */
ForeignMenu	*foreign_menu_create(void);
void		foreign_menu_set_dbusmenu(ForeignMenu *m, const char *service, const char *path);
void		foreign_menu_set_gtk(ForeignMenu *m, const char *service,
			const char *menubar_path, const char *appmenu_path,
			const char *win_path, const char *app_path);
void		foreign_menu_set_x11_window(ForeignMenu *m, unsigned int xid,
			unsigned int leader_xid);

/* Bridge used by foreign-wayland.c to attach a WlSlot's menu to its Xwayland WM slot */
void		foreign_x11_set_slot_menu(void *xwl_handle, void *menu);
void		foreign_menu_clear(ForeignMenu *m);
void		foreign_menu_destroy(ForeignMenu *m);

/*
 * Copy the current inline tag-bar menu string (UTF-8) if its version differs
 * from *last_ver. Returns 1 if copied (updating *last_ver), 0 if unchanged.
 */
int		foreign_menu_get_tag(ForeignMenu *m, unsigned int *last_ver,
			char *out, size_t outsz);

/*
 * Handle a Button-2 command from the tag bar.
 * Returns 1 if handled (matched "..", breadcrumb, active token, or "Menu <path>"),
 * 0 if Acme should execute the command normally.
 */
int		foreign_menu_exec(ForeignMenu *m, const char *cmd);

#ifdef _WIN32
/*
 * Native Win32 menubar support (used by foreign-win32.c): build the
 * HMENU tree incrementally and hand it to foreign_menu_set_native().
 * The builder is consumed (freed) by set_native.
 */
typedef struct FMBuilder FMBuilder;
FMBuilder	*foreign_fmbuilder_new(void);
void		foreign_fmbuilder_leaf(FMBuilder *b, const char *utf8_label,
			int id, int enabled, int checked);
void		foreign_fmbuilder_separator(FMBuilder *b);
void		foreign_fmbuilder_begin(FMBuilder *b, const char *utf8_label);
void		foreign_fmbuilder_end(FMBuilder *b);
void		foreign_menu_set_native(ForeignMenu *m, FMBuilder *b, void *hwnd);
#endif

#endif
