/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: the object manager's core (docs/abi/windows.md W2).
 *
 * An NT object is a description of one of the NT types below, and a handle to
 * it is a descriptor naming that description - (fd + 1) * 4 - with the
 * handle's access mask kept in the descriptor table's entry. So a reference is
 * vibeos_file_get, closing is the table's remove and a put, and fork copies
 * handles as it copies descriptors: the machinery seven phases of Linux work
 * have tested, not a second copy of it.
 *
 * What is the object manager's own: the state of each object, in a table here
 * under its own lock; names, which map onto a description so that opening a
 * name hands out another reference to the same object; and the access masks,
 * checked for every operation as Windows checks them.
 *
 * An object's name is kept as its whole path ("\BaseNamedObjects\x"), with
 * the serial of the directory it is in; a name asked for is walked a component
 * at a time, through the directories and symbolic links there are (WO-013). The
 * ones Windows makes at boot are a list here, and become objects only while
 * somebody has one open. */

#include "nt_internal.h"
#include "vibeos/nt_upcase.h"

/* quota: NT_OB_PER_PROCESS a process, enforced where one is made. */
static nt_ob_t g_ob[NT_OB_MAX];
/* No slot from here on is used: a wait looks through the table at every turn,
 * and a machine has a handful of objects, not a table full. */
static uint32_t g_ob_end;
static uint32_t g_ob_serial;
static vibeos_lock_t g_ob_lock;

void nt_ob_lock(void) {
    ks_lock(&g_ob_lock, __func__);
}

void nt_ob_unlock(void) {
    ks_unlock(&g_ob_lock);
}

void nt_ob_reset(void) {
    uint32_t i;
    for (i = 0; i < NT_OB_MAX; i++) {
        g_ob[i].used = 0;
    }
    g_ob_end = 0;
}

void nt_ob_each(const vibeos_file_ops_t *ops, void (*fn)(nt_ob_t *o, void *ctx), void *ctx) {
    uint32_t i;

    for (i = 0; i < g_ob_end; i++) {
        if (g_ob[i].used && g_ob[i].file && g_ob[i].file->ops == ops) {
            fn(&g_ob[i], ctx);
        }
    }
}

nt_ob_t *nt_ob_of(const vibeos_file_t *f) {
    if (!f || !f->ops || !f->ops->nt_type || f->nt_ob < 0 || f->nt_ob >= (int)NT_OB_MAX ||
        !g_ob[f->nt_ob].used) {
        return 0;
    }
    return &g_ob[f->nt_ob];
}

/* The last reference to an object went: its slot, and with it its name. */
void nt_ob_release(vibeos_file_t *f) {
    nt_ob_lock();
    if (f->nt_ob >= 0 && f->nt_ob < (int)NT_OB_MAX) {
        g_ob[f->nt_ob].used = 0;
        g_ob[f->nt_ob].file = 0;
        while (g_ob_end != 0u && !g_ob[g_ob_end - 1u].used) {
            g_ob_end--;
        }
    }
    f->nt_ob = -1;
    nt_ob_unlock();
}

/* ---- names ----------------------------------------------------------------------- */

static uint16_t fold(uint16_t c) {
    return vibeos_nt_upcase(c);
}

/* Is `o` what the first `len` characters of `n` name, in directory `parent`? */
static int name_eq(const nt_ob_t *o, const nt_name_t *n, uint32_t len, uint32_t parent) {
    uint32_t i;

    if (o->name_len != len || o->name_len == 0u || o->parent != parent) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        uint16_t a = o->name[i], b = n->chars[i];
        /* Case is ignored when either asked for it: the existing object's
         * creator or this caller - Windows' rule is the caller's attribute,
         * and every caller through kernel32 sets it. */
        if (n->insensitive || o->name_ci) {
            a = fold(a);
            b = fold(b);
        }
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

/* Do the `len` characters at `name` start with `s`, which is upper case,
 * ignoring case? */
static int name_at(const uint16_t *name, uint32_t len, const char *s) {
    uint32_t i;

    for (i = 0; s[i]; i++) {
        if (i >= len || fold(name[i]) != (uint8_t)s[i]) {
            return 0;
        }
    }
    return 1;
}

/* Is it a name of the caller's own session? Everybody here is in session 1,
 * the PEB says, so what tells one user's names from another's is whose they
 * are: on Windows two users have two sessions, and one's "App" is not the
 * other's - nor can it be taken first to refuse them (M-282). A Global\ name
 * is by now what the link points to, and everybody's. */
static int name_is_private(const nt_name_t *n) {
    return name_at(n->chars, n->len, "\\SESSIONS\\1\\BASENAMEDOBJECTS\\");
}

static int name_at_session(const nt_ob_t *o) {
    return name_at(o->name, o->name_len, "\\SESSIONS\\1\\BASENAMEDOBJECTS\\");
}

static uint32_t caller_euid(void) {
    int me = ks_current();

    return (me >= 0 && ks_ps(me)) ? ks_ps(me)->cred.euid : 0u;
}

/* What the first `len` characters of `n` name in directory `parent`: its slot,
 * or -1. Of two that differ in case alone, a caller to whom that is nothing has
 * the later one, as on Windows. Under the lock. */
static int find_named(const nt_name_t *n, uint32_t len, uint32_t parent) {
    int own = name_is_private(n);
    uint32_t i, euid = caller_euid();
    int found = -1;

    for (i = 0; i < g_ob_end; i++) {
        if (g_ob[i].used && g_ob[i].file && (!own || g_ob[i].owner_uid == euid) &&
            (found < 0 || (int32_t)(g_ob[i].serial - g_ob[found].serial) > 0) && name_eq(&g_ob[i], n, len, parent)) {
            found = (int)i;
        }
    }
    return found;
}

/* The names Windows has made by the time a program runs: directories, and the
 * links that make "Local\x" and "Global\x" the session's and everybody's.
 * `open` is where an ordinary user may add a name; the rest is the system's. */
static const struct {
    const char *path;
    const char *target;   /* null: a directory */
    uint32_t open;
} g_system_names[] = {
    { "\\", 0, 0 },
    { "\\??", 0, 1u },
    { "\\DosDevices", "\\??", 0 },
    { "\\BaseNamedObjects", 0, 1u },
    { "\\BaseNamedObjects\\Global", "\\BaseNamedObjects", 0 },
    { "\\BaseNamedObjects\\Local", "\\BaseNamedObjects", 0 },
    { "\\BaseNamedObjects\\Session", "\\Sessions\\BNOLINKS", 0 },
    { "\\Sessions", 0, 0 },
    { "\\Sessions\\BNOLINKS", 0, 0 },
    { "\\Sessions\\BNOLINKS\\1", "\\Sessions\\1\\BaseNamedObjects", 0 },
    { "\\Sessions\\1", 0, 0 },
    { "\\Sessions\\1\\BaseNamedObjects", 0, 1u },
    { "\\Sessions\\1\\BaseNamedObjects\\Global", "\\BaseNamedObjects", 0 },
    { "\\Sessions\\1\\BaseNamedObjects\\Local", "\\Sessions\\1\\BaseNamedObjects", 0 },
    { "\\Sessions\\1\\BaseNamedObjects\\Session", "\\Sessions\\BNOLINKS", 0 },
};
#define SYSTEM_NAMES ((uint32_t)(sizeof(g_system_names) / sizeof(g_system_names[0])))

static uint32_t ascii_len(const char *s) {
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

/* The system's name the first `len` characters of `n` are, and one; 0 for none.
 * Found, `n` is given its spelling: names are kept with their whole path. */
static uint32_t find_system(nt_name_t *n, uint32_t len) {
    uint32_t i, k;

    for (i = 0; i < SYSTEM_NAMES; i++) {
        const char *s = g_system_names[i].path;

        if (ascii_len(s) != len) {
            continue;
        }
        for (k = 0; k < len; k++) {
            uint16_t a = n->chars[k], b = (uint8_t)s[k];

            if (n->insensitive ? fold(a) != fold(b) : a != b) {
                break;
            }
        }
        if (k == len) {
            for (k = 0; k < len; k++) {
                n->chars[k] = (uint8_t)s[k];
            }
            return i + 1u;
        }
    }
    return 0;
}

#define NT_LINK_HOPS 32u

/* The link whose name ends at `end` in `n` becomes where it points. */
static uint32_t follow(nt_name_t *n, uint32_t end, const uint16_t *to, uint32_t len) {
    uint32_t i, rest = n->len - end;

    if (len != 0u && rest != 0u && to[len - 1u] == '\\') {
        len--;   /* "\" and "\x" are "\x" */
    }
    if (len + rest > NT_PATH_CHARS) {
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    if (len > end) {
        for (i = rest; i-- > 0u;) {
            n->chars[len + i] = n->chars[end + i];
        }
    } else {
        for (i = 0; i < rest; i++) {
            n->chars[len + i] = n->chars[end + i];
        }
    }
    for (i = 0; i < len; i++) {
        n->chars[i] = to[i];
    }
    n->len = len + rest;
    return n->len != 0u && n->chars[0] == '\\' ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD;
}

/* Walk `n` to its last component, under the lock: every one before it has to be
 * a directory, or a link to one. A link that is the last is followed too,
 * unless it is links the caller is after. SUCCESS says where the name is, not
 * that there is anything at it: n->parent, n->system. */
static uint32_t resolve(nt_name_t *n, int links) {
    uint32_t at = n->base, parent = n->from, hops = 0;

    n->system = 0;
    n->parent = 0;
    while (n->len != 1u || at != 0u || n->chars[0] != '\\') {
        uint32_t end = at + 1u, sys, st, i;
        int named, last;

        while (end < n->len && n->chars[end] != '\\') {
            end++;
        }
        if (end >= n->len) {
            end = n->len;
        }
        if (end <= at + 1u) {
            return VIBEOS_STATUS_OBJECT_NAME_INVALID;   /* "\\", or nothing after the last */
        }
        last = end == n->len;
        sys = parent == 0u ? find_system(n, end) : 0u;
        named = sys != 0u ? -1 : find_named(n, end, parent);
        if (sys != 0u ? g_system_names[sys - 1u].target != 0
                      : named >= 0 && g_ob[named].file->ops == &g_nt_symlink_ops) {
            if (last && links) {
                n->parent = parent;
                n->system = sys;
                return VIBEOS_STATUS_SUCCESS;
            }
            if (++hops > NT_LINK_HOPS) {
                return VIBEOS_STATUS_OBJECT_NAME_INVALID;   /* links in a ring */
            }
            if (sys != 0u) {
                const char *to = g_system_names[sys - 1u].target;
                uint16_t wide[NT_NAME_MAX];

                for (i = 0; i < NT_NAME_MAX && to[i]; i++) {
                    wide[i] = (uint8_t)to[i];
                }
                st = follow(n, end, wide, i);
            } else {
                st = follow(n, end, g_ob[named].u.dir.target, g_ob[named].u.dir.len);
            }
            if (st != VIBEOS_STATUS_SUCCESS) {
                return st;
            }
            at = 0;
            parent = 0;
            continue;
        }
        if (last) {
            n->parent = parent;
            n->system = sys;
            return VIBEOS_STATUS_SUCCESS;
        }
        if (sys != 0u) {
            parent = 0;
        } else if (named < 0) {
            return VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND;
        } else if (g_ob[named].file->ops != &g_nt_directory_ops) {
            return VIBEOS_STATUS_OBJECT_TYPE_MISMATCH;
        } else {
            parent = g_ob[named].serial;
            for (i = 0; i < end; i++) {
                n->chars[i] = g_ob[named].name[i];   /* the directory's own spelling */
            }
        }
        at = end;
    }
    n->system = 1u;   /* the root */
    return VIBEOS_STATUS_SUCCESS;
}

/* May the caller put a name where the walk ended? In a directory of the
 * system's that is for everybody, in one of its own; root anywhere. */
static int may_add(const nt_name_t *n) {
    uint32_t i, k, end = n->len, euid = caller_euid();

    if (euid == 0u) {
        return 1;
    }
    if (n->parent != 0u) {
        for (i = 0; i < g_ob_end; i++) {
            if (g_ob[i].used && g_ob[i].serial == n->parent) {
                return g_ob[i].owner_uid == euid;
            }
        }
        return 0;
    }
    while (end > 0u && n->chars[end - 1u] != '\\') {
        end--;
    }
    end = end > 1u ? end - 1u : end;   /* the directory's own name */
    for (i = 0; i < SYSTEM_NAMES; i++) {
        if (g_system_names[i].open == 0u || ascii_len(g_system_names[i].path) != end) {
            continue;
        }
        for (k = 0; k < end && n->chars[k] == (uint8_t)g_system_names[i].path[k]; k++) {
        }
        if (k == end) {
            return 1;
        }
    }
    return 0;
}

static uint32_t read_attributes(uint64_t oa, nt_name_t *out, uint32_t *attributes, uint64_t *root_out) {
    uint8_t blk[VIBEOS_OA_SIZE];
    uint8_t us[VIBEOS_USTR_SIZE];
    uint64_t root, uname, buf;
    uint32_t len, i;
    uint16_t length;

    out->len = 0;
    out->insensitive = 0;
    out->null = 1;
    out->base = 0;
    out->from = 0;
    out->parent = 0;
    out->system = 0;
    *root_out = 0;
    *attributes = 0;
    if (oa == 0u) {
        return VIBEOS_STATUS_SUCCESS;   /* no attributes: an unnamed object */
    }
    if (!nt_user_ok(oa, sizeof(blk), 0) ||
        nt_copy_in(blk, oa, sizeof(blk)) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    for (len = 0, i = 0; i < 4u; i++) {
        len |= (uint32_t)blk[VIBEOS_OA_LENGTH + i] << (8u * i);
    }
    for (root = 0, uname = 0, i = 0; i < 8u; i++) {
        root |= (uint64_t)blk[VIBEOS_OA_ROOT_DIRECTORY + i] << (8u * i);
        uname |= (uint64_t)blk[VIBEOS_OA_OBJECT_NAME + i] << (8u * i);
    }
    for (i = 0; i < 4u; i++) {
        *attributes |= (uint32_t)blk[VIBEOS_OA_ATTRIBUTES + i] << (8u * i);
    }
    if (len != VIBEOS_OA_SIZE || (*attributes & ~VIBEOS_OBJ_VALID_ATTRIBUTES)) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    out->insensitive = (*attributes & VIBEOS_OBJ_CASE_INSENSITIVE) ? 1 : 0;
    *root_out = root;
    if (uname == 0u) {
        return VIBEOS_STATUS_SUCCESS;
    }
    if (!nt_user_ok(uname, sizeof(us), 0) ||
        nt_copy_in(us, uname, sizeof(us)) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    length = (uint16_t)(us[VIBEOS_USTR_LENGTH] | (us[VIBEOS_USTR_LENGTH + 1] << 8));
    for (buf = 0, i = 0; i < 8u; i++) {
        buf |= (uint64_t)us[VIBEOS_USTR_BUFFER + i] << (8u * i);
    }
    if ((length & 1u) != 0u) {
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    out->null = 0;
    if (length == 0u) {
        return VIBEOS_STATUS_SUCCESS;   /* an empty name is no name */
    }
    if (length / 2u > NT_PATH_CHARS) {
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    if (!nt_user_ok(buf, length, 0) ||
        nt_copy_in(out->chars, buf, length) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    out->len = length / 2u;
    /* A name is a path and starts at the root, or it is in a directory and does
     * not. */
    if ((out->chars[0] == '\\') != (root == 0u)) {
        return VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* A file's: one relative to a directory's handle is not opened yet. */
uint32_t nt_read_attributes(uint64_t oa, nt_name_t *out, uint32_t *attributes) {
    uint64_t root = 0;
    uint32_t st = read_attributes(oa, out, attributes, &root);

    return st == VIBEOS_STATUS_SUCCESS && root != 0u && out->len != 0u ? VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND : st;
}

uint32_t nt_read_object_attributes(uint64_t oa, nt_name_t *out, uint32_t *attributes, vibeos_file_t **root) {
    uint64_t h = 0;
    uint32_t i, sep, st = read_attributes(oa, out, attributes, &h);
    vibeos_file_t *f;
    nt_ob_t *o;

    *root = 0;
    if (st != VIBEOS_STATUS_SUCCESS || h == 0u) {
        return st;
    }
    st = nt_handle_ref(h, &g_nt_directory_ops, 0, &f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    if (out->len == 0u) {
        *root = f;   /* the directory itself, to an open that says so */
        return VIBEOS_STATUS_SUCCESS;
    }
    nt_ob_lock();
    o = nt_ob_of(f);
    /* "\" already ends in the separator a name in it needs. */
    sep = o && o->name_len == 1u ? 0u : 1u;
    if (!o || o->name_len + sep + out->len > NT_PATH_CHARS) {
        nt_ob_unlock();
        vibeos_file_put(f);
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    out->base = o->name_len + sep - 1u;
    out->from = o->u.dir.system ? 0u : o->serial;
    for (i = out->len; i-- > 0u;) {
        out->chars[out->base + 1u + i] = out->chars[i];
    }
    for (i = 0; i < o->name_len; i++) {
        out->chars[i] = o->name[i];
    }
    out->chars[out->base] = '\\';
    out->len += out->base + 1u;
    nt_ob_unlock();
    *root = f;
    return VIBEOS_STATUS_SUCCESS;
}

/* ---- creating and opening ---------------------------------------------------------- */

/* The object at `name`, which was walked: SUCCESS with a reference to it. One of
 * the system's that nobody has open is made, for as long as somebody does. Under
 * the lock. */
static uint32_t ob_make(const vibeos_file_ops_t *ops, const nt_name_t *name, uint32_t attributes, uint32_t creator,
                        uint32_t uid, vibeos_file_t **out, void (*init)(nt_ob_t *o, const void *ctx),
                        const void *ctx);

static void system_init(nt_ob_t *o, const void *ctx) {
    const char *target = g_system_names[*(const uint32_t *)ctx - 1u].target;
    uint32_t i;

    o->u.dir.system = 1u;
    for (i = 0; target && target[i]; i++) {
        o->u.dir.target[i] = (uint8_t)target[i];
        o->u.dir.len = i + 1u;
    }
}

static uint32_t ob_at(const vibeos_file_ops_t *ops, const nt_name_t *name, uint32_t creator, uint32_t uid,
                      vibeos_file_t **out) {
    int named = find_named(name, name->len, name->parent);

    if (named < 0 && name->system == 0u) {
        return VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (ops != (named >= 0 ? g_ob[named].file->ops
                           : g_system_names[name->system - 1u].target ? &g_nt_symlink_ops : &g_nt_directory_ops)) {
        return VIBEOS_STATUS_OBJECT_TYPE_MISMATCH;
    }
    if (named < 0) {
        return ob_make(ops, name, 0, creator, uid, out, system_init, &name->system);
    }
    if (!vibeos_file_try_get(g_ob[named].file)) {
        return VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;   /* going as we look */
    }
    *out = g_ob[named].file;
    return VIBEOS_STATUS_SUCCESS;
}

uint32_t nt_ob_create(const vibeos_file_ops_t *ops, nt_name_t *name, uint32_t attributes,
                      vibeos_file_t **out, int *existed,
                      void (*init)(nt_ob_t *o, const void *ctx), const void *ctx) {
    int me = ks_current();
    uint32_t st, creator = me >= 0 ? ks_id(me)->tgid : 0u;
    uint32_t uid = creator != 0u ? vibeos_files_charge() : 0u;

    *out = 0;
    *existed = 0;
    nt_ob_lock();
    if (name && name->len) {
        st = resolve(name, ops == &g_nt_symlink_ops);
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = ob_at(ops, name, creator, uid, out);
        }
        /* An existing name: the same object, for a create of its type that said
         * OBJ_OPENIF, a collision for one that did not - it was handed
         * somebody's object, and told so by a success - and a type mismatch
         * for any other. */
        if (st == VIBEOS_STATUS_SUCCESS && !(attributes & VIBEOS_OBJ_OPENIF)) {
            vibeos_file_t *have = *out;

            nt_ob_unlock();
            vibeos_file_put(have);   /* after the lock: the last one takes it */
            *out = 0;
            return VIBEOS_STATUS_OBJECT_NAME_COLLISION;
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            nt_ob_unlock();
            *existed = 1;
            return VIBEOS_STATUS_OBJECT_NAME_EXISTS;
        }
        if (st == VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) {
            /* Longer than an object keeps, once every link in it is followed. */
            st = !may_add(name) ? VIBEOS_STATUS_ACCESS_DENIED
                 : name->len > NT_NAME_MAX ? VIBEOS_STATUS_OBJECT_NAME_INVALID : st;
        }
        if (st != VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) {
            nt_ob_unlock();
            return st;
        }
    }
    st = ob_make(ops, name, attributes, creator, uid, out, init, ctx);
    nt_ob_unlock();
    return st;
}

static uint32_t ob_make(const vibeos_file_ops_t *ops, const nt_name_t *name, uint32_t attributes, uint32_t creator,
                        uint32_t uid, vibeos_file_t **out, void (*init)(nt_ob_t *o, const void *ctx),
                        const void *ctx) {
    vibeos_file_t *f;
    int slot = -1;
    uint32_t i;

    {
        uint32_t mine = 0, his = 0, users = 0;

        if (g_ob_end < NT_OB_MAX) {
            slot = (int)g_ob_end;
        }
        for (i = 0; i < g_ob_end; i++) {
            if (!g_ob[i].used && (slot < 0 || (int)i < slot)) {
                slot = (int)i;
            }
            mine += g_ob[i].used && g_ob[i].owner == creator;
            his += g_ob[i].used && g_ob[i].charged == uid;
            users += g_ob[i].used && g_ob[i].charged != 0u;
        }
        if ((creator != 0u && mine >= NT_OB_PER_PROCESS) ||
            vibeos_share_refused(uid, his, users, 1u, NT_OB_MAX)) {
            return VIBEOS_STATUS_QUOTA_EXCEEDED;   /* its share (M-110), or its user's (M-284) */
        }
    }
    if (slot < 0) {
        return VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    }
    f = vibeos_file_alloc(ops, 0);
    if (!f) {
        return VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    }
    {
        nt_ob_t *o = &g_ob[slot];
        uint8_t *raw = (uint8_t *)o;
        for (i = 0; i < sizeof(*o); i++) {
            raw[i] = 0;   /* the slot's last tenant leaves nothing behind */
        }
        o->used = 1;
        if ((uint32_t)slot >= g_ob_end) {
            g_ob_end = (uint32_t)slot + 1u;
        }
        o->owner = creator;
        o->charged = uid;
        o->owner_uid = caller_euid();
        o->file = f;
        g_ob_serial += g_ob_serial == 0xFFFFFFFFu ? 2u : 1u;   /* 0 is the system's directories' */
        o->serial = g_ob_serial;
        o->name_ci = (attributes & VIBEOS_OBJ_CASE_INSENSITIVE) ? 1u : 0u;
        if (name) {
            for (i = 0; i < name->len; i++) {
                o->name[i] = name->chars[i];
            }
            o->name_len = name->len;
            o->parent = name->parent;
        }
        /* Its state before the lock goes, which is when the name is there for
         * anybody to open: a mutant created owned was, for a moment, a free
         * one another process could take (M-115). */
        if (init) {
            init(o, ctx);
        }
    }
    f->nt_ob = slot;
    *out = f;
    return VIBEOS_STATUS_SUCCESS;
}

uint32_t nt_ob_open(const vibeos_file_ops_t *ops, nt_name_t *name, vibeos_file_t **out) {
    int me = ks_current();
    uint32_t st, creator = me >= 0 ? ks_id(me)->tgid : 0u;
    uint32_t uid = creator != 0u ? vibeos_files_charge() : 0u;

    *out = 0;
    if (!name || name->len == 0u) {
        return VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD;
    }
    nt_ob_lock();
    st = resolve(name, ops == &g_nt_symlink_ops);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = ob_at(ops, name, creator, uid, out);
    }
    nt_ob_unlock();
    return st;
}

/* The last component of `name` into `e`, if the rest is the `dir` characters
 * at `in` and the separator. */
static int entry_in(const uint16_t *in, uint32_t dir, uint32_t (*at)(const void *, uint32_t), const void *name,
                    uint32_t len, nt_ob_entry_t *e) {
    uint32_t i, k = dir == 1u ? 1u : dir + 1u;   /* "\" is its own separator */

    if (len <= k || at(name, k - 1u) != '\\') {
        return 0;
    }
    for (i = 0; i < dir; i++) {
        if (at(name, i) != in[i]) {
            return 0;
        }
    }
    for (e->len = 0; k < len; k++) {
        if (at(name, k) == '\\') {
            return 0;   /* deeper than this */
        }
        e->name[e->len++] = (uint16_t)at(name, k);
    }
    return 1;
}

static uint32_t at_ascii(const void *s, uint32_t i) {
    return ((const uint8_t *)s)[i];
}

static uint32_t at_wide(const void *s, uint32_t i) {
    return ((const uint16_t *)s)[i];
}

int nt_ob_entry(const vibeos_file_t *f, uint32_t want, nt_ob_entry_t *out) {
    uint32_t i, n = 0, serial, euid = caller_euid();
    const nt_ob_t *d;
    int found = 0;

    nt_ob_lock();
    d = nt_ob_of(f);
    serial = d && !d->u.dir.system ? d->serial : 0u;
    for (i = 0; d && d->u.dir.system && !found && i < SYSTEM_NAMES; i++) {
        const char *s = g_system_names[i].path;

        if (entry_in(d->name, d->name_len, at_ascii, s, ascii_len(s), out) && n++ == want) {
            out->type = g_system_names[i].target ? "SymbolicLink" : "Directory";
            found = 1;
        }
    }
    for (i = 0; d && !found && i < g_ob_end; i++) {
        const nt_ob_t *o = &g_ob[i];
        const nt_type_t *t = o->used && o->file ? o->file->ops->nt_type : 0;

        /* The system's are above, open or not; a session's are its user's. */
        if (!t || o->name_len == 0u || o->parent != serial ||
            ((o->file->ops == &g_nt_directory_ops || o->file->ops == &g_nt_symlink_ops) && o->u.dir.system)) {
            continue;
        }
        if (d->u.dir.system && name_at_session(o) && o->owner_uid != euid) {
            continue;
        }
        if (entry_in(d->name, d->name_len, at_wide, o->name, o->name_len, out) && n++ == want) {
            out->type = t->name;
            found = 1;
        }
    }
    nt_ob_unlock();
    return found;
}

/* ---- access ------------------------------------------------------------------------ */

uint32_t nt_ob_authorize(const vibeos_file_t *f, uint32_t want, uint32_t mapped, uint32_t *granted) {
    const uint32_t others = VIBEOS_SYNCHRONIZE | VIBEOS_READ_CONTROL;
    int me = ks_current();
    uint32_t euid = (me >= 0 && ks_ps(me)) ? ks_ps(me)->cred.euid : 0u, owner;

    *granted = mapped;
    if (!f || f->nt_ob < 0 || euid == 0u) {
        return VIBEOS_STATUS_SUCCESS;
    }
    nt_ob_lock();
    owner = g_ob[f->nt_ob].owner_uid;
    /* The system's directories and links are everybody's to look in: who may
     * add a name to one is may_add's to say. */
    if ((f->ops == &g_nt_directory_ops || f->ops == &g_nt_symlink_ops) && g_ob[f->nt_ob].u.dir.system) {
        owner = euid;
    }
    nt_ob_unlock();
    if (owner == euid) {
        return VIBEOS_STATUS_SUCCESS;
    }
    if (want & VIBEOS_MAXIMUM_ALLOWED) {
        *granted = mapped & others;   /* the most it may have, not the type's all */
        return VIBEOS_STATUS_SUCCESS;
    }
    if (mapped & ~others) {
        return VIBEOS_STATUS_ACCESS_DENIED;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* Is `want` something an object of this type can be opened for? Not for
 * nothing, and not for rights the type does not have: the bits used to be
 * dropped, and the handle was good for less than its opener was told. */
uint32_t nt_rights_known(const vibeos_file_ops_t *ops, uint32_t want) {
    const uint32_t generic = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE | VIBEOS_GENERIC_EXECUTE |
                             VIBEOS_GENERIC_ALL | VIBEOS_MAXIMUM_ALLOWED;
    const uint32_t all = ops && ops->nt_type ? ops->nt_type->all_access : 0xFFFFFFFFu;

    if (want & VIBEOS_ACCESS_SYSTEM_SECURITY) {
        return VIBEOS_STATUS_PRIVILEGE_NOT_HELD;   /* SeSecurityPrivilege, which nobody has */
    }
    return want != 0u && (want & ~(all | generic | VIBEOS_SYNCHRONIZE)) == 0u ? VIBEOS_STATUS_SUCCESS
                                                                              : VIBEOS_STATUS_ACCESS_DENIED;
}

uint32_t nt_map_access(const vibeos_file_ops_t *ops, uint32_t want) {
    return nt_map_access_with(ops ? ops->nt_type : 0, want);
}

uint32_t nt_map_access_with(const nt_type_t *t, uint32_t want) {
    uint32_t all = t ? t->all_access : VIBEOS_STANDARD_RIGHTS_REQUIRED | VIBEOS_SYNCHRONIZE;
    uint32_t got = want & ~(VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE | VIBEOS_GENERIC_EXECUTE |
                            VIBEOS_GENERIC_ALL | VIBEOS_MAXIMUM_ALLOWED);

    if (want & VIBEOS_GENERIC_READ) {
        got |= t ? t->generic_read : 0u;
    }
    if (want & VIBEOS_GENERIC_WRITE) {
        got |= t ? t->generic_write : 0u;
    }
    if (want & VIBEOS_GENERIC_EXECUTE) {
        got |= t ? t->generic_execute : 0u;
    }
    if (want & (VIBEOS_GENERIC_ALL | VIBEOS_MAXIMUM_ALLOWED)) {
        /* Nothing here limits what a process may have of an object it can
         * name: security descriptors are the security plan's (SEC). */
        got |= all;
    }
    /* SYNCHRONIZE can be asked of any object, also of one whose type's "all"
     * leaves it out: a keyed event's does (WO-011). */
    return got & (all | VIBEOS_SYNCHRONIZE);
}

/* ---- handles ------------------------------------------------------------------------ */

uint32_t nt_handle_install(vibeos_file_t *f, uint32_t access, uint32_t attributes,
                           uint64_t *handle) {
    vibeos_procstate_t *ps;
    int me = ks_current();
    int fd;

    *handle = 0;
    ps = me >= 0 ? ks_ps(me) : 0;
    if (!ps) {
        vibeos_file_put(f);
        return VIBEOS_STATUS_INVALID_HANDLE;
    }
    ks_lock(&ps->files_lock, __func__);
    /* Not inherited unless asked: an NT handle crosses into a child only with
     * OBJ_INHERIT, where a Linux descriptor crosses unless it is marked. */
    fd = vibeos_fdtable_install(&ps->files, f,
                                (attributes & VIBEOS_OBJ_INHERIT) ? 0u : VIBEOS_FD_CLOEXEC, 0);
    if (fd >= 0) {
        (void)vibeos_fdtable_set_access(&ps->files, (uint64_t)fd, access);
    }
    ks_unlock(&ps->files_lock);
    if (fd < 0) {
        vibeos_file_put(f);
        return VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    }
    *handle = nt_handle_of_fd((uint32_t)fd);
    return VIBEOS_STATUS_SUCCESS;
}

/* The low two bits of a handle are the program's to mark it with: Windows never
 * looks at them (kernel32:sync), and neither does this. */
static int fd_of_handle(uint64_t h, uint32_t *fd) {
    if (h < 4u || h / 4u > (uint64_t)VIBEOS_FD_MAX) {
        return 0;
    }
    *fd = (uint32_t)(h / 4u - 1u);
    return 1;
}

static uint32_t handle_ref_in(vibeos_procstate_t *ps, uint64_t h, const vibeos_file_ops_t *ops, uint32_t need,
                              vibeos_file_t **out, uint32_t *granted);

uint32_t nt_handle_ref(uint64_t h, const vibeos_file_ops_t *ops, uint32_t need,
                       vibeos_file_t **out, uint32_t *granted) {
    int me = ks_current();

    return handle_ref_in(me < 0 ? 0 : ks_ps(me), h, ops, need, out, granted);
}

/* The same out of the table of `ps`, which the caller holds. */
static uint32_t handle_ref_in(vibeos_procstate_t *ps, uint64_t h, const vibeos_file_ops_t *ops, uint32_t need,
                              vibeos_file_t **out, uint32_t *granted) {
    vibeos_file_t *f;
    uint32_t fd, access;

    *out = 0;
    if (!fd_of_handle(h, &fd) || !ps) {
        return VIBEOS_STATUS_INVALID_HANDLE;
    }
    ks_lock(&ps->files_lock, __func__);
    f = vibeos_fdtable_get(&ps->files, fd);
    access = vibeos_fdtable_access(&ps->files, fd);
    vibeos_file_get(f);
    ks_unlock(&ps->files_lock);
    if (!f) {
        return VIBEOS_STATUS_INVALID_HANDLE;
    }
    if (ops && f->ops != ops) {
        vibeos_file_put(f);
        return VIBEOS_STATUS_OBJECT_TYPE_MISMATCH;
    }
    /* A descriptor the Linux side installed - a Windows program's standard
     * handles, inherited from its shell - carries no mask: its rights are the
     * ones its open mode gives, FILE_GENERIC_READ and FILE_GENERIC_WRITE. */
    if (access == 0u && !f->ops->nt_type) {
        uint32_t mode = f->flags & 3u;   /* O_RDONLY 0, O_WRONLY 1, O_RDWR 2 */
        access = (mode != 1u ? 0x00120089u : 0u) | (mode != 0u ? 0x00120116u : 0u);
    }
    if ((access & need) != need) {
        vibeos_file_put(f);
        return VIBEOS_STATUS_ACCESS_DENIED;
    }
    if (granted) {
        *granted = access;
    }
    *out = f;
    return VIBEOS_STATUS_SUCCESS;
}

/* NtClose(Handle). The pseudo-handles name the caller and close nothing, and a
 * handle its program protected is closed by its process's end alone. */
uint32_t nt_close_handle(uint64_t h) {
    vibeos_procstate_t *ps;
    vibeos_file_t *f;
    uint32_t fd;
    int me = ks_current(), kept;

    if (h == VIBEOS_NT_CURRENT_PROCESS || h == VIBEOS_NT_CURRENT_THREAD) {
        return VIBEOS_STATUS_SUCCESS;
    }
    if (!fd_of_handle(h, &fd) || me < 0 || (ps = ks_ps(me)) == 0) {
        return VIBEOS_STATUS_INVALID_HANDLE;
    }
    ks_lock(&ps->files_lock, __func__);
    kept = (vibeos_fdtable_flags(&ps->files, fd) & VIBEOS_FD_PROTECTED) != 0u;
    f = kept ? 0 : vibeos_fdtable_remove(&ps->files, fd);
    ks_unlock(&ps->files_lock);
    if (!f) {
        return kept ? VIBEOS_STATUS_HANDLE_NOT_CLOSABLE : VIBEOS_STATUS_INVALID_HANDLE;
    }
    vibeos_file_closed(f);   /* the same rules as a Linux close (#261) */
    vibeos_file_put(f);   /* after the lock: the last reference may do work */
    return VIBEOS_STATUS_SUCCESS;
}

static long nt_close(uint64_t h) {
    return NT_STATUS(nt_close_handle(h));
}

/* NtDuplicateObject(SourceProcess, SourceHandle, TargetProcess, TargetHandle,
 * DesiredAccess, HandleAttributes, Options), within the calling process: the
 * other processes a handle can be duplicated into are W6's. */
/* A handle for `f` in another process's table, taking over the caller's
 * reference. The table is still in use or it is refused: one closed by its
 * process's last thread would keep the reference for ever. A status. */
static uint32_t nt_handle_install_in(vibeos_procstate_t *ps, vibeos_file_t *f, uint32_t access,
                                     uint32_t attributes, uint64_t *handle) {
    int fd = -1;

    *handle = 0;
    ks_lock(&ps->files_lock, __func__);
    if (__atomic_load_n(&ps->files_users, __ATOMIC_ACQUIRE) != 0u) {
        fd = vibeos_fdtable_install(&ps->files, f,
                                    (attributes & VIBEOS_OBJ_INHERIT) ? 0u : VIBEOS_FD_CLOEXEC, 0);
        if (fd >= 0) {
            (void)vibeos_fdtable_set_access(&ps->files, (uint64_t)fd, access);
        }
    }
    ks_unlock(&ps->files_lock);
    if (fd < 0) {
        vibeos_file_put(f);
        return VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    }
    *handle = ((uint64_t)fd + 1u) * 4u;
    return VIBEOS_STATUS_SUCCESS;
}

/* Undo nt_handle_install_in: handle `h` out of `ps`'s table, if it still
 * holds `f` - the process may have closed it and had the number reused in
 * between, and then the slot is its own. Nor one it protected from closing. */
void nt_handle_uninstall_in(vibeos_procstate_t *ps, uint64_t h, const vibeos_file_t *f) {
    vibeos_file_t *g = 0;
    uint32_t fd;

    if (!fd_of_handle(h, &fd)) {
        return;
    }
    ks_lock(&ps->files_lock, __func__);
    if (vibeos_fdtable_get(&ps->files, fd) == f &&
        !(vibeos_fdtable_flags(&ps->files, fd) & VIBEOS_FD_PROTECTED)) {
        g = vibeos_fdtable_remove(&ps->files, fd);
    }
    ks_unlock(&ps->files_lock);
    if (g) {
        vibeos_file_put(g);   /* after the lock: the last reference may do work */
    }
}

/* A handle duplicated into its own process and closed by that is the same
 * number, with the rights and the inheritance asked for: Windows closes the
 * source first and gives its place out again, and programs count on it
 * (kernel32:process). 0 if it is not to be closed, or is `f` no more. */
static int handle_renew(uint64_t h, const vibeos_file_t *f, uint32_t access, uint32_t attributes) {
    vibeos_procstate_t *ps = ks_ps(ks_current());
    uint32_t fd;
    int done;

    if (!ps || !fd_of_handle(h, &fd)) {
        return 0;
    }
    ks_lock(&ps->files_lock, __func__);
    done = vibeos_fdtable_get(&ps->files, fd) == f &&
           !(vibeos_fdtable_flags(&ps->files, fd) & VIBEOS_FD_PROTECTED);
    if (done) {
        (void)vibeos_fdtable_set_flags(&ps->files, fd, (attributes & VIBEOS_OBJ_INHERIT) ? 0u : VIBEOS_FD_CLOEXEC);
        (void)vibeos_fdtable_set_access(&ps->files, fd, access);
    }
    ks_unlock(&ps->files_lock);
    return done;
}

/* NtDuplicateObject: from this process or another, into this one or another;
 * either other one is named by a handle with PROCESS_DUP_HANDLE (W6, and the
 * source since WO-014). */
static long duplicate_object(uint64_t src_proc, uint64_t src, uint64_t dst_proc,
                             uint64_t dst_u, uint64_t want, uint64_t attributes,
                             uint64_t options) {
    vibeos_file_t *f;
    vibeos_procstate_t *other = 0, *from = 0;
    uint32_t granted = 0, st;
    uint64_t h = 0;

    if (src_proc != VIBEOS_NT_CURRENT_PROCESS) {
        st = nt_process_ps_get(src_proc, 0x0040u /* PROCESS_DUP_HANDLE */, &from);
        if (st != VIBEOS_STATUS_SUCCESS) {
            return NT_STATUS(st);
        }
        if (from == ks_ps(ks_current())) {
            ks_procstate_put(from);
            from = 0;
        }
    }
    if (dst_proc != VIBEOS_NT_CURRENT_PROCESS && dst_u != 0u) {
        st = nt_process_ps_get(dst_proc, 0x0040u /* PROCESS_DUP_HANDLE */, &other);
        if (st != VIBEOS_STATUS_SUCCESS) {
            if (from) {
                ks_procstate_put(from);
            }
            return NT_STATUS(st);
        }
        if (other == ks_ps(ks_current())) {
            ks_procstate_put(other);   /* a handle to oneself: the same table */
            other = 0;
        }
    }
    if (!from && (src == VIBEOS_NT_CURRENT_PROCESS || src == VIBEOS_NT_CURRENT_THREAD)) {
        /* A pseudo-handle, for a real one: how a thread gives another a handle
         * to itself. It holds every right, and there is nothing to close. */
        st = src == VIBEOS_NT_CURRENT_PROCESS ? nt_process_self(&f) : nt_thread_self(&f);
        granted = st == VIBEOS_STATUS_SUCCESS ? f->ops->nt_type->all_access : 0u;
        options &= ~(uint64_t)VIBEOS_DUPLICATE_CLOSE_SOURCE;
    } else {
        st = from ? handle_ref_in(from, src, 0, 0, &f, &granted) : nt_handle_ref(src, 0, 0, &f, &granted);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        if (other) {
            ks_procstate_put(other);
        }
        if (from) {
            ks_procstate_put(from);
        }
        return NT_STATUS(st);
    }
    if (dst_u != 0u) {
        uint32_t access = (options & VIBEOS_DUPLICATE_SAME_ACCESS)
                              ? granted : nt_map_access(f->ops, (uint32_t)want);

        /* Never more than the source had (#170): a child handed a handle
         * limited to SYNCHRONIZE duplicated it with EVENT_ALL_ACCESS. With no
         * descriptor to judge a wider request by, it is refused. */
        if (!(options & VIBEOS_DUPLICATE_SAME_ACCESS)) {
            /* A bit that is no right of the type: refused, not dropped. */
            const int unknown = f->ops->nt_type && want != 0u &&
                                nt_rights_known(f->ops, (uint32_t)want) != VIBEOS_STATUS_SUCCESS;

            if (((uint32_t)want & VIBEOS_MAXIMUM_ALLOWED) && !unknown) {
                access &= granted;
            } else if (unknown || (access & ~granted) != 0u) {
                vibeos_file_put(f);
                if (other) {
                    ks_procstate_put(other);
                }
                if (from) {
                    ks_procstate_put(from);
                }
                return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
            }
        }
        if (!other && !from && (options & VIBEOS_DUPLICATE_CLOSE_SOURCE)) {
            if (nt_copy_out(dst_u, &src, sizeof(src)) != 0) {
                vibeos_file_put(f);
                return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
            }
            if (handle_renew(src, f, access, (uint32_t)attributes)) {
                vibeos_file_put(f);
                return NT_STATUS(VIBEOS_STATUS_SUCCESS);
            }
        }
        vibeos_file_get(f);   /* the new handle's own */
        st = other ? nt_handle_install_in(other, f, access, (uint32_t)attributes, &h)
                   : nt_handle_install(f, access, (uint32_t)attributes, &h);
        if (st == VIBEOS_STATUS_SUCCESS &&
            nt_copy_out(dst_u, &h, sizeof(h)) != 0) {
            /* A handle nobody was told the number of is one nobody closes:
             * taken back from the table it went into, which in another
             * process is that process's - the caller's nt_close_handle would
             * close an unrelated handle of its own (issue #158). */
            if (other) {
                nt_handle_uninstall_in(other, h, f);
            } else {
                (void)nt_close_handle(h);
            }
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        }
    } else {
        st = VIBEOS_STATUS_SUCCESS;   /* nowhere to put it: only the close below */
    }
    if (st == VIBEOS_STATUS_SUCCESS && (options & VIBEOS_DUPLICATE_CLOSE_SOURCE)) {
        if (from) {
            nt_handle_uninstall_in(from, src, f);   /* that process's, not our handle of the same number */
        } else {
            (void)nt_close_handle(src);
        }
    }
    vibeos_file_put(f);
    if (other) {
        ks_procstate_put(other);
    }
    if (from) {
        ks_procstate_put(from);
    }
    return NT_STATUS(st);
}

/* A duplicate that was refused leaves 0 for its handle. */
static long nt_duplicate_object(uint64_t src_proc, uint64_t src, uint64_t dst_proc,
                                uint64_t dst_u, uint64_t want, uint64_t attributes,
                                uint64_t options) {
    const uint64_t none = 0;
    const long r = duplicate_object(src_proc, src, dst_proc, dst_u, want, attributes, options);

    if (r != NT_STATUS(VIBEOS_STATUS_SUCCESS) && dst_u != 0u) {
        (void)nt_copy_out(dst_u, &none, sizeof(none));
    }
    return r;
}

static void ob_put32(uint8_t *b, uint32_t at, uint32_t v) {
    uint32_t i;

    for (i = 0; i < 4u; i++) {
        b[at + i] = (uint8_t)(v >> (8u * i));
    }
}

/* A UNICODE_STRING at `at` whose characters are `n` bytes, terminated, at
 * `out + chars` in the program: where they will be copied to. */
static void ob_ustring(uint8_t *b, uint32_t at, uint64_t out, uint32_t chars, uint32_t n) {
    const uint64_t p = out + chars;

    b[at] = (uint8_t)n;
    b[at + 1u] = (uint8_t)(n >> 8);
    b[at + 2u] = (uint8_t)(n + 2u);
    b[at + 3u] = (uint8_t)((n + 2u) >> 8);
    ob_put32(b, at + 4u, 0);
    ob_put32(b, at + 8u, (uint32_t)p);
    ob_put32(b, at + 12u, (uint32_t)(p >> 32));
}

/* The name of the object `f` is, into `out`: its size in bytes, 0 for none. */
static uint32_t ob_name(const vibeos_file_t *f, uint8_t *out, uint32_t cap) {
    uint32_t n = 0, i;
    nt_ob_t *o;

    if (!f->ops->nt_type) {
        return nt_file_object_name(f, out, cap);
    }
    if (f->ops == &g_nt_key_ops) {
        return nt_key_object_name(f, out, cap);
    }
    nt_ob_lock();
    o = nt_ob_of(f);
    if (o) {
        n = 2u * o->name_len;
        for (i = 0; i < o->name_len && 2u * i + 1u < cap; i++) {
            out[2u * i] = (uint8_t)o->name[i];
            out[2u * i + 1u] = (uint8_t)(o->name[i] >> 8);
        }
    }
    nt_ob_unlock();
    return n;
}

#define OB_BASIC 0u
#define OB_NAME 1u
#define OB_TYPE 2u
#define OB_HANDLE_FLAGS 4u
#define OB_BASIC_SIZE 56u
#define OB_TYPE_SIZE 104u

/* NtQueryObject(Handle, Class, Information, Length, ReturnLength): of any
 * handle, whatever it was granted (WO-090). The basic class says the granted
 * mask, how many hold the object and how long its name and type records are;
 * a security descriptor there is none of. */
static long nt_query_object(uint64_t h, uint64_t cls, uint64_t out, uint64_t len, uint64_t ret_u) {
    uint8_t b[OB_TYPE_SIZE + 2u * VIBEOS_FILE_PATH + 64u];
    uint32_t granted = 0, need = 0, n, i, fd, flags = 0, st;
    vibeos_procstate_t *ps;
    const nt_type_t *t;
    vibeos_file_t *f;

    if ((uint32_t)cls != OB_BASIC && (uint32_t)cls != OB_NAME && (uint32_t)cls != OB_TYPE &&
        (uint32_t)cls != OB_HANDLE_FLAGS) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    st = nt_handle_ref(h, 0, 0, &f, &granted);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    for (i = 0; i < sizeof(b); i++) {
        b[i] = 0;
    }
    if (fd_of_handle(h, &fd) && (ps = ks_ps(ks_current())) != 0) {
        ks_lock(&ps->files_lock, __func__);
        flags = vibeos_fdtable_flags(&ps->files, fd);
        ks_unlock(&ps->files_lock);
    }
    t = f->ops->nt_type ? f->ops->nt_type : nt_file_nt_type();
    for (n = 0; t->name[n]; n++) {
    }
    switch ((uint32_t)cls) {
        case OB_BASIC: {
            uint32_t name = ob_name(f, b, 0);

            need = OB_BASIC_SIZE;
            ob_put32(b, 0, (flags & VIBEOS_FD_CLOEXEC) ? 0u : VIBEOS_OBJ_INHERIT);
            ob_put32(b, 4u, granted);
            ob_put32(b, 8u, __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE) - 1u);   /* less this call's own */
            ob_put32(b, 12u, __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE));
            ob_put32(b, 36u, name ? 16u + name + 2u : 0u);
            ob_put32(b, 40u, OB_TYPE_SIZE + 2u * n + 2u);
            break;
        }
        case OB_NAME: {
            uint32_t name = ob_name(f, b + 16u, (uint32_t)sizeof(b) - 18u);

            if (name > sizeof(b) - 18u) {
                vibeos_file_put(f);
                return NT_STATUS(VIBEOS_STATUS_INSUFFICIENT_RESOURCES);
            }
            need = 16u;   /* no name: an empty string, and nowhere */
            if (name != 0u) {
                need = 16u + name + 2u;
                ob_ustring(b, 0, out, 16u, name);
            }
            break;
        }
        case OB_TYPE:
            need = OB_TYPE_SIZE + 2u * n + 2u;
            ob_ustring(b, 0, out, OB_TYPE_SIZE, 2u * n);
            ob_put32(b, 68u, t->generic_read);
            ob_put32(b, 72u, t->generic_write);
            ob_put32(b, 76u, t->generic_execute);
            ob_put32(b, 80u, t->all_access);
            ob_put32(b, 84u, t->all_access | t->valid_more);
            for (i = 0; i < n; i++) {
                b[OB_TYPE_SIZE + 2u * i] = (uint8_t)t->name[i];
            }
            break;
        default:
            need = 2u;
            b[0] = (flags & VIBEOS_FD_CLOEXEC) ? 0u : 1u;      /* Inherit */
            b[1] = (flags & VIBEOS_FD_PROTECTED) ? 1u : 0u;    /* ProtectFromClose */
            break;
    }
    vibeos_file_put(f);
    if (ret_u != 0u && nt_copy_out(ret_u, &need, sizeof(need)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if ((uint32_t)len < need) {
        return NT_STATUS((uint32_t)cls == OB_NAME && (uint32_t)len >= 16u ? VIBEOS_STATUS_BUFFER_OVERFLOW
                                                                        : VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    return NT_STATUS(nt_copy_out(out, b, need) != 0 ? VIBEOS_STATUS_ACCESS_VIOLATION : VIBEOS_STATUS_SUCCESS);
}

/* NtSetInformationObject(Handle, Class, Information, Length): whether a handle is
 * inherited and whether it may be closed, which is all the calls there are
 * set. A pseudo-handle is in no table and has neither. */
static long nt_set_information_object(uint64_t h, uint64_t cls, uint64_t in, uint64_t len) {
    vibeos_procstate_t *ps = ks_ps(ks_current());
    uint8_t b[2];
    uint32_t fd;
    int done;

    if ((uint32_t)cls != OB_HANDLE_FLAGS) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if ((uint32_t)len != sizeof(b)) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    if (nt_copy_in(b, in, sizeof(b)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (!ps || !fd_of_handle(h, &fd)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_HANDLE);
    }
    ks_lock(&ps->files_lock, __func__);
    done = vibeos_fdtable_get(&ps->files, fd) != 0 &&
           vibeos_fdtable_set_flags(&ps->files, fd, (b[0] ? 0u : VIBEOS_FD_CLOEXEC) |
                                                        (b[1] ? VIBEOS_FD_PROTECTED : 0u)) == 0;
    ks_unlock(&ps->files_lock);
    return NT_STATUS(done ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_INVALID_HANDLE);
}

#define NT_OBJECT_SERVICES(X) \
    X(VIBEOS_NT_NR_NtSetInformationObject, NtSetInformationObject, FCNTL, PTRS(NT_IN_BUF(2, 3)), \
      nt_set_information_object(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3))) \
    X(VIBEOS_NT_NR_NtQueryObject, NtQueryObject, FCNTL, PTRS(NT_OUT_BUF(2, 3), OUT_OPT(4, 4)), \
      nt_query_object(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3), ARG(4))) \
    X(VIBEOS_NT_NR_NtClose, NtClose, CLOSE, NOPTR, nt_close(ARG(0))) \
    X(VIBEOS_NT_NR_NtDuplicateObject, NtDuplicateObject, DUP, \
      PTRS(OUT_OPT(3, 8)), \
      nt_duplicate_object(ARG(0), ARG(1), ARG(2), ARG(3), NT_ARG32(4), NT_ARG32(5), NT_ARG32(6)))

NT_DEFINE_SERVICES(object, NT_OBJECT_SERVICES)
