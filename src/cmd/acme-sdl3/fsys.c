/*
 * Mount-id bookkeeping for the standalone acme.
 *
 * The standalone build has no in-process 9P filesystem: nothing ever
 * spawned fsysproc, so the server loop, the dirtab hierarchy, the fid
 * table and the request handlers were removed.  What remains here is
 * the Mntdir lifecycle that exec.c/run() and the warning machinery
 * still rely on, along with respond()/messagesize, which xfid.c and
 * logf.c (event-log bookkeeping) still call.
 *
 * Should the acme filesystem ever be revived, its server lived in the
 * history of this file (fsysproc reading 9P messages from a pipe) and
 * in src/cmd/acme/fsys.c, the pristine upstream copy.
 */

#include <u.h>
#include <libc.h>
#include <draw.h>
#include <thread.h>
#include <cursor.h>
#include <mouse.h>
#include <keyboard.h>
#include <frame.h>
#include <fcall.h>
#include <plumb.h>
#include <libsec.h>
#include "dat.h"
#include "fns.h"

char Eperm[] = "permission denied";

int	messagesize = Maxblock+IOHDRSZ;	/* good start */

/*
 * Mntdirs track the per-command mount identities: run() creates one
 * per executed command, warnings attach outputs to them, and children
 * that finish release them.
 */

typedef struct Mnt Mnt;
struct Mnt
{
	QLock	lk;
	int		id;
	Mntdir	*md;
};

static Mnt	mnt;

void
fsysinit(void)
{
	/* Formerly negotiated the 9P version and installed the %F
	 * formatter; nothing to do without the filesystem. */
}

void
fsysclose(void)
{
	/* Formerly flagged fsysproc to stop reading its (nonexistent)
	 * service pipe; nothing to do without the filesystem. */
}

Mntdir*
fsysaddid(Rune *dir, int ndir, Rune **incl, int nincl)
{
	Mntdir *m;
	int id;

	qlock(&mnt.lk);
	id = ++mnt.id;
	m = emalloc(sizeof *m);
	m->id = id;
	m->dir =  dir;
	m->ref = 1;	/* one for Command, one will be incremented in attach */
	m->ndir = ndir;
	m->next = mnt.md;
	m->incl = incl;
	m->nincl = nincl;
	mnt.md = m;
	qunlock(&mnt.lk);
	return m;
}

void
fsysincid(Mntdir *m)
{
	qlock(&mnt.lk);
	m->ref++;
	qunlock(&mnt.lk);
}

void
fsysdelid(Mntdir *idm)
{
	Mntdir *m, *prev;
	int i;
	char buf[64];

	if(idm == nil)
		return;
	qlock(&mnt.lk);
	if(--idm->ref > 0){
		qunlock(&mnt.lk);
		return;
	}
	prev = nil;
	for(m=mnt.md; m; m=m->next){
		if(m == idm){
			if(prev)
				prev->next = m->next;
			else
				mnt.md = m->next;
			for(i=0; i<m->nincl; i++)
				free(m->incl[i]);
			free(m->incl);
			free(m->dir);
			free(m);
			qunlock(&mnt.lk);
			return;
		}
		prev = m;
	}
	qunlock(&mnt.lk);
	sprint(buf, "fsysdelid: can't find id %d\n", idm->id);
	sendp(cerr, estrdup(buf));
}

/*
 * Called only in exec.c:/^run(), from a different FD group
 */
Mntdir*
fsysmount(Rune *dir, int ndir, Rune **incl, int nincl)
{
	return fsysaddid(dir, ndir, incl, nincl);
}

/*
 * Reply to a 9P request.  Still referenced by xfid.c and logf.c
 * (event-log bookkeeping); their call paths exist only under the
 * removed filesystem dispatch, so replies are formed and validated
 * here, but there is no transport to write them to.
 */
Xfid*
respond(Xfid *x, Fcall *t, char *err)
{
	int n;

	if(err){
		t->type = Rerror;
		t->ename = err;
	}else
		t->type = x->fcall.type+1;
	t->fid = x->fcall.fid;
	t->tag = x->fcall.tag;
	if(x->buf == nil)
		x->buf = emalloc(messagesize);
	n = convS2M(t, x->buf, messagesize);
	if(n <= 0)
		error("convert error in convS2M");
	free(x->buf);
	x->buf = nil;
	return x;
}
