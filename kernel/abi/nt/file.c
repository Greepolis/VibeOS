/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: the file services of W1 (docs/abi/windows.md).
 *
 * NtWriteFile, synchronous and at the file's own position: what a console
 * program's output needs. The rest of the file services, and NtWriteFile's
 * offsets, events and APCs, are W4's. */

#include "nt_internal.h"
#include "vibeos/path.h"
#include "vibeos/fileops.h"
#include "vibeos/cred.h"
#include "vibeos/filelock.h"
#include "vibeos/tty.h"
#include "vibeos/nt_upcase.h"

/* The file a handle names, if the handle was granted `need` - every bit of it.
 * The only way a file service reaches a file: the mask a handle was opened or
 * duplicated with is what it may do, and a service that took the description
 * straight from the table let a handle opened for its attributes read the data,
 * and a duplicate with fewer rights get them back (v7 review). `granted`, if
 * given, says what the handle may do beyond `need`. */
vibeos_file_t *nt_file_get(uint64_t handle, uint32_t need, uint32_t *granted) {
    vibeos_file_t *f = 0;

    return nt_handle_ref(handle, 0, need, &f, granted) == VIBEOS_STATUS_SUCCESS ? f : 0;
}

/* Why nt_file_get refused: asked again, for the status. */
static uint32_t nt_file_refusal(uint64_t handle, uint32_t need) {
    vibeos_file_t *f = 0;
    uint32_t st = nt_handle_ref(handle, 0, need, &f, 0);

    if (f) {
        vibeos_file_put(f);
    }
    return st == VIBEOS_STATUS_SUCCESS ? VIBEOS_STATUS_INVALID_HANDLE : st;
}

/* Who is asking: the process's credentials, which a Windows program has as a
 * Linux one does (docs/abi/ L2), read under the lock that guards them. Root
 * for a task with no process state - the kernel itself. */
void nt_cred(vibeos_cred_t *out) {
    int me = ks_current();
    vibeos_procstate_t *ps = me >= 0 ? ks_ps(me) : 0;

    if (!ps) {
        vibeos_cred_root(out);
        return;
    }
    ks_lock(&ps->files_lock, __func__);
    *out = ps->cred;
    ks_unlock(&ps->files_lock);
}

uint64_t nt_handle_of_fd(uint32_t fd) {
    return ((uint64_t)fd + 1u) * 4u;
}

uint32_t nt_status_of_errno(long err) {
    switch (err < 0 ? -err : err) {
        case VIBEOS_EBADF:  return VIBEOS_STATUS_INVALID_HANDLE;
        case VIBEOS_EFAULT: return VIBEOS_STATUS_ACCESS_VIOLATION;
        case VIBEOS_EPIPE:  return VIBEOS_STATUS_PIPE_BROKEN;
        case VIBEOS_ENOMEM: return VIBEOS_STATUS_NO_MEMORY;
        case VIBEOS_EINVAL: return VIBEOS_STATUS_INVALID_PARAMETER;
        case VIBEOS_EACCES:
        case VIBEOS_EPERM:  return VIBEOS_STATUS_ACCESS_DENIED;
        default:            return VIBEOS_STATUS_UNSUCCESSFUL;
    }
}

/* The two offsets that are not offsets (Windows' FILE_WRITE_TO_END_OF_FILE
 * and FILE_USE_FILE_POINTER_POSITION, as LARGE_INTEGER high-low -1:-1 and
 * -1:-2). */
#define NT_OFF_END     0xFFFFFFFFFFFFFFFFull
#define NT_OFF_CURRENT 0xFFFFFFFFFFFFFFFEull

/* NtReadFile and NtWriteFile(File, Event, ApcRoutine, ApcContext,
 * IoStatusBlock, Buffer, Length, ByteOffset, Key), W4 step 2.
 *
 * At ByteOffset when one is given, at the handle's position otherwise or when
 * it says so, at the end for a write that asks; the position moves past what
 * was moved either way, as on a synchronous handle - and every handle here is
 * synchronous but a pipe's end opened otherwise (pipe.c): the call returns
 * complete. The event is reset as the call starts and set as it completes, and
 * an APC queued to the calling thread then, unless the call failed. A read at or past the end
 * is STATUS_END_OF_FILE with nothing moved. The status block is written last. */
/* Does a lock refuse this transfer (W4 step 7)? Windows' locks are mandatory. */
static int nt_lock_refuses(vibeos_file_t *f, int write, uint32_t key, uint64_t at, uint64_t len) {
    if (len == 0u || !f->mnt || vibeos_flk_count() == 0u || at + len - 1u < at) {
        return 0;
    }
    return vibeos_flk_nt_refuses(f->mnt, f->node, VIBEOS_FLK_OWNER_NT(f), key, write, at, at + len - 1u);
}

void nt_io_told(const vibeos_file_t *f, uint32_t st, uint64_t info, uint64_t apc, uint64_t ctx, uint64_t iosb) {
    const int me = ks_current();
    vibeos_file_t *port;
    uint64_t key;

    if (st >= 0xC0000000u || me < 0) {
        return;   /* a call that failed is told by what it returned */
    }
    if (apc != 0u) {
        (void)nt_apc_put(me, ks_seq(me), ks_id(me)->tgid, apc, ctx, iosb, 0);
    } else if (ctx != 0u && !(f->nt_notify & VIBEOS_NT_SKIP_PORT_ON_SUCCESS) && (port = nt_port_of(f, &key)) != 0) {
        nt_port_post(port, key, ctx, st, info);
        vibeos_file_put(port);
    }
}

static long nt_rw(int write, uint64_t file, uint64_t event, uint64_t apc, uint64_t ctx, uint64_t iosb_u,
                  uint64_t buf, uint64_t len, uint64_t offp, uint64_t key_u) {
    vibeos_file_t *f;
    vibeos_nt_iosb_t iosb;
    uint32_t key = 0;
    uint64_t off = NT_OFF_CURRENT;
    long n;
    uint32_t st, need, pipe = VIBEOS_STATUS_SUCCESS;
    int refused = 0, end, device;

    if (apc != 0u && !nt_user_ok(apc, 1u, 0)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if ((offp != 0u && nt_copy_in(&off, offp, sizeof(off)) != 0) ||
        /* The row has no room for a fourth pointer: judged here. */
        (key_u != 0u && (!nt_user_ok(key_u, sizeof(key), 0) || nt_copy_in(&key, key_u, sizeof(key)) != 0))) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    end = off == NT_OFF_END;
    /* FILE_READ_DATA, or FILE_WRITE_DATA - FILE_APPEND_DATA for a write at
     * the end. */
    need = write ? (off == NT_OFF_END ? 0x0004u : 0x0002u) : 0x0001u;
    f = nt_file_get(file, need, 0);
    if (!f) {
        return NT_STATUS(nt_file_refusal(file, need));
    }
    device = nt_pipe_is(f) || nt_slot_is(f);
    /* A joined file's calls are told to its port, and to nobody else. */
    if (apc != 0u && f->nt_port) {
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if (event != 0u && (st = nt_io_event(event, 0)) != VIBEOS_STATUS_SUCCESS) {
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    if (!write) {
        nt_watch_filled(buf, len);
    }
    if (device) {
        uint32_t moved;   /* it has no offsets, and says more than an errno can */

        if (nt_slot_is(f)) {
            pipe = nt_slot_rw(f, write, buf, (uint32_t)len, &moved);
        } else if (nt_pipe_async(f)) {
            const nt_pipe_ask_t a = { buf, (uint32_t)len, event, apc, ctx, iosb_u };

            pipe = nt_pipe_ask(f, write ? NT_PIPE_ASK_WRITE : NT_PIPE_ASK_READ, &a, &moved);
        } else {
            pipe = nt_pipe_rw(f, write, buf, (uint32_t)len, &moved);
        }
        /* The rest when it is over; and one refused has no status block. */
        if (pipe == VIBEOS_STATUS_PENDING || pipe >= 0xC0000000u) {
            vibeos_file_put(f);
            return NT_STATUS(pipe);
        }
        n = (long)moved;
    } else if (off == NT_OFF_CURRENT || !(write ? f->ops->pwrite : f->ops->pread)) {
        /* `len` is the row's NT_ARG32: 32 bits already, decided in one place. */
        if (off != NT_OFF_CURRENT && off != NT_OFF_END) {
            n = -VIBEOS_EINVAL;   /* a console or a pipe has no offsets */
        } else if (nt_lock_refuses(f, write, key, f->pos, len)) {
            n = 0;
            refused = 1;
        } else if (write) {
            n = f->ops->write ? f->ops->write(f, buf, len) : -VIBEOS_EBADF;
        } else {
            n = f->ops->read ? f->ops->read(f, buf, len) : -VIBEOS_EBADF;
        }
    } else {
        if (end) {
            vibeos_file_stat_t s;

            vibeos_file_stat_clear(&s);
            off = (f->ops->stat && f->ops->stat(f, &s) == 0) ? s.size : f->size;
        }
        if (off >= 0x8000000000000000ull) {
            n = -VIBEOS_EINVAL;
        } else if (nt_lock_refuses(f, write, key, off, len)) {
            n = 0;
            refused = 1;
        } else {
            /* At the end, the end is read again where the write lands: two
             * handles appending read one size and wrote over each other
             * (M-287). The size above only judged the locks. */
            n = write && end && f->ops->pwrite_end ? f->ops->pwrite_end(f, buf, len, &off)
                : write ? f->ops->pwrite(f, buf, len, off) : f->ops->pread(f, buf, len, off);
            if (n >= 0) {
                vibeos_file_pos_take(f);
                f->pos = off + (uint64_t)n;
                vibeos_file_pos_give(f);
            }
        }
    }
    st = device ? pipe
       : refused ? VIBEOS_STATUS_FILE_LOCK_CONFLICT
       : n < 0 ? nt_status_of_errno(n)
       : (!write && n == 0 && len != 0u) ? VIBEOS_STATUS_END_OF_FILE : VIBEOS_STATUS_SUCCESS;
    iosb.status = st;
    iosb.information = n < 0 ? 0u : (uint64_t)n;
    if (nt_copy_out(iosb_u, &iosb, sizeof(iosb)) != 0) {
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (event != 0u) {
        (void)nt_io_event(event, 1);
    }
    nt_io_told(f, st, iosb.information, apc, ctx, iosb_u);
    vibeos_file_put(f);
    return NT_STATUS(st);
}

/* ---- NT paths onto the VFS (W2) --------------------------------------------------
 *
 * W2 knows one kind of NT path, the one a DOS path becomes: "\??\C:\dir\file".
 * Drive C: is the process's root. C:\Windows is /usr/lib/windows - one place
 * for Windows' system files, read-only and updated with the OS
 * (docs/filesystems/hierarchy/hierarchy.md; E4-023) - so a program that asks for
 * the system directory, or ntdll loading C:\Windows\System32\kernel32.dll,
 * finds them where the hierarchy puts them, and no /windows exists at the top.
 * Separators become '/', and a name beyond ASCII becomes UTF-8 (W4 step 6).
 *
 * Asked without case (OBJ_CASE_INSENSITIVE, which is every Win32 open), each
 * component that the filesystem does not find as written is looked for in its
 * directory by folding: FAT compares without case for itself, tmpfs and ext2
 * do not, and a program that wrote FOO.TXT expects to open foo.txt. Folding is
 * ASCII's; a byte beyond it compares exactly. A component found nowhere is
 * left as given, since it may be the one being created. */

static int nt_fold_eq(const char *a, const char *b, uint32_t n) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        char x = a[i], y = b[i];

        if (x >= 'a' && x <= 'z') {
            x = (char)(x - 32);
        }
        if (y >= 'a' && y <= 'z') {
            y = (char)(y - 32);
        }
        if (x != y || b[i] == 0) {
            return 0;
        }
    }
    return b[n] == 0;
}

/* Where C: is: the process's root, which chroot moves. The walks of a
 * program's paths start there and cannot climb out of it; they started at the
 * machine's root, so a chrooted NT program reached the whole filesystem (v7
 * review). */
void nt_root(char *out, uint32_t cap) {
    int me = ks_current();
    vibeos_procstate_t *ps = me >= 0 ? ks_ps(me) : 0;
    uint32_t i = 0;

    if (ps) {
        ks_lock(&ps->files_lock, __func__);
        for (; ps->root[i] && i + 1u < cap; i++) {
            out[i] = ps->root[i];
        }
        ks_unlock(&ps->files_lock);
    }
    if (i == 0u) {
        out[i++] = '/';
    }
    out[i] = 0;
}

/* A description's path - the machine's - as the process rooted at `root` would
 * write it, or 0 for one outside it: a handle that came in from a parent. */
static const char *nt_in_root(const char *path, const char *root) {
    uint32_t n = 0;

    if (root[0] == '/' && root[1] == 0) {
        return path;
    }
    while (root[n]) {
        if (path[n] != root[n]) {
            return 0;
        }
        n++;
    }
    return path[n] == '/' ? path + n : path[n] == 0 ? "/" : 0;
}

__attribute__((noinline)) static void nt_case_resolve(char *path) {
    char root[VIBEOS_PATH_MAX];
    uint32_t start = 1, end;
    vibeos_cred_t who;

    nt_root(root, sizeof(root));
    /* Walked and listed as the caller (M-312): walked by the kernel for
     * itself, the spelling of a name in a directory the caller may not read
     * came back in the path it opened. */
    nt_cred(&who);
    while (path[start]) {
        vibeos_path_t w, pw;
        char saved;

        for (end = start; path[end] && path[end] != '/'; end++) {
        }
        saved = path[end];
        path[end] = 0;
        if (vibeos_path_walk_as(root, root, path, 0u, &who, &w) != 0 || !w.exists) {
            vibeos_fsmount_t *m = 0;
            const char *tail = 0;
            char name[VIBEOS_NAME_MAX + 1u];
            uint32_t i, k, found = 0, pl = 0;
            uint64_t size;
            int is_dir;

            /* The parent, as the walk from the root finds it: its machine
             * path is what the mount table and the filesystem are asked by. */
            path[start - 1u] = 0;
            if (vibeos_path_walk_as(root, root, start == 1u ? "/" : path, 0u, &who, &pw) == 0 && pw.exists &&
                vibeos_cred_may(&who, 0, pw.node.mode, pw.node.uid, pw.node.gid, VIBEOS_MAY_READ) == 0 &&
                vibeos_fs_resolve(pw.path, &m, &tail) == 0) {
                while (*tail == '/') {
                    tail++;
                }
                for (i = 0; !found && vibeos_fs_list(m, tail, i, name, sizeof(name), &size, &is_dir) == 0; i++) {
                    if (nt_fold_eq(path + start, name, end - start)) {
                        for (k = 0; k < end - start; k++) {
                            path[start + k] = name[k];
                        }
                        found = 1;
                    }
                }
                /* A mount point need not be an entry of the filesystem under
                 * it: one directly below the parent's machine path. */
                while (pw.path[pl]) {
                    pl++;
                }
                if (pl == 1u) {
                    pl = 0;   /* the machine's root: "/" + name */
                }
                for (i = 0; !found && i < vibeos_fs_mount_count(); i++) {
                    const char *mp = vibeos_fs_mount_path(i);

                    for (k = 0; k < pl && mp[k] == pw.path[k]; k++) {
                    }
                    if (k == pl && mp[k] == '/' && nt_fold_eq(path + start, mp + k + 1u, end - start)) {
                        uint32_t c;

                        for (c = 0; c < end - start; c++) {
                            path[start + c] = mp[k + 1u + c];
                        }
                        found = 1;
                    }
                }
            }
            path[start - 1u] = '/';
            if (!found) {
                path[end] = saved;
                return;
            }
        }
        path[end] = saved;
        if (!saved) {
            return;
        }
        start = end + 1u;
    }
}

/* C:\Windows, whatever its case - Windows' own name is not case sensitive
 * here even when the rest of the open is - becomes /usr/lib/windows; the rest
 * of the path follows it. -1 if that does not fit. */
__attribute__((noinline)) static int nt_windows_dir(char *path, uint32_t cap) {
    static const char from[] = "/windows";
    static const char to[] = "/usr/lib/windows";
    uint32_t i, len = 0, grow = (uint32_t)(sizeof(to) - sizeof(from));

    for (i = 0; from[i]; i++) {
        char c = path[i];

        if (c >= 'A' && c <= 'Z') {
            c = (char)(c + 32);
        }
        if (c != from[i]) {
            return 0;
        }
    }
    if (path[i] != 0 && path[i] != '/') {
        return 0;   /* C:\WindowsApps is not C:\Windows */
    }
    while (path[len]) {
        len++;
    }
    if (len + grow + 1u > cap) {
        return -1;
    }
    for (i = len + 1u; i-- > sizeof(from) - 1u;) {
        path[i + grow] = path[i];
    }
    for (i = 0; to[i]; i++) {
        path[i] = to[i];
    }
    return 0;
}

uint32_t nt_vfs_path(const nt_name_t *n, char *out, uint32_t cap) {
    static const char prefix[] = "\\??\\", volume[] = VIBEOS_NT_VOLUME_NAME, null_device[] = "/dev/null";
    uint32_t i, o = 0, units = 1, at = 6;

    if (n->len < 7u) {
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    for (i = 0; i < 4u; i++) {
        if (n->chars[i] != (uint16_t)(uint8_t)prefix[i]) {
            return VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD;
        }
    }
    /* The one DOS device there is besides the console, which kernel32 opens. */
    if (n->len == 7u && (n->chars[4] | 0x20u) == 'n' && (n->chars[5] | 0x20u) == 'u' &&
        (n->chars[6] | 0x20u) == 'l' && cap >= sizeof(null_device)) {
        for (i = 0; i < sizeof(null_device); i++) {
            out[i] = null_device[i];
        }
        return VIBEOS_STATUS_SUCCESS;
    }
    for (i = 0; volume[i] && 4u + i < n->len && (n->chars[4u + i] | (volume[i] >= 'A' ? 0x20u : 0u)) ==
                                                    ((uint8_t)volume[i] | (volume[i] >= 'A' ? 0x20u : 0u)); i++) {
    }
    if (volume[i] == 0) {
        at = 4u + i;   /* the volume by its own name: what follows is what follows C: */
    } else if ((n->chars[4] != 'C' && n->chars[4] != 'c') || n->chars[5] != ':') {
        return VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND;   /* no other drive exists */
    }
    if (at >= n->len || n->chars[at] != '\\') {
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    for (i = at; i < n->len; i += units) {
        uint32_t c = n->chars[i];
        uint8_t u[4];
        uint32_t k, len;

        units = 1;
        if (c >= 0xD800u && c < 0xDC00u && i + 1u < n->len &&
            n->chars[i + 1u] >= 0xDC00u && n->chars[i + 1u] < 0xE000u) {
            c = 0x10000u + ((c - 0xD800u) << 10) + (n->chars[i + 1u] - 0xDC00u);
            units = 2;   /* a surrogate pair is one character */
        } else if (c >= 0xD800u && c < 0xE000u) {
            return VIBEOS_STATUS_OBJECT_NAME_INVALID;   /* half a pair */
        }
        if (c == 0u || c == '/') {
            return VIBEOS_STATUS_OBJECT_NAME_INVALID;   /* '/' would split a name */
        }
        /* What no Windows name holds: a wildcard above all, which would
         * otherwise name a file whose name is a pattern. */
        if (c < 0x20u || c == '?' || c == '*' || c == '<' || c == '>' || c == '|' || c == '"') {
            return VIBEOS_STATUS_OBJECT_NAME_INVALID;
        }
        if (c < 0x80u) {
            u[0] = c == '\\' ? (uint8_t)'/' : (uint8_t)c;
            len = 1;
        } else if (c < 0x800u) {
            u[0] = (uint8_t)(0xC0u | (c >> 6));
            u[1] = (uint8_t)(0x80u | (c & 0x3Fu));
            len = 2;
        } else if (c < 0x10000u) {
            u[0] = (uint8_t)(0xE0u | (c >> 12));
            u[1] = (uint8_t)(0x80u | ((c >> 6) & 0x3Fu));
            u[2] = (uint8_t)(0x80u | (c & 0x3Fu));
            len = 3;
        } else {
            u[0] = (uint8_t)(0xF0u | (c >> 18));
            u[1] = (uint8_t)(0x80u | ((c >> 12) & 0x3Fu));
            u[2] = (uint8_t)(0x80u | ((c >> 6) & 0x3Fu));
            u[3] = (uint8_t)(0x80u | (c & 0x3Fu));
            len = 4;
        }
        if (o + len + 1u > cap) {
            return VIBEOS_STATUS_OBJECT_NAME_INVALID;
        }
        for (k = 0; k < len; k++) {
            out[o++] = (char)u[k];
        }
    }
    out[o] = 0;
    if (nt_windows_dir(out, cap) != 0) {
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    if (n->insensitive) {
        nt_case_resolve(out);
    }
    return VIBEOS_STATUS_SUCCESS;
}

uint32_t nt_status_of_open(long err) {
    switch (err < 0 ? -err : err) {
        case VIBEOS_ENOENT:  return VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
        case VIBEOS_ENOTDIR: return VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND;
        default:             return nt_status_of_errno(err);
    }
}

/* What a walk that ended early says: the last component's absence is not an
 * error of the walk's, so a name it did not find is a directory on the way. */
static uint32_t nt_status_of_walk(long err) {
    return err == -VIBEOS_ENOENT ? VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND : nt_status_of_open(err);
}

/* What a file handle may be asked to do (W2's part of the file rights). */
#define NT_FILE_READ_DATA      0x0001u
#define NT_FILE_APPEND_DATA    0x0004u
#define NT_FILE_WRITE_EA       0x0010u
#define NT_FILE_EXECUTE        0x0020u
#define NT_FILE_WRITE_ATTRIBUTES 0x0100u
#define NT_FILE_ALL_ACCESS     0x001F01FFu
#define NT_FILE_OPENED         1u

static const nt_type_t g_file_type = {
    "File", NT_FILE_ALL_ACCESS, 0x00120089u, 0x00120116u, 0x001200A0u, 0, 0, 0,
};

#define NT_ATTR_READONLY  0x01u

/* The hidden and the system attribute: nothing a mode says, so they are kept
 * beside the file as Samba keeps them on Linux, in user.DOSATTRIB as "0x6"
 * (WO-005). A filesystem with no extended attributes has files that are
 * neither, and setting them there is no error, as it never was. */
#define NT_ATTR_HIDDEN 0x02u
#define NT_ATTR_SYSTEM 0x04u
#define NT_ATTR_KEPT   (NT_ATTR_HIDDEN | NT_ATTR_SYSTEM)
#define NT_DOS_NAME    "DOSATTRIB"
#define NT_DOS_LEN     9u

static uint32_t nt_dos_attrs(vibeos_fsmount_t *m, const vibeos_fs_node_t *node) {
    uint8_t v[64];
    uint32_t a = 0, i;
    long n = m ? vibeos_fs_getxattr(m, node, VIBEOS_XATTR_USER, NT_DOS_NAME, NT_DOS_LEN, v, sizeof(v)) : 0;

    if (n < 3 || v[0] != '0' || v[1] != 'x') {
        return 0;
    }
    /* Up to its end, or the NUL Samba has after it with more behind. */
    for (i = 2u; i < (uint32_t)n && i < 10u; i++) {
        uint32_t c = v[i] | 0x20u;

        if (c >= '0' && c <= '9') {
            a = a << 4 | (c - '0');
        } else if (c >= 'a' && c <= 'f') {
            a = a << 4 | (c - 'a' + 10u);
        } else {
            break;
        }
    }
    return a & NT_ATTR_KEPT;
}

/* The two set to what `attrs` says, by a caller already found to be allowed. */
static uint32_t nt_dos_set(vibeos_fsmount_t *m, const vibeos_fs_node_t *node, uint32_t attrs) {
    char v[3] = { '0', 'x', (char)('0' + (attrs & NT_ATTR_KEPT)) };
    int r;

    if (!m || nt_dos_attrs(m, node) == (attrs & NT_ATTR_KEPT)) {
        return VIBEOS_STATUS_SUCCESS;
    }
    r = (attrs & NT_ATTR_KEPT)
            ? vibeos_fs_setxattr(m, node, VIBEOS_XATTR_USER, NT_DOS_NAME, NT_DOS_LEN, v, sizeof(v), 0)
            : vibeos_fs_removexattr(m, node, VIBEOS_XATTR_USER, NT_DOS_NAME, NT_DOS_LEN);
    return r == 0 || r == -VIBEOS_EOPNOTSUPP ? VIBEOS_STATUS_SUCCESS : nt_status_of_errno(r);
}

/* The file a description holds, as the filesystem names it. */
static vibeos_fs_node_t nt_node_held(const vibeos_file_t *f) {
    vibeos_fs_node_t n = {0};

    n.id = f->node;
    n.gen = f->node_gen;
    n.is_dir = f->isdir;
    return n;
}

static uint32_t nt_dos_of(const vibeos_file_t *f) {
    vibeos_fs_node_t n = nt_node_held(f);

    return f->node != 0u ? nt_dos_attrs(f->mnt, &n) : 0u;
}

/* A file nobody may write is Windows' read-only one, and that is not deleted
 * until the attribute is taken off - whoever asks, root as well (WO-068). Not
 * asked of a directory, whose attribute Windows only shows. */
static int nt_kept_readonly(uint32_t mode, int isdir) {
    return !isdir && (mode & 0222u) == 0u;
}

/* NtCreateFile's dispositions and the options both services read (W4 step 1). */
#define NT_FILE_SUPERSEDE      0u
#define NT_FILE_OPEN           1u
#define NT_FILE_CREATE         2u
#define NT_FILE_OPEN_IF        3u
#define NT_FILE_OVERWRITE      4u
#define NT_FILE_OVERWRITE_IF   5u
#define NT_FILE_DIRECTORY_FILE      0x00000001u
#define NT_FILE_NON_DIRECTORY_FILE  0x00000040u
#define NT_FILE_DELETE_ON_CLOSE     0x00001000u
/* What the status block's Information says happened. */
#define NT_FILE_SUPERSEDED     0u
#define NT_FILE_CREATED        2u
#define NT_FILE_OVERWRITTEN    3u

/* The directory a walk's last component is in, as Linux's openat asks it of
 * the same walk. */
uint32_t nt_image_present(const char *path) {
    char root[VIBEOS_PATH_MAX];
    vibeos_cred_t who;
    vibeos_path_t w;
    int rc;

    nt_cred(&who);
    nt_root(root, sizeof(root));
    rc = vibeos_path_walk_as(root, root, path, 0u, &who, &w);
    if (rc != 0) {
        return nt_status_of_open(rc);
    }
    if (!w.exists) {
        return VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    return w.node.is_dir ? VIBEOS_STATUS_FILE_IS_A_DIRECTORY : VIBEOS_STATUS_SUCCESS;
}

#define NT_WALK_TRIES 8u

__attribute__((noinline)) static int nt_parent_of(const vibeos_path_t *w, vibeos_fs_node_t *dir) {
    char parent[VIBEOS_PATH_MAX];
    vibeos_path_t pw;
    uint32_t cut = 0, i;

    if (w->dir_known) {
        *dir = w->dir;   /* the one the walk searched, not another by its name (#195) */
        return 0;
    }
    for (i = 0; w->path[i]; i++) {
        if (w->path[i] == '/') {
            cut = i;
        }
    }
    for (i = 0; i < cut; i++) {
        parent[i] = w->path[i];
    }
    if (cut == 0u) {
        parent[cut++] = '/';
    }
    parent[cut] = 0;
    if (vibeos_path_walk("/", "/", parent, 0u, &pw) != 0) {
        return -1;
    }
    *dir = pw.node;
    return 0;
}

/* The file just made is `who`'s. The file that was made, never whatever has its
 * name by now (#195). */
__attribute__((noinline)) static int nt_give_to(vibeos_file_t *f, const vibeos_cred_t *who) {
    vibeos_fs_attr_t own;
    vibeos_fs_node_t made = {0};
    char now[VIBEOS_FILE_PATH];

    (void)vibeos_file_path_copy(f, now);
    own.valid = VIBEOS_ATTR_UID | VIBEOS_ATTR_GID;
    own.uid = who->fsuid;
    own.gid = who->fsgid;
    made.id = f->node;
    made.gen = f->node_gen;
    return vibeos_fs_setattr_node(f->mnt, &made, now + f->tail, &own);
}

/* Open or make the file an NT name names, as `disposition` and `options` say,
 * and install a handle to it: NtCreateFile whole, and NtOpenFile as its OPEN.
 *
 * Decided before anything is touched, in Windows' order: the name, then
 * whether it exists and what the disposition makes of that, then whether it is
 * the kind of file the options asked for, then permission. A refusal leaves
 * the file as it was - an OVERWRITE refused for permission must not have
 * truncated anything. */
static long nt_file_open_or_create_once(uint64_t out, uint32_t want, uint64_t oa, uint64_t iosb_u,
                             uint32_t share, uint32_t disposition, uint32_t options,
                             uint32_t file_attributes, vibeos_file_t **keep) {
    nt_name_t name;
    uint32_t attributes = 0, st, access, flags, info, may;
    char path[VIBEOS_FILE_PATH], root[VIBEOS_PATH_MAX];
    vibeos_path_t w;
    vibeos_cred_t who;
    vibeos_file_t *f;
    vibeos_nt_iosb_t iosb;
    long err = 0;
    int rc, isdir;
    uint64_t h;
    int trunc, device, adds = 0;
    /* The process's umask, as Linux's open applies it: a file NT made was
     * 0644 whatever the maker had asked of its others (M-288). */
    vibeos_procstate_t *ps = ks_current() >= 0 ? ks_ps(ks_current()) : 0;
    const uint32_t umask = ps ? __atomic_load_n(&ps->umask, __ATOMIC_RELAXED) : 022u;

    if (disposition > NT_FILE_OVERWRITE_IF || (share & ~7u) != 0u ||
        ((options & NT_FILE_DIRECTORY_FILE) && (options & NT_FILE_NON_DIRECTORY_FILE))) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    /* A directory is made or opened, never superseded or overwritten. */
    if ((options & NT_FILE_DIRECTORY_FILE) && disposition != NT_FILE_CREATE &&
        disposition != NT_FILE_OPEN && disposition != NT_FILE_OPEN_IF) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    st = nt_read_attributes(oa, &name, &attributes);
    if (st == VIBEOS_STATUS_SUCCESS && name.len == 0u) {
        st = VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    access = nt_map_access_with(&g_file_type, want);
    if (st == VIBEOS_STATUS_SUCCESS && keep && (nt_pipe_name(&name) != 0u || nt_slot_name(&name) != 0u || nt_display_name(&name) != 0u)) {
        return NT_STATUS(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH);
    }
    if (st == VIBEOS_STATUS_SUCCESS && nt_pipe_name(&name) != 0u) {
        return nt_pipe_open(&name, nt_pipe_name(&name), access, attributes, disposition, options, out, iosb_u);
    }
    if (st == VIBEOS_STATUS_SUCCESS && nt_slot_name(&name) != 0u) {
        return nt_slot_open(&name, nt_slot_name(&name), access, attributes, disposition, options, out, iosb_u);
    }
    if (st == VIBEOS_STATUS_SUCCESS && nt_display_name(&name) != 0u) {
        return nt_display_open(&name, nt_display_name(&name), access, attributes, disposition, out, iosb_u);
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = nt_vfs_path(&name, path, sizeof(path));
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if ((options & NT_FILE_DELETE_ON_CLOSE) && !(access & VIBEOS_DELETE)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);   /* Windows asks DELETE for it */
    }
    nt_cred(&who);
    /* FILE_CREATE makes the name itself or nothing: a symbolic link left at
     * it is the name taken, not a way to make a file wherever it points - as
     * O_CREAT|O_EXCL does not follow one (v7 review). */
    nt_root(root, sizeof(root));
    rc = vibeos_path_walk_as(root, root, path,
                             vibeos_open_walk_flags(VIBEOS_O_CREAT |
                                                    (disposition == NT_FILE_CREATE ? VIBEOS_O_EXCL : 0u)),
                             &who, &w);
    if (rc != 0) {
        return NT_STATUS(nt_status_of_walk(rc));
    }
    if (w.exists && disposition == NT_FILE_CREATE) {
        return NT_STATUS(VIBEOS_STATUS_OBJECT_NAME_COLLISION);
    }
    if (!w.exists && (disposition == NT_FILE_OPEN || disposition == NT_FILE_OVERWRITE)) {
        return NT_STATUS(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND);
    }
    isdir = w.exists ? w.node.is_dir : (options & NT_FILE_DIRECTORY_FILE) != 0u;
    if (isdir && (options & NT_FILE_NON_DIRECTORY_FILE)) {
        return NT_STATUS(VIBEOS_STATUS_FILE_IS_A_DIRECTORY);
    }
    if (!isdir && (options & NT_FILE_DIRECTORY_FILE)) {
        return NT_STATUS(VIBEOS_STATUS_NOT_A_DIRECTORY);
    }
    /* What the handle may do to the data decides the description's mode;
     * attributes alone open it to read, which reads nothing. */
    flags = (access & (NT_FILE_WRITE_DATA | NT_FILE_APPEND_DATA))
                ? ((access & NT_FILE_READ_DATA) ? VIBEOS_O_RDWR : VIBEOS_O_WRONLY)
                : VIBEOS_O_RDONLY;
    if (isdir) {
        /* The bits that write a file's data are, on a directory, adding a file
         * to it and a directory: asked for as write permission below, and no
         * way to write through the handle. */
        if (w.exists && (disposition == NT_FILE_SUPERSEDE || disposition == NT_FILE_OVERWRITE ||
                         disposition == NT_FILE_OVERWRITE_IF)) {
            return NT_STATUS(VIBEOS_STATUS_FILE_IS_A_DIRECTORY);
        }
        adds = flags != VIBEOS_O_RDONLY;
        flags = VIBEOS_O_RDONLY | VIBEOS_O_DIRECTORY;
    }
    info = NT_FILE_OPENED;
    if (w.exists && (disposition == NT_FILE_SUPERSEDE || disposition == NT_FILE_OVERWRITE ||
                     disposition == NT_FILE_OVERWRITE_IF)) {
        /* A hidden or a system file is written over only by who says it is. */
        if (nt_dos_attrs(w.mnt, &w.node) & ~file_attributes) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
        }
        flags |= VIBEOS_O_TRUNC;
        info = disposition == NT_FILE_SUPERSEDE ? NT_FILE_SUPERSEDED : NT_FILE_OVERWRITTEN;
    }
    if (w.exists) {
        may = ((flags & VIBEOS_O_ACCMODE) != VIBEOS_O_WRONLY && (access & NT_FILE_READ_DATA)
                   ? VIBEOS_MAY_READ : 0u) |
              ((flags & VIBEOS_O_ACCMODE) != VIBEOS_O_RDONLY || (flags & VIBEOS_O_TRUNC) || adds
                   ? VIBEOS_MAY_WRITE : 0u) |
              ((access & NT_FILE_EXECUTE) && !isdir && vibeos_cred_may_own(&who, w.node.uid) != 0
                   ? VIBEOS_MAY_EXEC : 0u);
        /* FILE_EXECUTE is the owner's without asking, as Windows gives a file's
         * maker every right to it: a program that makes a file and opens it to
         * map it and run is common, and the owner could set the bit. */
        if (may != 0u && vibeos_cred_may(&who, 0, w.node.mode, w.node.uid, w.node.gid, may) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
        }
        /* Nobody writes a read-only file, root neither, until the attribute is
         * taken off. */
        if ((may & VIBEOS_MAY_WRITE) && nt_kept_readonly(w.node.mode, isdir)) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
        }
        /* The rights that change the name or the file's own record are
         * judged here, once, as the mask a handle carries is what every
         * service asks later (v7 review): DELETE - and DELETE_ON_CLOSE,
         * whose release unlinks with the kernel's authority - by the rule
         * for taking a name from its directory, sticky bit included;
         * FILE_WRITE_ATTRIBUTES by ownership, or permission to write. */
        if (access & VIBEOS_DELETE) {
            vibeos_fs_node_t dir;

            /* A directory that cannot be found again refuses: it was read
             * as permission, as the Linux handlers did (issue #195). */
            if (who.fsuid != 0u && (nt_parent_of(&w, &dir) != 0 ||
                vibeos_cred_may_remove(&who, dir.mode, dir.uid, dir.gid, w.node.uid) != 0)) {
                return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
            }
        }
        if ((options & NT_FILE_DELETE_ON_CLOSE) && nt_kept_readonly(w.node.mode, isdir)) {
            return NT_STATUS(VIBEOS_STATUS_CANNOT_DELETE);
        }
        if ((access & 0x100u /* FILE_WRITE_ATTRIBUTES */) && vibeos_cred_may_own(&who, w.node.uid) != 0 &&
            vibeos_cred_may(&who, 0, w.node.mode, w.node.uid, w.node.gid, VIBEOS_MAY_WRITE) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
        }
    } else {
        /* A new name in its directory: write and search permission there,
         * which the walk's parent carries. */
        vibeos_fs_node_t dir;

        if (nt_parent_of(&w, &dir) != 0 ||
            vibeos_cred_may(&who, 0, dir.mode, dir.uid, dir.gid, VIBEOS_MAY_WRITE | VIBEOS_MAY_EXEC) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
        }
        if (isdir) {
            vibeos_fs_attr_t as;

            /* Born its maker's (M-263), in the directory just judged (#195). */
            as.valid = VIBEOS_ATTR_MODE | VIBEOS_ATTR_UID | VIBEOS_ATTR_GID;
            as.mode = 0755u & ~umask;
            as.uid = who.fsuid;
            as.gid = who.fsgid;
            as.atime_ns = as.mtime_ns = 0;
            rc = vibeos_fs_mkdir_at(w.mnt, w.tail, &as, &w.guard);
            if (rc != 0) {
                return rc == -VIBEOS_ESTALE ? rc : NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
            }
            rc = vibeos_path_walk_as(root, root, path, vibeos_open_walk_flags(VIBEOS_O_RDONLY), &who, &w);
            if (rc != 0) {
                return NT_STATUS(nt_status_of_open(rc));
            }
            /* Found again by name: somebody else's directory there by now is
             * not the one that was made, and nobody was asked about it. */
            if (!w.node.is_dir || (who.fsuid != 0u && w.node.uid != who.fsuid)) {
                return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
            }
        } else {
            flags |= VIBEOS_O_CREAT;
        }
        info = NT_FILE_CREATED;
    }
    /* The share check comes before the file is overwritten - a refused open
     * changes nothing - so the truncation waits for it. */
    trunc = (flags & VIBEOS_O_TRUNC) != 0u;
    /* A device has nothing to cut off, and nobody has it to themselves. */
    device = w.exists && (w.node.mode & VIBEOS_S_IFMT) == VIBEOS_S_IFCHR;
    f = vibeos_open_path(&w, flags & ~VIBEOS_O_TRUNC,
                         ((file_attributes & NT_ATTR_READONLY) ? 0444u : 0644u) & ~umask, &err);
    if (!f) {
        if (err == -VIBEOS_ESTALE) {
            return err;   /* another directory there now: from the walk again */
        }
        return NT_STATUS(nt_status_of_open(err));
    }
    if (!device && vibeos_file_share_claim(f, ((access & (NT_FILE_READ_DATA | NT_FILE_EXECUTE)) ? VIBEOS_SHARE_READ : 0u) |
                                       ((access & (NT_FILE_WRITE_DATA | NT_FILE_APPEND_DATA)) ? VIBEOS_SHARE_WRITE : 0u) |
                                       ((access & VIBEOS_DELETE) ? VIBEOS_SHARE_DELETE : 0u),
                                share) != 0) {
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_SHARING_VIOLATION);
    }
    if (trunc && !device && (!f->ops->truncate || f->ops->truncate(f, 0u) != 0)) {
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
    }
    f->nt_async = (options & NT_FILE_SYNCHRONOUS) == 0u;
    if (options & NT_FILE_DELETE_ON_CLOSE) {
        f->unlink_on_release = 1;   /* the name goes with the last handle; DELETE was judged above */
    }
    /* A file made here is its maker's, as Linux's open makes it (v7 review:
     * every one was root's). */
    if (info == NT_FILE_CREATED && !isdir && (who.fsuid != 0u || who.fsgid != 0u)) {
        /* A file that could not be given to its maker is not handed out as
         * root's: it goes again, with its name, and the open is refused
         * (M-288). */
        if (nt_give_to(f, &who) != 0) {
            f->unlink_on_release = 1;
            vibeos_file_put(f);
            return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
        }
    }
    /* A file made or written over has the attributes its maker gave. One the
     * filesystem has no room to say it of is made all the same. */
    if (info != NT_FILE_OPENED && !device) {
        vibeos_fs_node_t made = nt_node_held(f);

        (void)nt_dos_set(f->mnt, &made, file_attributes);
    }
    if (keep) {
        *keep = f;
        return NT_STATUS(VIBEOS_STATUS_SUCCESS);
    }
    st = nt_handle_install(f, access, attributes, &h);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    iosb.status = VIBEOS_STATUS_SUCCESS;
    iosb.information = info;
    if (nt_copy_out(out, &h, sizeof(h)) != 0 ||
        nt_copy_out(iosb_u, &iosb, sizeof(iosb)) != 0) {
        (void)nt_close_handle(h);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* Again from the walk while the directory that was asked is not the one there
 * (#195); a path that never holds still names nothing. */
static long nt_file_open_or_create(uint64_t out, uint32_t want, uint64_t oa, uint64_t iosb_u,
                             uint32_t share, uint32_t disposition, uint32_t options,
                             uint32_t file_attributes) {
    uint32_t tries;

    for (tries = 0; tries < NT_WALK_TRIES; tries++) {
        long r = nt_file_open_or_create_once(out, want, oa, iosb_u, share, disposition, options,
                                             file_attributes, 0);

        if (r != -VIBEOS_ESTALE) {
            return r;
        }
    }
    return NT_STATUS(VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND);
}

uint32_t nt_file_open_kept(uint64_t oa, vibeos_file_t **f) {
    uint32_t tries;

    for (tries = 0; tries < NT_WALK_TRIES; tries++) {
        long r = nt_file_open_or_create_once(0, NT_FILE_READ_DATA | NT_FILE_WRITE_DATA, oa, 0, VIBEOS_SHARE_READ,
                                             NT_FILE_OPEN, NT_FILE_NON_DIRECTORY_FILE, 0u, f);

        if (r != -VIBEOS_ESTALE) {
            return (uint32_t)r;
        }
    }
    return VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND;
}

/* NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
 * ShareAccess, OpenOptions): NtCreateFile's FILE_OPEN. */
static long nt_open_file(uint64_t out, uint64_t want, uint64_t oa, uint64_t iosb_u,
                         uint64_t share, uint64_t options) {
    return nt_file_open_or_create(out, (uint32_t)want, oa, iosb_u, (uint32_t)share, NT_FILE_OPEN,
                                  (uint32_t)options, 0u);
}

/* NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
 * AllocationSize, FileAttributes, ShareAccess, CreateDisposition,
 * CreateOptions, EaBuffer, EaLength). The allocation size is a hint; of the
 * attributes a file made here keeps the read-only one, and the handle that
 * made it writes all the same; extended attributes are refused rather than
 * dropped. */
static long nt_create_file(uint64_t out, uint64_t want, uint64_t oa, uint64_t iosb_u, uint64_t share,
                           uint64_t disposition, uint64_t options, uint64_t ea, uint64_t ea_len,
                           uint64_t file_attributes) {
    if (ea != 0u && ea_len != 0u) {
        return NT_STATUS(VIBEOS_STATUS_NOT_IMPLEMENTED);
    }
    return nt_file_open_or_create(out, (uint32_t)want, oa, iosb_u, (uint32_t)share, (uint32_t)disposition,
                                  (uint32_t)options, (uint32_t)file_attributes);
}

/* ---- a file's information (W4 step 3) ---------------------------------------------
 *
 * The classes a program asks most, laid out as ntifs.h lays them out - the
 * offsets are written beside each, and Wine's tests read every one. Times are
 * Windows', 100 ns since 1601; the attributes are what the mode says: a
 * directory, or a file that is read-only when nobody may write it. */
#define NT_EPOCH_1601_100NS 116444736000000000ull
#define NT_ATTR_DIRECTORY 0x10u
#define NT_ATTR_ARCHIVE   0x20u

enum {
    NT_FI_BASIC = 4, NT_FI_STANDARD = 5, NT_FI_INTERNAL = 6, NT_FI_ACCESS = 8, NT_FI_NAME = 9, NT_FI_RENAME = 10,
    NT_FI_LINK = 11,
    NT_FI_DISPOSITION = 13, NT_FI_POSITION = 14, NT_FI_ALL = 18, NT_FI_ALLOCATION = 19,
    NT_FI_END_OF_FILE = 20, NT_FI_NETWORK_OPEN = 34, NT_FI_ATTRIBUTE_TAG = 35
};

static uint64_t nt_time_of(uint64_t ns) {
    return ns == 0u ? 0u : ns / 100u + NT_EPOCH_1601_100NS;
}

/* A FILETIME a caller set, as the VFS's nanoseconds: 0 and -1 leave the time
 * alone, as Windows reads them, and so does a time before 1970, which the
 * VFS's clock cannot hold. A negative LARGE_INTEGER or one whose distance from
 * 1970 overflows in nanoseconds is refused: it was multiplied by 100 as it
 * came, and wrapped into some other date (issue #150). 0, or -1 refused. */
static int filetime_ns(uint64_t t, uint32_t bit, uint64_t *ns, uint32_t *valid) {
    if (t == 0u || t == ~0ull) {
        return 0;
    }
    if ((int64_t)t < 0 || (t >= NT_EPOCH_1601_100NS && t - NT_EPOCH_1601_100NS > ~0ull / 100u)) {
        return -1;
    }
    if (t >= NT_EPOCH_1601_100NS) {
        *ns = (t - NT_EPOCH_1601_100NS) * 100u;
        *valid |= bit;
    }
    return 0;
}

static void put64(uint8_t *b, uint32_t at, uint64_t v) {
    uint32_t i;
    for (i = 0; i < 8u; i++) {
        b[at + i] = (uint8_t)(v >> (8u * i));
    }
}

static void put32(uint8_t *b, uint32_t at, uint32_t v) {
    uint32_t i;
    for (i = 0; i < 4u; i++) {
        b[at + i] = (uint8_t)(v >> (8u * i));
    }
}

static uint64_t get64(const uint8_t *b, uint32_t at) {
    uint64_t v = 0;
    uint32_t i;
    for (i = 0; i < 8u; i++) {
        v |= (uint64_t)b[at + i] << (8u * i);
    }
    return v;
}

static uint32_t nt_attrs_of(const vibeos_file_stat_t *s, uint32_t dos) {
    uint32_t a = dos | ((s->mode & 0170000u) == 0040000u ? NT_ATTR_DIRECTORY : NT_ATTR_ARCHIVE);
    return (s->mode & 0222u) == 0u ? a | NT_ATTR_READONLY : a;
}

/* FILE_BASIC_INFORMATION: creation, access, write, change; attributes at 32. */
static void nt_basic(uint8_t *b, uint32_t at, const vibeos_file_stat_t *s, uint32_t dos) {
    put64(b, at + 0u, nt_time_of(s->ctime_ns));
    put64(b, at + 8u, nt_time_of(s->atime_ns));
    put64(b, at + 16u, nt_time_of(s->mtime_ns));
    put64(b, at + 24u, nt_time_of(s->ctime_ns));
    put32(b, at + 32u, nt_attrs_of(s, dos));
}

/* FILE_STANDARD_INFORMATION: allocation, end of file, links, delete pending,
 * directory. */
static void nt_standard(uint8_t *b, uint32_t at, const vibeos_file_stat_t *s, const vibeos_file_t *f) {
    int dir = (s->mode & 0170000u) == 0040000u;
    put64(b, at + 0u, dir ? 0u : (s->size + 4095u) & ~4095ull);
    put64(b, at + 8u, dir ? 0u : s->size);
    put32(b, at + 16u, s->nlink || s->unlinked ? s->nlink : 1u);
    b[at + 20u] = f->unlink_on_release ? 1u : 0u;
    b[at + 21u] = dir ? 1u : 0u;
}

/* FILE_NAME_INFORMATION at `at`: the length in bytes, then the name from the
 * volume's root in UTF-16 - "\\dir\\file" - as much as fits. The bytes it
 * needed, whole. */
/* A VFS name as UTF-16 at b + at, as much as fits below `cap`, '/' as '\'
 * (W4 step 6): the number of UTF-16 units the whole name takes. A byte that
 * does not start a sequence UTF-8 allows is taken as itself, so a name some
 * other system wrote in Latin-1 still comes back as something to open. */
uint32_t nt_utf16_put(const char *s, uint8_t *b, uint32_t at, uint32_t cap) {
    const uint8_t *p = (const uint8_t *)s;
    uint32_t units = 0;

    while (*p) {
        uint32_t c = *p, more = 0, k;
        uint16_t u[2];
        uint32_t nu = 1;

        if (c >= 0xF0u && c < 0xF5u) {
            c &= 0x07u;
            more = 3;
        } else if (c >= 0xE0u && c < 0xF0u) {
            c &= 0x0Fu;
            more = 2;
        } else if (c >= 0xC2u && c < 0xE0u) {
            c &= 0x1Fu;
            more = 1;
        }
        for (k = 1; k <= more; k++) {
            if ((p[k] & 0xC0u) != 0x80u) {
                break;
            }
        }
        if (k <= more) {
            c = *p;   /* not UTF-8 after all */
            more = 0;
        } else {
            for (k = 1; k <= more; k++) {
                c = (c << 6) | (p[k] & 0x3Fu);
            }
        }
        p += 1u + more;
        if (c == '/') {
            c = '\\';
        }
        if (c >= 0x10000u) {
            u[0] = (uint16_t)(0xD800u + ((c - 0x10000u) >> 10));
            u[1] = (uint16_t)(0xDC00u + ((c - 0x10000u) & 0x3FFu));
            nu = 2;
        } else {
            u[0] = (uint16_t)c;
        }
        for (k = 0; k < nu; k++, units++) {
            if (at + 2u * units + 2u <= cap) {
                b[at + 2u * units] = (uint8_t)u[k];
                b[at + 2u * units + 1u] = (uint8_t)(u[k] >> 8);
            }
        }
    }
    return units;
}

static uint32_t nt_name_info(uint8_t *b, uint32_t at, uint32_t cap, const vibeos_file_t *f) {
    char path[VIBEOS_FILE_PATH], root[VIBEOS_PATH_MAX];
    const char *name;
    uint32_t n;

    (void)vibeos_file_path_copy(f, path);
    /* From the process's root: a program in a chroot was told where on the
     * machine it is (M-289). Of a file outside, its own name and no more. */
    nt_root(root, sizeof(root));
    name = nt_in_root(path, root);
    if (!name) {
        for (name = path, n = 0; path[n]; n++) {
            name = path[n] == '/' ? path + n : name;
        }
    }
    n = nt_utf16_put(name, b, at + 4u, cap);

    if (cap >= at + 4u) {
        put32(b, at, 2u * n);
    }
    return 4u + 2u * n;
}

/* A file as an object: on the one volume there is, by the device's name. A
 * console or a pipe has no name here. */
uint32_t nt_file_object_name(const vibeos_file_t *f, uint8_t *out, uint32_t cap) {
    static const char dev[] = "\\Device\\HarddiskVolume1";
    uint8_t b[4u + 2u * VIBEOS_FILE_PATH];
    uint32_t n, i, at = 2u * (uint32_t)(sizeof(dev) - 1u);
    char path[VIBEOS_FILE_PATH];

    if (vibeos_file_path_copy(f, path) == 0u || path[0] != '/' || !f->mnt) {
        return 0;
    }
    n = nt_name_info(b, 0, (uint32_t)sizeof(b), f) - 4u;
    if (at + n > cap || 4u + n > sizeof(b)) {
        return at + n;
    }
    for (i = 0; i < sizeof(dev) - 1u; i++) {
        out[2u * i] = (uint8_t)dev[i];
        out[2u * i + 1u] = 0;
    }
    for (i = 0; i < n; i++) {
        out[at + i] = b[4u + i];
    }
    return at + n;
}

uint32_t nt_image_name(const char *exe, int win32, uint8_t *out, uint32_t cap) {
    const char *dev = win32 ? "C:" : "\\Device\\HarddiskVolume1";
    char root[VIBEOS_PATH_MAX], name[VIBEOS_PATH_MAX + 24u];
    const char *in;
    uint32_t n = 0, i;

    nt_root(root, sizeof(root));
    in = nt_in_root(exe, root);
    if (!in || in[0] != '/') {
        return 0;
    }
    while (dev[n]) {
        name[n] = dev[n];
        n++;
    }
    for (i = 0; in[i] && n + 1u < sizeof(name); i++) {
        name[n++] = in[i] == '/' ? '\\' : in[i];
    }
    name[n] = 0;
    n = 2u * nt_utf16_put(name, out, 0u, 0u);
    if (n <= cap) {
        (void)nt_utf16_put(name, out, 0u, cap);
    }
    return n;
}

const nt_type_t *nt_file_nt_type(void) {
    return &g_file_type;
}

/* What a handle must have been granted for each class, as Windows asks it:
 * the attributes and times FILE_READ_ATTRIBUTES to read and
 * FILE_WRITE_ATTRIBUTES to set, a rename and a disposition DELETE, the end of
 * the file and its allocation FILE_WRITE_DATA, the rest nothing. */
static uint32_t nt_query_needs(uint32_t cls) {
    return cls == NT_FI_BASIC || cls == NT_FI_ALL || cls == 34u || cls == 35u ? 0x80u : 0u;
}

static uint32_t nt_set_needs(uint32_t cls) {
    return cls == NT_FI_BASIC || cls == NT_FI_LINK ? 0x100u
         : cls == NT_FI_RENAME || cls == NT_FI_DISPOSITION ? VIBEOS_DELETE
         : cls == NT_FI_ALLOCATION || cls == NT_FI_END_OF_FILE ? 0x2u : 0u;
}

/* Does this filesystem's number for a file stay the file's? FAT's is where
 * its entry sits, which a rename moves. */
static int nt_node_stable(const vibeos_file_t *f) {
    return vibeos_fs_ids_stay(f->mnt) && f->node != 0u;
}

/* The file `f` holds, and no other that has its name by the time it is used. */
static void nt_guard_of(const vibeos_file_t *f, vibeos_fs_guard_t *g) {
    *g = (vibeos_fs_guard_t){0};
    if (nt_node_stable(f)) {
        g->has_node = VIBEOS_FS_GUARD_IS;
        g->node = f->node;
        g->node_gen = f->node_gen;
    }
}

/* May the caller take the name of the file `f` holds away - delete it or move
 * it from its directory - as the credentials' shared rule says (sticky bit
 * included)? A status, and in `g` what was judged, for the change to be made
 * on that and nothing else (#195). The kernel's own walk: the path is a
 * description's, already the file's. */
static uint32_t nt_may_remove_path(const vibeos_file_t *f, const vibeos_cred_t *who, vibeos_fs_guard_t *g) {
    char path[VIBEOS_FILE_PATH];
    vibeos_path_t w;
    vibeos_fs_node_t dir;

    nt_guard_of(f, g);
    if (who->fsuid == 0u) {
        return VIBEOS_STATUS_SUCCESS;
    }
    (void)vibeos_file_path_copy(f, path);
    if (vibeos_path_walk("/", "/", path, VIBEOS_PATH_NOFOLLOW, &w) != 0 || !w.exists ||
        nt_parent_of(&w, &dir) != 0) {
        return VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    g->has_dir = 1;
    g->dir = dir.id;
    g->dir_gen = dir.gen;
    return vibeos_cred_may_remove(who, dir.mode, dir.uid, dir.gid, w.node.uid) == 0
               ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_ACCESS_DENIED;
}

/* FILE_RENAME_INFORMATION's move of the file `f` holds to the path `to`. Where
 * it goes is where the walk as the caller ended: the name was resolved a
 * second time, with no credentials and through no link, so what was judged and
 * what was replaced could be two files (#195). */
__attribute__((noinline)) static uint32_t nt_rename(vibeos_file_t *f, const char *to, int replace) {
    char root[VIBEOS_PATH_MAX], was[VIBEOS_FILE_PATH];
    vibeos_fs_guard_t from;
    vibeos_cred_t who;
    vibeos_path_t tw;
    vibeos_fs_node_t dir;
    uint32_t st, tries, same;
    int r = -VIBEOS_ESTALE;

    nt_cred(&who);
    nt_root(root, sizeof(root));
    for (tries = 0; tries < NT_WALK_TRIES && r == -VIBEOS_ESTALE; tries++) {
        if ((st = nt_may_remove_path(f, &who, &from)) != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
        /* A link at the new name is the name, and is what gets replaced. */
        if (vibeos_path_walk_as(root, root, to, VIBEOS_PATH_CREATE | VIBEOS_PATH_NOFOLLOW, &who, &tw) != 0) {
            return VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND;
        }
        /* Onto its own name: done, and not a name that is taken. */
        (void)vibeos_file_path_copy(f, was);
        for (same = 0; was[same] && was[same] == tw.path[same]; same++) {
        }
        if (tw.exists && was[same] == tw.path[same] && tw.node.id == f->node) {
            return VIBEOS_STATUS_SUCCESS;
        }
        if (who.fsuid != 0u && (nt_parent_of(&tw, &dir) != 0 ||
            vibeos_cred_may_add(&who, dir.mode, dir.uid, dir.gid) != 0 ||
             (tw.exists && vibeos_cred_may_remove(&who, dir.mode, dir.uid, dir.gid, tw.node.uid) != 0))) {
            return VIBEOS_STATUS_ACCESS_DENIED;
        }
        if (!f->mnt) {
            return VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND;
        }
        if (f->mnt != tw.mnt) {
            return VIBEOS_STATUS_NOT_SAME_DEVICE;
        }
        (void)vibeos_file_path_copy(f, was);
        if (!vibeos_paths_fit(was, tw.path)) {
            return VIBEOS_STATUS_NAME_TOO_LONG;
        }
        r = vibeos_fs_rename_at(f->mnt, was + f->tail, &from, tw.tail, &tw.guard,
                                replace ? 0u : VIBEOS_RENAME_NOREPLACE);
    }
    if (r == 0) {
        /* Not f->path: rewriting it in the middle, the descriptions after it
         * in the table were compared with the new name and left behind. */
        vibeos_paths_moved(was, tw.path);
        return VIBEOS_STATUS_SUCCESS;
    }
    return r == -VIBEOS_EEXIST ? VIBEOS_STATUS_OBJECT_NAME_COLLISION
         : r == -VIBEOS_ESTALE ? VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND
         : nt_status_of_open(r);
}

/* FILE_LINK_INFORMATION's second name for the file `f` holds, at the path
 * `to` (WO-070): never a directory's, never on another volume, and never over
 * a name that is there - replacing one is not done, and says so. The handle
 * had to be granted FILE_WRITE_ATTRIBUTES, which its owner or somebody who may
 * write the file is: nobody pins another user's file by a name of their own. */
__attribute__((noinline)) static uint32_t nt_link(vibeos_file_t *f, const char *to, int replace) {
    char root[VIBEOS_PATH_MAX], was[VIBEOS_FILE_PATH];
    vibeos_fs_guard_t from;
    vibeos_cred_t who;
    vibeos_path_t tw;
    vibeos_fs_node_t dir;
    uint32_t tries;
    int r = -VIBEOS_ESTALE;

    if (f->isdir) {
        return VIBEOS_STATUS_FILE_IS_A_DIRECTORY;
    }
    if (!f->mnt) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    nt_cred(&who);
    nt_root(root, sizeof(root));
    nt_guard_of(f, &from);
    for (tries = 0; tries < NT_WALK_TRIES && r == -VIBEOS_ESTALE; tries++) {
        if (vibeos_path_walk_as(root, root, to, VIBEOS_PATH_CREATE | VIBEOS_PATH_NOFOLLOW, &who, &tw) != 0) {
            return VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND;
        }
        if (tw.exists) {
            return replace ? VIBEOS_STATUS_NOT_SUPPORTED : VIBEOS_STATUS_OBJECT_NAME_COLLISION;
        }
        if (nt_parent_of(&tw, &dir) != 0 || vibeos_cred_may_add(&who, dir.mode, dir.uid, dir.gid) != 0) {
            return VIBEOS_STATUS_ACCESS_DENIED;
        }
        if (f->mnt != tw.mnt) {
            return VIBEOS_STATUS_NOT_SAME_DEVICE;
        }
        (void)vibeos_file_path_copy(f, was);
        r = vibeos_fs_link_at(f->mnt, was + f->tail, &from, tw.tail, &tw.guard);
    }
    return r == 0 ? VIBEOS_STATUS_SUCCESS
         : r == -VIBEOS_EEXIST ? VIBEOS_STATUS_OBJECT_NAME_COLLISION
         : r == -VIBEOS_ESTALE ? VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND
         : nt_status_of_open(r);
}

/* The terminal a description is, or null: the console, or either end of a
 * pseudo-terminal - the ones Linux's terminal ioctls answer for. */
static vibeos_term_t *nt_term_of(const vibeos_file_t *f) {
    /* The file layer's answer, which knows revocation: this one returned the
     * live console for a description the last session's end had revoked, so
     * a program left behind read the next Password:'s length and could turn
     * its echo on (M-164). */
    return vibeos_file_term(f);
}

static uint32_t nt_console_query(vibeos_file_t *f, uint8_t *b) {
    vibeos_term_t *t = nt_term_of(f);
    /* Zeroed: clang's analyzer cannot see that the terminal fills both, and
     * an unfilled field would reach the program as kernel stack. Written
     * field by field, as every other class here is: a byte copy of the
     * struct read its bytes through a cast the analyzer took for garbage. */
    vibeos_nt_console_info_t ci = {0};
    vibeos_tty_modes_t m = {0};
    vibeos_tty_size_t sz = {0};

    if (!t) {
        return VIBEOS_STATUS_INVALID_HANDLE;
    }
    vibeos_term_get(t, &m);
    vibeos_term_get_size(t, &sz);
    ci.mode = ((m.lflag & VIBEOS_TTY_ISIG) ? VIBEOS_NT_CONSOLE_PROCESSED_INPUT : 0u) |
              ((m.lflag & VIBEOS_TTY_ICANON) ? VIBEOS_NT_CONSOLE_LINE_INPUT : 0u) |
              ((m.lflag & VIBEOS_TTY_ECHO) ? VIBEOS_NT_CONSOLE_ECHO_INPUT : 0u);
    ci.pending = vibeos_term_pending(t);
    ci.rows = sz.rows;
    ci.cols = sz.cols;
    put32(b, 0u, ci.mode);
    put32(b, 4u, ci.pending);
    put32(b, 8u, (uint32_t)ci.rows | ((uint32_t)ci.cols << 16));
    put32(b, 12u, vibeos_term_cursor(t));   /* column, then row, as declared */
    return VIBEOS_STATUS_SUCCESS;
}

/* The three bits into the terminal's modes; the rest of them as they were.
 * Out of line mode a read returns as soon as one byte is there (MIN 1), which
 * is what ReadConsoleInput needs. Echo of an erase follows echo itself. */
static uint32_t nt_console_set(vibeos_file_t *f, uint32_t mode) {
    vibeos_term_t *t = nt_term_of(f);
    vibeos_tty_modes_t m;
    const uint32_t ours = VIBEOS_TTY_ISIG | VIBEOS_TTY_ICANON | VIBEOS_TTY_ECHO | VIBEOS_TTY_ECHOE;

    if (!t) {
        return VIBEOS_STATUS_INVALID_HANDLE;
    }
    /* A background job does not change the terminal, as TCSETS asks on the
     * Linux side (S1 step 2): the job is stopped, or refused (M-164). */
    if (vibeos_term_job_check(t, VIBEOS_SIGTTOU) != 0) {
        return VIBEOS_STATUS_ACCESS_DENIED;
    }
    vibeos_term_get(t, &m);
    m.lflag &= ~ours;
    m.lflag |= ((mode & VIBEOS_NT_CONSOLE_PROCESSED_INPUT) ? VIBEOS_TTY_ISIG : 0u) |
               ((mode & VIBEOS_NT_CONSOLE_LINE_INPUT) ? VIBEOS_TTY_ICANON : 0u) |
               ((mode & VIBEOS_NT_CONSOLE_ECHO_INPUT) ? VIBEOS_TTY_ECHO | VIBEOS_TTY_ECHOE : 0u);
    if (!(mode & VIBEOS_NT_CONSOLE_LINE_INPUT)) {
        m.cc[VIBEOS_TTY_VMIN] = 1u;
        m.cc[VIBEOS_TTY_VTIME] = 0u;
    }
    vibeos_term_set(t, &m, 0);
    return VIBEOS_STATUS_SUCCESS;
}

/* NtQueryInformationFile(File, IoStatusBlock, Information, Length, Class). */
static long nt_query_information_file(uint64_t file, uint64_t iosb_u, uint64_t out, uint64_t len,
                                      uint64_t cls) {
    uint8_t b[512];
    uint32_t need, done, st = VIBEOS_STATUS_SUCCESS, i, granted = 0;
    vibeos_file_stat_t s;
    vibeos_nt_iosb_t iosb;
    vibeos_file_t *f;

    switch ((uint32_t)cls) {
        case NT_FI_BASIC: need = 40u; break;
        case NT_FI_ACCESS: need = 4u; break;
        case NT_FI_STANDARD: need = 24u; break;
        case NT_FI_INTERNAL: case NT_FI_POSITION: case NT_FI_ATTRIBUTE_TAG: need = 8u; break;
        case NT_FI_NAME: need = 4u; break;
        case NT_FI_NETWORK_OPEN: need = 56u; break;
        case NT_FI_ALL: need = 100u; break;
        case VIBEOS_NT_FILE_PIPE: need = 8u; break;
        case VIBEOS_NT_FILE_PIPE_LOCAL: need = 40u; break;
        case VIBEOS_NT_FILE_MAILSLOT_QUERY: need = (uint32_t)sizeof(vibeos_nt_mailslot_info_t); break;
        case VIBEOS_NT_FILE_NOTIFY: need = 4u; break;
        case VIBEOS_NT_FILE_VIBEOS_CONSOLE: need = (uint32_t)sizeof(vibeos_nt_console_info_t); break;
        default: return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if (len < need) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    f = nt_file_get(file, nt_query_needs((uint32_t)cls), &granted);
    if (!f) {
        return NT_STATUS(nt_file_refusal(file, nt_query_needs((uint32_t)cls)));
    }
    if (f->ops->nt_type) {
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH);   /* an event, or another thing that is no file */
    }
    for (i = 0; i < sizeof(b); i++) {
        b[i] = 0;
    }
    vibeos_file_stat_clear(&s);
    /* A class built from the file's metadata is not answered with zeros
     * when the filesystem could not read it (#275): the caller could not
     * tell a failed read from an empty file. The name and the position are
     * not metadata, and are answered either way. */
    if (f->ops->stat && (uint32_t)cls != NT_FI_NAME && (uint32_t)cls != NT_FI_POSITION) {
        int sr = f->ops->stat(f, &s);

        if (sr < 0) {
            vibeos_file_put(f);
            return NT_STATUS(nt_status_of_errno(sr));
        }
    }
    done = need;
    switch ((uint32_t)cls) {
        case NT_FI_BASIC:
            nt_basic(b, 0, &s, nt_dos_of(f));
            break;
        case NT_FI_STANDARD:
            nt_standard(b, 0, &s, f);
            break;
        case NT_FI_ACCESS:
            put32(b, 0, granted);
            break;
        case NT_FI_INTERNAL:
            put64(b, 0, s.ino);
            break;
        case NT_FI_POSITION:
            /* Under the description's position lock, which every writer of
             * the position takes: shared by duplicated handles (#274). */
            vibeos_file_pos_take(f);
            put64(b, 0, f->pos);
            vibeos_file_pos_give(f);
            break;
        case NT_FI_ATTRIBUTE_TAG:
            put32(b, 0, nt_attrs_of(&s, nt_dos_of(f)));
            break;
        case VIBEOS_NT_FILE_NOTIFY:
            put32(b, 0, __atomic_load_n(&f->nt_notify, __ATOMIC_ACQUIRE));
            break;
        case VIBEOS_NT_FILE_VIBEOS_CONSOLE:
            st = nt_console_query(f, b);
            if (st != VIBEOS_STATUS_SUCCESS) {
                vibeos_file_put(f);
                return NT_STATUS(st);
            }
            break;
        case VIBEOS_NT_FILE_MAILSLOT_QUERY: {
            vibeos_nt_mailslot_info_t m = { 0 };

            st = nt_slot_query(f, &m);
            if (st != VIBEOS_STATUS_SUCCESS) {
                vibeos_file_put(f);
                return NT_STATUS(st);
            }
            put32(b, 0, m.max);
            put32(b, 4u, m.quota);
            put32(b, 8u, m.next);
            put32(b, 12u, m.messages);
            put64(b, 16u, (uint64_t)m.wait);
            break;
        }
        case VIBEOS_NT_FILE_PIPE: case VIBEOS_NT_FILE_PIPE_LOCAL:
            st = !nt_pipe_is(f) ? VIBEOS_STATUS_INVALID_PARAMETER
               : nt_pipe_query(f, (uint32_t)cls, b) == 0u ? VIBEOS_STATUS_PIPE_DISCONNECTED : VIBEOS_STATUS_SUCCESS;
            if (st != VIBEOS_STATUS_SUCCESS) {
                vibeos_file_put(f);
                return NT_STATUS(st);
            }
            break;
        case NT_FI_NETWORK_OPEN:
            nt_basic(b, 0, &s, 0u);   /* the four times, then sizes, then attributes */
            put64(b, 32u, (s.size + 4095u) & ~4095ull);
            put64(b, 40u, s.size);
            put32(b, 48u, nt_attrs_of(&s, nt_dos_of(f)));
            break;
        default: {
            /* NAME alone, or ALL: basic 0, standard 40, internal 64, EA 72,
             * access 76, position 80, mode 88, alignment 92, name 96. */
            uint32_t at = (uint32_t)cls == NT_FI_NAME ? 0u : 96u;
            uint32_t cap = len < sizeof(b) ? (uint32_t)len : (uint32_t)sizeof(b);
            uint32_t whole;

            if ((uint32_t)cls == NT_FI_ALL) {
                nt_basic(b, 0, &s, nt_dos_of(f));
                nt_standard(b, 40u, &s, f);
                put64(b, 64u, s.ino);
                vibeos_file_pos_take(f);
                put64(b, 80u, f->pos);
                vibeos_file_pos_give(f);
            }
            whole = at + nt_name_info(b, at, cap, f);
            done = whole <= cap ? whole : cap;
            if (whole > cap) {
                st = VIBEOS_STATUS_BUFFER_OVERFLOW;   /* what fitted was written */
            }
            break;
        }
    }
    vibeos_file_put(f);
    if (nt_copy_out(out, b, done) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    iosb.status = st;
    iosb.information = done;
    if (nt_copy_out(iosb_u, &iosb, sizeof(iosb)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(st);
}

/* Two of what NtSetInformationFile sets, out of it and not inlined, as whatever
 * else here holds a path is not: all of them on one frame came to seven
 * kilobytes (M-262). */
__attribute__((noinline)) static uint32_t nt_set_basic(vibeos_file_t *f, const uint8_t *b) {
    /* Times that are neither 0 (unchanged) nor -1 (do not update),
     * as the access and write times setattr keeps; and of the
     * attributes, unless they are 0 (unchanged), the read-only one,
     * which is nobody's permission to write (WO-068). It was read
     * and dropped, and the call said it had been set. */
    vibeos_fsmount_t *m = 0;
    const char *tail = 0;
    vibeos_fs_attr_t a;
    uint64_t at = get64(b, 8), wt = get64(b, 16);
    uint32_t attrs = (uint32_t)get64(b, 32);
    uint32_t st = VIBEOS_STATUS_SUCCESS;
    vibeos_file_stat_t is;
    char now[VIBEOS_FILE_PATH];

    (void)vibeos_file_path_copy(f, now);

    a.valid = 0;
    a.atime_ns = a.mtime_ns = 0;
    if (filetime_ns(at, VIBEOS_ATTR_ATIME, &a.atime_ns, &a.valid) != 0 ||
        filetime_ns(wt, VIBEOS_ATTR_MTIME, &a.mtime_ns, &a.valid) != 0) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (attrs != 0u && !f->isdir && f->ops->stat && f->ops->stat(f, &is) == 0 &&
        nt_kept_readonly(is.mode, 0) != ((attrs & NT_ATTR_READONLY) != 0u)) {
        vibeos_cred_t who;

        /* The mode is the owner's to change, whoever may write. */
        nt_cred(&who);
        if (vibeos_cred_may_own(&who, is.uid) != 0) {
            return VIBEOS_STATUS_ACCESS_DENIED;
        }
        a.valid |= VIBEOS_ATTR_MODE;
        a.mode = ((attrs & NT_ATTR_READONLY) ? is.mode & ~0222u : is.mode | 0200u) & 07777u;
    }
    if (attrs != 0u && f->node != 0u) {
        vibeos_fs_node_t held = nt_node_held(f);

        /* FILE_WRITE_ATTRIBUTES was judged when the handle was made. */
        if ((st = nt_dos_set(f->mnt, &held, attrs)) != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
    }
    if (a.valid != 0u && nt_node_stable(f)) {
        /* The file the handle was granted the right on (#195). */
        vibeos_fs_node_t held = nt_node_held(f);

        st = vibeos_fs_setattr_node(f->mnt, &held, now[f->tail] ? now + f->tail : "/", &a) == 0
                 ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_ACCESS_DENIED;
    } else if (a.valid != 0u && (vibeos_fs_resolve(now, &m, &tail) != 0 ||
                                 vibeos_fs_setattr(m, *tail ? tail : "/", &a) != 0)) {
        st = VIBEOS_STATUS_ACCESS_DENIED;
    } else if (a.valid == 0u && attrs != 0u && f->mnt) {
        /* Set to what they were: nothing to write, and told all the
         * same (kernel32:change), as chmod to the same mode is. */
        vibeos_fs_notify(f->mnt, now[f->tail] ? now + f->tail : "/", f->node, VIBEOS_FSN_ATTRIB, 0, f->isdir);
    }
    return st;
}

__attribute__((noinline)) static uint32_t nt_set_name(vibeos_file_t *f, const uint8_t *b, uint32_t len, uint32_t cls) {
    /* FILE_RENAME_INFORMATION, and FILE_LINK_INFORMATION, which is
     * laid out alike: replace if exists at 0, root directory
     * at 8 (refused unless 0), name length at 16, name at 20 - an NT
     * path, onto the VFS as NtCreateFile's is. */
    nt_name_t name;
    uint32_t nl = (uint32_t)b[16] | (uint32_t)b[17] << 8 | (uint32_t)b[18] << 16 |
                  (uint32_t)b[19] << 24, i, st;
    char to[VIBEOS_FILE_PATH];

    if (get64(b, 8) != 0u || nl == 0u || (nl & 1u) || 20u + nl > len ||
        nl / 2u > sizeof(name.chars) / sizeof(name.chars[0])) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    name.len = nl / 2u;
    name.insensitive = 1;   /* a Win32 rename is asked without case */
    for (i = 0; i < name.len; i++) {
        name.chars[i] = (uint16_t)(b[20u + 2u * i] | (uint16_t)b[21u + 2u * i] << 8);
    }
    st = nt_vfs_path(&name, to, sizeof(to));
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = cls == NT_FI_LINK ? nt_link(f, to, b[0] != 0u) : nt_rename(f, to, b[0] != 0u);
    }
    return st;
}

/* NtSetInformationFile(File, IoStatusBlock, Information, Length, Class). */
static long nt_set_information_file(uint64_t file, uint64_t iosb_u, uint64_t in, uint64_t len,
                                    uint64_t cls) {
    uint8_t b[8u + 8u + 4u + 2u * VIBEOS_FILE_PATH];
    uint32_t need, st = VIBEOS_STATUS_SUCCESS;
    vibeos_nt_iosb_t iosb;
    vibeos_file_t *f;

    switch ((uint32_t)cls) {
        case NT_FI_BASIC: need = 40u; break;
        case NT_FI_POSITION: case NT_FI_END_OF_FILE: case NT_FI_ALLOCATION: need = 8u; break;
        case NT_FI_DISPOSITION: need = 1u; break;
        case NT_FI_RENAME: case NT_FI_LINK: need = 20u; break;
        case VIBEOS_NT_FILE_VIBEOS_CONSOLE: need = 4u; break;
        case VIBEOS_NT_FILE_PIPE: case VIBEOS_NT_FILE_MAILSLOT_SET: need = 8u; break;
        case VIBEOS_NT_FILE_COMPLETION: need = 16u; break;
        case VIBEOS_NT_FILE_NOTIFY: need = 4u; break;
        default: return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if (len < need) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    if (len > sizeof(b)) {
        len = sizeof(b);
    }
    if (nt_copy_in(b, in, (uint32_t)len) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    f = nt_file_get(file, nt_set_needs((uint32_t)cls), 0);
    if (!f) {
        return NT_STATUS(nt_file_refusal(file, nt_set_needs((uint32_t)cls)));
    }
    switch ((uint32_t)cls) {
        case VIBEOS_NT_FILE_VIBEOS_CONSOLE:
            st = nt_console_set(f, (uint32_t)get64(b, 0) & 0xFFFFFFFFu);
            break;
        case VIBEOS_NT_FILE_PIPE:
            st = nt_pipe_set(f, (uint32_t)get64(b, 0), (uint32_t)(get64(b, 0) >> 32));
            break;
        case VIBEOS_NT_FILE_MAILSLOT_SET:
            st = nt_slot_set(f, (int64_t)get64(b, 0));
            break;
        case VIBEOS_NT_FILE_COMPLETION:
            st = nt_port_join(f, get64(b, 0), get64(b, 8));
            break;
        case VIBEOS_NT_FILE_NOTIFY:
            if (f->nt_async) {   /* a mode once taken is not given up */
                (void)__atomic_fetch_or(&f->nt_notify, (uint8_t)(b[0] & 7u), __ATOMIC_ACQ_REL);
            } else {
                st = VIBEOS_STATUS_INVALID_PARAMETER;
            }
            break;
        case NT_FI_POSITION:
            if (get64(b, 0) >= 0x8000000000000000ull) {
                st = VIBEOS_STATUS_INVALID_PARAMETER;   /* a LARGE_INTEGER, signed */
                break;
            }
            vibeos_file_pos_take(f);
            f->pos = get64(b, 0);
            vibeos_file_pos_give(f);
            break;
        case NT_FI_END_OF_FILE:
            st = get64(b, 0) >= 0x8000000000000000ull ? VIBEOS_STATUS_INVALID_PARAMETER
               : !f->ops->truncate ? VIBEOS_STATUS_INVALID_PARAMETER
               : f->ops->truncate(f, get64(b, 0)) == 0 ? VIBEOS_STATUS_SUCCESS
               : VIBEOS_STATUS_ACCESS_DENIED;
            break;
        case NT_FI_ALLOCATION:
            break;   /* a reservation hint: space is not reserved (#17) */
        case NT_FI_DISPOSITION: {
            /* The name goes with the last handle - and the release unlinks
             * with the kernel's authority, so the caller's is asked now. */
            vibeos_cred_t who;
            vibeos_fs_guard_t g;   /* the release looks for its own file again */
            vibeos_file_stat_t now;

            nt_cred(&who);
            if (b[0] && f->ops->stat && f->ops->stat(f, &now) == 0 && nt_kept_readonly(now.mode, f->isdir)) {
                st = VIBEOS_STATUS_CANNOT_DELETE;
                break;
            }
            if (b[0] && (st = nt_may_remove_path(f, &who, &g)) != VIBEOS_STATUS_SUCCESS) {
                break;
            }
            f->unlink_on_release = b[0] ? 1 : 0;
            break;
        }
        case NT_FI_BASIC:
            st = nt_set_basic(f, b);
            break;
        default:
            st = nt_set_name(f, b, (uint32_t)len, (uint32_t)cls);
            break;
    }
    vibeos_file_put(f);
    iosb.status = st;
    iosb.information = 0;
    if (nt_copy_out(iosb_u, &iosb, sizeof(iosb)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(st);
}

/* ---- the small services (W4 step 4) ------------------------------------------------- */

/* The name an object-attributes block names, walked as the caller: 0 and the
 * walk, or the status. */
static uint32_t nt_walk_attributes(uint64_t oa, vibeos_path_t *w) {
    nt_name_t name;
    uint32_t attributes = 0, st;
    char path[VIBEOS_FILE_PATH], root[VIBEOS_PATH_MAX];
    vibeos_cred_t who;
    int rc;

    st = nt_read_attributes(oa, &name, &attributes);
    if (st == VIBEOS_STATUS_SUCCESS && name.len == 0u) {
        st = VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = nt_vfs_path(&name, path, sizeof(path));
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    nt_cred(&who);
    nt_root(root, sizeof(root));
    /* As a creation walks, which tells a missing name from a missing directory. */
    rc = vibeos_path_walk_as(root, root, path, vibeos_open_walk_flags(VIBEOS_O_CREAT), &who, w);
    return rc != 0 ? nt_status_of_walk(rc)
         : w->exists ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
}

/* NtQueryAttributesFile(ObjectAttributes, FILE_BASIC_INFORMATION) and
 * NtQueryFullAttributesFile(ObjectAttributes, FILE_NETWORK_OPEN_INFORMATION):
 * what a handle would say, without opening one. */
static long nt_query_attributes(uint64_t oa, uint64_t out, int full) {
    vibeos_path_t w;
    vibeos_file_stat_t s;
    uint8_t b[56];
    uint32_t i, dos, st = nt_walk_attributes(oa, &w);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    for (i = 0; i < sizeof(b); i++) {
        b[i] = 0;
    }
    vibeos_file_stat_from_node(&s, &w.node);
    dos = nt_dos_attrs(w.mnt, &w.node);
    nt_basic(b, 0, &s, dos);
    if (full) {
        put64(b, 32u, (s.size + 4095u) & ~4095ull);
        put64(b, 40u, s.size);
        put32(b, 48u, nt_attrs_of(&s, dos));
    }
    if (nt_copy_out(out, b, full ? 56u : 40u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtDeleteFile(ObjectAttributes): the name goes now - a file unlinked, an
 * empty directory removed. */
static long nt_delete_file(uint64_t oa) {
    vibeos_path_t w;
    vibeos_cred_t who;
    vibeos_fs_node_t dir;
    uint32_t st, tries;
    int r = -VIBEOS_ESTALE;

    nt_cred(&who);
    for (tries = 0; tries < NT_WALK_TRIES && r == -VIBEOS_ESTALE; tries++) {
        if ((st = nt_walk_attributes(oa, &w)) != VIBEOS_STATUS_SUCCESS) {
            return NT_STATUS(st);
        }
        if (nt_kept_readonly(w.node.mode, w.node.is_dir)) {
            return NT_STATUS(VIBEOS_STATUS_CANNOT_DELETE);
        }
        if (nt_parent_of(&w, &dir) != 0 ||
            vibeos_cred_may_remove(&who, dir.mode, dir.uid, dir.gid, w.node.uid) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);   /* the sticky bit too: /tmp */
        }
        r = w.node.is_dir ? vibeos_fs_rmdir_at(w.mnt, w.tail, &w.guard) : vibeos_fs_unlink_at(w.mnt, w.tail, &w.guard);
    }
    if (r == -VIBEOS_ENOTEMPTY) {
        return NT_STATUS(VIBEOS_STATUS_DIRECTORY_NOT_EMPTY);
    }
    return NT_STATUS(r == 0 ? VIBEOS_STATUS_SUCCESS
                     : r == -VIBEOS_EBUSY || r == -VIBEOS_EPERM ? VIBEOS_STATUS_CANNOT_DELETE
                     : r == -VIBEOS_ESTALE ? VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND
                     : nt_status_of_open(r));
}

/* A status block saying `st` and `n`; the status, or an access violation. */
static long nt_iosb_done(uint64_t iosb_u, uint32_t st, uint64_t n) {
    vibeos_nt_iosb_t iosb;

    iosb.status = st;
    iosb.information = n;
    if (nt_copy_out(iosb_u, &iosb, sizeof(iosb)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(st);
}

/* NtFlushBuffersFile(File, IoStatusBlock): the description's sync. */
static long nt_flush_buffers_file(uint64_t file, uint64_t iosb_u) {
    vibeos_file_t *f = nt_file_get(file, 0x2u, 0);
    int r;

    if (!f) {
        return NT_STATUS(nt_file_refusal(file, 0x2u));
    }
    r = f->ops->sync ? f->ops->sync(f) : 0;
    vibeos_file_put(f);
    return nt_iosb_done(iosb_u, r == 0 ? VIBEOS_STATUS_SUCCESS : nt_status_of_errno(r), 0);
}

/* The cancels. What there may be is a watched directory's, or a pipe's. */
static long nt_cancel_io_file(uint64_t file, uint64_t iosb_u) {
    vibeos_file_t *f = nt_file_get(file, 0u, 0);

    if (!f) {
        return NT_STATUS(nt_file_refusal(file, 0u));
    }
    (void)(nt_pipe_is(f) ? nt_pipe_cancel(f, 0, 0) : nt_change_cancel(f, 0, 0));
    vibeos_file_put(f);
    return nt_iosb_done(iosb_u, VIBEOS_STATUS_SUCCESS, 0);
}

static long nt_cancel_io_file_ex(uint64_t file, uint64_t which, uint64_t iosb_u) {
    vibeos_file_t *f = nt_file_get(file, 0u, 0);
    uint32_t n;

    if (!f) {
        return NT_STATUS(nt_file_refusal(file, 0u));
    }
    n = nt_pipe_is(f) ? nt_pipe_cancel(f, which, 1) : nt_change_cancel(f, which, 1);
    vibeos_file_put(f);
    return nt_iosb_done(iosb_u, n != 0u ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_NOT_FOUND, 0);
}

/* NtQueryVolumeInformationFile(File, IoStatusBlock, Information, Length,
 * Class): Volume (1), Size (3), Device (4), Attribute (5), FullSize (7). */
static long nt_query_volume_information_file(uint64_t file, uint64_t iosb_u, uint64_t out,
                                             uint64_t len, uint64_t cls) {
    uint8_t b[64];
    uint32_t need, done, i, st = VIBEOS_STATUS_SUCCESS;
    vibeos_fsmount_t *m = 0;
    const char *tail = 0, *type;
    char path[VIBEOS_FILE_PATH];
    vibeos_fs_statfs_t sf;
    vibeos_file_t *f;

    switch ((uint32_t)cls) {
        case 1: need = 18u; break;
        case 3: need = 24u; break;
        case 4: need = 8u; break;
        case 5: need = 12u; break;
        case 7: need = 32u; break;
        default: return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if (len < need) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    f = nt_file_get(file, 0u, 0);
    if (!f) {
        return NT_STATUS(nt_file_refusal(file, 0u));
    }
    for (i = 0; i < sizeof(b); i++) {
        b[i] = 0;
    }
    sf.block_size = 512u;
    sf.blocks = sf.blocks_free = 0;
    type = "VibeFS";
    (void)vibeos_file_path_copy(f, path);
    if (path[0] == '/' && vibeos_fs_resolve(path, &m, &tail) == 0 && m) {
        (void)vibeos_fs_statfs(m, &sf);
        type = (m->type && m->type[0] == 'f') ? "FAT" : "NTFS";
    }
    if (sf.block_size == 0u) {
        sf.block_size = 512u;
    }
    vibeos_file_put(f);
    done = need;
    switch ((uint32_t)cls) {
        case 1:
            break;   /* no creation time, serial 0, no label */
        case 3:
            put64(b, 0, sf.blocks);
            put64(b, 8, sf.blocks_free);
            put32(b, 16, 1u);
            put32(b, 20, sf.block_size);
            break;
        case 7:
            put64(b, 0, sf.blocks);
            put64(b, 8, sf.blocks_free);
            put64(b, 16, sf.blocks_free);
            put32(b, 24, 1u);
            put32(b, 28, sf.block_size);
            break;
        case 4: {
            /* FILE_FS_DEVICE_INFORMATION's type, by what the file is: GetFileType
             * is this answer, and a terminal reported as a disk is a program
             * that finds no console - FinalCommander's Windows build could not
             * open CONIN$ for that (S7 step 3). A character device is the
             * console, a pipe or a socket a named pipe, the rest a disk. */
            vibeos_file_stat_t ks;
            uint32_t kind;

            vibeos_file_stat_clear(&ks);
            if (f->ops->stat) {
                (void)f->ops->stat(f, &ks);
            }
            kind = ks.mode & VIBEOS_S_IFMT;
            put32(b, 0, kind == VIBEOS_S_IFCHR ? 0x50u /* FILE_DEVICE_CONSOLE */
                        : kind == VIBEOS_S_IFIFO || kind == VIBEOS_S_IFSOCK ? 0x11u /* NAMED_PIPE */
                        : 7u /* FILE_DEVICE_DISK */);
            break;
        }
        default: {
            /* Case-preserved names, Unicode on disk; the name in UTF-16. */
            uint32_t n = 0, cap = len < sizeof(b) ? (uint32_t)len : (uint32_t)sizeof(b);

            put32(b, 0, 0x2u | 0x4u);
            put32(b, 4, 255u);
            while (type[n]) {
                n++;
            }
            put32(b, 8, 2u * n);
            for (i = 0; i < n && 12u + 2u * i + 2u <= cap; i++) {
                b[12u + 2u * i] = (uint8_t)type[i];
            }
            done = 12u + 2u * n;
            if (done > cap) {
                done = cap;
                st = VIBEOS_STATUS_BUFFER_OVERFLOW;
            }
            break;
        }
    }
    if (nt_copy_out(out, b, done) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return nt_iosb_done(iosb_u, st, done);
}

/* ---- directories (W4 step 5) ---------------------------------------------------------- */

/* A mask, both in UTF-16, without case, as Windows matches names. '*' is any
 * run and '?' any one; the three others are DOS's, which kernel32 writes for
 * what a program meant by its: '<' a run that ends at the last dot, '>' any
 * one or none before a dot or at the end, '"' a dot or the end. "*.*" is no
 * exception here: it wants a dot, and kernel32 asks for "*".
 *
 * Without recursion: a star remembers where it was and how far into the name
 * it has reached, and a mismatch goes back there one character further. That
 * is linear in the mask times the name. The recursive version tried every
 * split at every star - exponential in the stars, and a 63-character mask of
 * them against a 255-character name held a core inside the kernel (v7
 * review). */
static int nt_mask_match(const uint16_t *m, const uint16_t *n) {
    const uint16_t *star = 0, *resume = 0, *dot = 0, *p;

    for (p = n; *p; p++) {
        if (*p == '.') {
            dot = p;
        }
    }
    dot = dot ? dot + 1 : p;   /* as far as a '<' reaches */
    while (*n) {
        if (*m == '*' || *m == '<') {
            star = m++;
            resume = n;
        } else if (*m == '>' && *n == '.') {
            m++;
        } else if (*m != 0 && (*m == '?' || *m == '>' || (*m == '"' && *n == '.') ||
                               vibeos_nt_upcase(*m) == vibeos_nt_upcase(*n))) {
            m++;
            n++;
        } else if (star && (*star == '*' || resume < dot)) {
            m = star + 1;
            n = ++resume;
        } else {
            return 0;
        }
    }
    while (*m == '*' || *m == '<' || *m == '>' || *m == '"') {
        m++;
    }
    return *m == 0;
}

/* Where each class puts the name, and how much is before it: Directory (1)
 * 64, FullDirectory (2) 68, BothDirectory (3) 94, Names (12) 12,
 * IdBothDirectory (37) 104, IdFullDirectory (38) 80. 0: not a class here. */
static uint32_t nt_dir_name_at(uint32_t cls) {
    switch (cls) {
        case 1: return 64u;
        case 2: return 68u;
        case 3: return 94u;
        case 12: return 12u;
        case 37: return 104u;
        case 38: return 80u;
        default: return 0u;
    }
}

/* The least a buffer may be: an entry with one character, aligned. Three
 * classes are asked of a directory and answered by none: their size is judged
 * first all the same. 0: not a class here. */
static uint32_t nt_dir_least(uint32_t cls) {
    const uint32_t at = nt_dir_name_at(cls);

    switch (cls) {
        case 29: return 72u;   /* ObjectId */
        case 32: return 56u;   /* Quota */
        case 33: return 16u;   /* ReparsePoint */
        default: return at != 0u ? (at + 2u + 7u) & ~7u : 0u;
    }
}

/* NtQueryDirectoryFile(File, Event, ApcRoutine, ApcContext, IoStatusBlock,
 * FileInformation, Length, FileInformationClass, ReturnSingleEntry, FileName,
 * RestartScan): the entries after the handle's place that match its mask, as
 * many as fit, each 8-aligned and chained by NextEntryOffset. The mask is
 * taken from FileName on the first call or a restart, and kept: a restart
 * without one keeps it too. Nothing at all on a handle's first call is
 * NO_SUCH_FILE, which leaves the status block alone; nothing after that
 * NO_MORE_FILES.
 *
 * The mask and the name it is held against are in a page of the description's:
 * the mask was cut at 63 characters, and a search for a longer name found
 * nothing. */
#define NT_DIR_PAGE 4096u   /* what does not fit comes with the next call */
#define NT_MASK_UNITS 255u
#define NT_DIR_NAME   1024u /* where in the page the name goes, in bytes */
static long nt_query_directory_into(uint8_t *b, uint64_t file, uint64_t event, uint64_t apc, uint64_t iosb_u,
                                    uint64_t out, uint64_t len, uint64_t cls, uint64_t single,
                                    uint64_t mask_u, uint64_t restart) {
    uint32_t name_at = nt_dir_name_at((uint32_t)cls), used = 0, last = 0, st, cap, entries = 0, k0;
    vibeos_file_t *f;
    int first, asked0, short_of = 0;
    uint64_t pos0;
    char root[VIBEOS_PATH_MAX];
    vibeos_cred_t who;
    void *mask0;

    if (apc != 0u) {
        return NT_STATUS(VIBEOS_STATUS_NOT_IMPLEMENTED);   /* W5's */
    }
    if (nt_dir_least((uint32_t)cls) != 0u && len < nt_dir_least((uint32_t)cls)) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    if (name_at == 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    f = nt_file_get(file, 0x1u, 0);
    if (!f) {
        return NT_STATUS(nt_file_refusal(file, 0x1u));
    }
    if (!f->ops->readdir) {
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);   /* not a directory */
    }
    if (event != 0u && (st = nt_io_event(event, 0)) != VIBEOS_STATUS_SUCCESS) {
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    vibeos_file_pos_take(f);
    /* Where the stream stood, for a result the caller never received. */
    pos0 = f->nt_scan;
    asked0 = f->nt_scanned;
    mask0 = f->gen_text;
    first = restart || !asked0;
    if (first && mask_u != 0u) {
        /* UNICODE_STRING: Length (bytes) at 0, Buffer at 8. Read whole into
         * a buffer of its own before anything is changed: a mask whose
         * string or buffer could not be read was taken as no mask - every
         * name - and the cursor had already been reset (issue #162). */
        uint8_t us[16];
        uint16_t *chars = 0;
        uint32_t n = 0;

        /* Written above only when there is an event: without one the test
         * below read whatever the stack held (M-286). */
        st = VIBEOS_STATUS_SUCCESS;
        if (nt_copy_in(us, mask_u, sizeof(us)) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        } else {
            n = ((uint32_t)us[0] | (uint32_t)us[1] << 8) / 2u;
            if (n > NT_MASK_UNITS) {
                st = VIBEOS_STATUS_OBJECT_NAME_INVALID;   /* longer than a name can be */
            } else if (n != 0u && !(chars = (uint16_t *)ks_page_alloc())) {
                st = VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
            } else if (n != 0u && nt_copy_in(chars, get64(us, 8), 2u * n) != 0) {
                st = VIBEOS_STATUS_ACCESS_VIOLATION;
            }
        }
        if (st != VIBEOS_STATUS_SUCCESS) {
            if (chars) {
                ks_page_free(chars, "directory mask");
            }
            vibeos_file_pos_give(f);
            vibeos_file_put(f);
            return NT_STATUS(st);
        }
        if (chars) {
            chars[n] = 0;
        }
        f->gen_text = chars;
    }
    f->nt_scanned = 1;
    if (restart) {
        f->nt_scan = 0;
    }
    cap = len < NT_DIR_PAGE ? (uint32_t)len : NT_DIR_PAGE;
    nt_cred(&who);
    nt_root(root, sizeof(root));
    /* All of it, once: the gaps that align each entry to eight bytes are
     * copied out with the entries, and were the kernel's stack (v7 review). */
    for (k0 = 0; k0 < cap; k0++) {
        b[k0] = 0;
    }
    for (;;) {
        vibeos_dirent_t de;
        vibeos_file_stat_t s;
        uint32_t nl = 0, dos = 0, rec, at;
        int got = f->ops->readdir(f, f->nt_scan, &de);

        if (got == VIBEOS_READDIR_END) {
            break;
        }
        if (got != VIBEOS_READDIR_SKIP && f->gen_text) {
            uint8_t *name = (uint8_t *)f->gen_text + NT_DIR_NAME;
            uint32_t units = nt_utf16_put(de.name, name, 0u, NT_DIR_PAGE - NT_DIR_NAME - 2u);

            name[2u * units] = name[2u * units + 1u] = 0;
            got = nt_mask_match((const uint16_t *)f->gen_text, (const uint16_t *)(const void *)name)
                      ? got : VIBEOS_READDIR_SKIP;
        }
        if (got == VIBEOS_READDIR_SKIP) {
            f->nt_scan = de.next;
            continue;
        }
        nl = nt_utf16_put(de.name, b, 0u, 0u);   /* its length in UTF-16 units */
        rec = name_at + 2u * nl;
        at = (used + 7u) & ~7u;
        if (at + rec > cap) {
            if (entries != 0u) {
                break;
            }
            /* Not even one fits: as much of it as fits - its fixed part is
             * always there, the length check saw to that - and the warning;
             * the position stays, so the next call gets it whole. */
            rec = cap - at;
            short_of = 1;
        }
        vibeos_file_stat_clear(&s);
        s.mode = de.mode;
        s.ino = de.ino;
        {
            /* What stat would say of it to the caller: its size and times, by
             * its path. The walk was the kernel's own, so it went through a
             * link to a file the caller may not reach, or out of its root,
             * and said how large that was (M-289). Refused, the entry keeps
             * its name and its kind. */
            char child[VIBEOS_FILE_PATH];
            const char *inside;
            uint32_t p = vibeos_file_path_copy(f, child), q = 0;
            vibeos_path_t w;

            if (p > 1u && p + 1u < sizeof(child)) {
                child[p++] = '/';
            }
            while (de.name[q] && p + 1u < sizeof(child)) {
                child[p++] = de.name[q++];
            }
            child[p] = 0;
            inside = nt_in_root(child, root);
            if (inside && vibeos_path_walk_as(root, root, inside, 0u, &who, &w) == 0 && w.exists) {
                vibeos_file_stat_from_node(&s, &w.node);
                dos = (uint32_t)cls == 12u ? 0u : nt_dos_attrs(w.mnt, &w.node);   /* names alone: not asked */
            }
        }
        if ((uint32_t)cls == 12u) {
            put32(b, at + 4u, (uint32_t)f->nt_scan);
            put32(b, at + 8u, 2u * nl);
        } else {
            put32(b, at + 4u, (uint32_t)f->nt_scan);
            nt_basic(b, at + 8u, &s, 0u);   /* the four times; its attributes word lands on EndOfFile and is overwritten */
            put64(b, at + 40u, (s.mode & 0170000u) == 0040000u ? 0u : s.size);
            put64(b, at + 48u, (s.mode & 0170000u) == 0040000u ? 0u : (s.size + 4095u) & ~4095ull);
            put32(b, at + 56u, nt_attrs_of(&s, dos));
            put32(b, at + 60u, 2u * nl);
            if ((uint32_t)cls == 37u) {
                put64(b, at + 96u, s.ino);
            } else if ((uint32_t)cls == 38u) {
                put64(b, at + 72u, s.ino);
            }
        }
        (void)nt_utf16_put(de.name, b, at + name_at, at + rec);
        if (short_of) {
            used = at + rec;
            break;
        }
        if (entries != 0u) {
            put32(b, last, at - last);   /* the previous entry's NextEntryOffset */
        }
        last = at;
        used = at + rec;
        entries++;
        f->nt_scan = de.next;
        if (single) {
            break;
        }
    }
    st = short_of ? VIBEOS_STATUS_BUFFER_OVERFLOW
       : entries != 0u ? VIBEOS_STATUS_SUCCESS
       : !asked0 ? VIBEOS_STATUS_NO_SUCH_FILE : VIBEOS_STATUS_NO_MORE_FILES;
    /* Copied out while the position is still ours: a buffer that faults
     * puts the stream back where it was, or the entries it held would be
     * skipped by the retry (issue #161) - and the lock is what keeps that
     * from undoing a concurrent query's progress. */
    if (used != 0u && nt_copy_out(out, b, used) != 0) {
        void *taken = f->gen_text;

        f->nt_scan = pos0;
        f->nt_scanned = (uint8_t)asked0;
        f->gen_text = mask0;
        vibeos_file_pos_give(f);
        if (taken && taken != mask0) {
            ks_page_free(taken, "directory mask");
        }
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (mask0 == f->gen_text) {
        mask0 = 0;   /* kept */
    }
    vibeos_file_pos_give(f);
    vibeos_file_put(f);
    if (mask0) {
        ks_page_free(mask0, "directory mask");
    }
    if (st == VIBEOS_STATUS_NO_SUCH_FILE) {
        return NT_STATUS(st);
    }
    if (event != 0u) {
        (void)nt_io_event(event, 1);
    }
    return nt_iosb_done(iosb_u, st, used);
}

/* The entries are made in a page of their own: on the stack they were the
 * largest frame of the kernel, with a walk and a filesystem under it (M-178). */
static long nt_query_directory_file(uint64_t file, uint64_t event, uint64_t apc, uint64_t iosb_u,
                                    uint64_t out, uint64_t len, uint64_t cls, uint64_t single,
                                    uint64_t mask_u, uint64_t restart) {
    uint8_t *b = (uint8_t *)ks_page_alloc();
    long r;

    if (!b) {
        return NT_STATUS(VIBEOS_STATUS_NO_MEMORY);
    }
    r = nt_query_directory_into(b, file, event, apc, iosb_u, out, len, cls, single, mask_u, restart);
    ks_page_free(b, "directory query");
    return r;
}

/* ---- byte-range locks (W4 step 7) ----------------------------------------------------
 *
 * Windows' locks belong to the handle's file object and are mandatory: a read
 * or write through another handle that meets one is refused, not merely
 * advised against. They live in the record-lock table under the description
 * as owner - the OFD rule, which is Windows' - and go when it does. */

static uint32_t nt_tgid(void) {
    int me = ks_current();

    return me >= 0 ? ks_id(me)->tgid : 0u;
}

static uint32_t nt_lock_range(uint64_t off_u, uint64_t len_u, uint64_t *start, uint64_t *count) {
    uint64_t off, len;

    if (nt_copy_in(&off, off_u, 8u) != 0 ||
        nt_copy_in(&len, len_u, 8u) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    if (len != 0u && off + len - 1u < off) {
        return VIBEOS_STATUS_INVALID_PARAMETER;   /* past the end of numbers */
    }
    *start = off;
    *count = len;
    return VIBEOS_STATUS_SUCCESS;
}

/* NtLockFile(File, Event, ApcRoutine, ApcContext, IoStatusBlock, ByteOffset,
 * Length, Key, FailImmediately, ExclusiveLock). A lock another handle is in
 * the way of is waited for unless the caller says not to: in the call, whatever
 * the handle, as nothing completes afterwards here (WO-113). One the table has
 * no room for is not granted, and no wait would change that. */
static long nt_lock_file(uint64_t file, uint64_t event, uint64_t apc, uint64_t iosb_u, uint64_t off_u,
                         uint64_t len_u, uint32_t key, int wait, uint64_t exclusive) {
    uint64_t start = 0, len = 0;
    uint32_t st, granted = 0;
    vibeos_file_t *f;
    int r;

    if (apc != 0u) {
        return NT_STATUS(VIBEOS_STATUS_NOT_IMPLEMENTED);
    }
    st = nt_lock_range(off_u, len_u, &start, &len);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    f = nt_file_get(file, 0u, &granted);
    if (!f) {
        return NT_STATUS(nt_file_refusal(file, 0u));
    }
    if ((granted & 0x3u) == 0u) {   /* FILE_READ_DATA or FILE_WRITE_DATA, as Windows asks */
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
    }
    if (!f->mnt || f->isdir) {
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if (event != 0u && (st = nt_io_event(event, 0)) != VIBEOS_STATUS_SUCCESS) {
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    /* The process's id: the table bounds what one process holds by it, and
     * with 0 for all, every NT process shared one quarter (v7 review). */
    for (;;) {
        r = vibeos_flk_nt_lock(f->mnt, f->node, VIBEOS_FLK_OWNER_NT(f), nt_tgid(), key, exclusive != 0u,
                               start, len);
        if (r != -VIBEOS_EAGAIN || !wait || nt_interrupted(ks_current())) {
            break;
        }
        ks_wait_tick();
    }
    vibeos_file_put(f);
    st = r == 0 ? VIBEOS_STATUS_SUCCESS
       : VIBEOS_STATUS_LOCK_NOT_GRANTED;   /* in the way, or no room: either way not granted */
    if (event != 0u && st == VIBEOS_STATUS_SUCCESS) {
        (void)nt_io_event(event, 1);
    }
    return nt_iosb_done(iosb_u, st, 0u);
}

/* NtUnlockFile(File, IoStatusBlock, ByteOffset, Length, Key): exactly a range
 * this handle locked, under the Key it locked it with. */
static long nt_unlock_file(uint64_t file, uint64_t iosb_u, uint64_t off_u, uint64_t len_u, uint32_t key) {
    uint64_t start = 0, len = 0;
    uint32_t st, granted = 0;
    vibeos_file_t *f;

    st = nt_lock_range(off_u, len_u, &start, &len);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    f = nt_file_get(file, 0u, &granted);
    if (!f) {
        return NT_STATUS(nt_file_refusal(file, 0u));
    }
    if ((granted & 0x3u) == 0u) {   /* FILE_READ_DATA or FILE_WRITE_DATA, as Windows asks */
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
    }
    if (!f->mnt || vibeos_flk_nt_unlock(f->mnt, f->node, VIBEOS_FLK_OWNER_NT(f), key, start, len) != 0) {
        vibeos_file_put(f);
        return NT_STATUS(VIBEOS_STATUS_RANGE_NOT_LOCKED);
    }
    vibeos_file_put(f);
    return nt_iosb_done(iosb_u, VIBEOS_STATUS_SUCCESS, 0u);
}

#define NT_FILE_SERVICES(X) \
    X(VIBEOS_NT_NR_NtOpenFile, NtOpenFile, OPEN, \
      PTRS(OUT(0, 8), OUT(3, sizeof(vibeos_nt_iosb_t))), \
      nt_open_file(ARG(0), NT_ARG32(1), ARG(2), ARG(3), NT_ARG32(4), NT_ARG32(5))) \
    X(VIBEOS_NT_NR_NtCreateFile, NtCreateFile, OPEN, \
      PTRS(OUT(0, 8), OUT(3, sizeof(vibeos_nt_iosb_t))), \
      nt_create_file(ARG(0), NT_ARG32(1), ARG(2), ARG(3), NT_ARG32(6), NT_ARG32(7), NT_ARG32(8), ARG(9), \
                     NT_ARG32(10), NT_ARG32(5))) \
    X(VIBEOS_NT_NR_NtQueryInformationFile, NtQueryInformationFile, FSTAT, \
      PTRS(OUT(1, sizeof(vibeos_nt_iosb_t)), NT_OUT_BUF(2, 3)), \
      nt_query_information_file(ARG(0), ARG(1), ARG(2), NT_ARG32(3), NT_ARG32(4))) \
    X(VIBEOS_NT_NR_NtSetInformationFile, NtSetInformationFile, FSTAT, \
      PTRS(OUT(1, sizeof(vibeos_nt_iosb_t)), NT_IN_BUF(2, 3)), \
      nt_set_information_file(ARG(0), ARG(1), ARG(2), NT_ARG32(3), NT_ARG32(4))) \
    X(VIBEOS_NT_NR_NtQueryAttributesFile, NtQueryAttributesFile, STAT, \
      PTRS(OUT(1, 40)), nt_query_attributes(ARG(0), ARG(1), 0)) \
    X(VIBEOS_NT_NR_NtQueryFullAttributesFile, NtQueryFullAttributesFile, STAT, \
      PTRS(OUT(1, 56)), nt_query_attributes(ARG(0), ARG(1), 1)) \
    X(VIBEOS_NT_NR_NtDeleteFile, NtDeleteFile, OPEN, NOPTR, nt_delete_file(ARG(0))) \
    X(VIBEOS_NT_NR_NtFlushBuffersFile, NtFlushBuffersFile, FSTAT, \
      PTRS(OUT(1, sizeof(vibeos_nt_iosb_t))), nt_flush_buffers_file(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtCancelIoFile, NtCancelIoFile, FSTAT, \
      PTRS(OUT(1, sizeof(vibeos_nt_iosb_t))), nt_cancel_io_file(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtCancelIoFileEx, NtCancelIoFileEx, FSTAT, \
      PTRS(OUT(2, sizeof(vibeos_nt_iosb_t))), nt_cancel_io_file_ex(ARG(0), ARG(1), ARG(2))) \
    X(VIBEOS_NT_NR_NtQueryVolumeInformationFile, NtQueryVolumeInformationFile, FSTAT, \
      PTRS(OUT(1, sizeof(vibeos_nt_iosb_t)), NT_OUT_BUF(2, 3)), \
      nt_query_volume_information_file(ARG(0), ARG(1), ARG(2), NT_ARG32(3), NT_ARG32(4))) \
    X(VIBEOS_NT_NR_NtQueryDirectoryFile, NtQueryDirectoryFile, GETDENTS, \
      PTRS(OUT(4, sizeof(vibeos_nt_iosb_t)), NT_OUT_BUF(5, 6), IN_OPT(9, 16)), \
      nt_query_directory_file(ARG(0), ARG(1), ARG(2), ARG(4), ARG(5), NT_ARG32(6), NT_ARG32(7), \
                              ARG(8) & 0xFFu, ARG(9), ARG(10) & 0xFFu)) \
    X(VIBEOS_NT_NR_NtLockFile, NtLockFile, FCNTL, \
      PTRS(OUT(4, sizeof(vibeos_nt_iosb_t)), IN(5, 8), IN(6, 8)), \
      nt_lock_file(ARG(0), ARG(1), ARG(2), ARG(4), ARG(5), ARG(6), NT_ARG32(7), (ARG(8) & 0xFFu) == 0u, \
                   ARG(9) & 0xFFu)) \
    X(VIBEOS_NT_NR_NtUnlockFile, NtUnlockFile, FCNTL, \
      PTRS(OUT(1, sizeof(vibeos_nt_iosb_t)), IN(2, 8), IN(3, 8)), \
      nt_unlock_file(ARG(0), ARG(1), ARG(2), ARG(3), NT_ARG32(4))) \
    X(VIBEOS_NT_NR_NtReadFile, NtReadFile, READ, \
      PTRS(OUT(4, sizeof(vibeos_nt_iosb_t)), NT_OUT_BUF(5, 6), IN_OPT(7, 8)), \
      nt_rw(0, ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), NT_ARG32(6), ARG(7), ARG(8))) \
    X(VIBEOS_NT_NR_NtWriteFile, NtWriteFile, WRITE, \
      PTRS(OUT(4, sizeof(vibeos_nt_iosb_t)), NT_IN_BUF(5, 6), IN_OPT(7, 8)), \
      nt_rw(1, ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), NT_ARG32(6), ARG(7), ARG(8)))

NT_DEFINE_SERVICES(file, NT_FILE_SERVICES)
