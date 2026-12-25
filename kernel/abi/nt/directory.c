/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: object directories and symbolic links (WO-013).
 *
 * A directory is a place in the object manager's namespace and a link another
 * name for one. What they do - a name walked through them, a name kept in one -
 * is object.c's, which owns the namespace; here is what is particular to the
 * two types: making them, reading a link, and listing a directory. */

#include "nt_internal.h"

#define DIRECTORY_QUERY 0x1u
#define DIRECTORY_ALL_ACCESS 0x000F000Fu
#define SYMBOLIC_LINK_QUERY 0x1u
#define SYMBOLIC_LINK_ALL_ACCESS 0x000F0001u

static const nt_type_t g_directory_type = {
    "Directory",
    DIRECTORY_ALL_ACCESS,
    VIBEOS_READ_CONTROL | 0x3u,   /* query and traverse */
    VIBEOS_READ_CONTROL | 0xCu,   /* make an object in it, and a directory */
    VIBEOS_READ_CONTROL | 0x3u,
    0,
    0,
    0,
};

static const nt_type_t g_symlink_type = {
    "SymbolicLink",
    SYMBOLIC_LINK_ALL_ACCESS,
    VIBEOS_READ_CONTROL | SYMBOLIC_LINK_QUERY,
    VIBEOS_READ_CONTROL,
    VIBEOS_READ_CONTROL | SYMBOLIC_LINK_QUERY,
    0,
    0,
    0,
};

const vibeos_file_ops_t g_nt_directory_ops = {
    .name = "nt-directory",
    .release = nt_ob_release,
    .nt_type = &g_directory_type,
};

const vibeos_file_ops_t g_nt_symlink_ops = {
    .name = "nt-symlink",
    .release = nt_ob_release,
    .nt_type = &g_symlink_type,
};

typedef struct {
    uint16_t chars[NT_NAME_MAX];
    uint32_t len;
} target_t;

static void symlink_init(nt_ob_t *o, const void *ctx) {
    const target_t *t = (const target_t *)ctx;
    uint32_t i;

    for (i = 0; i < t->len; i++) {
        o->u.dir.target[i] = t->chars[i];
    }
    o->u.dir.len = t->len;
}

/* NtCreateDirectoryObject(Handle, DesiredAccess, ObjectAttributes). */
static long nt_create_directory(uint64_t out, uint32_t want, uint64_t oa) {
    return nt_create_common(&g_nt_directory_ops, out, want, oa, 0, 0, 0);
}

static uint32_t get16(const uint8_t *b, uint32_t at) {
    return (uint32_t)b[at] | ((uint32_t)b[at + 1u] << 8);
}

static uint64_t get64(const uint8_t *b, uint32_t at) {
    uint64_t v = 0;
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        v |= (uint64_t)b[at + i] << (8u * i);
    }
    return v;
}

/* NtCreateSymbolicLinkObject(Handle, DesiredAccess, ObjectAttributes, Target):
 * the target is a name like any other, and need not be there. */
static long nt_create_symlink(uint64_t out, uint32_t want, uint64_t oa, uint64_t target_u) {
    uint8_t us[VIBEOS_USTR_SIZE];
    uint32_t bytes;
    target_t t;
    long r;

    if (nt_copy_in(us, target_u, sizeof(us)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    bytes = get16(us, VIBEOS_USTR_LENGTH);
    if (bytes == 0u || (bytes & 1u) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if (bytes > sizeof(t.chars)) {
        return NT_STATUS(VIBEOS_STATUS_OBJECT_NAME_INVALID);   /* no name is that long here */
    }
    if (!nt_user_ok(get64(us, VIBEOS_USTR_BUFFER), bytes, 0) ||
        nt_copy_in(t.chars, get64(us, VIBEOS_USTR_BUFFER), bytes) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    t.len = bytes / 2u;
    r = nt_create_common(&g_nt_symlink_ops, out, want, oa, 0, symlink_init, &t);
    /* A link found with OBJ_OPENIF is a plain success, the one type of which
     * Windows does not say that it was there. */
    return r == NT_STATUS(VIBEOS_STATUS_OBJECT_NAME_EXISTS) ? NT_STATUS(VIBEOS_STATUS_SUCCESS) : r;
}

/* NtQuerySymbolicLinkObject(Handle, Target, ReturnedLength): where it points,
 * terminated. The length is said, terminator included, whether or not it fits;
 * the string is left alone when it does not. */
static long nt_query_symlink(uint64_t h, uint64_t target_u, uint64_t ret_u) {
    uint8_t us[VIBEOS_USTR_SIZE];
    uint16_t text[NT_NAME_MAX + 1u];
    uint32_t i, len = 0, need, st;
    vibeos_file_t *f;
    nt_ob_t *o;

    st = nt_handle_ref(h, &g_nt_symlink_ops, SYMBOLIC_LINK_QUERY, &f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    nt_ob_lock();
    o = nt_ob_of(f);
    for (len = 0; o && len < o->u.dir.len; len++) {
        text[len] = o->u.dir.target[len];
    }
    nt_ob_unlock();
    vibeos_file_put(f);
    text[len] = 0;
    need = 2u * len + 2u;
    if (nt_copy_in(us, target_u, sizeof(us)) != 0 ||
        (ret_u != 0u && nt_copy_out(ret_u, &need, sizeof(need)) != 0)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (get16(us, VIBEOS_USTR_MAXIMUM) < need) {
        return NT_STATUS(VIBEOS_STATUS_BUFFER_TOO_SMALL);
    }
    for (i = 0; i < 2u; i++) {
        us[VIBEOS_USTR_LENGTH + i] = (uint8_t)((2u * len) >> (8u * i));
    }
    if (!nt_user_ok(get64(us, VIBEOS_USTR_BUFFER), need, 1) ||
        nt_copy_out(get64(us, VIBEOS_USTR_BUFFER), text, need) != 0 ||
        nt_copy_out(target_u, us, 2u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

#define ENTRY 32u   /* an OBJECT_DIRECTORY_INFORMATION: two UNICODE_STRINGs */

static uint32_t type_len(const nt_ob_entry_t *e) {
    uint32_t n = 0;

    while (e->type[n]) {
        n++;
    }
    return n;
}

/* What an entry's two strings take, terminated. */
static uint32_t entry_text(const nt_ob_entry_t *e) {
    return 2u * (e->len + 1u + type_len(e) + 1u);
}

static void put_ustr(uint8_t *b, uint32_t bytes, uint64_t at) {
    uint32_t i;

    b[VIBEOS_USTR_LENGTH] = (uint8_t)bytes;
    b[VIBEOS_USTR_LENGTH + 1u] = (uint8_t)(bytes >> 8);
    b[VIBEOS_USTR_MAXIMUM] = (uint8_t)(bytes + 2u);
    b[VIBEOS_USTR_MAXIMUM + 1u] = (uint8_t)((bytes + 2u) >> 8);
    for (i = 0; i < 8u; i++) {
        b[VIBEOS_USTR_BUFFER + i] = (uint8_t)(at >> (8u * i));
    }
}

/* One entry's record at `rec` in the program and its text at `text`. */
static int put_entry(const nt_ob_entry_t *e, uint64_t rec, uint64_t text) {
    uint16_t wide[NT_NAME_MAX + 1u];
    uint8_t b[ENTRY] = { 0 };
    uint32_t i, n = type_len(e);

    put_ustr(b, 2u * e->len, text);
    put_ustr(b + VIBEOS_USTR_SIZE, 2u * n, text + 2u * (e->len + 1u));
    for (i = 0; i < e->len; i++) {
        wide[i] = e->name[i];
    }
    wide[e->len] = 0;
    if (nt_copy_out(rec, b, sizeof(b)) != 0 || nt_copy_out(text, wide, 2u * (e->len + 1u)) != 0) {
        return -1;
    }
    for (i = 0; i <= n; i++) {
        wide[i] = (uint8_t)e->type[i];
    }
    return nt_copy_out(text + 2u * (e->len + 1u), wide, 2u * (n + 1u));
}

/* NtQueryDirectoryObject(Handle, Buffer, Length, ReturnSingleEntry, RestartScan,
 * Context, ReturnLength): the names in a directory from the `Context`th on - one,
 * or as many as fit - then an empty record, then the strings. Each name is
 * asked for by its place, so one made or gone meanwhile may be missed or seen
 * twice, as on Windows. */
static long nt_query_directory(uint64_t h, uint64_t out, uint32_t len, uint32_t single, uint32_t restart,
                               uint64_t ctx_u, uint64_t ret_u) {
    static const uint8_t none[ENTRY] = { 0 };
    uint32_t first = 0, n = 0, size = ENTRY, text, st, i, end;
    nt_ob_entry_t e;
    vibeos_file_t *f;
    int more;

    if (nt_copy_in(&first, ctx_u, sizeof(first)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    first = restart ? 0u : first;
    st = nt_handle_ref(h, &g_nt_directory_ops, DIRECTORY_QUERY, &f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    more = nt_ob_entry(f, first, &e);
    if (!more) {
        st = VIBEOS_STATUS_NO_MORE_ENTRIES;
    } else if (single) {
        size += ENTRY + entry_text(&e);
        n = size <= len;
        st = n ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_BUFFER_TOO_SMALL;
    } else {
        while (more && size + ENTRY + entry_text(&e) <= len) {
            size += ENTRY + entry_text(&e);
            n++;
            more = nt_ob_entry(f, first + n, &e);
        }
        st = more ? VIBEOS_STATUS_MORE_ENTRIES : VIBEOS_STATUS_SUCCESS;
    }
    end = first + n;
    text = (n + 1u) * ENTRY;
    for (i = 0; i < n; i++) {
        /* Asked again, and it may be another by now: only if it fits still. */
        if (!nt_ob_entry(f, first + i, &e) || text + entry_text(&e) > size) {
            break;
        }
        if (put_entry(&e, out + i * ENTRY, out + text) != 0) {
            vibeos_file_put(f);
            return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
        }
        text += entry_text(&e);
    }
    vibeos_file_put(f);
    for (; i <= n && (i + 1u) * ENTRY <= len && st != VIBEOS_STATUS_BUFFER_TOO_SMALL; i++) {
        if (nt_copy_out(out + i * ENTRY, none, sizeof(none)) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
        }
    }
    if ((ret_u != 0u && nt_copy_out(ret_u, &size, sizeof(size)) != 0) ||
        (st != VIBEOS_STATUS_NO_MORE_ENTRIES && st != VIBEOS_STATUS_BUFFER_TOO_SMALL &&
         nt_copy_out(ctx_u, &end, sizeof(end)) != 0)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(st);
}

#define NT_DIRECTORY_SERVICES(X) \
    X(VIBEOS_NT_NR_NtCreateDirectoryObject, NtCreateDirectoryObject, FCNTL, PTRS(OUT(0, 8)), \
      nt_create_directory(ARG(0), (uint32_t)ARG(1), ARG(2))) \
    X(VIBEOS_NT_NR_NtOpenDirectoryObject, NtOpenDirectoryObject, FCNTL, PTRS(OUT(0, 8)), \
      nt_create_common(&g_nt_directory_ops, ARG(0), (uint32_t)ARG(1), ARG(2), 1, 0, 0)) \
    X(VIBEOS_NT_NR_NtQueryDirectoryObject, NtQueryDirectoryObject, FCNTL, \
      PTRS(NT_OUT_BUF(1, 2), OUT(5, 4), OUT_OPT(6, 4)), \
      nt_query_directory(ARG(0), ARG(1), (uint32_t)ARG(2), (uint8_t)ARG(3), (uint8_t)ARG(4), ARG(5), ARG(6))) \
    X(VIBEOS_NT_NR_NtCreateSymbolicLinkObject, NtCreateSymbolicLinkObject, FCNTL, \
      PTRS(OUT(0, 8), IN(3, VIBEOS_USTR_SIZE)), \
      nt_create_symlink(ARG(0), (uint32_t)ARG(1), ARG(2), ARG(3))) \
    X(VIBEOS_NT_NR_NtOpenSymbolicLinkObject, NtOpenSymbolicLinkObject, FCNTL, PTRS(OUT(0, 8)), \
      nt_create_common(&g_nt_symlink_ops, ARG(0), (uint32_t)ARG(1), ARG(2), 1, 0, 0)) \
    X(VIBEOS_NT_NR_NtQuerySymbolicLinkObject, NtQuerySymbolicLinkObject, FCNTL, \
      PTRS(OUT(1, VIBEOS_USTR_SIZE), OUT_OPT(2, 4)), nt_query_symlink(ARG(0), ARG(1), ARG(2)))

NT_DEFINE_SERVICES(directory, NT_DIRECTORY_SERVICES)
