/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The socket a program waits on for devices that come and go: Linux's netlink with
 * the protocol NETLINK_KOBJECT_UEVENT (phase DE1 of
 * docs/ui-design/desktop-environments.md). libudev opens one before it lists a single
 * device, and a compositor does not start without it.
 *
 * Nothing is ever said on it, and that is the truth: every device this kernel has is
 * found at boot and none is taken away, so there is no news. The day one can come
 * later, this is where it is told. Until then a reader waits, as on a Linux machine
 * where nobody plugs anything in, and a sender - udevd, passing news on - has nobody
 * to send to.
 *
 * The address is a number and a mask of groups, kept in the description (proc_pid
 * and rdev, which no socket uses otherwise) and given back as it was bound. Two
 * sockets may have the same number, which Linux refuses: nothing here is ever
 * addressed by it. */

#include "files_internal.h"

static long news_bind(vibeos_file_t *f, const vibeos_sockaddr_t *a) {
    f->proc_pid = a->ip != 0u ? a->ip : ks_id(ks_current())->tgid;
    f->rdev = a->groups;
    return 0;
}

static long news_name(vibeos_file_t *f, int peer, vibeos_sockaddr_t *out) {
    *out = (vibeos_sockaddr_t){.family = VIBEOS_SA_NEWS};
    if (!peer) {
        out->ip = f->proc_pid;
        out->groups = f->rdev;
    }
    return 0;                              /* the peer is the kernel, number 0 */
}

static long news_recvmsg(vibeos_file_t *f, vibeos_msg_t *m) {
    const uint64_t until = f->sk_rcvtimeo != 0u ? ks_ticks() + f->sk_rcvtimeo : 0u;

    for (;;) {
        const uint32_t mark = ks_wait_mark();

        if ((m->flags & VIBEOS_MSG_DONTWAIT) != 0u ||
            (__atomic_load_n(&f->flags, __ATOMIC_ACQUIRE) & VIBEOS_O_NONBLOCK) != 0u ||
            (until != 0u && ks_ticks() >= until)) {
            return -VIBEOS_EAGAIN;
        }
        if (ks_current() >= 0 && ks_signal_interrupts(ks_current())) {
            return -VIBEOS_RESTART_CALL;
        }
        ks_wait_event(mark, until);
    }
}

static long news_sendmsg(vibeos_file_t *f, vibeos_msg_t *m) {
    (void)f;
    (void)m;
    return -VIBEOS_ECONNREFUSED;
}

static long news_listen(vibeos_file_t *f, int backlog) {
    (void)f;
    (void)backlog;
    return -VIBEOS_EOPNOTSUPP;
}

static long news_connect(vibeos_file_t *f, const vibeos_sockaddr_t *a) {
    (void)f;
    (void)a;
    return -VIBEOS_EOPNOTSUPP;
}

static long news_accept(vibeos_file_t *f, uint32_t owner, vibeos_file_t **child, vibeos_sockaddr_t *peer) {
    (void)f;
    (void)owner;
    (void)child;
    (void)peer;
    return -VIBEOS_EOPNOTSUPP;
}

static long news_shutdown(vibeos_file_t *f, int how) {
    (void)f;
    (void)how;
    return -VIBEOS_EOPNOTSUPP;
}

static long news_getopt(vibeos_file_t *f, int opt, void *val, uint32_t *len) {
    if (opt == VIBEOS_SO_NREAD && *len >= sizeof(int32_t)) {
        *(int32_t *)val = 0;
        *len = sizeof(int32_t);
        return 0;
    }
    return vibeos_sockopt_get(f, opt, val, len);
}

static const vibeos_sock_ops_t g_news_sockops = {
    .bind = news_bind,
    .listen = news_listen,
    .connect = news_connect,
    .accept = news_accept,
    .sendmsg = news_sendmsg,
    .recvmsg = news_recvmsg,
    .shutdown = news_shutdown,
    .name = news_name,
    .setopt = vibeos_sockopt_set,
    .getopt = news_getopt,
};

static long news_read(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    vibeos_msg_t m = {0};

    (void)buf;
    (void)len;
    return news_recvmsg(f, &m);
}

static long news_write(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    (void)f;
    (void)buf;
    (void)len;
    return -VIBEOS_ECONNREFUSED;
}

static int news_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    (void)f;
    out->mode = VIBEOS_S_IFSOCK | 0777u;
    out->ino = 0x2FFFFu;                   /* below the local sockets' */
    return 0;
}

static uint32_t news_ready(vibeos_file_t *f) {
    (void)f;
    return VIBEOS_READY_OUT;
}

const vibeos_file_ops_t vibeos_fops_devnews = {
    .name = "device news",
    .read = news_read,
    .write = news_write,
    .stat = news_stat,
    .ready = news_ready,
    .sockops = &g_news_sockops,
};

vibeos_file_t *vibeos_devnews_create(int type, uint32_t flags, long *err) {
    vibeos_file_t *f = vibeos_file_alloc(&vibeos_fops_devnews, VIBEOS_O_RDWR | flags);

    if (!f) {
        *err = -VIBEOS_ENFILE;
        return 0;
    }
    vibeos_sockopt_init(f, type, VIBEOS_SA_NEWS);
    return f;
}
