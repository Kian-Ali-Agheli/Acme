#define _GNU_SOURCE
#include "foreign-menu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>

/*
 * =============== Shared menu-model core ===============
 *
 * Everything in this section is intentionally free of platform or D-Bus
 * headers: it defines the MenuItem tree, the inline tag renderer and the
 * open-submenu stack machinery used BOTH by the D-Bus/gtk worker (below)
 * and by the native Win32 HMENU engine at the bottom of this file.
 */

#define MAX_MENU_DEPTH 8

enum {
	MPROTO_NONE = 0,
	MPROTO_DBUSMENU,
	MPROTO_GTK,
	MPROTO_NATIVE		/* OS-native menubar imported into the model (Win32) */
};

typedef struct MenuItem MenuItem;

typedef struct GtkVal GtkVal;
struct GtkVal
{
	int		type;	/* DBUS_TYPE_INVALID if unset */
	union {
		int		b;
		char		*s;
		int32_t		i32;
		uint32_t	u32;
		int64_t		i64;
		uint64_t	u64;
		double		d;
	} u;
};

typedef struct GtkRawItem GtkRawItem;
struct GtkRawItem
{
	char		*label;
	char		*action;
	int		has_target;
	GtkVal		target;
	int		has_submenu;
	uint32_t	sub_group;
	uint32_t	sub_menu;
	int		has_section;
	uint32_t	sec_group;
	uint32_t	sec_menu;
};

typedef struct GtkMenuModel GtkMenuModel;
struct GtkMenuModel
{
	uint32_t	group;
	uint32_t	menu_id;
	GtkRawItem	*items;
	int		nitems;
	GtkMenuModel	*next;
};

typedef struct GtkAction GtkAction;
struct GtkAction
{
	char		*full_name;	/* "app.<name>" or "win.<name>" */
	int		enabled;
	int		has_state;
	GtkVal		state;
	GtkAction	*next;
};

struct MenuItem
{
	int		id;
	char		*label;
	char		*token;
	int		visible;
	int		enabled;
	int		is_sep;
	int		is_submenu;
	int		is_toggle;
	int		checked;
	char		*action;
	int		has_target;
	GtkVal		target;
	MenuItem	**children;
	int		nchildren;
};

struct ForeignMenu
{
	int		refs;
	int		destroyed;
	char		*service;
	char		*owner;
	char		*path;
	int		proto;
	char		*gtk_menubar_path;
	char		*gtk_appmenu_path;
	char		*gtk_win_path;
	char		*gtk_app_path;
	int		gtk_has_win_actions;
	int		gtk_has_app_actions;
	uint32_t	*gtk_groups;
	int		gtk_ngroups;
	GtkMenuModel	*gtk_models;
	GtkAction	*gtk_actions;
	uint32_t	xids[8];
	int		nxids;
	uintptr_t	native_hwnd;	/* HWND for MPROTO_NATIVE (full 64-bit) */
	int		reg_retries;
	int		bound_via_registrar;
	MenuItem	*root;
	int		depth;
	int		stack_ids[MAX_MENU_DEPTH];
	char		*stack_labels[MAX_MENU_DEPTH];
	int		pending_refresh;
	int		pending_parent;	/* -1 = root + active stack, >= 0 = specific parent */
	char		*tag_str;
	unsigned int	version;
	ForeignMenu	*next;
};

static int		fm_debug;		/* shared verbosity knob (engines set it) */
static void		(*fm_notify)(void);	/* shared "tag changed" wakeup hook */

/* Releases a protocol-specific MenuItem target payload; set by engines
 * that hang auxiliary data off GtkVal (the D-Bus engine assigns
 * gtk_val_clear; native engines leave NULL). */
static void		(*mi_target_free)(GtkVal *);

static char*
strdup_nonempty(const char *s)
{
	return (s != NULL && s[0] != '\0') ? strdup(s) : NULL;
}

static MenuItem*
menu_item_new(const char *label)
{
	MenuItem *n = (MenuItem*)calloc(1, sizeof *n);

	if(n == NULL)
		return NULL;
	n->visible = 1;
	n->enabled = 1;
	n->label = strdup_nonempty(label);
	return n;
}

static void
menu_item_free(MenuItem *it)
{
	int i;

	if(it == NULL)
		return;
	for(i = 0; i < it->nchildren; i++)
		menu_item_free(it->children[i]);
	free(it->children);
	free(it->label);
	free(it->token);
	free(it->action);
	if(mi_target_free != NULL)
		mi_target_free(&it->target);
	free(it);
}

static void
menu_clear_stack_locked(ForeignMenu *m)
{
	int i;
	for(i = 0; i < m->depth; i++){
		free(m->stack_labels[i]);
		m->stack_labels[i] = NULL;
	}
	m->depth = 0;
}

/* ---------- Label sanitization & inline tag formatting ---------- */

static char*
sanitize_base_name(const char *label, char mnem)
{
	char buf[128];
	size_t out = 0;
	const unsigned char *p;
	int prev_us = 1;

	if(label == NULL)
		return strdup("Item");

	for(p = (const unsigned char*)label; *p != '\0' && out < sizeof buf - 2; p++){
		unsigned char c = *p;
		/* Strip toolkit mnemonic ('&' in Qt, '_' in GTK; doubled = literal) */
		if(mnem != 0 && c == (unsigned char)mnem){
			if(p[1] == (unsigned char)mnem){
				p++;
			}else{
				continue;
			}
		}
		if(c == 0xE2 && p[1] == 0x80 && p[2] == 0xA6){
			p += 2;
			continue;
		}
		if(c == '.' && p[1] == '.' && p[2] == '.'){
			p += 2;
			continue;
		}
		if(c == ' ' || c == '\t' || c == '\n' || c == '\r'){
			if(!prev_us && out > 0){
				buf[out++] = '_';
				prev_us = 1;
			}
			continue;
		}
		if(c == '/'){
			buf[out++] = '-';
			prev_us = 0;
			continue;
		}
		if(c >= 0x80 || isalnum(c) || c == '_' || c == '-' || c == '.' || c == '+'){
			buf[out++] = (char)c;
			prev_us = (c == '_');
		}
	}
	while(out > 0 && (buf[out - 1] == '_' || buf[out - 1] == '.'))
		out--;
	if(out == 0)
		return strdup("Item");
	buf[out] = '\0';
	return strdup(buf);
}

static void
assign_child_tokens(MenuItem *parent, char mnem)
{
	int i, j;

	if(parent == NULL)
		return;
	for(i = 0; i < parent->nchildren; i++){
		MenuItem *ch = parent->children[i];
		char *base;
		char tok[160];
		int dup = 1;

		free(ch->token);
		ch->token = NULL;
		if(!ch->visible || !ch->enabled || ch->is_sep)
			continue;

		base = sanitize_base_name(ch->label, mnem);
		/* Cap token length (UTF-8 safe) so verbose items stay compact */
		if(base != NULL){
			size_t bl = strlen(base);
			if(bl > 24){
				bl = 24;
				while(bl > 0 && ((unsigned char)base[bl] & 0xC0) == 0x80)
					bl--;
				base[bl] = '\0';
			}
		}
		for(;;){
			const char *pre = (ch->is_toggle && ch->checked) ? "*" : "";
			const char *suf = ch->is_submenu ? "/" : "";
			int clash = 0;

			if(dup == 1)
				snprintf(tok, sizeof tok, "%s%s%s", pre, base, suf);
			else
				snprintf(tok, sizeof tok, "%s%s_%d%s", pre, base, dup, suf);

			for(j = 0; j < i; j++){
				if(parent->children[j]->token != NULL
				&& strcmp(parent->children[j]->token, tok) == 0){
					clash = 1;
					break;
				}
			}
			if(!clash)
				break;
			dup++;
		}
		free(base);
		ch->token = strdup(tok);
	}
}

static MenuItem*
find_item_by_id(MenuItem *node, int id)
{
	int i;

	if(node == NULL)
		return NULL;
	if(node->id == id)
		return node;
	for(i = 0; i < node->nchildren; i++){
		MenuItem *found = find_item_by_id(node->children[i], id);
		if(found != NULL)
			return found;
	}
	return NULL;
}

static MenuItem*
current_menu_node_locked(ForeignMenu *m)
{
	if(m->root == NULL)
		return NULL;
	while(m->depth > 0){
		MenuItem *n = find_item_by_id(m->root, m->stack_ids[m->depth - 1]);
		if(n != NULL)
			return n;
		free(m->stack_labels[m->depth - 1]);
		m->stack_labels[m->depth - 1] = NULL;
		m->depth--;
	}
	return m->root;
}

/* Re-enter open submenu levels by matching sanitized token names after a
 * tree rebuild; levels whose submenu disappeared are dropped (falling back
 * toward the root) instead of leaving a stale breadcrumb path */
static void
menu_rewalk_stack_locked(ForeignMenu *m)
{
	char *labels[MAX_MENU_DEPTH];
	char mnem;
	int depth = m->depth, i, j;
	MenuItem *node;

	if(depth == 0 || depth > MAX_MENU_DEPTH || m->root == NULL)
		return;
	mnem = '_';
	for(i = 0; i < depth; i++){
		labels[i] = m->stack_labels[i];
		m->stack_labels[i] = NULL;
	}
	m->depth = 0;

	node = m->root;
	for(i = 0; i < depth && node != NULL; i++){
		MenuItem *hit = NULL;
		if(labels[i] == NULL)
			break;
		assign_child_tokens(node, mnem);
		for(j = 0; j < node->nchildren; j++){
			MenuItem *ch = node->children[j];
			char *base;
			int eq;
			if(!ch->is_submenu || !ch->visible || !ch->enabled || ch->is_sep)
				continue;
			base = sanitize_base_name(ch->label, mnem);
			eq = (base != NULL && strcmp(base, labels[i]) == 0);
			free(base);
			if(eq){
				hit = ch;
				break;
			}
		}
		if(hit == NULL)
			break;
		free(labels[i]);
		labels[i] = NULL;
		m->stack_ids[m->depth] = hit->id;
		m->stack_labels[m->depth] = sanitize_base_name(hit->label, mnem);
		m->depth++;
		node = hit;
	}
	for(i = 0; i < depth; i++)
		free(labels[i]);
}

static void
rebuild_tag_locked(ForeignMenu *m)
{
	MenuItem *cur = current_menu_node_locked(m);
	char buf[4096];
	size_t pos = 0;
	int i;

	buf[0] = '\0';
	if(cur != NULL){
		assign_child_tokens(cur, '_');

		if(m->depth > 0){
			pos += (size_t)snprintf(buf + pos, sizeof buf - pos, ".. ");
			for(i = 0; i < m->depth && pos < sizeof buf - 8; i++){
				pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "%s%s",
					i > 0 ? "/" : "",
					m->stack_labels[i] ? m->stack_labels[i] : "Menu");
			}
			if(pos < sizeof buf - 4)
				pos += (size_t)snprintf(buf + pos, sizeof buf - pos, ":");
		}

		for(i = 0; i < cur->nchildren && pos < sizeof buf - 8; i++){
			MenuItem *ch = cur->children[i];
			if(ch->token == NULL)
				continue;
			if(pos >= 200){
				/* Cap total tag length; mark the truncation */
				pos += (size_t)snprintf(buf + pos, sizeof buf - pos, " ...");
				break;
			}
			if(pos > 0 && pos < sizeof buf - 2)
				buf[pos++] = ' ';
			pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "%s", ch->token);
		}
	}

	if(m->tag_str == NULL || strcmp(m->tag_str, buf) != 0){
		free(m->tag_str);
		m->tag_str = strdup(buf);
		m->version++;
		if(fm_debug)
			fprintf(stderr, "foreign-menu: tag -> '%s'\n", buf);
		if(fm_notify != NULL)
			fm_notify();
	}
}

static int
count_active_children(MenuItem *node)
{
	int i, n = 0;
	if(node == NULL)
		return 0;
	for(i = 0; i < node->nchildren; i++){
		MenuItem *ch = node->children[i];
		if(ch->visible && ch->enabled && !ch->is_sep)
			n++;
	}
	return n;
}

static int
token_matches_segment(const char *tok, const char *seg)
{
	size_t tl, sl;

	if(tok == NULL || seg == NULL)
		return 0;
	if((tok[0] == '+' || tok[0] == '*') && tok[0] != seg[0])
		tok++;
	tl = strlen(tok);
	sl = strlen(seg);
	if(tl > 0 && tok[tl - 1] == '/')
		tl--;
	if(sl > 0 && seg[sl - 1] == '/')
		sl--;
	return tl == sl && strncasecmp(tok, seg, tl) == 0;
}

/* ==== End of shared menu-model core ==== */

#ifdef HAVE_DBUS

typedef struct MenuCmd MenuCmd;
typedef struct RegEntry RegEntry;

#include <dbus/dbus.h>
#include <pthread.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <errno.h>


enum {
	MCMD_SET_DBUSMENU = 1,
	MCMD_SET_GTK,
	MCMD_SET_X11_WINDOW,
	MCMD_CLEAR,
	MCMD_OPEN_SUBMENU,
	MCMD_POP,
	MCMD_RESET_ROOT,
	MCMD_ACTIVATE,
	MCMD_EXEC_PATH,
	MCMD_DESTROY
};

struct MenuCmd
{
	int		type;
	ForeignMenu	*menu;
	int		id;
	char		*s1;
	char		*s2;
	char		*s3;
	char		*s4;
	char		*s5;
	uint32_t	u1;
	uint32_t	u2;
	MenuCmd		*next;
};

struct RegEntry
{
	uint32_t	xid;
	char		*service;
	char		*path;
	RegEntry	*next;
};

static int		fm_started;
static int		fm_pipe[2] = { -1, -1 };
static pthread_mutex_t	fm_mu = PTHREAD_MUTEX_INITIALIZER;
static MenuCmd		*fm_cmd_head, *fm_cmd_tail;
static ForeignMenu	*fm_menus;
static DBusConnection	*fm_conn;
static RegEntry		*fm_reg;
static int		fm_owns_registrar;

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

static int
valid_dbus_path(const char *p)
{
	return p != NULL && p[0] == '/';
}

static void
gtk_val_clear(GtkVal *v)
{
	if(v == NULL)
		return;
	if(v->type == DBUS_TYPE_STRING)
		free(v->u.s);
	memset(v, 0, sizeof *v);
	v->type = DBUS_TYPE_INVALID;
}

static void
gtk_val_copy(GtkVal *dst, const GtkVal *src)
{
	*dst = *src;
	if(src->type == DBUS_TYPE_STRING)
		dst->u.s = src->u.s ? strdup(src->u.s) : NULL;
}

static int
gtk_val_equal(const GtkVal *a, const GtkVal *b)
{
	if(a->type != b->type || a->type == DBUS_TYPE_INVALID)
		return 0;
	switch(a->type){
	case DBUS_TYPE_BOOLEAN: return a->u.b == b->u.b;
	case DBUS_TYPE_INT32:   return a->u.i32 == b->u.i32;
	case DBUS_TYPE_UINT32:  return a->u.u32 == b->u.u32;
	case DBUS_TYPE_INT64:   return a->u.i64 == b->u.i64;
	case DBUS_TYPE_UINT64:  return a->u.u64 == b->u.u64;
	case DBUS_TYPE_DOUBLE:  return a->u.d == b->u.d;
	case DBUS_TYPE_STRING:
		return a->u.s != NULL && b->u.s != NULL && strcmp(a->u.s, b->u.s) == 0;
	default:
		return 0;
	}
}

static int
gtk_val_read_variant(DBusMessageIter *var_iter, GtkVal *out)
{
	DBusMessageIter sub;
	int t;

	memset(out, 0, sizeof *out);
	out->type = DBUS_TYPE_INVALID;
	if(dbus_message_iter_get_arg_type(var_iter) != DBUS_TYPE_VARIANT)
		return 0;
	dbus_message_iter_recurse(var_iter, &sub);
	t = dbus_message_iter_get_arg_type(&sub);
	switch(t){
	case DBUS_TYPE_BOOLEAN: {
		dbus_bool_t b = FALSE;
		dbus_message_iter_get_basic(&sub, &b);
		out->type = t;
		out->u.b = b ? 1 : 0;
		return 1;
	}
	case DBUS_TYPE_STRING: {
		const char *s = NULL;
		dbus_message_iter_get_basic(&sub, &s);
		out->type = t;
		out->u.s = s ? strdup(s) : strdup("");
		return 1;
	}
	case DBUS_TYPE_INT32: {
		dbus_int32_t v = 0;
		dbus_message_iter_get_basic(&sub, &v);
		out->type = t;
		out->u.i32 = (int32_t)v;
		return 1;
	}
	case DBUS_TYPE_UINT32: {
		dbus_uint32_t v = 0;
		dbus_message_iter_get_basic(&sub, &v);
		out->type = t;
		out->u.u32 = (uint32_t)v;
		return 1;
	}
	case DBUS_TYPE_INT64: {
		dbus_int64_t v = 0;
		dbus_message_iter_get_basic(&sub, &v);
		out->type = t;
		out->u.i64 = (int64_t)v;
		return 1;
	}
	case DBUS_TYPE_UINT64: {
		dbus_uint64_t v = 0;
		dbus_message_iter_get_basic(&sub, &v);
		out->type = t;
		out->u.u64 = (uint64_t)v;
		return 1;
	}
	case DBUS_TYPE_DOUBLE: {
		double v = 0;
		dbus_message_iter_get_basic(&sub, &v);
		out->type = t;
		out->u.d = v;
		return 1;
	}
	default:
		return 0;
	}
}

static void
gtk_val_append_variant(DBusMessageIter *parent, const GtkVal *v)
{
	DBusMessageIter var;
	const char *sig;

	switch(v->type){
	case DBUS_TYPE_BOOLEAN: sig = "b"; break;
	case DBUS_TYPE_STRING:  sig = "s"; break;
	case DBUS_TYPE_INT32:   sig = "i"; break;
	case DBUS_TYPE_UINT32:  sig = "u"; break;
	case DBUS_TYPE_INT64:   sig = "x"; break;
	case DBUS_TYPE_UINT64:  sig = "t"; break;
	case DBUS_TYPE_DOUBLE:  sig = "d"; break;
	default: return;
	}

	dbus_message_iter_open_container(parent, DBUS_TYPE_VARIANT, sig, &var);
	switch(v->type){
	case DBUS_TYPE_BOOLEAN: {
		dbus_bool_t b = v->u.b ? TRUE : FALSE;
		dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &b);
		break;
	}
	case DBUS_TYPE_STRING: {
		const char *s = v->u.s ? v->u.s : "";
		dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &s);
		break;
	}
	case DBUS_TYPE_INT32: {
		dbus_int32_t x = v->u.i32;
		dbus_message_iter_append_basic(&var, DBUS_TYPE_INT32, &x);
		break;
	}
	case DBUS_TYPE_UINT32: {
		dbus_uint32_t x = v->u.u32;
		dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &x);
		break;
	}
	case DBUS_TYPE_INT64: {
		dbus_int64_t x = v->u.i64;
		dbus_message_iter_append_basic(&var, DBUS_TYPE_INT64, &x);
		break;
	}
	case DBUS_TYPE_UINT64: {
		dbus_uint64_t x = v->u.u64;
		dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT64, &x);
		break;
	}
	case DBUS_TYPE_DOUBLE: {
		double x = v->u.d;
		dbus_message_iter_append_basic(&var, DBUS_TYPE_DOUBLE, &x);
		break;
	}
	}
	dbus_message_iter_close_container(parent, &var);
}

static void
gtk_raw_item_clear(GtkRawItem *ri)
{
	free(ri->label);
	free(ri->action);
	gtk_val_clear(&ri->target);
	memset(ri, 0, sizeof *ri);
}

static void
gtk_free_models_locked(ForeignMenu *m)
{
	GtkMenuModel *mm, *next;
	int i;

	for(mm = m->gtk_models; mm != NULL; mm = next){
		next = mm->next;
		for(i = 0; i < mm->nitems; i++)
			gtk_raw_item_clear(&mm->items[i]);
		free(mm->items);
		free(mm);
	}
	m->gtk_models = NULL;
	free(m->gtk_groups);
	m->gtk_groups = NULL;
	m->gtk_ngroups = 0;
}

static void
gtk_free_actions_locked(ForeignMenu *m)
{
	GtkAction *a, *next;
	for(a = m->gtk_actions; a != NULL; a = next){
		next = a->next;
		free(a->full_name);
		gtk_val_clear(&a->state);
		free(a);
	}
	m->gtk_actions = NULL;
	m->gtk_has_win_actions = 0;
	m->gtk_has_app_actions = 0;
}

static void
gtk_clear_state_locked(ForeignMenu *m)
{
	gtk_free_models_locked(m);
	gtk_free_actions_locked(m);
	free(m->gtk_menubar_path); m->gtk_menubar_path = NULL;
	free(m->gtk_appmenu_path); m->gtk_appmenu_path = NULL;
	free(m->gtk_win_path);     m->gtk_win_path = NULL;
	free(m->gtk_app_path);     m->gtk_app_path = NULL;
}

static void
menu_ref_locked(ForeignMenu *m)
{
	m->refs++;
}

static void
menu_unref_locked(ForeignMenu *m)
{
	m->refs--;
	if(m->refs > 0)
		return;
	menu_clear_stack_locked(m);
	menu_item_free(m->root);
	gtk_clear_state_locked(m);
	free(m->service);
	free(m->path);
	free(m->owner);
	free(m->tag_str);
	free(m);
}

static void
menu_add_xid_locked(ForeignMenu *m, uint32_t id)
{
	int i;
	if(id == 0)
		return;
	for(i = 0; i < m->nxids; i++)
		if(m->xids[i] == id)
			return;
	if(m->nxids < 8)
		m->xids[m->nxids++] = id;
}

static int
menu_has_xid_locked(const ForeignMenu *m, uint32_t id)
{
	int i;
	if(id == 0)
		return 0;
	for(i = 0; i < m->nxids; i++)
		if(m->xids[i] == id)
			return 1;
	return 0;
}

/* Queue a menu command; fm_mu must already be held by the caller. */
static void
post_mcmd_locked(int type, ForeignMenu *m, int id, const char *s1, const char *s2)
{
	MenuCmd *c;
	char b = 'm';

	if(!fm_started || m == NULL)
		return;
	c = (MenuCmd*)calloc(1, sizeof *c);
	if(c == NULL)
		return;
	c->type = type;
	c->menu = m;
	c->id = id;
	c->s1 = s1 ? strdup(s1) : NULL;
	c->s2 = s2 ? strdup(s2) : NULL;

	menu_ref_locked(m);
	if(fm_cmd_tail != NULL)
		fm_cmd_tail->next = c;
	else
		fm_cmd_head = c;
	fm_cmd_tail = c;

	if(fm_pipe[1] >= 0){
		ssize_t r = write(fm_pipe[1], &b, 1);
		(void)r;
	}
}

static void
post_mcmd(int type, ForeignMenu *m, int id, const char *s1, const char *s2)
{
	if(!fm_started || m == NULL)
		return;
	pthread_mutex_lock(&fm_mu);
	post_mcmd_locked(type, m, id, s1, s2);
	pthread_mutex_unlock(&fm_mu);
}

/* ---------- com.canonical.dbusmenu client ---------- */

static MenuItem*
parse_layout_struct(DBusMessageIter *st_iter)
{
	DBusMessageIter st, props, entry, var, children, ch_var;
	MenuItem *it;
	dbus_int32_t id = 0;

	if(dbus_message_iter_get_arg_type(st_iter) != DBUS_TYPE_STRUCT)
		return NULL;

	it = (MenuItem*)calloc(1, sizeof *it);
	if(it == NULL)
		return NULL;
	it->visible = 1;
	it->enabled = 1;

	dbus_message_iter_recurse(st_iter, &st);
	if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32){
		dbus_message_iter_get_basic(&st, &id);
		it->id = (int)id;
		dbus_message_iter_next(&st);
	}

	/* a{sv}: properties */
	if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY){
		dbus_message_iter_recurse(&st, &props);
		while(dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY){
			const char *key = NULL;
			dbus_message_iter_recurse(&props, &entry);
			if(dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING){
				dbus_message_iter_get_basic(&entry, &key);
				dbus_message_iter_next(&entry);
				if(key != NULL && dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT){
					int vt;
					dbus_message_iter_recurse(&entry, &var);
					vt = dbus_message_iter_get_arg_type(&var);
					if(strcmp(key, "label") == 0 && vt == DBUS_TYPE_STRING){
						const char *s = NULL;
						dbus_message_iter_get_basic(&var, &s);
						free(it->label);
						it->label = s ? strdup(s) : NULL;
					}else if(strcmp(key, "type") == 0 && vt == DBUS_TYPE_STRING){
						const char *s = NULL;
						dbus_message_iter_get_basic(&var, &s);
						if(s != NULL && strcmp(s, "separator") == 0)
							it->is_sep = 1;
					}else if(strcmp(key, "children-display") == 0 && vt == DBUS_TYPE_STRING){
						const char *s = NULL;
						dbus_message_iter_get_basic(&var, &s);
						if(s != NULL && strcmp(s, "submenu") == 0)
							it->is_submenu = 1;
					}else if(strcmp(key, "visible") == 0 && vt == DBUS_TYPE_BOOLEAN){
						dbus_bool_t b = TRUE;
						dbus_message_iter_get_basic(&var, &b);
						it->visible = b ? 1 : 0;
					}else if(strcmp(key, "enabled") == 0 && vt == DBUS_TYPE_BOOLEAN){
						dbus_bool_t b = TRUE;
						dbus_message_iter_get_basic(&var, &b);
						it->enabled = b ? 1 : 0;
					}else if(strcmp(key, "toggle-type") == 0 && vt == DBUS_TYPE_STRING){
						const char *s = NULL;
						dbus_message_iter_get_basic(&var, &s);
						if(s != NULL && (strcmp(s, "checkmark") == 0 || strcmp(s, "radio") == 0))
							it->is_toggle = 1;
					}else if(strcmp(key, "toggle-state") == 0 && vt == DBUS_TYPE_INT32){
						dbus_int32_t ts = 0;
						dbus_message_iter_get_basic(&var, &ts);
						it->checked = (ts == 1);
					}
				}
			}
			dbus_message_iter_next(&props);
		}
		dbus_message_iter_next(&st);
	}

	/* av: child structs wrapped in variants */
	if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY){
		int cap = 0;
		dbus_message_iter_recurse(&st, &children);
		while(dbus_message_iter_get_arg_type(&children) == DBUS_TYPE_VARIANT){
			MenuItem *ch;
			dbus_message_iter_recurse(&children, &ch_var);
			ch = parse_layout_struct(&ch_var);
			if(ch != NULL){
				if(it->nchildren >= cap){
					int ncap = cap ? cap * 2 : 8;
					MenuItem **nc = (MenuItem**)realloc(it->children,
						(size_t)ncap * sizeof(MenuItem*));
					if(nc == NULL){
						menu_item_free(ch);
						break;
					}
					it->children = nc;
					cap = ncap;
				}
				it->children[it->nchildren++] = ch;
			}
			dbus_message_iter_next(&children);
		}
		if(it->nchildren > 0)
			it->is_submenu = 1;
	}

	return it;
}

static void
dbusmenu_about_to_show(const char *service, const char *path, int item_id)
{
	DBusMessage *msg, *reply;
	DBusError err;
	dbus_int32_t id = item_id;

	if(fm_conn == NULL || service == NULL || path == NULL)
		return;
	msg = dbus_message_new_method_call(service, path,
		"com.canonical.dbusmenu", "AboutToShow");
	if(msg == NULL)
		return;
	dbus_message_append_args(msg, DBUS_TYPE_INT32, &id, DBUS_TYPE_INVALID);
	dbus_error_init(&err);
	reply = dbus_connection_send_with_reply_and_block(fm_conn, msg, 500, &err);
	dbus_message_unref(msg);
	if(reply != NULL)
		dbus_message_unref(reply);
	if(dbus_error_is_set(&err))
		dbus_error_free(&err);
}

static MenuItem*
dbusmenu_get_layout(const char *service, const char *path, int parent_id, int depth)
{
	DBusMessage *msg, *reply;
	DBusMessageIter iter, arr;
	DBusError err;
	dbus_int32_t pid = parent_id, rdepth = depth;
	MenuItem *res = NULL;

	if(fm_conn == NULL || service == NULL || path == NULL)
		return NULL;
	msg = dbus_message_new_method_call(service, path,
		"com.canonical.dbusmenu", "GetLayout");
	if(msg == NULL)
		return NULL;

	dbus_message_iter_init_append(msg, &iter);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_INT32, &pid);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_INT32, &rdepth);
	dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "s", &arr);
	dbus_message_iter_close_container(&iter, &arr);

	dbus_error_init(&err);
	reply = dbus_connection_send_with_reply_and_block(fm_conn, msg, 800, &err);
	dbus_message_unref(msg);
	if(reply == NULL){
		if(fm_debug && dbus_error_is_set(&err))
			fprintf(stderr, "foreign-menu: GetLayout(%s %s id=%d) failed: %s\n",
				service, path, parent_id, err.message);
		if(dbus_error_is_set(&err))
			dbus_error_free(&err);
		return NULL;
	}

	if(dbus_message_iter_init(reply, &iter)){
		/* Skip revision (u) */
		if(dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_UINT32)
			dbus_message_iter_next(&iter);
		res = parse_layout_struct(&iter);
	}
	dbus_message_unref(reply);
	return res;
}

static void
dbusmenu_send_event(const char *service, const char *path, int item_id, const char *ev_name)
{
	DBusMessage *msg, *reply;
	DBusMessageIter iter, var;
	DBusError err;
	dbus_int32_t id = item_id;
	const char *empty = "";
	dbus_uint32_t ts = (dbus_uint32_t)time(NULL);

	if(fm_conn == NULL || service == NULL || path == NULL)
		return;
	msg = dbus_message_new_method_call(service, path,
		"com.canonical.dbusmenu", "Event");
	if(msg == NULL)
		return;

	dbus_message_iter_init_append(msg, &iter);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_INT32, &id);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &ev_name);
	dbus_message_iter_open_container(&iter, DBUS_TYPE_VARIANT, "s", &var);
	dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &empty);
	dbus_message_iter_close_container(&iter, &var);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_UINT32, &ts);

	dbus_error_init(&err);
	reply = dbus_connection_send_with_reply_and_block(fm_conn, msg, 500, &err);
	dbus_message_unref(msg);
	if(fm_debug){
		if(reply == NULL && dbus_error_is_set(&err))
			fprintf(stderr, "foreign-menu: Event(%s %s id=%d '%s') err: %s\n",
				service, path, item_id, ev_name, err.message);
		else
			fprintf(stderr, "foreign-menu: Event(%s %s id=%d '%s') ok\n",
				service, path, item_id, ev_name);
	}
	if(reply != NULL)
		dbus_message_unref(reply);
	if(dbus_error_is_set(&err))
		dbus_error_free(&err);
}

static char*
resolve_bus_owner(const char *service)
{
	DBusMessage *msg, *reply;
	DBusError err;
	const char *owner = NULL;
	char *res = NULL;

	if(fm_conn == NULL || service == NULL || service[0] == '\0')
		return NULL;
	if(service[0] == ':')
		return strdup(service);
	msg = dbus_message_new_method_call("org.freedesktop.DBus",
		"/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner");
	if(msg == NULL)
		return NULL;
	dbus_message_append_args(msg, DBUS_TYPE_STRING, &service, DBUS_TYPE_INVALID);
	dbus_error_init(&err);
	reply = dbus_connection_send_with_reply_and_block(fm_conn, msg, 500, &err);
	dbus_message_unref(msg);
	if(reply != NULL){
		if(dbus_message_get_args(reply, NULL, DBUS_TYPE_STRING, &owner, DBUS_TYPE_INVALID) && owner != NULL)
			res = strdup(owner);
		dbus_message_unref(reply);
	}
	if(dbus_error_is_set(&err))
		dbus_error_free(&err);
	return res;
}

static void
send_closed_ids(const char *svc, const char *pth, const int *ids, int n)
{
	int i;
	if(svc == NULL || pth == NULL)
		return;
	for(i = n - 1; i >= 0; i--)
		dbusmenu_send_event(svc, pth, ids[i], "closed");
}


static void
replace_node_children(MenuItem *dst, MenuItem *src)
{
	int i;

	if(dst == NULL || src == NULL)
		return;
	for(i = 0; i < dst->nchildren; i++)
		menu_item_free(dst->children[i]);
	free(dst->children);
	dst->children = src->children;
	dst->nchildren = src->nchildren;
	src->children = NULL;
	src->nchildren = 0;
}

static void
refresh_menu_node_ex(ForeignMenu *m, int parent_id, int call_about_to_show, int rebuild)
{
	char *svc = NULL, *pth = NULL;
	MenuItem *fetched;
	int req_depth = (parent_id == 0) ? 2 : 1;

	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed && m->service != NULL && m->path != NULL){
		svc = strdup(m->service);
		pth = strdup(m->path);
	}
	pthread_mutex_unlock(&fm_mu);
	if(svc == NULL || pth == NULL){
		free(svc);
		free(pth);
		return;
	}

	if(call_about_to_show)
		dbusmenu_about_to_show(svc, pth, parent_id);
	fetched = dbusmenu_get_layout(svc, pth, parent_id, req_depth);
	free(svc);
	free(pth);

	if(fetched == NULL)
		return;

	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed){
		if(parent_id == 0 || m->root == NULL){
			menu_item_free(m->root);
			m->root = fetched;
			fetched = NULL;
		}else{
			MenuItem *target = find_item_by_id(m->root, parent_id);
			if(target != NULL)
				replace_node_children(target, fetched);
		}
		if(rebuild)
			rebuild_tag_locked(m);
	}
	pthread_mutex_unlock(&fm_mu);
	menu_item_free(fetched);
}

static void
refresh_menu_node(ForeignMenu *m, int parent_id)
{
	refresh_menu_node_ex(m, parent_id, 1, 1);
}

/* Read-only refresh (NEVER calls AboutToShow or Event("opened")) */
static void
refresh_menu_passive(ForeignMenu *m, int parent_id)
{
	int ids[MAX_MENU_DEPTH];
	int depth = 0, i, has_parent = 0;

	pthread_mutex_lock(&fm_mu);
	if(m->destroyed){
		pthread_mutex_unlock(&fm_mu);
		return;
	}
	depth = m->depth;
	for(i = 0; i < depth; i++)
		ids[i] = m->stack_ids[i];
	if(parent_id > 0 && find_item_by_id(m->root, parent_id) != NULL)
		has_parent = 1;
	pthread_mutex_unlock(&fm_mu);

	if(has_parent){
		refresh_menu_node_ex(m, parent_id, 0, 1);
		return;
	}

	/* Root or unknown parent: refresh root, then re-populate open stack levels */
	refresh_menu_node_ex(m, 0, 0, depth == 0);
	for(i = 0; i < depth; i++)
		refresh_menu_node_ex(m, ids[i], 0, 0);

	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed){
		menu_rewalk_stack_locked(m);
		rebuild_tag_locked(m);
	}
	pthread_mutex_unlock(&fm_mu);
}


static void gtk_activate_action(ForeignMenu *m, const char *action,
	int has_target, const GtkVal *target);

static void
exec_menu_path(ForeignMenu *m, const char *path_arg)
{
	char *copy, *seg, *save = NULL;
	int cur_id = 0;
	int matched_id = -1, matched_sub = 0;
	int walked[MAX_MENU_DEPTH], nwalked = 0;
	char *svc = NULL, *pth = NULL;
	MenuItem *hit = NULL;
	int is_gtk;

	if(path_arg == NULL)
		return;
	while(*path_arg == ' ' || *path_arg == '\t')
		path_arg++;
	if(*path_arg == '\0'){
		pthread_mutex_lock(&fm_mu);
		menu_clear_stack_locked(m);
		rebuild_tag_locked(m);
		pthread_mutex_unlock(&fm_mu);
		return;
	}

	pthread_mutex_lock(&fm_mu);
	is_gtk = (m->proto == MPROTO_GTK);
	if(!is_gtk && m->service != NULL && m->path != NULL){
		svc = strdup(m->service);
		pth = strdup(m->path);
	}
	pthread_mutex_unlock(&fm_mu);
	if(!is_gtk && (svc == NULL || pth == NULL)){
		free(svc);
		free(pth);
		return;
	}

	if(is_gtk){
		/* GTK tree is fully materialized; walk tokens directly */
		copy = strdup(path_arg);
		for(seg = strtok_r(copy, "/", &save); seg != NULL; seg = strtok_r(NULL, "/", &save)){
			MenuItem *node = NULL;

			pthread_mutex_lock(&fm_mu);
			node = find_item_by_id(m->root, cur_id);
			if(node != NULL){
				int i;
				assign_child_tokens(node, '_');
				for(i = 0; i < node->nchildren; i++){
					if(token_matches_segment(node->children[i]->token, seg)){
						hit = node->children[i];
						break;
					}
				}
			}
			if(hit != NULL){
				matched_id = hit->id;
				matched_sub = hit->is_submenu;
			}else{
				matched_id = -1;
			}
			pthread_mutex_unlock(&fm_mu);

			if(matched_id < 0)
				break;
			cur_id = matched_id;
		}
		free(copy);

		if(matched_id >= 0){
			char *act = NULL;
			int has_t = 0;
			GtkVal tval;

			memset(&tval, 0, sizeof tval);
			tval.type = DBUS_TYPE_INVALID;
			pthread_mutex_lock(&fm_mu);
			hit = find_item_by_id(m->root, matched_id);
			if(hit != NULL && hit->action != NULL){
				act = strdup(hit->action);
				has_t = hit->has_target;
				gtk_val_copy(&tval, &hit->target);
			}
			menu_clear_stack_locked(m);
			if(matched_sub && hit != NULL && m->depth < MAX_MENU_DEPTH){
				m->stack_ids[m->depth] = matched_id;
				m->stack_labels[m->depth] = sanitize_base_name(hit->label, '_');
				m->depth++;
			}
			rebuild_tag_locked(m);
			pthread_mutex_unlock(&fm_mu);
			if(!matched_sub && act != NULL)
				gtk_activate_action(m, act, has_t, &tval);
			gtk_val_clear(&tval);
			free(act);
		}
		return;
	}

	copy = strdup(path_arg);
	for(seg = strtok_r(copy, "/", &save); seg != NULL; seg = strtok_r(NULL, "/", &save)){
		MenuItem *node;
		int i;

		refresh_menu_node(m, cur_id);

		pthread_mutex_lock(&fm_mu);
		node = find_item_by_id(m->root, cur_id);
		if(node != NULL){
			assign_child_tokens(node, '_');
			for(i = 0; i < node->nchildren; i++){
				if(token_matches_segment(node->children[i]->token, seg)){
					hit = node->children[i];
					break;
				}
			}
		}
		if(hit != NULL){
			matched_id = hit->id;
			matched_sub = hit->is_submenu;
			if(nwalked < MAX_MENU_DEPTH)
				walked[nwalked++] = matched_id;
		}else{
			matched_id = -1;
		}
		pthread_mutex_unlock(&fm_mu);

		if(matched_id < 0)
			break;
		cur_id = matched_id;
	}
	free(copy);

	if(matched_id >= 0){
		if(!matched_sub){
			dbusmenu_send_event(svc, pth, matched_id, "clicked");
			if(nwalked > 1)
				send_closed_ids(svc, pth, walked, nwalked - 1);
			pthread_mutex_lock(&fm_mu);
			menu_clear_stack_locked(m);
			rebuild_tag_locked(m);
			pthread_mutex_unlock(&fm_mu);
		}else{
			int nactive;
			refresh_menu_node(m, matched_id);
			pthread_mutex_lock(&fm_mu);
			hit = find_item_by_id(m->root, matched_id);
			nactive = count_active_children(hit);
			if(hit != NULL && nactive == 0){
				/* Empty submenu: activate instead of opening */
				menu_clear_stack_locked(m);
				pthread_mutex_unlock(&fm_mu);
				dbusmenu_send_event(svc, pth, matched_id, "clicked");
				if(nwalked > 0)
					send_closed_ids(svc, pth, walked, nwalked);
				pthread_mutex_lock(&fm_mu);
				rebuild_tag_locked(m);
				pthread_mutex_unlock(&fm_mu);
			}else{
				menu_clear_stack_locked(m);
				if(m->depth < MAX_MENU_DEPTH){
					m->stack_ids[m->depth] = matched_id;
					m->stack_labels[m->depth] = sanitize_base_name(hit ? hit->label : "Menu", '_');
					m->depth++;
				}
				rebuild_tag_locked(m);
				pthread_mutex_unlock(&fm_mu);
			}
		}
	}
	free(svc);
	free(pth);
}

/* ---------- org.gtk.Menus & org.gtk.Actions client ---------- */

static int
gtk_group_subscribed_locked(ForeignMenu *m, uint32_t grp)
{
	int i;
	for(i = 0; i < m->gtk_ngroups; i++){
		if(m->gtk_groups[i] == grp)
			return 1;
	}
	return 0;
}

static void
gtk_mark_group_subscribed_locked(ForeignMenu *m, uint32_t grp)
{
	uint32_t *ng;
	if(gtk_group_subscribed_locked(m, grp))
		return;
	ng = (uint32_t*)realloc(m->gtk_groups, (size_t)(m->gtk_ngroups + 1) * sizeof(uint32_t));
	if(ng == NULL)
		return;
	m->gtk_groups = ng;
	m->gtk_groups[m->gtk_ngroups++] = grp;
}

static GtkMenuModel*
gtk_find_model_locked(ForeignMenu *m, uint32_t grp, uint32_t mid, int create)
{
	GtkMenuModel *mm;
	for(mm = m->gtk_models; mm != NULL; mm = mm->next){
		if(mm->group == grp && mm->menu_id == mid)
			return mm;
	}
	if(!create)
		return NULL;
	mm = (GtkMenuModel*)calloc(1, sizeof *mm);
	if(mm == NULL)
		return NULL;
	mm->group = grp;
	mm->menu_id = mid;
	mm->next = m->gtk_models;
	m->gtk_models = mm;
	return mm;
}

static void
gtk_parse_raw_item_dict(DBusMessageIter *dict_iter, GtkRawItem *ri)
{
	DBusMessageIter props, entry, var, st;

	memset(ri, 0, sizeof *ri);
	ri->target.type = DBUS_TYPE_INVALID;
	if(dbus_message_iter_get_arg_type(dict_iter) != DBUS_TYPE_ARRAY)
		return;
	dbus_message_iter_recurse(dict_iter, &props);
	while(dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY){
		const char *key = NULL;
		dbus_message_iter_recurse(&props, &entry);
		if(dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING){
			dbus_message_iter_get_basic(&entry, &key);
			dbus_message_iter_next(&entry);
			if(key != NULL && dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT){
				dbus_message_iter_recurse(&entry, &var);
				if(strcmp(key, "label") == 0
				&& dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING){
					const char *s = NULL;
					dbus_message_iter_get_basic(&var, &s);
					free(ri->label);
					ri->label = s ? strdup(s) : NULL;
				}else if(strcmp(key, "action") == 0
				&& dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING){
					const char *s = NULL;
					dbus_message_iter_get_basic(&var, &s);
					free(ri->action);
					ri->action = s ? strdup(s) : NULL;
				}else if(strcmp(key, "target") == 0){
					gtk_val_clear(&ri->target);
					ri->has_target = gtk_val_read_variant(&entry, &ri->target);
				}else if((strcmp(key, ":submenu") == 0 || strcmp(key, ":section") == 0)
				&& dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRUCT){
					dbus_uint32_t g = 0, id = 0;
					dbus_message_iter_recurse(&var, &st);
					if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_UINT32){
						dbus_message_iter_get_basic(&st, &g);
						dbus_message_iter_next(&st);
						if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_UINT32){
							dbus_message_iter_get_basic(&st, &id);
							if(strcmp(key, ":submenu") == 0){
								ri->has_submenu = 1;
								ri->sub_group = (uint32_t)g;
								ri->sub_menu = (uint32_t)id;
							}else{
								ri->has_section = 1;
								ri->sec_group = (uint32_t)g;
								ri->sec_menu = (uint32_t)id;
							}
						}
					}
				}
			}
		}
		dbus_message_iter_next(&props);
	}
}

static GtkRawItem*
gtk_parse_item_array(DBusMessageIter *arr_iter, int *nout)
{
	DBusMessageIter it;
	GtkRawItem *items = NULL;
	int n = 0, cap = 0;

	*nout = 0;
	if(dbus_message_iter_get_arg_type(arr_iter) != DBUS_TYPE_ARRAY)
		return NULL;
	dbus_message_iter_recurse(arr_iter, &it);
	while(dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY){
		if(n >= cap){
			int ncap = cap ? cap * 2 : 8;
			GtkRawItem *ni = (GtkRawItem*)realloc(items, (size_t)ncap * sizeof *ni);
			if(ni == NULL)
				break;
			items = ni;
			cap = ncap;
		}
		gtk_parse_raw_item_dict(&it, &items[n++]);
		dbus_message_iter_next(&it);
	}
	*nout = n;
	return items;
}

static void
gtk_menus_end_groups(const char *service, const char *path,
	const uint32_t *groups, int ngroups)
{
	DBusMessage *msg;
	DBusMessageIter iter, arr;
	int i;

	if(fm_conn == NULL || service == NULL || !valid_dbus_path(path) || ngroups <= 0)
		return;
	msg = dbus_message_new_method_call(service, path, "org.gtk.Menus", "End");
	if(msg == NULL)
		return;
	dbus_message_iter_init_append(msg, &iter);
	dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "u", &arr);
	for(i = 0; i < ngroups; i++){
		dbus_uint32_t g = groups[i];
		dbus_message_iter_append_basic(&arr, DBUS_TYPE_UINT32, &g);
	}
	dbus_message_iter_close_container(&iter, &arr);
	dbus_message_set_no_reply(msg, TRUE);
	dbus_connection_send(fm_conn, msg, NULL);
	dbus_connection_flush(fm_conn);
	dbus_message_unref(msg);
}

static int
gtk_menus_start_groups(ForeignMenu *m, const uint32_t *groups, int ngroups)
{
	char *svc = NULL, *pth = NULL;
	DBusMessage *msg, *reply;
	DBusMessageIter iter, arr, outer, st;
	DBusError err;
	int i, got = 0;
	int ngroups_parsed = 0, nitems_tot = 0;

	if(fm_conn == NULL || ngroups <= 0)
		return 0;
	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed && m->service != NULL && valid_dbus_path(m->path)){
		svc = strdup(m->service);
		pth = strdup(m->path);
	}
	pthread_mutex_unlock(&fm_mu);
	if(svc == NULL || pth == NULL){
		free(svc); free(pth);
		return 0;
	}

	msg = dbus_message_new_method_call(svc, pth, "org.gtk.Menus", "Start");
	if(msg == NULL){
		free(svc); free(pth);
		return 0;
	}
	dbus_message_iter_init_append(msg, &iter);
	dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "u", &arr);
	for(i = 0; i < ngroups; i++){
		dbus_uint32_t g = groups[i];
		dbus_message_iter_append_basic(&arr, DBUS_TYPE_UINT32, &g);
	}
	dbus_message_iter_close_container(&iter, &arr);

	dbus_error_init(&err);
	reply = dbus_connection_send_with_reply_and_block(fm_conn, msg, 800, &err);
	dbus_message_unref(msg);
	if(reply == NULL){
		if(fm_debug && dbus_error_is_set(&err))
			fprintf(stderr, "foreign-menu: org.gtk.Menus.Start(%s %s) err: %s\n",
				svc, pth, err.message);
		if(dbus_error_is_set(&err))
			dbus_error_free(&err);
		free(svc); free(pth);
		return 0;
	}
	free(svc); free(pth);

	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed){
		for(i = 0; i < ngroups; i++)
			gtk_mark_group_subscribed_locked(m, groups[i]);

		if(dbus_message_iter_init(reply, &iter)
		&& dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY){
			dbus_message_iter_recurse(&iter, &outer);
			while(dbus_message_iter_get_arg_type(&outer) == DBUS_TYPE_STRUCT){
				dbus_uint32_t g = 0, mid = 0;
				GtkRawItem *items = NULL;
				int nitems = 0;
				GtkMenuModel *mm;

				dbus_message_iter_recurse(&outer, &st);
				if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_UINT32){
					dbus_message_iter_get_basic(&st, &g);
					dbus_message_iter_next(&st);
				}
				if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_UINT32){
					dbus_message_iter_get_basic(&st, &mid);
					dbus_message_iter_next(&st);
				}
				items = gtk_parse_item_array(&st, &nitems);
				ngroups_parsed++;
				nitems_tot += nitems;
				mm = gtk_find_model_locked(m, (uint32_t)g, (uint32_t)mid, 1);
				if(mm != NULL){
					int k;
					for(k = 0; k < mm->nitems; k++)
						gtk_raw_item_clear(&mm->items[k]);
					free(mm->items);
					mm->items = items;
					mm->nitems = nitems;
					got++;
				}else{
					int k;
					for(k = 0; k < nitems; k++)
						gtk_raw_item_clear(&items[k]);
					free(items);
				}
				dbus_message_iter_next(&outer);
			}
		}
		if(fm_debug)
			fprintf(stderr, "foreign-menu: gtk Start(%s) -> %d groups, %d items\n",
				dbus_message_get_path(reply) ? dbus_message_get_path(reply) : "",
				ngroups_parsed, nitems_tot);
	}
	pthread_mutex_unlock(&fm_mu);
	dbus_message_unref(reply);
	return got;
}

static GtkAction*
gtk_find_action_locked(ForeignMenu *m, const char *full_name, int create)
{
	GtkAction *a;
	for(a = m->gtk_actions; a != NULL; a = a->next){
		if(strcmp(a->full_name, full_name) == 0)
			return a;
	}
	if(!create)
		return NULL;
	a = (GtkAction*)calloc(1, sizeof *a);
	if(a == NULL)
		return NULL;
	a->full_name = strdup(full_name);
	a->enabled = 1;
	a->state.type = DBUS_TYPE_INVALID;
	a->next = m->gtk_actions;
	m->gtk_actions = a;
	return a;
}

static void
gtk_parse_action_desc_dict_locked(ForeignMenu *m, const char *prefix,
	DBusMessageIter *dict_iter)
{
	DBusMessageIter entries, ent, st, states;

	if(dbus_message_iter_get_arg_type(dict_iter) != DBUS_TYPE_ARRAY)
		return;
	dbus_message_iter_recurse(dict_iter, &entries);
	while(dbus_message_iter_get_arg_type(&entries) == DBUS_TYPE_DICT_ENTRY){
		const char *name = NULL;
		dbus_message_iter_recurse(&entries, &ent);
		if(dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_STRING){
			dbus_message_iter_get_basic(&ent, &name);
			dbus_message_iter_next(&ent);
			if(name != NULL && dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_STRUCT){
				char full[256];
				GtkAction *a;
				dbus_bool_t en = TRUE;

				snprintf(full, sizeof full, "%s%s", prefix, name);
				a = gtk_find_action_locked(m, full, 1);
				if(a != NULL){
					dbus_message_iter_recurse(&ent, &st);
					if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_BOOLEAN){
						dbus_message_iter_get_basic(&st, &en);
						a->enabled = en ? 1 : 0;
						dbus_message_iter_next(&st);
					}
					/* Skip parameter signature (g) */
					if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_SIGNATURE)
						dbus_message_iter_next(&st);
					/* State array (av) */
					gtk_val_clear(&a->state);
					a->has_state = 0;
					if(dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY){
						dbus_message_iter_recurse(&st, &states);
						if(dbus_message_iter_get_arg_type(&states) == DBUS_TYPE_VARIANT)
							a->has_state = gtk_val_read_variant(&states, &a->state);
					}
				}
			}
		}
		dbus_message_iter_next(&entries);
	}
}

static int
gtk_fetch_actions_group(ForeignMenu *m, const char *service, const char *path,
	const char *prefix)
{
	DBusMessage *msg, *reply;
	DBusMessageIter iter;
	DBusError err;

	if(fm_conn == NULL || service == NULL || !valid_dbus_path(path))
		return 0;
	msg = dbus_message_new_method_call(service, path, "org.gtk.Actions", "DescribeAll");
	if(msg == NULL)
		return 0;
	dbus_error_init(&err);
	reply = dbus_connection_send_with_reply_and_block(fm_conn, msg, 800, &err);
	dbus_message_unref(msg);
	if(reply == NULL){
		if(fm_debug && dbus_error_is_set(&err))
			fprintf(stderr, "foreign-menu: DescribeAll(%s %s) err: %s\n",
				service, path, err.message);
		if(dbus_error_is_set(&err))
			dbus_error_free(&err);
		return 0;
	}
	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed && dbus_message_iter_init(reply, &iter))
		gtk_parse_action_desc_dict_locked(m, prefix, &iter);
	pthread_mutex_unlock(&fm_mu);
	dbus_message_unref(reply);
	return 1;
}

static int
gtk_submenu_id(uint32_t grp, uint32_t mid)
{
	return (int)(((grp & 0x3FFF) << 16) | (mid & 0xFFFF)) + 1;
}

static void
gtk_append_child(MenuItem *parent, MenuItem *ch)
{
	MenuItem **nc = (MenuItem**)realloc(parent->children,
		(size_t)(parent->nchildren + 1) * sizeof(MenuItem*));
	if(nc == NULL){
		menu_item_free(ch);
		return;
	}
	parent->children = nc;
	parent->children[parent->nchildren++] = ch;
}

static void
gtk_build_node_locked(ForeignMenu *m, MenuItem *parent,
	uint32_t grp, uint32_t mid, int depth, int *leaf_seq)
{
	GtkMenuModel *mm;
	int i;

	if(depth > MAX_MENU_DEPTH + 4)
		return;
	mm = gtk_find_model_locked(m, grp, mid, 0);
	if(mm == NULL)
		return;

	for(i = 0; i < mm->nitems; i++){
		GtkRawItem *ri = &mm->items[i];
		MenuItem *ch;

		if(ri->has_section){
			gtk_build_node_locked(m, parent, ri->sec_group, ri->sec_menu,
				depth + 1, leaf_seq);
			continue;
		}
		if(ri->label == NULL || ri->label[0] == '\0')
			continue;

		ch = (MenuItem*)calloc(1, sizeof *ch);
		if(ch == NULL)
			continue;
		ch->visible = 1;
		ch->enabled = 1;
		ch->label = strdup(ri->label);
		ch->target.type = DBUS_TYPE_INVALID;

		if(ri->has_submenu){
			ch->id = gtk_submenu_id(ri->sub_group, ri->sub_menu);
			ch->is_submenu = 1;
			gtk_build_node_locked(m, ch, ri->sub_group, ri->sub_menu,
				depth + 1, leaf_seq);
		}else{
			ch->id = 0x40000000 + ((*leaf_seq)++);
			if(ri->action != NULL){
				GtkAction *a;
				ch->action = strdup(ri->action);
				if(ri->has_target){
					ch->has_target = 1;
					gtk_val_copy(&ch->target, &ri->target);
				}
				a = gtk_find_action_locked(m, ri->action, 0);
				if(a != NULL){
					ch->enabled = a->enabled;
					if(a->has_state){
						if(a->state.type == DBUS_TYPE_BOOLEAN && !ch->has_target){
							ch->is_toggle = 1;
							ch->checked = a->state.u.b;
						}else if(ch->has_target){
							ch->is_toggle = 1;
							ch->checked = gtk_val_equal(&a->state, &ch->target);
						}
					}
				}else if((strncmp(ri->action, "win.", 4) == 0 && m->gtk_has_win_actions)
				      || (strncmp(ri->action, "app.", 4) == 0 && m->gtk_has_app_actions)){
					ch->enabled = 0;
				}
			}else{
				ch->enabled = 0;
			}
		}
		gtk_append_child(parent, ch);
	}
}

static void
gtk_ensure_groups_and_rebuild(ForeignMenu *m)
{
	int pass;

	/* Discover and Start any referenced :section / :submenu groups */
	for(pass = 0; pass < 8; pass++){
		uint32_t missing[64];
		int nmiss = 0;
		GtkMenuModel *mm;

		pthread_mutex_lock(&fm_mu);
		if(m->destroyed){
			pthread_mutex_unlock(&fm_mu);
			return;
		}
		if(m->gtk_ngroups == 0){
			missing[nmiss++] = 0;
		}else{
			for(mm = m->gtk_models; mm != NULL && nmiss < 64; mm = mm->next){
				int i, k;
				for(i = 0; i < mm->nitems && nmiss < 64; i++){
					uint32_t cand[2];
					int nc = 0;
					if(mm->items[i].has_section)
						cand[nc++] = mm->items[i].sec_group;
					if(mm->items[i].has_submenu)
						cand[nc++] = mm->items[i].sub_group;
					for(k = 0; k < nc && nmiss < 64; k++){
						int j, dup = 0;
						if(gtk_group_subscribed_locked(m, cand[k]))
							continue;
						for(j = 0; j < nmiss; j++){
							if(missing[j] == cand[k]){
								dup = 1;
								break;
							}
						}
						if(!dup)
							missing[nmiss++] = cand[k];
					}
				}
			}
		}
		pthread_mutex_unlock(&fm_mu);

		if(nmiss == 0)
			break;
		if(gtk_menus_start_groups(m, missing, nmiss) == 0)
			break;
	}

	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed){
		MenuItem *root = (MenuItem*)calloc(1, sizeof *root);
		if(root != NULL){
			int leaf_seq = 1;
			root->id = 0;
			root->visible = 1;
			root->enabled = 1;
			root->target.type = DBUS_TYPE_INVALID;
			gtk_build_node_locked(m, root, 0, 0, 0, &leaf_seq);
			menu_item_free(m->root);
			m->root = root;
			menu_rewalk_stack_locked(m);
			rebuild_tag_locked(m);
		}
	}
	pthread_mutex_unlock(&fm_mu);
}

/* Full re-Start after an org.gtk.Menus.Changed on the menubar/appmenu
 * path: re-fetch groups [0, 1] plus the groups of any open submenus,
 * then rebuild the tree and tag unconditionally */
static void
gtk_restart_groups_and_rebuild(ForeignMenu *m)
{
	uint32_t groups[8];
	int ngroups = 0, i;

	pthread_mutex_lock(&fm_mu);
	if(m->destroyed){
		pthread_mutex_unlock(&fm_mu);
		return;
	}
	groups[ngroups++] = 0;
	if(ngroups < 8)
		groups[ngroups++] = 1;
	for(i = 0; i < m->depth && ngroups < 8; i++){
		int sid = m->stack_ids[i];
		uint32_t grp = (sid > 0) ? (uint32_t)((sid - 1) >> 16) : 0;
		int j, dup = 0;
		for(j = 0; j < ngroups; j++)
			if(groups[j] == grp){
				dup = 1;
				break;
			}
		if(!dup)
			groups[ngroups++] = grp;
	}
	pthread_mutex_unlock(&fm_mu);

	gtk_menus_start_groups(m, groups, ngroups);

	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed){
		MenuItem *root = (MenuItem*)calloc(1, sizeof *root);
		if(root != NULL){
			int leaf_seq = 1;
			root->id = 0;
			root->visible = 1;
			root->enabled = 1;
			root->target.type = DBUS_TYPE_INVALID;
			gtk_build_node_locked(m, root, 0, 0, 0, &leaf_seq);
			menu_item_free(m->root);
			m->root = root;
			menu_rewalk_stack_locked(m);
			rebuild_tag_locked(m);
		}
	}
	pthread_mutex_unlock(&fm_mu);
}

static void
gtk_activate_action(ForeignMenu *m, const char *action, int has_target, const GtkVal *target)
{
	char *svc = NULL, *apath = NULL;
	const char *aname = action;
	DBusMessage *msg, *reply;
	DBusMessageIter iter, parr, plat;
	DBusError err;

	if(fm_conn == NULL || action == NULL || action[0] == '\0')
		return;

	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed && m->service != NULL){
		const char *act_path;
		svc = strdup(m->service);
		if(strncmp(action, "app.", 4) == 0 && valid_dbus_path(m->gtk_app_path)){
			apath = strdup(m->gtk_app_path);
			aname = action + 4;
		}else if(strncmp(action, "win.", 4) == 0 && valid_dbus_path(m->gtk_win_path)){
			apath = strdup(m->gtk_win_path);
			aname = action + 4;
		}else{
			/* Unprefixed action names (e.g. "unity.menu-item-..." from
			 * appmenu-gtk-module) dispatch in full to the fallback
			 * object path */
			act_path = m->gtk_win_path ? m->gtk_win_path
				: (m->gtk_app_path ? m->gtk_app_path
				: (m->gtk_menubar_path ? m->gtk_menubar_path
					: m->gtk_appmenu_path));
			if(valid_dbus_path(act_path))
				apath = strdup(act_path);
		}
	}
	pthread_mutex_unlock(&fm_mu);

	if(svc == NULL || apath == NULL){
		free(svc); free(apath);
		return;
	}

	msg = dbus_message_new_method_call(svc, apath, "org.gtk.Actions", "Activate");
	if(msg == NULL){
		free(svc); free(apath);
		return;
	}
	dbus_message_iter_init_append(msg, &iter);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &aname);
	dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "v", &parr);
	if(has_target && target != NULL && target->type != DBUS_TYPE_INVALID)
		gtk_val_append_variant(&parr, target);
	dbus_message_iter_close_container(&iter, &parr);
	dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &plat);
	dbus_message_iter_close_container(&iter, &plat);

	dbus_error_init(&err);
	reply = dbus_connection_send_with_reply_and_block(fm_conn, msg, 500, &err);
	dbus_message_unref(msg);
	if(fm_debug){
		if(reply == NULL && dbus_error_is_set(&err))
			fprintf(stderr, "foreign-menu: gtk Activate(%s %s '%s') err: %s\n",
				svc, apath, aname, err.message);
		else
			fprintf(stderr, "foreign-menu: gtk Activate(%s %s '%s') ok\n",
				svc, apath, aname);
	}
	if(reply != NULL)
		dbus_message_unref(reply);
	if(dbus_error_is_set(&err))
		dbus_error_free(&err);
	free(svc);
	free(apath);
}

/* Unsubscribe old GTK groups before switching/clearing protocols */
static void
gtk_end_if_active(ForeignMenu *m)
{
	char *svc = NULL, *pth = NULL;
	uint32_t *grps = NULL;
	int ngrps = 0;

	pthread_mutex_lock(&fm_mu);
	if(m->proto == MPROTO_GTK && m->gtk_ngroups > 0
	&& m->service != NULL && valid_dbus_path(m->path)){
		svc = strdup(m->service);
		pth = strdup(m->path);
		ngrps = m->gtk_ngroups;
		grps = (uint32_t*)malloc((size_t)ngrps * sizeof(uint32_t));
		if(grps != NULL)
			memcpy(grps, m->gtk_groups, (size_t)ngrps * sizeof(uint32_t));
	}
	pthread_mutex_unlock(&fm_mu);
	if(svc != NULL && pth != NULL && grps != NULL)
		gtk_menus_end_groups(svc, pth, grps, ngrps);
	free(svc); free(pth); free(grps);
}

static int
registrar_query_external(uint32_t xid, char **out_svc, char **out_path)
{
	DBusMessage *msg, *reply;
	DBusError err;
	dbus_uint32_t uxid = xid;
	const char *svc = NULL, *opath = NULL;
	int ok = 0;

	*out_svc = NULL;
	*out_path = NULL;
	if(fm_conn == NULL || xid == 0)
		return 0;

	msg = dbus_message_new_method_call("com.canonical.AppMenu.Registrar",
		"/com/canonical/AppMenu/Registrar",
		"com.canonical.AppMenu.Registrar", "GetMenuForWindow");
	if(msg == NULL)
		return 0;
	dbus_message_append_args(msg, DBUS_TYPE_UINT32, &uxid, DBUS_TYPE_INVALID);

	dbus_error_init(&err);
	reply = dbus_connection_send_with_reply_and_block(fm_conn, msg, 400, &err);
	dbus_message_unref(msg);
	if(reply != NULL){
		if(dbus_message_get_args(reply, NULL,
			DBUS_TYPE_STRING, &svc,
			DBUS_TYPE_OBJECT_PATH, &opath,
			DBUS_TYPE_INVALID)
		&& svc != NULL && svc[0] != '\0'
		&& opath != NULL && opath[0] == '/' && strcmp(opath, "/") != 0){
			*out_svc = strdup(svc);
			*out_path = strdup(opath);
			ok = (*out_svc != NULL && *out_path != NULL);
		}
		dbus_message_unref(reply);
	}
	if(dbus_error_is_set(&err))
		dbus_error_free(&err);
	return ok;
}

static void
bind_x11_window_menu(ForeignMenu *m, uint32_t xid, uint32_t leader_xid)
{
	RegEntry *e;
	char *svc = NULL, *pth = NULL;
	uint32_t cands[8];
	int ncands = 0, i, skip = 0;
	int has_real_menu;

	pthread_mutex_lock(&fm_mu);
	if(m->destroyed){
		pthread_mutex_unlock(&fm_mu);
		return;
	}
	menu_add_xid_locked(m, xid);
	menu_add_xid_locked(m, leader_xid);
	m->reg_retries = 0;
	/* The registrar may override MPROTO_GTK while the GTK tree is empty */
	has_real_menu = (m->proto != MPROTO_NONE && !m->bound_via_registrar
		&& m->root != NULL && m->root->nchildren > 0);
	if(has_real_menu)
		skip = 1;
	ncands = m->nxids;
	for(i = 0; i < ncands; i++)
		cands[i] = m->xids[i];

	if(!skip){
		for(e = fm_reg; e != NULL; e = e->next){
			if(menu_has_xid_locked(m, e->xid)){
				svc = e->service ? strdup(e->service) : NULL;
				pth = e->path ? strdup(e->path) : NULL;
				break;
			}
		}
	}
	pthread_mutex_unlock(&fm_mu);

	if(skip)
		return;

	for(i = 0; svc == NULL && i < ncands; i++)
		registrar_query_external(cands[i], &svc, &pth);

	if(svc != NULL && pth != NULL){
		if(fm_debug)
			fprintf(stderr, "foreign-menu: registrar matched xid=0x%x -> %s %s\n",
				cands[i > 0 ? i - 1 : 0], svc, pth);
		post_mcmd(MCMD_SET_DBUSMENU, m, 1, svc, pth);
	}
	free(svc);
	free(pth);
}

/* Called from fm_worker_thread() when !fm_owns_registrar; returns 1 if
 * any unresolved X11 slot still needs polling */
static int
poll_external_registrars(void)
{
	ForeignMenu *m;
	int pending = 0;

	if(fm_owns_registrar || fm_conn == NULL)
		return 0;

	pthread_mutex_lock(&fm_mu);
	for(m = fm_menus; m != NULL; ){
		ForeignMenu *next;
		uint32_t cands[8];
		int ncands, i;
		int has_real_menu;

		if(m->destroyed || m->nxids == 0){
			m = m->next;
			continue;
		}
		has_real_menu = (m->proto != MPROTO_NONE && !m->bound_via_registrar
			&& m->root != NULL && m->root->nchildren > 0);
		if(has_real_menu || m->reg_retries >= 60){ /* stop after ~15s */
			m = m->next;
			continue;
		}
		m->reg_retries++;
		pending = 1;
		ncands = m->nxids;
		for(i = 0; i < ncands; i++)
			cands[i] = m->xids[i];
		next = m->next;
		menu_ref_locked(m);
		if(next != NULL)
			menu_ref_locked(next);
		pthread_mutex_unlock(&fm_mu);

		for(i = 0; i < ncands; i++){
			char *svc = NULL, *pth = NULL;
			if(registrar_query_external(cands[i], &svc, &pth)){
				if(fm_debug)
					fprintf(stderr, "foreign-menu: late registrar match xid=0x%x -> %s %s\n",
						cands[i], svc, pth);
				post_mcmd(MCMD_SET_DBUSMENU, m, 1, svc, pth);
				free(svc);
				free(pth);
				break;
			}
		}

		pthread_mutex_lock(&fm_mu);
		menu_unref_locked(m);
		if(next != NULL)
			menu_unref_locked(next);
		m = next;
	}
	pthread_mutex_unlock(&fm_mu);
	return pending;
}

/* ---------- Fallback com.canonical.AppMenu.Registrar ---------- */

static DBusHandlerResult
registrar_message_cb(DBusConnection *conn, DBusMessage *msg, void *data)
{
	const char *member = dbus_message_get_member(msg);
	(void)data;

	if(dbus_message_is_method_call(msg, "com.canonical.AppMenu.Registrar", "RegisterWindow")){
		dbus_uint32_t xid = 0;
		const char *opath = NULL;
		const char *sender = dbus_message_get_sender(msg);
		DBusMessage *reply;

		if(dbus_message_get_args(msg, NULL,
			DBUS_TYPE_UINT32, &xid,
			DBUS_TYPE_OBJECT_PATH, &opath,
			DBUS_TYPE_INVALID) && sender != NULL && opath != NULL){
			RegEntry *e;
			for(e = fm_reg; e != NULL; e = e->next){
				if(e->xid == xid){
					free(e->service);
					free(e->path);
					e->service = strdup(sender);
					e->path = strdup(opath);
					break;
				}
			}
			if(e == NULL){
				e = (RegEntry*)calloc(1, sizeof *e);
				if(e != NULL){
					e->xid = xid;
					e->service = strdup(sender);
					e->path = strdup(opath);
					e->next = fm_reg;
					fm_reg = e;
				}
			}
			/* Wake menus whose XID (or leader) just registered */
			{
				ForeignMenu *m;
				pthread_mutex_lock(&fm_mu);
				for(m = fm_menus; m != NULL; m = m->next){
					int has_real_menu;
					if(m->destroyed)
						continue;
					has_real_menu = (m->proto != MPROTO_NONE
						&& !m->bound_via_registrar
						&& m->root != NULL && m->root->nchildren > 0);
					if(menu_has_xid_locked(m, xid) && !has_real_menu){
						if(fm_debug)
							fprintf(stderr, "foreign-menu: RegisterWindow(0x%x) -> %s %s\n",
								xid, sender, opath);
						post_mcmd_locked(MCMD_SET_DBUSMENU, m, 1, sender, opath);
					}
				}
				pthread_mutex_unlock(&fm_mu);
			}
		}
		reply = dbus_message_new_method_return(msg);
		if(reply != NULL){
			dbus_connection_send(conn, reply, NULL);
			dbus_message_unref(reply);
		}
		return DBUS_HANDLER_RESULT_HANDLED;
	}

	if(dbus_message_is_method_call(msg, "com.canonical.AppMenu.Registrar", "UnregisterWindow")){
		dbus_uint32_t xid = 0;
		DBusMessage *reply;

		if(dbus_message_get_args(msg, NULL, DBUS_TYPE_UINT32, &xid, DBUS_TYPE_INVALID)){
			RegEntry **pp;
			for(pp = &fm_reg; *pp != NULL; pp = &(*pp)->next){
				if((*pp)->xid == xid){
					RegEntry *rm = *pp;
					*pp = rm->next;
					free(rm->service);
					free(rm->path);
					free(rm);
					break;
				}
			}
			/* Drop registrar-bound menus whose XID went away */
			{
				ForeignMenu *m;
				pthread_mutex_lock(&fm_mu);
				for(m = fm_menus; m != NULL; m = m->next){
					if(!m->destroyed && m->bound_via_registrar
					&& menu_has_xid_locked(m, xid)){
						post_mcmd_locked(MCMD_CLEAR, m, 0, NULL, NULL);
					}
				}
				pthread_mutex_unlock(&fm_mu);
			}
		}
		reply = dbus_message_new_method_return(msg);
		if(reply != NULL){
			dbus_connection_send(conn, reply, NULL);
			dbus_message_unref(reply);
		}
		return DBUS_HANDLER_RESULT_HANDLED;
	}

	if(dbus_message_is_method_call(msg, "com.canonical.AppMenu.Registrar", "GetMenuForWindow")){
		dbus_uint32_t xid = 0;
		const char *svc = "";
		const char *opath = "/";
		DBusMessage *reply;

		if(dbus_message_get_args(msg, NULL, DBUS_TYPE_UINT32, &xid, DBUS_TYPE_INVALID)){
			RegEntry *e;
			for(e = fm_reg; e != NULL; e = e->next){
				if(e->xid == xid){
					svc = e->service ? e->service : "";
					opath = e->path ? e->path : "/";
					break;
				}
			}
		}
		reply = dbus_message_new_method_return(msg);
		if(reply != NULL){
			dbus_message_append_args(reply,
				DBUS_TYPE_STRING, &svc,
				DBUS_TYPE_OBJECT_PATH, &opath,
				DBUS_TYPE_INVALID);
			dbus_connection_send(conn, reply, NULL);
			dbus_message_unref(reply);
		}
		return DBUS_HANDLER_RESULT_HANDLED;
	}

	(void)member;
	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static DBusHandlerResult
dbus_signal_filter(DBusConnection *conn, DBusMessage *msg, void *data)
{
	int is_layout, is_props;
	(void)conn; (void)data;

	if(dbus_message_is_signal(msg, "org.freedesktop.DBus", "NameOwnerChanged")){
		const char *name = NULL, *old_own = NULL, *new_own = NULL;
		if(dbus_message_get_args(msg, NULL,
			DBUS_TYPE_STRING, &name,
			DBUS_TYPE_STRING, &old_own,
			DBUS_TYPE_STRING, &new_own,
			DBUS_TYPE_INVALID)
		&& old_own != NULL && old_own[0] != '\0'
		&& new_own != NULL && new_own[0] == '\0'){
			RegEntry **pp = &fm_reg;
			ForeignMenu *m;
			while(*pp != NULL){
				if((*pp)->service != NULL && strcmp((*pp)->service, old_own) == 0){
					RegEntry *rm = *pp;
					*pp = rm->next;
					free(rm->service);
					free(rm->path);
					free(rm);
				}else{
					pp = &(*pp)->next;
				}
			}
			pthread_mutex_lock(&fm_mu);
			for(m = fm_menus; m != NULL; m = m->next){
				const char *ms = m->owner ? m->owner : m->service;
				if(!m->destroyed && ms != NULL && strcmp(ms, old_own) == 0)
					post_mcmd_locked(MCMD_CLEAR, m, 0, NULL, NULL);
			}
			pthread_mutex_unlock(&fm_mu);
		}
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	if(dbus_message_is_signal(msg, "org.gtk.Menus", "Changed")){
		const char *sender = dbus_message_get_sender(msg);
		const char *opath = dbus_message_get_path(msg);
		DBusMessageIter iter, arr, st;
		ForeignMenu *m;

		if(sender == NULL || opath == NULL)
			return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

		pthread_mutex_lock(&fm_mu);
		for(m = fm_menus; m != NULL; m = m->next){
			const char *ms = m->owner ? m->owner : m->service;
			if(m->destroyed || m->proto != MPROTO_GTK || ms == NULL || m->path == NULL)
				continue;
			if(strcmp(ms, sender) != 0 || strcmp(m->path, opath) != 0)
				continue;

			if(dbus_message_iter_init(msg, &iter)
			&& dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY){
				dbus_message_iter_recurse(&iter, &arr);
				while(dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT){
					dbus_uint32_t g = 0, mid = 0, pos = 0, rem = 0;
					GtkRawItem *added = NULL;
					int nadd = 0;
					GtkMenuModel *mm;

					dbus_message_iter_recurse(&arr, &st);
					dbus_message_iter_get_basic(&st, &g); dbus_message_iter_next(&st);
					dbus_message_iter_get_basic(&st, &mid); dbus_message_iter_next(&st);
					dbus_message_iter_get_basic(&st, &pos); dbus_message_iter_next(&st);
					dbus_message_iter_get_basic(&st, &rem); dbus_message_iter_next(&st);
					added = gtk_parse_item_array(&st, &nadd);

					mm = gtk_find_model_locked(m, (uint32_t)g, (uint32_t)mid, 1);
					if(mm != NULL){
						int p = (int)pos, r = (int)rem, k;
						if(p > mm->nitems) p = mm->nitems;
						if(p + r > mm->nitems) r = mm->nitems - p;
						for(k = p; k < p + r; k++)
							gtk_raw_item_clear(&mm->items[k]);
						{
							int new_n = mm->nitems - r + nadd;
							GtkRawItem *ni = new_n > 0 ?
								(GtkRawItem*)calloc((size_t)new_n, sizeof *ni) : NULL;
							if(ni != NULL || new_n == 0){
								if(p > 0)
									memcpy(ni, mm->items, (size_t)p * sizeof *ni);
								if(nadd > 0)
									memcpy(ni + p, added, (size_t)nadd * sizeof *ni);
								if(mm->nitems - (p + r) > 0)
									memcpy(ni + p + nadd, mm->items + p + r,
										(size_t)(mm->nitems - (p + r)) * sizeof *ni);
								free(mm->items);
								mm->items = ni;
								mm->nitems = new_n;
							}
						}
					}
					free(added);
					dbus_message_iter_next(&arr);
				}
			}
			m->pending_refresh = 1;
			/* Changed on the menubar/appmenu path: request a full
			 * org.gtk.Menus re-Start (handled on the worker thread) */
			m->pending_parent = -2;
			break;
		}
		pthread_mutex_unlock(&fm_mu);
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	if(dbus_message_is_signal(msg, "org.gtk.Actions", "Changed")){
		const char *sender = dbus_message_get_sender(msg);
		const char *opath = dbus_message_get_path(msg);
		ForeignMenu *m;

		if(sender == NULL || opath == NULL)
			return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

		pthread_mutex_lock(&fm_mu);
		for(m = fm_menus; m != NULL; m = m->next){
			const char *ms = m->owner ? m->owner : m->service;
			const char *prefix = NULL;
			DBusMessageIter iter, arr, ent;

			if(m->destroyed || m->proto != MPROTO_GTK || ms == NULL)
				continue;
			if(strcmp(ms, sender) != 0)
				continue;
			if(m->gtk_app_path != NULL && strcmp(m->gtk_app_path, opath) == 0)
				prefix = "app.";
			else if(m->gtk_win_path != NULL && strcmp(m->gtk_win_path, opath) == 0)
				prefix = "win.";
			else
				continue;

			if(dbus_message_iter_init(msg, &iter)){
				/* 1. as removals */
				if(dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY){
					dbus_message_iter_recurse(&iter, &arr);
					while(dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRING){
						const char *nm = NULL;
						char full[256];
						GtkAction **pp;
						dbus_message_iter_get_basic(&arr, &nm);
						if(nm != NULL){
							snprintf(full, sizeof full, "%s%s", prefix, nm);
							for(pp = &m->gtk_actions; *pp != NULL; pp = &(*pp)->next){
								if(strcmp((*pp)->full_name, full) == 0){
									GtkAction *rm = *pp;
									*pp = rm->next;
									free(rm->full_name);
									gtk_val_clear(&rm->state);
									free(rm);
									break;
								}
							}
						}
						dbus_message_iter_next(&arr);
					}
					dbus_message_iter_next(&iter);
				}
				/* 2. a{sb} enabled_changes */
				if(dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY){
					dbus_message_iter_recurse(&iter, &arr);
					while(dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY){
						const char *nm = NULL;
						dbus_bool_t en = TRUE;
						dbus_message_iter_recurse(&arr, &ent);
						if(dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_STRING){
							dbus_message_iter_get_basic(&ent, &nm);
							dbus_message_iter_next(&ent);
							if(nm != NULL && dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_BOOLEAN){
								char full[256];
								GtkAction *a;
								dbus_message_iter_get_basic(&ent, &en);
								snprintf(full, sizeof full, "%s%s", prefix, nm);
								a = gtk_find_action_locked(m, full, 1);
								if(a != NULL)
									a->enabled = en ? 1 : 0;
							}
						}
						dbus_message_iter_next(&arr);
					}
					dbus_message_iter_next(&iter);
				}
				/* 3. a{sv} state_changes */
				if(dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY){
					dbus_message_iter_recurse(&iter, &arr);
					while(dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY){
						const char *nm = NULL;
						dbus_message_iter_recurse(&arr, &ent);
						if(dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_STRING){
							dbus_message_iter_get_basic(&ent, &nm);
							dbus_message_iter_next(&ent);
							if(nm != NULL && dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_VARIANT){
								char full[256];
								GtkAction *a;
								snprintf(full, sizeof full, "%s%s", prefix, nm);
								a = gtk_find_action_locked(m, full, 1);
								if(a != NULL){
									gtk_val_clear(&a->state);
									a->has_state = gtk_val_read_variant(&ent, &a->state);
								}
							}
						}
						dbus_message_iter_next(&arr);
					}
					dbus_message_iter_next(&iter);
				}
				/* 4. a{s(bgav)} additions */
				if(dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY)
					gtk_parse_action_desc_dict_locked(m, prefix, &iter);
			}
			m->pending_refresh = 1;
			m->pending_parent = -1;
			break;
		}
		pthread_mutex_unlock(&fm_mu);
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	is_layout = dbus_message_is_signal(msg, "com.canonical.dbusmenu", "LayoutUpdated");
	is_props = !is_layout && dbus_message_is_signal(msg,
		"com.canonical.dbusmenu", "ItemsPropertiesUpdated");
	if(!is_layout && !is_props)
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	{
		const char *sender = dbus_message_get_sender(msg);
		const char *opath = dbus_message_get_path(msg);
		dbus_uint32_t rev = 0;
		dbus_int32_t parent = -1;
		ForeignMenu *m;

		if(is_layout){
			dbus_message_get_args(msg, NULL,
				DBUS_TYPE_UINT32, &rev,
				DBUS_TYPE_INT32, &parent,
				DBUS_TYPE_INVALID);
		}

		pthread_mutex_lock(&fm_mu);
		for(m = fm_menus; m != NULL; m = m->next){
			const char *match_svc;
			if(m->destroyed || m->path == NULL || sender == NULL || opath == NULL)
				continue;
			match_svc = m->owner ? m->owner : m->service;
			if(match_svc != NULL
			&& strcmp(match_svc, sender) == 0
			&& strcmp(m->path, opath) == 0){
				if(!m->pending_refresh){
					m->pending_refresh = 1;
					m->pending_parent = is_layout ? (int)parent : -1;
				}else if(!is_layout || m->pending_parent != (int)parent){
					m->pending_parent = -1;
				}
				break;
			}
		}
		pthread_mutex_unlock(&fm_mu);
	}
	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/* ---------- Worker thread ---------- */

static void
process_cmds(void)
{
	MenuCmd *list, *c;

	pthread_mutex_lock(&fm_mu);
	list = fm_cmd_head;
	fm_cmd_head = fm_cmd_tail = NULL;
	pthread_mutex_unlock(&fm_mu);

	while(list != NULL){
		c = list;
		list = c->next;

		switch(c->type){
		case MCMD_SET_DBUSMENU:
			gtk_end_if_active(c->menu);
			pthread_mutex_lock(&fm_mu);
			if(!c->menu->destroyed){
				free(c->menu->service);
				free(c->menu->path);
				free(c->menu->owner);
				c->menu->proto = MPROTO_DBUSMENU;
				gtk_clear_state_locked(c->menu);
				c->menu->service = c->s1 ? strdup(c->s1) : NULL;
				c->menu->path = c->s2 ? strdup(c->s2) : NULL;
				c->menu->owner = resolve_bus_owner(c->s1);
				c->menu->bound_via_registrar =
					(c->type == MCMD_SET_DBUSMENU && c->id != 0) ? 1 : 0;
				menu_clear_stack_locked(c->menu);
				menu_item_free(c->menu->root);
				c->menu->root = NULL;
			}
			pthread_mutex_unlock(&fm_mu);
			if(fm_debug)
				fprintf(stderr, "foreign-menu: set_dbusmenu %s %s\n",
					c->s1 ? c->s1 : "", c->s2 ? c->s2 : "");
			refresh_menu_node(c->menu, 0);
			break;

		case MCMD_SET_GTK: {
			char *svc = NULL, *wpath = NULL, *apath = NULL, *own = NULL;
			int has_w = 0, has_a = 0, got_mb = 0;

			gtk_end_if_active(c->menu);
			own = resolve_bus_owner(c->s1);
			pthread_mutex_lock(&fm_mu);
			if(!c->menu->destroyed){
				gtk_clear_state_locked(c->menu);
				free(c->menu->service);
				free(c->menu->owner);
				free(c->menu->path);
				c->menu->proto = MPROTO_GTK;
				c->menu->service = strdup_nonempty(c->s1);
				c->menu->owner = own; own = NULL;
				c->menu->bound_via_registrar =
					(c->type == MCMD_SET_DBUSMENU && c->id != 0) ? 1 : 0;
				c->menu->gtk_menubar_path = strdup_nonempty(c->s2);
				c->menu->gtk_appmenu_path = strdup_nonempty(c->s3);
				c->menu->gtk_win_path = strdup_nonempty(c->s4);
				c->menu->gtk_app_path = strdup_nonempty(c->s5);
				c->menu->path = valid_dbus_path(c->menu->gtk_menubar_path)
					? strdup(c->menu->gtk_menubar_path)
					: (valid_dbus_path(c->menu->gtk_appmenu_path)
						? strdup(c->menu->gtk_appmenu_path) : NULL);
				menu_clear_stack_locked(c->menu);
				menu_item_free(c->menu->root);
				c->menu->root = NULL;
				svc = c->menu->service ? strdup(c->menu->service) : NULL;
				wpath = c->menu->gtk_win_path ? strdup(c->menu->gtk_win_path) : NULL;
				apath = c->menu->gtk_app_path ? strdup(c->menu->gtk_app_path) : NULL;
			}
			pthread_mutex_unlock(&fm_mu);
			free(own);

			if(fm_debug)
				fprintf(stderr, "foreign-menu: set_gtk svc=%s mb=%s am=%s win=%s app=%s\n",
					svc ? svc : "", c->s2 ? c->s2 : "", c->s3 ? c->s3 : "",
					wpath ? wpath : "", apath ? apath : "");

			if(svc != NULL){
				if(valid_dbus_path(apath))
					has_a = gtk_fetch_actions_group(c->menu, svc, apath, "app.");
				if(valid_dbus_path(wpath))
					has_w = gtk_fetch_actions_group(c->menu, svc, wpath, "win.");
				if(!valid_dbus_path(apath) && !valid_dbus_path(wpath)){
					/* appmenu-gtk-module exports actions on the menubar
					 * (or appmenu) object path itself; names arrive
					 * pre-prefixed, so parse them verbatim */
					char *mpath = NULL;
					pthread_mutex_lock(&fm_mu);
					if(!c->menu->destroyed){
						const char *act_path = c->menu->gtk_win_path
							? c->menu->gtk_win_path
							: (c->menu->gtk_app_path ? c->menu->gtk_app_path
							: (c->menu->gtk_menubar_path
								? c->menu->gtk_menubar_path
								: c->menu->gtk_appmenu_path));
						if(valid_dbus_path(act_path))
							mpath = strdup(act_path);
					}
					pthread_mutex_unlock(&fm_mu);
					if(mpath != NULL)
						gtk_fetch_actions_group(c->menu, svc, mpath, "");
					free(mpath);
				}
				pthread_mutex_lock(&fm_mu);
				if(!c->menu->destroyed){
					c->menu->gtk_has_app_actions = has_a;
					c->menu->gtk_has_win_actions = has_w;
				}
				pthread_mutex_unlock(&fm_mu);

				gtk_ensure_groups_and_rebuild(c->menu);

				/* Fall back to app_menu_path if menubar_path yielded no items */
				pthread_mutex_lock(&fm_mu);
				got_mb = (c->menu->root != NULL && c->menu->root->nchildren > 0);
				if(!c->menu->destroyed && !got_mb
				&& valid_dbus_path(c->menu->gtk_appmenu_path)
				&& (c->menu->path == NULL
				    || strcmp(c->menu->path, c->menu->gtk_appmenu_path) != 0)){
					free(c->menu->path);
					c->menu->path = strdup(c->menu->gtk_appmenu_path);
					gtk_free_models_locked(c->menu);
					got_mb = -1;
				}
				pthread_mutex_unlock(&fm_mu);
				if(got_mb == -1)
					gtk_ensure_groups_and_rebuild(c->menu);
			}
			free(svc); free(wpath); free(apath);
			break;
		}

		case MCMD_CLEAR:
			gtk_end_if_active(c->menu);
			pthread_mutex_lock(&fm_mu);
			if(!c->menu->destroyed){
				free(c->menu->service);
				free(c->menu->path);
				free(c->menu->owner);
				c->menu->service = NULL;
				c->menu->path = NULL;
				c->menu->owner = NULL;
				c->menu->proto = MPROTO_NONE;
				c->menu->nxids = 0;
				c->menu->reg_retries = 0;
				c->menu->bound_via_registrar = 0;
				gtk_clear_state_locked(c->menu);
				menu_clear_stack_locked(c->menu);
				menu_item_free(c->menu->root);
				c->menu->root = NULL;
				rebuild_tag_locked(c->menu);
			}
			pthread_mutex_unlock(&fm_mu);
			break;

		case MCMD_OPEN_SUBMENU: {
			int already_pushed = 0;
			int is_gtk;
			pthread_mutex_lock(&fm_mu);
			is_gtk = (c->menu->proto == MPROTO_GTK);
			if(!c->menu->destroyed && c->menu->depth < MAX_MENU_DEPTH){
				MenuItem *hit = find_item_by_id(c->menu->root, c->id);
				if(hit != NULL){
					c->menu->stack_ids[c->menu->depth] = c->id;
					c->menu->stack_labels[c->menu->depth] =
						sanitize_base_name(hit->label, '_');
					c->menu->depth++;
					already_pushed = 1;
				}
			}
			pthread_mutex_unlock(&fm_mu);
			if(already_pushed && is_gtk){
				/* GTK models are pre-built; no AboutToShow round-trip */
				pthread_mutex_lock(&fm_mu);
				if(!c->menu->destroyed)
					rebuild_tag_locked(c->menu);
				pthread_mutex_unlock(&fm_mu);
			}else if(already_pushed){
				MenuItem *hit;
				int nactive;
				refresh_menu_node(c->menu, c->id);
				pthread_mutex_lock(&fm_mu);
				hit = find_item_by_id(c->menu->root, c->id);
				nactive = count_active_children(hit);
				if(hit != NULL && nactive == 0 && !c->menu->destroyed){
					/* Submenu turned out empty (e.g. single-profile Konsole
					 * New_Tab): activate it instead of showing an empty pane */
					char *svc = NULL, *pth = NULL;
					int ids[MAX_MENU_DEPTH], nids, i;
					if(c->menu->service != NULL && c->menu->path != NULL){
						svc = strdup(c->menu->service);
						pth = strdup(c->menu->path);
					}
					nids = c->menu->depth;
					for(i = 0; i < nids && i < MAX_MENU_DEPTH; i++)
						ids[i] = c->menu->stack_ids[i];
					menu_clear_stack_locked(c->menu);
					pthread_mutex_unlock(&fm_mu);
					if(svc != NULL && pth != NULL){
						dbusmenu_send_event(svc, pth, c->id, "clicked");
						send_closed_ids(svc, pth, ids, nids);
					}
					free(svc);
					free(pth);
					pthread_mutex_lock(&fm_mu);
					if(!c->menu->destroyed)
						rebuild_tag_locked(c->menu);
					pthread_mutex_unlock(&fm_mu);
				}else{
					pthread_mutex_unlock(&fm_mu);
					pthread_mutex_lock(&fm_mu);
					if(!c->menu->destroyed)
						rebuild_tag_locked(c->menu);
					pthread_mutex_unlock(&fm_mu);
				}
			}
			break;
		}

		case MCMD_POP: {
			char *svc = NULL, *pth = NULL;
			int ids[MAX_MENU_DEPTH], nids = 0, i;
			pthread_mutex_lock(&fm_mu);
			if(!c->menu->destroyed && c->menu->depth > 0){
				if(c->menu->service != NULL && c->menu->path != NULL){
					svc = strdup(c->menu->service);
					pth = strdup(c->menu->path);
				}
				nids = c->menu->depth;
				for(i = 0; i < nids && i < MAX_MENU_DEPTH; i++)
					ids[i] = c->menu->stack_ids[i];
				c->menu->depth--;
				free(c->menu->stack_labels[c->menu->depth]);
				c->menu->stack_labels[c->menu->depth] = NULL;
				rebuild_tag_locked(c->menu);
			}
			pthread_mutex_unlock(&fm_mu);
			if(nids > 0)
				send_closed_ids(svc, pth, ids, nids);
			free(svc);
			free(pth);
			break;
		}

		case MCMD_RESET_ROOT: {
			char *svc = NULL, *pth = NULL;
			int ids[MAX_MENU_DEPTH], nids = 0, i;
			pthread_mutex_lock(&fm_mu);
			if(!c->menu->destroyed){
				if(c->menu->depth > 0 && c->menu->service != NULL && c->menu->path != NULL){
					svc = strdup(c->menu->service);
					pth = strdup(c->menu->path);
					nids = c->menu->depth;
					for(i = 0; i < nids && i < MAX_MENU_DEPTH; i++)
						ids[i] = c->menu->stack_ids[i];
				}
				menu_clear_stack_locked(c->menu);
				rebuild_tag_locked(c->menu);
			}
			pthread_mutex_unlock(&fm_mu);
			if(nids > 0)
				send_closed_ids(svc, pth, ids, nids);
			free(svc);
			free(pth);
			break;
		}

		case MCMD_ACTIVATE: {
			char *svc = NULL, *pth = NULL;
			int ids[MAX_MENU_DEPTH], nids = 0, i;
			int is_gtk;
			char *act = NULL;
			int has_t = 0;
			GtkVal tval;

			memset(&tval, 0, sizeof tval);
			tval.type = DBUS_TYPE_INVALID;
			pthread_mutex_lock(&fm_mu);
			is_gtk = (c->menu->proto == MPROTO_GTK);
			if(!c->menu->destroyed && is_gtk){
				MenuItem *hit = find_item_by_id(c->menu->root, c->id);
				if(hit != NULL && hit->action != NULL){
					act = strdup(hit->action);
					has_t = hit->has_target;
					gtk_val_copy(&tval, &hit->target);
				}
				menu_clear_stack_locked(c->menu);
				rebuild_tag_locked(c->menu);
			}else{
				if(!c->menu->destroyed && c->menu->service != NULL && c->menu->path != NULL){
					svc = strdup(c->menu->service);
					pth = strdup(c->menu->path);
				}
				if(!c->menu->destroyed && c->menu->depth > 0){
					nids = c->menu->depth;
					for(i = 0; i < nids && i < MAX_MENU_DEPTH; i++)
						ids[i] = c->menu->stack_ids[i];
				}
				/* Leaf click: snap back to root like the GTK path */
				menu_clear_stack_locked(c->menu);
				rebuild_tag_locked(c->menu);
			}
			pthread_mutex_unlock(&fm_mu);
			if(!is_gtk && svc != NULL && pth != NULL){
				dbusmenu_send_event(svc, pth, c->id, "clicked");
				send_closed_ids(svc, pth, ids, nids);
			}
			free(svc);
			free(pth);
			if(is_gtk && act != NULL)
				gtk_activate_action(c->menu, act, has_t, &tval);
			gtk_val_clear(&tval);
			free(act);
			break;
		}

		case MCMD_EXEC_PATH:
			exec_menu_path(c->menu, c->s1);
			break;

		case MCMD_SET_X11_WINDOW:
			bind_x11_window_menu(c->menu, c->u1, c->u2);
			break;

		case MCMD_DESTROY: {
			ForeignMenu **pp;
			if(fm_debug)
				fprintf(stderr, "foreign-menu: destroy id=%p\n", (void*)c->menu);
			gtk_end_if_active(c->menu);
			pthread_mutex_lock(&fm_mu);
			c->menu->destroyed = 1;
			for(pp = &fm_menus; *pp != NULL; pp = &(*pp)->next){
				if(*pp == c->menu){
					*pp = c->menu->next;
					break;
				}
			}
			/* Drop primary ref */
			menu_unref_locked(c->menu);
			pthread_mutex_unlock(&fm_mu);
			break;
		}
		}

		pthread_mutex_lock(&fm_mu);
		menu_unref_locked(c->menu);
		pthread_mutex_unlock(&fm_mu);
		free(c->s1);
		free(c->s2);
		free(c->s3);
		free(c->s4);
		free(c->s5);
		free(c);
	}
}

static void
process_pending_refreshes(void)
{
	for(;;){
		ForeignMenu *m, *hit = NULL;
		int parent = -1;

		pthread_mutex_lock(&fm_mu);
		for(m = fm_menus; m != NULL; m = m->next){
			if(!m->destroyed && m->pending_refresh){
				m->pending_refresh = 0;
				parent = m->pending_parent;
				menu_ref_locked(m);
				hit = m;
				break;
			}
		}
		pthread_mutex_unlock(&fm_mu);

		if(hit == NULL)
			break;

		if(fm_debug)
			fprintf(stderr, "foreign-menu: passive refresh parent=%d\n", parent);
		if(hit->proto == MPROTO_GTK){
			if(parent == -2)
				gtk_restart_groups_and_rebuild(hit);
			else
				gtk_ensure_groups_and_rebuild(hit);
		}else
			refresh_menu_passive(hit, parent);

		pthread_mutex_lock(&fm_mu);
		menu_unref_locked(hit);
		pthread_mutex_unlock(&fm_mu);
	}
}

static void*
fm_worker_thread(void *arg)
{
	DBusError err;
	DBusObjectPathVTable vtable;
	int dbus_fd = -1;

	(void)arg;
	dbus_error_init(&err);
	fm_conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if(fm_conn == NULL){
		if(fm_debug)
			fprintf(stderr, "foreign-menu: session dbus failed: %s\n",
				dbus_error_is_set(&err) ? err.message : "unknown");
		if(dbus_error_is_set(&err))
			dbus_error_free(&err);
		return NULL;
	}
	dbus_connection_set_exit_on_disconnect(fm_conn, FALSE);

	/* Claim com.canonical.AppMenu.Registrar if no desktop panel owns it */
	memset(&vtable, 0, sizeof vtable);
	vtable.message_function = registrar_message_cb;
	dbus_connection_register_object_path(fm_conn,
		"/com/canonical/AppMenu/Registrar", &vtable, NULL);
	{
		int rrc = dbus_bus_request_name(fm_conn, "com.canonical.AppMenu.Registrar",
			DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
		fm_owns_registrar = (rrc == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
	}
	if(dbus_error_is_set(&err))
		dbus_error_free(&err);

	dbus_bus_add_match(fm_conn,
		"type='signal',interface='com.canonical.dbusmenu',member='LayoutUpdated'",
		&err);
	if(dbus_error_is_set(&err))
		dbus_error_free(&err);
	dbus_bus_add_match(fm_conn,
		"type='signal',interface='com.canonical.dbusmenu',member='ItemsPropertiesUpdated'",
		&err);
	if(dbus_error_is_set(&err))
		dbus_error_free(&err);
	dbus_bus_add_match(fm_conn,
		"type='signal',interface='org.gtk.Menus',member='Changed'", &err);
	if(dbus_error_is_set(&err)) dbus_error_free(&err);
	dbus_bus_add_match(fm_conn,
		"type='signal',interface='org.gtk.Actions',member='Changed'", &err);
	if(dbus_error_is_set(&err)) dbus_error_free(&err);
	dbus_bus_add_match(fm_conn,
		"type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged'",
		&err);
	if(dbus_error_is_set(&err)) dbus_error_free(&err);
	dbus_connection_add_filter(fm_conn, dbus_signal_filter, NULL, NULL);
	dbus_connection_flush(fm_conn);

	dbus_connection_get_unix_fd(fm_conn, &dbus_fd);

	for(;;){
		struct pollfd pfds[2];
		int nfds = 0;
		int need_reg_poll;

		process_cmds();
		while(dbus_connection_dispatch(fm_conn) == DBUS_DISPATCH_DATA_REMAINS)
			;
		process_pending_refreshes();
		process_cmds();
		dbus_connection_flush(fm_conn);
		need_reg_poll = poll_external_registrars();

		if(!dbus_connection_get_is_connected(fm_conn)){
			if(fm_debug)
				fprintf(stderr, "foreign-menu: session dbus disconnected\n");
			break;
		}

		pfds[nfds].fd = fm_pipe[0];
		pfds[nfds].events = POLLIN;
		pfds[nfds++].revents = 0;
		if(dbus_fd >= 0){
			pfds[nfds].fd = dbus_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds++].revents = 0;
		}

		if(poll(pfds, (nfds_t)nfds, need_reg_poll ? 250 : -1) < 0 && errno != EINTR)
			break;

		if(pfds[0].revents & POLLIN){
			char drain[64];
			while(read(fm_pipe[0], drain, sizeof drain) > 0)
				;
		}
		if(nfds > 1 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))){
			dbus_connection_read_write(fm_conn, 0);
			while(dbus_connection_dispatch(fm_conn) == DBUS_DISPATCH_DATA_REMAINS)
				;
		}
	}
	return NULL;
}

/* ---------- Public API ---------- */

int
foreign_menu_init(void (*notify_cb)(void))
{
	if(fm_started)
		return 0;
	fm_debug = getenv("ACME_DEBUG_FOREIGN") != NULL;
	fm_notify = notify_cb;
	mi_target_free = gtk_val_clear;
	dbus_threads_init_default();

	if(pipe(fm_pipe) < 0)
		return -1;
	set_nonblock_cloexec(fm_pipe[0]);
	set_nonblock_cloexec(fm_pipe[1]);

	fm_started = 1;
	if(spawn_masked_thread(fm_worker_thread, NULL) != 0){
		fm_started = 0;
		return -1;
	}
	return 0;
}

ForeignMenu*
foreign_menu_create(void)
{
	ForeignMenu *m;

	if(!fm_started)
		return NULL;
	m = (ForeignMenu*)calloc(1, sizeof *m);
	if(m == NULL)
		return NULL;
	m->refs = 1;
	pthread_mutex_lock(&fm_mu);
	m->next = fm_menus;
	fm_menus = m;
	pthread_mutex_unlock(&fm_mu);
	return m;
}

void
foreign_menu_set_dbusmenu(ForeignMenu *m, const char *service, const char *path)
{
	if(m == NULL || service == NULL || path == NULL || service[0] == '\0' || path[0] == '\0')
		return;
	post_mcmd(MCMD_SET_DBUSMENU, m, 0, service, path);
}

void
foreign_menu_set_gtk(ForeignMenu *m, const char *service,
	const char *menubar_path, const char *appmenu_path,
	const char *win_path, const char *app_path)
{
	MenuCmd *c;
	char b = 'm';

	if(!fm_started || m == NULL || service == NULL || service[0] == '\0')
		return;
	if(!valid_dbus_path(menubar_path) && !valid_dbus_path(appmenu_path))
		return;
	c = (MenuCmd*)calloc(1, sizeof *c);
	if(c == NULL)
		return;
	c->type = MCMD_SET_GTK;
	c->menu = m;
	c->s1 = strdup(service);
	c->s2 = strdup_nonempty(menubar_path);
	c->s3 = strdup_nonempty(appmenu_path);
	c->s4 = strdup_nonempty(win_path);
	c->s5 = strdup_nonempty(app_path);

	pthread_mutex_lock(&fm_mu);
	menu_ref_locked(m);
	if(fm_cmd_tail != NULL)
		fm_cmd_tail->next = c;
	else
		fm_cmd_head = c;
	fm_cmd_tail = c;
	pthread_mutex_unlock(&fm_mu);

	if(fm_pipe[1] >= 0){
		ssize_t r = write(fm_pipe[1], &b, 1);
		(void)r;
	}
}

void
foreign_menu_set_x11_window(ForeignMenu *m, unsigned int xid, unsigned int leader_xid)
{
	MenuCmd *c;
	char b = 'm';

	if(!fm_started || m == NULL || (xid == 0 && leader_xid == 0))
		return;
	c = (MenuCmd*)calloc(1, sizeof *c);
	if(c == NULL)
		return;
	c->type = MCMD_SET_X11_WINDOW;
	c->menu = m;
	c->u1 = (uint32_t)xid;
	c->u2 = (uint32_t)leader_xid;

	pthread_mutex_lock(&fm_mu);
	menu_ref_locked(m);
	if(fm_cmd_tail != NULL)
		fm_cmd_tail->next = c;
	else
		fm_cmd_head = c;
	fm_cmd_tail = c;
	pthread_mutex_unlock(&fm_mu);

	if(fm_pipe[1] >= 0){
		ssize_t r = write(fm_pipe[1], &b, 1);
		(void)r;
	}
}

void
foreign_menu_clear(ForeignMenu *m)
{
	if(m == NULL)
		return;
	post_mcmd(MCMD_CLEAR, m, 0, NULL, NULL);
}

void
foreign_menu_destroy(ForeignMenu *m)
{
	if(m == NULL)
		return;
	pthread_mutex_lock(&fm_mu);
	m->destroyed = 1;
	m->pending_refresh = 0;
	pthread_mutex_unlock(&fm_mu);
	post_mcmd(MCMD_DESTROY, m, 0, NULL, NULL);
}

int
foreign_menu_get_tag(ForeignMenu *m, unsigned int *last_ver, char *out, size_t outsz)
{
	int changed = 0;

	if(m == NULL || last_ver == NULL || out == NULL || outsz == 0)
		return 0;
	pthread_mutex_lock(&fm_mu);
	if(!m->destroyed && m->version != *last_ver){
		snprintf(out, outsz, "%s", m->tag_str ? m->tag_str : "");
		*last_ver = m->version;
		changed = 1;
	}
	pthread_mutex_unlock(&fm_mu);
	return changed;
}

int
foreign_menu_exec(ForeignMenu *m, const char *cmd)
{
	MenuItem *cur;
	int i, matched = 0, cmd_type = 0, target_id = 0;
	char *path_arg = NULL;
	size_t clen;

	if(m == NULL || cmd == NULL)
		return 0;
	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	clen = strlen(cmd);
	while(clen > 0 && (cmd[clen - 1] == ' ' || cmd[clen - 1] == '\t' || cmd[clen - 1] == '\n'))
		clen--;
	if(clen == 0)
		return 0;

	/* Explicit "Menu <path>" command */
	if(clen >= 4 && strncmp(cmd, "Menu", 4) == 0 && (clen == 4 || cmd[4] == ' ' || cmd[4] == '\t')){
		const char *arg = (clen > 4) ? cmd + 4 : "";
		char *trimmed = strndup(arg, clen - (size_t)(arg - cmd));
		post_mcmd(MCMD_EXEC_PATH, m, 0, trimmed, NULL);
		free(trimmed);
		return 1;
	}

	pthread_mutex_lock(&fm_mu);
	if(m->destroyed || m->root == NULL){
		pthread_mutex_unlock(&fm_mu);
		return 0;
	}

	if(m->depth > 0 && clen == 2 && strncmp(cmd, "..", 2) == 0){
		matched = 1;
		cmd_type = MCMD_POP;
	}else if(m->depth > 0 && cmd[clen - 1] == ':'){
		/* Clicking the breadcrumb label (e.g. "File:" or "View/Split_View:") resets to root */
		char bc[256];
		size_t bp = 0;
		for(i = 0; i < m->depth && bp < sizeof bc - 4; i++)
			bp += (size_t)snprintf(bc + bp, sizeof bc - bp, "%s%s",
				i > 0 ? "/" : "",
				m->stack_labels[i] ? m->stack_labels[i] : "Menu");
		if(bp + 1 == clen && strncmp(cmd, bc, bp) == 0){
			matched = 1;
			cmd_type = MCMD_RESET_ROOT;
		}
	}

	if(!matched){
		cur = current_menu_node_locked(m);
		if(cur != NULL){
			for(i = 0; i < cur->nchildren; i++){
				MenuItem *ch = cur->children[i];
				if(ch->token != NULL && strlen(ch->token) == clen
				&& strncmp(ch->token, cmd, clen) == 0){
					matched = 1;
					target_id = ch->id;
					cmd_type = ch->is_submenu ? MCMD_OPEN_SUBMENU : MCMD_ACTIVATE;
					break;
				}
			}
		}
	}
	pthread_mutex_unlock(&fm_mu);

	if(fm_debug && matched)
		fprintf(stderr, "foreign-menu: exec '%.*s' -> type=%d id=%d\n",
			(int)clen, cmd, cmd_type, target_id);
	if(fm_debug && !matched && clen > 0)
		fprintf(stderr,
			"foreign-menu: no match '%.*s' root=%s depth=%d\n",
			(int)clen, cmd,
			m->root != NULL ? "ready" : "NULL", m->depth);
	if(matched)
		post_mcmd(cmd_type, m, target_id, path_arg, NULL);
	return matched;
}

#elif defined(_WIN32)

/*
 * ============ Native Win32 menu engine ============
 *
 * Imports a top-level window's HMENU (notepad, WordPad, regedit, ...)
 * into the shared menu model: foreign-win32.c walks the HMENU and feeds
 * an FMBuilder; this module stores the tree, renders the inline tag
 * string, manages the open-submenu stack and executes commands by
 * posting WM_COMMAND back to the child window.  No worker thread, no
 * D-Bus: every call runs on Acme's own threads under one critical
 * section.
 */

#include <windows.h>

static CRITICAL_SECTION	fmw_cs;
static int		fmw_started;
static INIT_ONCE	fmw_once = INIT_ONCE_STATIC_INIT;
static ForeignMenu	*fmw_menus;

static BOOL CALLBACK
fmw_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	(void)once;
	(void)param;
	(void)ctx;
	InitializeCriticalSection(&fmw_cs);
	return TRUE;
}

static void
fmw_lock(void)
{
	InitOnceExecuteOnce(&fmw_once, fmw_once_cb, NULL, NULL);
	EnterCriticalSection(&fmw_cs);
}

static void
fmw_unlock(void)
{
	LeaveCriticalSection(&fmw_cs);
}

int
foreign_menu_init(void (*notify_cb)(void))
{
	fmw_lock();
	fm_notify = notify_cb;
	fm_debug = getenv("ACME_DEBUG_FOREIGN") != NULL;
	fmw_started = 1;
	fmw_unlock();
	return 0;
}

/* --------------- FMBuilder: incremental HMENU -> MenuItem importer --------- */

struct FMBuilder
{
	MenuItem	*stack[MAX_MENU_DEPTH + 1];
	int		depth;
	MenuItem	*root;		/* synthetic: never rendered itself */
	int		nnodes;
	int		next_sub_id;	/* unique negative ids for submenus */
};

static void
fmb_attach(FMBuilder *b, MenuItem *n)
{
	MenuItem *top;

	if(b == NULL || n == NULL)
		return;
	if(b->nnodes >= 1024){	/* sanity cap: a menubar this large is pathological */
		menu_item_free(n);
		return;
	}
	if(b->depth <= 0 || b->depth > MAX_MENU_DEPTH + 1){
		menu_item_free(n);
		return;
	}
	top = b->stack[b->depth - 1];
	top->children = (MenuItem**)realloc(top->children,
		(top->nchildren + 1) * sizeof(MenuItem*));
	if(top->children == NULL){
		top->nchildren = 0;
		menu_item_free(n);
		return;
	}
	top->children[top->nchildren++] = n;
	b->nnodes++;
}

/*
 * Returns a builder with a SYNTHETIC root already on the stack, so the
 * first imported top-level menu is a child (not the root) and sibling
 * attach/free logic can never see root == NULL depth == 0 ambiguities.
 */
FMBuilder*
foreign_fmbuilder_new(void)
{
	FMBuilder *b = (FMBuilder*)calloc(1, sizeof *b);

	if(b == NULL)
		return NULL;
	b->root = menu_item_new(NULL);
	if(b->root == NULL){
		free(b);
		return NULL;
	}
	b->root->id = 0;
	b->stack[0] = b->root;
	b->depth = 1;
	return b;
}

void
foreign_fmbuilder_leaf(FMBuilder *b, const char *utf8_label, int id,
	int enabled, int checked)
{
	MenuItem *n = menu_item_new(utf8_label);

	if(n == NULL)
		return;
	n->id = id;
	n->enabled = enabled != 0;
	n->checked = checked != 0;
	n->is_toggle = n->checked;
	fmb_attach(b, n);
}

void
foreign_fmbuilder_separator(FMBuilder *b)
{
	MenuItem *n = menu_item_new(NULL);

	if(n == NULL)
		return;
	n->is_sep = 1;
	n->enabled = 0;
	fmb_attach(b, n);
}

void
foreign_fmbuilder_begin(FMBuilder *b, const char *utf8_label)
{
	MenuItem *n = menu_item_new(utf8_label);

	if(n == NULL)
		return;
	n->is_submenu = 1;
	/* Negative unique id: distinguishable from the synthetic root (0)
	 * and from every 16-bit WM_COMMAND id the leaves carry. */
	n->id = -(++b->next_sub_id);
	fmb_attach(b, n);
	if(b->depth < MAX_MENU_DEPTH + 1)
		b->stack[b->depth++] = n;
}

void
foreign_fmbuilder_end(FMBuilder *b)
{
	if(b != NULL && b->depth > 0)
		b->depth--;
}

static void
menu_free_model(ForeignMenu *m)
{
	menu_clear_stack_locked(m);
	menu_item_free(m->root);
	m->root = NULL;
}

void
foreign_menu_set_native(ForeignMenu *m, FMBuilder *b, void *hwnd)
{
	MenuItem *newroot;
	char *saved_labels[MAX_MENU_DEPTH];
	int saved_depth, i;

	if(m == NULL || b == NULL)
		return;
	newroot = b->root;
	b->root = NULL;
	/* An empty synthetic root (no top-level menus attached) means the
	 * window has no menubar (yet / anymore) */
	if(newroot != NULL && newroot->nchildren == 0){
		menu_item_free(newroot);
		newroot = NULL;
	}
	free(b);

	fmw_lock();
	/* Preserve the open-submenu breadcrumb across rescans: grab the
	 * labels out BEFORE menu_free_model clears the stack, reinstall
	 * them after the new tree is in place, then re-walk. */
	saved_depth = m->depth > MAX_MENU_DEPTH ? MAX_MENU_DEPTH : m->depth;
	for(i = 0; i < saved_depth; i++){
		saved_labels[i] = m->stack_labels[i];
		m->stack_labels[i] = NULL;
	}
	menu_free_model(m);
	m->root = newroot;
	m->proto = MPROTO_NATIVE;
	m->native_hwnd = (uintptr_t)hwnd;
	m->xids[0] = (uint32_t)(uintptr_t)hwnd;	/* low bits kept for parity/debug */
	m->nxids = hwnd != NULL ? 1 : 0;
	if(saved_depth > 0 && m->root != NULL){
		for(i = 0; i < saved_depth; i++)
			m->stack_labels[i] = saved_labels[i];
		m->depth = saved_depth;
		menu_rewalk_stack_locked(m);	/* drops levels that vanished */
	}else{
		for(i = 0; i < saved_depth; i++)
			free(saved_labels[i]);
	}
	rebuild_tag_locked(m);
	fmw_unlock();
}

ForeignMenu*
foreign_menu_create(void)
{
	ForeignMenu *m;

	if(!fmw_started)
		return NULL;
	m = (ForeignMenu*)calloc(1, sizeof *m);
	if(m == NULL)
		return NULL;
	m->refs = 1;
	fmw_lock();
	m->next = fmw_menus;
	fmw_menus = m;
	fmw_unlock();
	return m;
}

void
foreign_menu_set_dbusmenu(ForeignMenu *m, const char *s, const char *pa)
{
	(void)m; (void)s; (void)pa;
}

void
foreign_menu_set_gtk(ForeignMenu *m, const char *s, const char *mb,
	const char *am, const char *w, const char *a)
{
	(void)m; (void)s; (void)mb; (void)am; (void)w; (void)a;
}

void
foreign_menu_set_x11_window(ForeignMenu *m, unsigned int x, unsigned int l)
{
	(void)m; (void)x; (void)l;
}

void
foreign_menu_clear(ForeignMenu *m)
{
	if(m == NULL)
		return;
	fmw_lock();
	menu_free_model(m);
	rebuild_tag_locked(m);
	fmw_unlock();
}

void
foreign_menu_destroy(ForeignMenu *m)
{
	ForeignMenu **pp, *prev = NULL;

	if(m == NULL)
		return;
	fmw_lock();
	m->destroyed = 1;
	for(pp = &fmw_menus; *pp != NULL; prev = *pp, pp = &(*pp)->next){
		if(*pp == m){
			*pp = m->next;
			break;
		}
	}
	(void)prev;
	menu_free_model(m);
	free(m->service);
	free(m->owner);
	free(m->path);
	free(m->tag_str);
	free(m);
	fmw_unlock();
}

int
foreign_menu_get_tag(ForeignMenu *m, unsigned int *last_ver, char *out,
	size_t outsz)
{
	int changed = 0;

	if(m == NULL || last_ver == NULL || out == NULL || outsz == 0)
		return 0;
	fmw_lock();
	if(!m->destroyed && m->version != *last_ver){
		snprintf(out, outsz, "%s", m->tag_str ? m->tag_str : "");
		*last_ver = m->version;
		changed = 1;
	}
	fmw_unlock();
	return changed;
}

/* Post a WM_COMMAND to the child window, as the menu bar itself would */
static int
native_activate_id(ForeignMenu *m, int id)
{
	HWND h;

	if(id < 0 || id > 0xFFFF)
		return 0;
	h = (HWND)m->native_hwnd;
	if(h == NULL || !IsWindow(h))
		return 0;
	PostMessageW(h, WM_COMMAND, MAKEWPARAM((WORD)id, 0), 0);
	return 1;
}

/* Walk a slash-separated token path ("File/New") on the current model */
static int
native_exec_path(ForeignMenu *m, const char *path_arg)
{
	char *copy, *seg;
	int cur_id = 0;
	int matched_id = -1, matched_sub = 0, ok = 0;
	int walked[MAX_MENU_DEPTH];
	int nwalked = 0;
	MenuItem *hit = NULL, *node;
	int i;

	if(path_arg == NULL)
		return 0;
	copy = strdup(path_arg);
	if(copy == NULL)
		return 0;
	fmw_lock();
	if(m->destroyed || m->root == NULL){
		fmw_unlock();
		free(copy);
		return 0;
	}
	for(seg = strtok(copy, "/"); seg != NULL; seg = strtok(NULL, "/")){
		node = find_item_by_id(m->root, cur_id);
		if(node == NULL)
			break;
		assign_child_tokens(node, '_');
		hit = NULL;
		for(i = 0; i < node->nchildren; i++){
			if(token_matches_segment(node->children[i]->token, seg)){
				hit = node->children[i];
				break;
			}
		}
		if(hit == NULL)
			break;
		matched_id = hit->id;
		matched_sub = hit->is_submenu;
		if(nwalked < MAX_MENU_DEPTH)
			walked[nwalked++] = matched_id;
		cur_id = matched_id;
	}
	free(copy);

	if(matched_id >= 0){
		/* Reset to root, then descend the walked chain (breadcrumbs). */
		menu_clear_stack_locked(m);
		if(matched_sub){
			for(i = 0; i < nwalked; i++){
				MenuItem *n = find_item_by_id(m->root, walked[i]);

				if(n == NULL || !n->is_submenu || m->depth >= MAX_MENU_DEPTH)
					break;
				m->stack_ids[m->depth] = walked[i];
				m->stack_labels[m->depth] = sanitize_base_name(n->label, '_');
				m->depth++;
			}
			ok = 1;
		}else{
			ok = native_activate_id(m, matched_id);
		}
		rebuild_tag_locked(m);
	}
	fmw_unlock();
	if(fm_debug && !ok)
		fprintf(stderr, "foreign-menu: native path miss '%s'\n", path_arg);
	return ok || matched_id >= 0;
}

int
foreign_menu_exec(ForeignMenu *m, const char *cmd)
{
	MenuItem *cur;
	int i, matched = 0;
	size_t clen;

	if(m == NULL || cmd == NULL)
		return 0;
	while(*cmd == ' ' || *cmd == '\t')
		cmd++;
	clen = strlen(cmd);
	while(clen > 0 && (cmd[clen-1] == ' ' || cmd[clen-1] == '\t'
	|| cmd[clen-1] == '\n' || cmd[clen-1] == '\r'))
		clen--;
	if(clen == 0)
		return 0;

	/* Explicit "Menu <path>" command mirrors the D-Bus behavior */
	if(clen >= 4 && strncmp(cmd, "Menu", 4) == 0
	&& (clen == 4 || cmd[4] == ' ' || cmd[4] == '\t')){
		char *arg = (char*)cmd + 4;

		while(*arg == ' ' || *arg == '\t')
			arg++;
		return native_exec_path(m, arg);
	}

	fmw_lock();
	if(m->destroyed || m->root == NULL){
		fmw_unlock();
		return 0;
	}

	if(m->depth > 0 && clen == 2 && strncmp(cmd, "..", 2) == 0){
		matched = 1;
		free(m->stack_labels[m->depth - 1]);
		m->stack_labels[m->depth - 1] = NULL;
		m->depth--;
	}else if(m->depth > 0 && cmd[clen - 1] == ':'){
		char bc[256];
		size_t bp = 0;

		for(i = 0; i < m->depth && bp < sizeof bc - 4; i++)
			bp += (size_t)snprintf(bc + bp, sizeof bc - bp, "%s%s",
				i > 0 ? "/" : "",
				m->stack_labels[i] ? m->stack_labels[i] : "Menu");
		if(bp + 1 == clen && strncmp(cmd, bc, bp) == 0){
			matched = 1;
			menu_clear_stack_locked(m);
		}
	}

	if(!matched){
		cur = current_menu_node_locked(m);
		if(cur != NULL){
			for(i = 0; i < cur->nchildren; i++){
				MenuItem *ch = cur->children[i];

				if(ch->token != NULL && strlen(ch->token) == clen
				&& strncmp(ch->token, cmd, clen) == 0){
					matched = 1;
					if(ch->is_submenu){
						if(m->depth < MAX_MENU_DEPTH){
							m->stack_ids[m->depth] = ch->id;
							m->stack_labels[m->depth] =
								sanitize_base_name(ch->label, '_');
							m->depth++;
						}
					}else{
						native_activate_id(m, ch->id);
					}
					break;
				}
			}
		}
	}
	if(matched)
		rebuild_tag_locked(m);
	fmw_unlock();

	if(fm_debug)
		fprintf(stderr, "foreign-menu: exec '%.*s' -> %d\n",
			(int)clen, cmd, matched);
	return matched;
}

#else /* neither D-Bus nor Win32 (stub for other targets) */

int foreign_menu_init(void (*notify_cb)(void)) { (void)notify_cb; return 0; }
ForeignMenu *foreign_menu_create(void) { return NULL; }
void foreign_menu_set_dbusmenu(ForeignMenu *m, const char *s, const char *p) { (void)m; (void)s; (void)p; }
void foreign_menu_set_gtk(ForeignMenu *m, const char *s, const char *mb, const char *am,
	const char *w, const char *a) { (void)m; (void)s; (void)mb; (void)am; (void)w; (void)a; }
void foreign_menu_set_x11_window(ForeignMenu *m, unsigned int x, unsigned int l)
{ (void)m; (void)x; (void)l; }
void foreign_menu_clear(ForeignMenu *m) { (void)m; }
void foreign_menu_destroy(ForeignMenu *m) { (void)m; }
int foreign_menu_get_tag(ForeignMenu *m, unsigned int *v, char *o, size_t n) { (void)m; (void)v; (void)o; (void)n; return 0; }
int foreign_menu_exec(ForeignMenu *m, const char *c) { (void)m; (void)c; return 0; }

#endif