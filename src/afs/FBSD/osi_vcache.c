/*
 * Copyright 2000, International Business Machines Corporation and others.
 * All Rights Reserved.
 *
 * This software has been released under the terms of the IBM Public
 * License.  For details, see the LICENSE file in the top-level source
 * directory or online at http://www.openafs.org/dl/license10.html
 */

#include <afsconfig.h>
#include "afs/param.h"

#include "afs/sysincludes.h"	/*Standard vendor system headers */
#include "afsincludes.h"	/*AFS-based standard headers */

#if __FreeBSD_version >= 1100095
# define HAVE_VREFL 1
#else
# define HAVE_VREFL 0
#endif

int
osi_TryEvictVCache(struct vcache *avc, int *slept, int defersleep)
{
    struct vnode *vp;
    int code;
    int evicted = 0;

    vp = AFSTOV(avc);

    if (!VI_TRYLOCK(vp))
	return evicted;
    code = osi_fbsd_checkinuse(avc);
    if (code != 0) {
	VI_UNLOCK(vp);
	return evicted;
    }

    if (AFS_IS_DOOMED(vp)) {
	VI_UNLOCK(vp);
	evicted = 1;
	return evicted;
    }

    vholdl(vp);

    ReleaseWriteLock(&afs_xvcache);
    AFS_GUNLOCK();

    *slept = 1;

    if (vn_lock(vp, LK_INTERLOCK|LK_EXCLUSIVE|LK_NOWAIT) == 0) {
	/*
	 * vrecycle() will vgone() only if its usecount is 0. If someone grabbed a
	 * new usecount ref just now, the vgone() will be skipped, and vrecycle
	 * will return 0.
	 */
	if (vrecycle(vp) != 0) {
	    evicted = 1;
	}

	AFS_VOP_UNLOCK(vp);
    }

    vdrop(vp);

    AFS_GLOCK();
    ObtainWriteLock(&afs_xvcache, 340);

    return evicted;
}

struct vcache *
osi_NewVnode(void)
{
    struct vcache *tvc;

    tvc = afs_osi_Alloc(sizeof(struct vcache));
    if (tvc == NULL) {
	return NULL;
    }
    tvc->v = NULL; /* important to clean this, or use memset 0 */

    return tvc;
}

void
osi_PrePopulateVCache(struct vcache *avc)
{
    memset(avc, 0, sizeof(struct vcache));
}

void
osi_AttachVnode(struct vcache *avc, int seq)
{
    struct vnode *vp;

    ReleaseWriteLock(&afs_xvcache);
    AFS_GUNLOCK();
    if (getnewvnode(MOUNT_AFS, afs_globalVFS, &afs_vnodeops, &vp))
	panic("afs getnewvnode");	/* can't happen */
    /* XXX verified on 80--TODO check on 7x */
    if (!vp->v_mount) {
        vn_lock(vp, LK_EXCLUSIVE | LK_RETRY); /* !glocked */
        insmntque(vp, afs_globalVFS);
#if __FreeBSD_version >= 1400000
	/*
	 * FreeBSD 14 and later split vnode allocation from vnode
	 * construction: getnewvnode(9) leaves the vnode VSTATE_UNINITIALIZED
	 * and it is up to the filesystem to complete the transition once the
	 * vnode has been wired up - compare the vn_set_state(vp,
	 * VSTATE_CONSTRUCTED) calls in vfs_allocate_syncvnode() and in the
	 * UFS, msdosfs, tmpfs, ext2fs and nfsclient node allocation paths.
	 * Without this every AFS vnode stays "uninitialized" as far as the
	 * VFS layer is concerned, which trips the vnode state assertion in
	 * the debug VOP wrappers on an INVARIANTS kernel:
	 *
	 *     VNASSERT(vn_get_state(vp) != VSTATE_UNINITIALIZED, vp)
	 *     at sys/kern/vfs_subr.c:5952 (vop_unlock_debugpre)
	 *     vfs_domount() <- kernel_mount() <- afs_cmount() <- sys_mount()
	 *
	 * FreeBSD 13 has no vnode states at all, so it needs nothing here.
	 */
	vn_set_state(vp, VSTATE_CONSTRUCTED);
#endif
	AFS_VOP_UNLOCK(vp);
    }
    AFS_GLOCK();
    ObtainWriteLock(&afs_xvcache,339);
    if (avc->v != NULL) {
        /* I'd like to know if this ever happens...
         * We don't drop global for the rest of this function,
         * so if we do lose the race, the other thread should
         * have found the same vnode and finished initializing
         * the vcache entry.  Is it conceivable that this vcache
         * entry could be recycled during this interval?  If so,
         * then there probably needs to be some sort of additional
         * mutual exclusion (an Embryonic flag would suffice).
         * -GAW */
	afs_warn("afs_NewVCache: lost the race\n");
	return;
    }
    avc->v = vp;
    avc->v->v_data = avc;
    lockinit(&avc->rwlock, PINOD, "vcache", 0, 0);
}

void
osi_PostPopulateVCache(struct vcache *avc)
{
    avc->v->v_mount = afs_globalVFS;
    vSetType(avc, VREG);
}

#if HAVE_VREFL
int
osi_vnhold(struct vcache *avc)
{
    struct vnode *vp = AFSTOV(avc);

    VI_LOCK(vp);
    if (AFS_IS_DOOMED(vp)) {
	VI_UNLOCK(vp);
	return ENOENT;
    }

    vrefl(vp);

    VI_UNLOCK(vp);
    return 0;
}
#else
int
osi_vnhold(struct vcache *avc)
{
    struct vnode *vp = AFSTOV(avc);
    /* Due to the practice of dropping the GLOCK in osi_AttachVnode, it is
     * possible that we end up with two threads in
     * afs_vop_lookup->afs_lookup->afs_DoBulkStat simultaneously. In one case I
     * saw thread X in afs_NewBulkVCache->afs_NewVCache_int->osi_AttachVnode
     * on a vcache while thread Y is attempting to call osi_vnhold on the same
     * vcache, which leads to a panic in vref.
     *
     * Presumably thread X, in osi_vnhold, had already called afs_NewVCache and
     * assigned a new vnode to the vcache, but this vnode pointer was cleared
     * by thread Y's osi_PrePopulateVCache before X got to osi_vnhold.
     *
     * There's no way just failing osi_vnhold in thread X is the right thing to
     * do, but I'll try it to see how often I get the warning.
     */
    if (vp == NULL) {
        afs_warn("afs: osi_vnhold on freed vcache 0x%p?\n", avc);
	return ENOENT;
    }

    vref(vp);
    VI_LOCK(vp);
    if (AFS_IS_DOOMED(vp)) {
	VI_UNLOCK(vp);
	vrele(vp);
	return ENOENT;
    }

    VI_UNLOCK(vp);
    return 0;
}
#endif /* HAVE_VREFL */
