/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Where processes stand when a directory is renamed, whoever renames it.
 *
 * This kernel keeps a working directory, a root and an open description's place
 * as paths, and Linux as the directory itself. So a rename rewrites them - or is
 * refused, when one of them would not fit: left as it was, it named whatever
 * came to be at the old path next, and for a root that is somebody else's
 * directory (M-262). */
#include "vibeos/file.h"
#include "vibeos/ksvc.h"
#include "vibeos/path.h"
#include "vibeos/procstate.h"

/* A reference to a slot's process state, if it still has one with a reference
 * left to share; under the scheduler's lock. Given back with
 * ks_procstate_put. Shared with shm.c, which counts attachments the same way. */
vibeos_procstate_t *vibeos_ps_hold(int slot) {
    vibeos_procstate_t *ps = ks_ps(slot);
    uint32_t r;

    if (!ps) {
        return 0;
    }
    r = __atomic_load_n(&ps->refs, __ATOMIC_ACQUIRE);
    do {
        if (r == 0u) {
            return 0;   /* being let go: as if it had none */
        }
    } while (!__atomic_compare_exchange_n(&ps->refs, &r, r + 1u, 0, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE));
    return ps;
}

/* A reference taken where the slot cannot change hands, as every other reader of
 * another task's state does: a bare ks_ps() could be a state whose last thread
 * has since gone and whose slot a new process now holds (issue #196). */
static int places_follow(const char *from, const char *to, int apply) {
    int fit = 1;
    uint32_t s;

    for (s = 0; fit && s < ks_slots(); s++) {
        vibeos_procstate_t *ps;

        ks_lock(ks_sched_lock(), __func__);
        ps = vibeos_ps_hold((int)s);
        ks_unlock(ks_sched_lock());
        if (!ps) {
            continue;
        }
        ks_lock(&ps->files_lock, __func__);
        if ((vibeos_path_follow(ps->cwd, sizeof(ps->cwd), from, to, apply) < 0 ||
             vibeos_path_follow(ps->root, sizeof(ps->root), from, to, apply) < 0) && !apply) {
            fit = 0;
        }
        ks_unlock(&ps->files_lock);
        ks_procstate_put(ps);
    }
    return fit;
}

int vibeos_paths_fit(const char *from, const char *to) {
    return places_follow(from, to, 0) && vibeos_file_paths_fit(from, to);
}

void vibeos_paths_moved(const char *from, const char *to) {
    (void)places_follow(from, to, 1);
    vibeos_file_paths_moved(from, to);
}
