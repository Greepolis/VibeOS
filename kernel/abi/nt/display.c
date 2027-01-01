/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: the way to the compositor (docs/abi/windows.md W9 step 3).
 *
 * user32 is a client of the session's compositor, as Wine's Wayland driver is,
 * and a Windows program has no call for either thing that takes: a connection
 * to a local socket, and memory handed over it. This device has both.
 * \Device\GianoDisplay\run\user\1000\wayland-0 opens a connection to the socket
 * of that path; NtReadFile reads what the compositor says; and one control,
 * FSCTL_GIANO_DISPLAY_SEND, sends a message, with the memory of a section
 * beside it if it names one.
 *
 * The caller is who asks: the path is walked as them, and the socket must be
 * one they may write to, as Linux's connect wants. */

#include "nt_internal.h"
#include "vibeos/fileops.h"
#include "vibeos/sockops.h"

int nt_display_is(const vibeos_file_t *f) { return f->ops == &vibeos_fops_unix; }

uint32_t nt_display_name(const nt_name_t *n) {
    static const char *const at[2] = { "\\??\\GIANODISPLAY", "\\DEVICE\\GIANODISPLAY" };

    return nt_device_name(n, at);
}

/* The socket of that path, judged for the caller: a status. */
static uint32_t display_target(const nt_name_t *name, uint32_t at, vibeos_sockaddr_t *a) {
    char root[VIBEOS_PATH_MAX];
    vibeos_cred_t who;
    vibeos_path_t w;
    uint32_t i, n = 0;
    int rc;

    if (at >= name->len || name->len - at + 2u > VIBEOS_SA_PATH_MAX) {
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    a->path[n++] = '/';
    for (i = at; i < name->len; i++) {
        const uint16_t c = name->chars[i];

        if (c == 0u || c > 0x7Eu) {
            return VIBEOS_STATUS_OBJECT_NAME_INVALID;
        }
        a->path[n++] = c == '\\' ? '/' : (char)c;
    }
    a->path[n] = 0;
    nt_cred(&who);
    nt_root(root, sizeof(root));
    rc = vibeos_path_walk_as(root, root, a->path, 0u, &who, &w);
    if (rc != 0) {
        return nt_status_of_open(rc);
    }
    if (!w.exists) {
        return VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if ((w.node.mode & VIBEOS_S_IFMT) != VIBEOS_S_IFSOCK) {
        return VIBEOS_STATUS_OBJECT_TYPE_MISMATCH;
    }
    if (vibeos_cred_may(&who, 0, w.node.mode, w.node.uid, w.node.gid, VIBEOS_MAY_WRITE) != 0) {
        return VIBEOS_STATUS_ACCESS_DENIED;
    }
    a->family = VIBEOS_SA_UNIX;
    a->path_len = (uint16_t)n;
    a->mnt = w.mnt;      /* the node judged is the node used (M-312) */
    a->node = w.node.id;
    return VIBEOS_STATUS_SUCCESS;
}

long nt_display_open(const nt_name_t *name, uint32_t at, uint32_t access, uint32_t attributes,
                     uint32_t disposition, uint64_t out, uint64_t iosb_u) {
    vibeos_sockaddr_t a = { 0 };
    vibeos_file_t *f;
    uint32_t st;
    long r = 0;

    if (disposition != 1u && disposition != 3u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);   /* it opens; it makes nothing */
    }
    if ((st = display_target(name, at, &a)) != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    f = vibeos_unix_create(VIBEOS_SOCK_STREAM, 0u, &r);
    if (!f) {
        return NT_STATUS(nt_status_of_errno(r));
    }
    r = f->ops->sockops->connect(f, &a);
    if (r != 0) {
        vibeos_file_put(f);
        return NT_STATUS(r == -VIBEOS_ECONNREFUSED ? VIBEOS_STATUS_CONNECTION_REFUSED : nt_status_of_errno(r));
    }
    /* Never the right to write: NtWriteFile into a connection the compositor
     * has closed would be SIGPIPE, which a Windows program has no word for.
     * The control below asks for the refusal instead. */
    return nt_device_handle(f, access & ~0x0006u, attributes, out, iosb_u, 1u);
}

/* FSCTL_GIANO_DISPLAY_SEND: the section, or 0, and the bytes. The memory goes
 * with the first byte; `moved` is how many bytes went, and a call cut short is
 * asked again for the rest, with no section. */
uint32_t nt_display_send(vibeos_file_t *f, uint64_t in, uint32_t in_len, uint32_t *moved) {
    vibeos_msg_t m = { 0 };
    vibeos_uiov_t iov;
    uint64_t section = 0;
    uint32_t st, i;
    long r;

    if (in_len <= sizeof(section)) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (!nt_user_ok(in, in_len, 0) || nt_copy_in(&section, in, sizeof(section)) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    iov.base = in + sizeof(section);
    iov.len = in_len - sizeof(section);
    m.iov = &iov;
    m.iovcnt = 1;
    m.flags = VIBEOS_MSG_NOSIGNAL;
    if (section != 0u) {
        st = nt_section_memory(section, &m.rights[0]);
        if (st != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
        m.nrights = 1;
    }
    r = f->ops->sockops->sendmsg(f, &m);
    for (i = 0; i < m.nrights; i++) {
        vibeos_file_put(m.rights[i]);   /* what it did not take over */
    }
    if (r < 0) {
        return r == -VIBEOS_EPIPE || r == -VIBEOS_ENOTCONN ? VIBEOS_STATUS_PIPE_DISCONNECTED : nt_status_of_errno(r);
    }
    *moved = (uint32_t)r;
    return VIBEOS_STATUS_SUCCESS;
}
