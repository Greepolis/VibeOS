/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vsh's line editor (docs/shell/s4.md step 4).
 *
 * The line is redrawn from where it starts, in rows counted relative to the
 * cursor, so a line longer than the screen survives the screen scrolling under
 * it. Typing at the end of a line that does not reach the margin prints the
 * byte alone: anything reading the terminal sees what was typed, once. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibeos/ucs.h"
#include "vsh_edit.h"

#define CTRL(x) ((unsigned char)((x) & 0x1f))
#define VSH_LIST_MAX 200u

static char *copy_of(const char *s) {
    size_t n = strlen(s) + 1u;
    char *p = malloc(n);

    if (!p) {
        (void)!fputs("vsh: out of memory\n", stderr);
        exit(2);
    }
    memcpy(p, s, n);
    return p;
}

/* ---- history ---------------------------------------------------------------- */

int vsh_hist_add(vsh_hist_t *h, const char *line) {
    if (!line[0] || (h->n > 0u && strcmp(h->items[h->n - 1u], line) == 0)) {
        return 0;
    }
    if (h->n == VSH_HIST_MAX) {
        free(h->items[0]);
        memmove(h->items, h->items + 1, (VSH_HIST_MAX - 1u) * sizeof(h->items[0]));
        h->n--;
    }
    h->items[h->n++] = copy_of(line);
    return 1;
}

void vsh_hist_clear(vsh_hist_t *h) {
    size_t i;

    for (i = 0; i < h->n; i++) {
        free(h->items[i]);
    }
    h->n = 0;
}

void vsh_names_add(vsh_names_t *l, const char *name) {
    size_t i;

    for (i = 0; i < l->n; i++) {
        if (strcmp(l->items[i], name) == 0) {
            return;     /* the same program in two PATH directories */
        }
    }
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2u : 32u;
        char **p = realloc(l->items, cap * sizeof(*p));

        if (!p) {
            (void)!fputs("vsh: out of memory\n", stderr);
            exit(2);
        }
        l->items = p;
        l->cap = cap;
    }
    l->items[l->n++] = copy_of(name);
}

static void names_free(vsh_names_t *l) {
    size_t i;

    for (i = 0; i < l->n; i++) {
        free(l->items[i]);
    }
    free(l->items);
    l->items = 0;
    l->n = l->cap = 0;
}

/* ---- the text --------------------------------------------------------------- */

static int is_cont(char c) {
    return ((unsigned char)c & 0xC0u) == 0x80u;
}

/* The columns of the character at s, and its bytes in *step, at most n. One cut
 * short is one column, as the mark a terminal draws for it. */
static size_t char_width(const char *s, size_t n, size_t *step) {
    const unsigned char c = (unsigned char)s[0];
    uint32_t cp = c >= 0xF0u ? c & 7u : c >= 0xE0u ? c & 15u : c & 31u;
    size_t need = c >= 0xF0u ? 4u : c >= 0xE0u ? 3u : c >= 0xC0u ? 2u : 1u, i;

    for (i = 1; i < need && i < n && is_cont(s[i]); i++) {
        cp = cp << 6 | ((unsigned char)s[i] & 0x3Fu);
    }
    *step = i;
    return need == 1u ? !is_cont(s[0]) : i < need ? 1u : vibeos_ucs_width(cp);
}

/* The cell after s, printed from cell `at` of rows of `cols`: a wide character
 * that does not fit at a row's end goes to the next and leaves a cell. Colours
 * take none. */
static size_t cells(size_t at, const char *s, size_t n, size_t cols) {
    size_t i = 0, step;

    while (i < n) {
        size_t w;

        if (s[i] == '\x1b' && i + 1u < n && s[i + 1u] == '[') {
            while (i < n && s[i] != 'm') {
                i++;
            }
            i++;
            continue;
        }
        w = char_width(s + i, n - i, &step);
        at += (w == 2u && at % cols == cols - 1u) + w;
        i += step;
    }
    return at;
}

static size_t width(const char *s, size_t n) {
    return cells(0, s, n, (size_t)-1);
}

/* A name's control characters are shown as '?': a directory's name is anybody's
 * to choose, and one with an escape in it would be a command to the terminal of
 * whoever walks in. */
static void plain_name(char *out, size_t cap, const char *s) {
    size_t k = 0;

    for (; *s && k + 1u < cap; s++) {
        out[k++] = (unsigned char)*s < 0x20u || *s == 0x7f ? '?' : *s;
    }
    out[k] = 0;
}

void vsh_prompt(char *out, size_t cap, const char *user, const char *cwd, size_t cols, int status, int colour) {
    char dir[128], who[24], code[32] = "";
    int root = strcmp(user, "root") == 0;
    size_t n = strlen(cwd), room = cols / 2u, w = width(cwd, n);
    const char *cut = "";

    room = room > 100u ? 100u : room < 8u ? 8u : room;
    if (w > room || n >= sizeof(dir)) {
        cut = "...";
        while (w > room - 3u || n >= sizeof(dir)) {     /* whole characters, from the front */
            do {
                cwd++;
                n--;
            } while (is_cont(*cwd));
            w = width(cwd, n);
        }
    }
    plain_name(dir, sizeof(dir), cwd);
    if (!colour) {
        snprintf(out, cap, "%s%s %c ", cut, dir, root ? '#' : '>');
        return;
    }
    /* Three fields on coloured grounds, the user's only where there is room:
     * who, in Giano's two colours - root is the other face -, where, and, after
     * a command that failed, its status. */
    who[0] = 0;
    if (cols >= 50u) {
        plain_name(who, sizeof(who), user);
    }
    /* 126 and 127 are the shell's own: it has just said why, in words. */
    if (status != 0 && status != 126 && status != 127) {
        snprintf(code, sizeof(code), "\x1b[30;41m %d ", status);
    }
    snprintf(out, cap, "%s%s%s%s\x1b[96;48;5;236m %s%s %s\x1b[0m %s\x1b[0m ",
             who[0] ? (root ? "\x1b[30;45m" : "\x1b[30;46m") : "", who[0] ? " " : "", who, who[0] ? " " : "",
             cut, dir, code, root ? "\x1b[1;33m#" : "\x1b[1;35m\xe2\x9d\xaf");
}

static void reserve(vsh_edit_t *e, size_t more) {
    if (e->len + more + 1u > e->cap) {
        size_t cap = (e->len + more + 1u) * 2u;
        char *p = realloc(e->b, cap);

        if (!p) {
            (void)!fputs("vsh: out of memory\n", stderr);
            exit(2);
        }
        e->b = p;
        e->cap = cap;
    }
}

static void set_text(vsh_edit_t *e, const char *s) {
    size_t n = strlen(s);

    e->len = 0;
    reserve(e, n);
    memcpy(e->b, s, n + 1u);
    e->len = e->pos = n;
}

static void insert(vsh_edit_t *e, const char *s, size_t n) {
    reserve(e, n);
    memmove(e->b + e->pos + n, e->b + e->pos, e->len - e->pos + 1u);
    memcpy(e->b + e->pos, s, n);
    e->pos += n;
    e->len += n;
}

static void cut(vsh_edit_t *e, size_t from, size_t to) {
    memmove(e->b + from, e->b + to, e->len - to + 1u);
    e->len -= to - from;
    e->pos = from;
}

static size_t prev_char(const vsh_edit_t *e, size_t p) {
    if (p > 0u) {
        p--;
        while (p > 0u && is_cont(e->b[p])) {
            p--;
        }
    }
    return p;
}

static size_t next_char(const vsh_edit_t *e, size_t p) {
    if (p < e->len) {
        p++;
        while (p < e->len && is_cont(e->b[p])) {
            p++;
        }
    }
    return p;
}

/* A letter of any alphabet counts: `perché` is one word to Ctrl+Right. */
static int in_word(char c) {
    unsigned char u = (unsigned char)c;

    return u >= 0x80u || u == '_' || (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') ||
           (u >= 'A' && u <= 'Z');
}

static size_t word_left(const vsh_edit_t *e, size_t p) {
    while (p > 0u && !in_word(e->b[p - 1u])) {
        p--;
    }
    while (p > 0u && in_word(e->b[p - 1u])) {
        p--;
    }
    return p;
}

static size_t word_right(const vsh_edit_t *e, size_t p) {
    while (p < e->len && !in_word(e->b[p])) {
        p++;
    }
    while (p < e->len && in_word(e->b[p])) {
        p++;
    }
    return p;
}

/* ---- the screen ------------------------------------------------------------- */

static void csi(vsh_edit_t *e, size_t n, char what) {
    char t[32];

    if (n > 0u) {
        int k = snprintf(t, sizeof(t), "\x1b[%zu%c", n, what);

        vsh_sb_putn(&e->out, t, (size_t)k);
    }
}

/* ---- colours ---------------------------------------------------------------------- */

enum { C_PLAIN, C_COMMAND, C_UNKNOWN, C_KEYWORD, C_STRING, C_OPTION, C_OPERATOR, C_VARIABLE, C_COMMENT };

/* The terminal's own sixteen, so a theme changes these too. */
static void pen(vsh_edit_t *e, int cls) {
    static const char *const sgr[] = {
        "\x1b[0m", "\x1b[0;1;32m", "\x1b[0;91m", "\x1b[0;1;35m", "\x1b[0;33m",
        "\x1b[0;36m", "\x1b[0;35m", "\x1b[0;96m", "\x1b[0;90m",
    };

    if (e->pen != cls) {
        vsh_sb_puts(&e->out, sgr[cls]);
        e->pen = cls;
    }
}

static char *word_text(const char *s, size_t n);

/* Every byte of the line gets its colour in `cls`. Not the parser: a line being
 * typed is seldom one it would take, and a colour that is wrong is only that. */
static void classify(vsh_edit_t *e) {
    size_t i = 0;
    int command = 1;        /* the next word is one */

    if (e->cls_cap < e->cap) {
        unsigned char *p = realloc(e->cls, e->cap);

        if (!p) {
            (void)!fputs("vsh: out of memory\n", stderr);
            exit(2);
        }
        e->cls = p;
        e->cls_cap = e->cap;
    }
    memset(e->cls, C_PLAIN, e->len);
    while (i < e->len) {
        size_t start = i;
        char quote = 0;

        if (e->b[i] == ' ' || e->b[i] == '\t') {
            i++;
            continue;
        }
        if (e->b[i] == '#') {
            memset(e->cls + i, C_COMMENT, e->len - i);
            return;
        }
        if (strchr("|;&()<>", e->b[i])) {
            command |= e->b[i] != '<' && e->b[i] != '>' && e->b[i] != ')';
            e->cls[i++] = C_OPERATOR;
            continue;
        }
        while (i < e->len && (quote || !strchr(" \t|;&()<>", e->b[i]))) {
            char c = e->b[i];

            if (quote) {
                e->cls[i] = C_STRING;
                quote = c == quote ? 0 : quote;
            } else if (c == '\'' || c == '"') {
                e->cls[i] = C_STRING;
                quote = c;
            } else if (c == '\\' && i + 1u < e->len) {
                i++;
            } else if (c == '$') {
                e->cls[i] = C_VARIABLE;
                while (i + 1u < e->len && in_word(e->b[i + 1u])) {
                    e->cls[++i] = C_VARIABLE;
                }
            }
            i++;
        }
        /* A brace is structure only alone, as the parser has it. */
        if (i - start == 1u && (e->b[start] == '{' || e->b[start] == '}')) {
            e->cls[start] = C_OPERATOR;
            command = 1;
            continue;
        }
        if (command) {
            size_t k = start;
            char *w = word_text(e->b + start, i - start);
            vsh_is_t kind = e->b[start] == '$' ? VSH_IS_PART : e->word(e->complete_user, w);

            free(w);
            while (k < i && in_word(e->b[k])) {
                k++;
            }
            if (k > start && k < i && e->b[k] == '=') {
                continue;       /* X=1 before the program it is for */
            }
            /* Half a name is no mistake while its end is being typed. */
            if (kind == VSH_IS_PART && !(i == e->len && e->pos == e->len) && e->b[start] != '$' &&
                !memchr(e->b + start, '/', i - start)) {
                kind = VSH_IS_NOTHING;
            }
            if (kind != VSH_IS_PART) {
                memset(e->cls + start, kind == VSH_IS_COMMAND   ? C_COMMAND
                                       : kind == VSH_IS_KEYWORD ? C_KEYWORD
                                                                  : C_UNKNOWN,
                       i - start);
            }
            /* `else if`; what follows any other keyword is not a command. */
            command = kind == VSH_IS_KEYWORD && i - start == 4u && e->b[start + 1u] == 'l';
        } else if (e->b[start] == '-') {
            size_t k;

            for (k = start; k < i && e->cls[k] == C_PLAIN && e->b[k] != '='; k++) {
                e->cls[k] = C_OPTION;
            }
        }
    }
}

static void put_line(vsh_edit_t *e) {
    size_t i, from = 0;

    if (!e->word) {
        vsh_sb_putn(&e->out, e->b, e->len);
        return;
    }
    classify(e);
    for (i = 1; i <= e->len; i++) {
        if (i == e->len || e->cls[i] != e->cls[from]) {
            pen(e, e->cls[from]);
            vsh_sb_putn(&e->out, e->b + from, i - from);
            from = i;
        }
    }
    pen(e, C_PLAIN);
}

static size_t word_start(const vsh_edit_t *e, int *first);

/* Without a line in history: the shortest name the last word could be, so a word
 * that is one already gets nothing. Kept, because it is asked for more than once
 * a key and a look at PATH is not free. */
static const char *guess_word(vsh_edit_t *e) {
    vsh_names_t l = {0, 0, 0};
    const char *best = 0, *p;
    size_t start, i;
    int first = 0;

    if (e->guess && e->len >= e->guess_from && strncmp(e->guess, e->b, e->len) == 0) {
        return e->guess[e->len] ? e->guess + e->len : 0;
    }
    /* What is on the screen may be the end of the one freed here, and the next can
     * be given the same address: whoever compares the two must find them different. */
    if (e->ghost) {
        e->ghost = "";
    }
    free(e->guess);
    e->guess = copy_of(e->b);
    e->guess_from = e->len;
    start = word_start(e, &first);
    if (!e->complete || start == e->len || strpbrk(e->b + start, "'\"\\$*?[")) {
        return 0;
    }
    e->complete(e->complete_user, e->b + start, first, &l);
    for (i = 0; i < l.n; i++) {
        size_t n = strlen(l.items[i]);

        /* One that would need quotes is Tab's to put in. */
        for (p = l.items[i]; (unsigned char)*p > 0x20u && *p != 0x7f && !strchr("'\"$\\;|&()<>*?[]{}%#~=", *p); p++) {
        }
        if (!*p && (!best || n < strlen(best) || (n == strlen(best) && strcmp(l.items[i], best) < 0))) {
            best = l.items[i];
        }
    }
    if (best && strncmp(best, e->b + start, e->len - start) == 0) {
        vsh_sb_t o = {0, 0, 0};

        vsh_sb_putn(&o, e->b, start);
        vsh_sb_puts(&o, best);
        free(e->guess);
        e->guess = copy_of(o.b);
        vsh_sb_free(&o);
    }
    names_free(&l);
    return e->guess[e->len] ? e->guess + e->len : 0;
}

/* Whether a line of history begins with a command there is: one mistyped is kept
 * for Up to bring back and be mended, and not to be offered. */
static int was_command(vsh_edit_t *e, const char *line) {
    size_t n = strcspn(line, " \t|;&()<>");
    char *w;
    int ok;

    if (n < e->len || n == 0u || line[0] == '$' || memchr(line, '=', n)) {
        return 1;       /* its name is typed already and has its colour, or is not the first word */
    }
    w = word_text(line, n);
    ok = e->word(e->complete_user, w) != VSH_IS_NOTHING;
    free(w);
    return ok;
}

/* The rest of the newest line of history that begins with this one; without one,
 * of the command or the file being named. Null for neither. */
static const char *suggestion(vsh_edit_t *e) {
    size_t i;

    if (!e->word || e->hurry || e->searching || e->menu_on || e->len == 0u || e->pos != e->len || e->hist_at != e->hist->n) {
        return 0;
    }
    for (i = e->hist->n; i > 0u; i--) {
        const char *s = e->hist->items[i - 1u], *p;

        if (strncmp(s, e->b, e->len) == 0 && s[e->len] && was_command(e, s)) {
            for (p = s; (unsigned char)*p >= 0x20u && *p != 0x7f; p++) {
            }
            return *p || is_cont(s[e->len]) ? 0 : s + e->len;
        }
    }
    return is_cont(e->b[e->len - 1u]) || (unsigned char)e->b[e->len - 1u] >= 0xC0u ? 0 : guess_word(e);
}

/* It never wraps: as much as the row has room for. */
static void put_ghost(vsh_edit_t *e, size_t total) {
    const char *s = suggestion(e);
    size_t room = e->cols - total % e->cols - 1u, n = 0, step, w;

    e->ghost = 0;
    if (!s || total % e->cols == 0u || room == 0u) {
        return;
    }
    while (s[n] && (w = char_width(s + n, strlen(s + n), &step)) <= room) {
        room -= w;
        n += step;
    }
    pen(e, C_COMMENT);
    vsh_sb_putn(&e->out, s, n);
    pen(e, C_PLAIN);
    e->ghost = s;
}

/* ---- Tab's menu --------------------------------------------------------------------- */

/* A name as the menu shows it: without the directory they all share. */
static const char *menu_label(const char *name, size_t *n) {
    size_t len = strlen(name), at = len > 1u && name[len - 1u] == '/' ? len - 1u : len;

    while (at > 0u && name[at - 1u] != '/') {
        at--;
    }
    *n = len - at;
    return name + at;
}

/* Under the line, framed, a window of rows that holds the chosen one. The rows it
 * took. */
static size_t put_menu(vsh_edit_t *e) {
    size_t i, k, widest = 1, rows, top, shown, inner;
    size_t most = e->rows / 2u > 10u ? 8u : e->rows / 2u > 3u ? e->rows / 2u - 2u : 1u;
    char t[48];

    for (i = 0; i < e->menu.n; i++) {
        size_t n, w;
        const char *s = menu_label(e->menu.items[i], &n);

        w = width(s, n);
        widest = w > widest ? w : widest;
    }
    widest = widest + 5u > e->cols ? e->cols - 5u : widest;
    e->menu_per_row = (e->cols - 3u) / (widest + 2u);
    e->menu_per_row = e->menu_per_row > e->menu.n ? e->menu.n : e->menu_per_row ? e->menu_per_row : 1u;
    inner = e->menu_per_row * (widest + 2u);
    rows = (e->menu.n + e->menu_per_row - 1u) / e->menu_per_row;
    shown = rows > most ? most : rows;
    top = e->menu_at < e->menu.n ? e->menu_at / e->menu_per_row : 0u;
    top = top < shown ? 0u : top - shown + 1u;

    pen(e, C_COMMENT);
    vsh_sb_puts(&e->out, "\r\n\xe2\x95\xad");
    for (k = 0; k < inner; k++) {
        vsh_sb_puts(&e->out, "\xe2\x94\x80");
    }
    vsh_sb_puts(&e->out, "\xe2\x95\xae");
    for (i = top; i < top + shown; i++) {
        vsh_sb_puts(&e->out, "\r\n\xe2\x94\x82");
        for (k = i * e->menu_per_row; k < (i + 1u) * e->menu_per_row; k++) {
            size_t n = 0, w = 0, cut = 0;
            const char *s = k < e->menu.n ? menu_label(e->menu.items[k], &n) : "";

            while (cut < n) {
                size_t step, cw = char_width(s + cut, n - cut, &step);

                if (w + cw > widest) {
                    break;
                }
                w += cw;
                cut += step;
            }
            if (k < e->menu.n && k == e->menu_at) {
                vsh_sb_puts(&e->out, "\x1b[0;30;46m");
                e->pen = -1;
            } else {
                pen(e, n > 0u && s[n - 1u] == '/' ? C_OPTION : C_PLAIN);
            }
            vsh_sb_putc(&e->out, ' ');
            for (n = 0; n < cut; n++) {
                /* A file's name is anybody's to choose. */
                vsh_sb_putc(&e->out, (unsigned char)s[n] < 0x20u || s[n] == 0x7f ? '?' : s[n]);
            }
            for (; w < widest + 1u; w++) {
                vsh_sb_putc(&e->out, ' ');
            }
        }
        pen(e, C_COMMENT);
        vsh_sb_puts(&e->out, "\xe2\x94\x82");
    }
    vsh_sb_puts(&e->out, "\r\n\xe2\x95\xb0");
    t[0] = 0;
    if (shown < rows) {
        snprintf(t, sizeof(t), " %zu/%zu ", e->menu_at < e->menu.n ? e->menu_at + 1u : 0u, e->menu.n);
    }
    k = strlen(t) < inner ? strlen(t) : 0u;
    vsh_sb_putn(&e->out, t, k);
    for (; k < inner; k++) {
        vsh_sb_puts(&e->out, "\xe2\x94\x80");
    }
    vsh_sb_puts(&e->out, "\xe2\x95\xaf");
    pen(e, C_PLAIN);
    return shown + 2u;
}

static void draw_prompt(vsh_edit_t *e, char *out, size_t cap) {
    if (e->searching) {
        snprintf(out, cap, "(cerca%s) '%s': ", e->found == e->hist->n && e->query_len ? " - nulla" : "",
                 e->query);
    } else {
        snprintf(out, cap, "%s", e->prompt);
    }
}

static void refresh(vsh_edit_t *e) {
    char p[VSH_PROMPT_MAX];
    size_t total, at, end_row, row, pw, step;

    draw_prompt(e, p, sizeof(p));
    pw = cells(0, p, strlen(p), e->cols);
    pen(e, C_PLAIN);
    csi(e, e->cursor_row, 'A');
    vsh_sb_putc(&e->out, '\r');
    if (e->prompt_up && !e->searching && pw < e->cols) {
        /* Left as it is: printed at every key it flickers, and whoever waits
         * for a prompt sees one that no command has ended at. */
        csi(e, pw, 'C');
        vsh_sb_puts(&e->out, "\x1b[J");
    } else {
        vsh_sb_puts(&e->out, "\x1b[J");
        vsh_sb_puts(&e->out, p);
    }
    e->prompt_up = !e->searching;
    e->undrawn = 0;
    put_line(e);
    total = cells(pw, e->b, e->len, e->cols);
    at = cells(pw, e->b, e->pos, e->cols);
    if (e->pos < e->len && at % e->cols == e->cols - 1u && char_width(e->b + e->pos, e->len - e->pos, &step) == 2u) {
        at++;       /* the wide one under the cursor is on the next row */
    }
    /* Exactly at the margin a terminal holds the cursor on the last column
     * until the next character: make the wrap happen, so a row count is true. */
    if (total > 0u && total % e->cols == 0u) {
        vsh_sb_puts(&e->out, "\r\n");
    }
    put_ghost(e, total);
    end_row = total / e->cols;
    row = at / e->cols;
    csi(e, end_row - row + (e->menu_on ? put_menu(e) : 0u), 'A');
    vsh_sb_putc(&e->out, '\r');
    csi(e, at % e->cols, 'C');
    e->cursor_row = row;
}

/* Below the whole line, wherever the cursor is in it. */
static void leave_line(vsh_edit_t *e) {
    char p[VSH_PROMPT_MAX];
    size_t total;

    pen(e, C_PLAIN);
    if (e->ghost) {
        vsh_sb_puts(&e->out, "\x1b[J");
        e->ghost = 0;
    }
    draw_prompt(e, p, sizeof(p));
    total = cells(cells(0, p, strlen(p), e->cols), e->b, e->len, e->cols);
    csi(e, total / e->cols - e->cursor_row, 'B');
    vsh_sb_puts(&e->out, "\r\n");
    e->cursor_row = 0;
    e->prompt_up = 0;
}

/* ---- history keys ----------------------------------------------------------- */

static void show_hist(vsh_edit_t *e, size_t at) {
    if (e->hist_at == e->hist->n) {
        free(e->draft);
        e->draft = copy_of(e->b);
    }
    e->hist_at = at;
    set_text(e, at == e->hist->n ? (e->draft ? e->draft : "") : e->hist->items[at]);
    refresh(e);
}

static void search_from(vsh_edit_t *e, size_t before) {
    size_t i;

    e->found = e->hist->n;
    for (i = before; e->query_len > 0u && i > 0u; i--) {
        const char *hit = strstr(e->hist->items[i - 1u], e->query);

        if (hit) {
            e->found = i - 1u;
            set_text(e, e->hist->items[i - 1u]);
            e->pos = (size_t)(hit - e->hist->items[i - 1u]);
            break;
        }
    }
    refresh(e);
}

static void search_leave(vsh_edit_t *e) {
    e->searching = 0;
    refresh(e);
}

/* ---- completion -------------------------------------------------------------- */

/* Where the word under the cursor starts, read from the beginning of the line
 * because only that knows which spaces are inside quotes. */
static size_t word_start(const vsh_edit_t *e, int *first) {
    size_t i, start = 0;
    char quote = 0;
    int seen = 0, cmd_seen = 0;

    i = 0;
    while (i < e->pos) {
        char c = e->b[i++];

        if (quote) {
            quote = c == quote ? 0 : quote;
        } else if (c == '\\' && i < e->pos) {
            i++;        /* the escaped character is not a separator */
            seen = 1;
        } else if (c == '\'' || c == '"') {
            quote = c;
            seen = 1;
        } else if (c == ' ' || c == '\t') {
            start = i;
            cmd_seen |= seen;
            seen = 0;
        } else if (c == ';' || c == '|' || c == '&' || c == '(') {
            start = i;
            seen = 0;
            cmd_seen = 0;
        } else {
            seen = 1;
        }
    }
    *first = !cmd_seen;
    return start;
}

/* The word as a name: its quotes and escapes gone. */
static char *word_text(const char *s, size_t n) {
    char *out = malloc(n + 1u);
    size_t i, k = 0;
    char quote = 0;

    if (!out) {
        (void)!fputs("vsh: out of memory\n", stderr);
        exit(2);
    }
    i = 0;
    while (i < n) {
        char c = s[i++];

        if (quote) {
            if (c == quote) {
                quote = 0;
            } else {
                out[k++] = c;
            }
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (c == '\\' && i < n && strchr(" '\"$\\", s[i])) {
            out[k++] = s[i++];
        } else {
            out[k++] = c;
        }
    }
    out[k] = 0;
    return out;
}

/* The name as a word. A backslash escapes only a few characters in this
 * language, so anything else that means something goes in single quotes. */
static void put_quoted(vsh_sb_t *o, const char *name) {
    const char *p;

    if (!strpbrk(name, " \t'\"$\\;|&()<>*?[]{}%#~=")) {
        vsh_sb_puts(o, name);
    } else if (!strchr(name, '\'')) {
        vsh_sb_putc(o, '\'');
        vsh_sb_puts(o, name);
        vsh_sb_putc(o, '\'');
    } else {
        p = name;
        while (*p) {
            if (*p == '\'') {
                vsh_sb_puts(o, "\"'\"");
                p++;
            } else {
                size_t run = strcspn(p, "'");

                vsh_sb_putc(o, '\'');
                vsh_sb_putn(o, p, run);
                vsh_sb_putc(o, '\'');
                p += run;
            }
        }
    }
}

static int by_name(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void list_names(vsh_edit_t *e, vsh_names_t *l) {
    size_t i, widest = 0, per_row, shown = l->n > VSH_LIST_MAX ? VSH_LIST_MAX : l->n;
    char t[64];

    for (i = 0; i < shown; i++) {
        size_t w = width(l->items[i], strlen(l->items[i]));

        widest = w > widest ? w : widest;
    }
    per_row = e->cols / (widest + 2u);
    per_row = per_row ? per_row : 1u;
    leave_line(e);
    for (i = 0; i < shown; i++) {
        size_t w = width(l->items[i], strlen(l->items[i])), pad;

        vsh_sb_puts(&e->out, l->items[i]);
        if ((i + 1u) % per_row == 0u || i + 1u == shown) {
            vsh_sb_puts(&e->out, "\r\n");
        } else {
            for (pad = w; pad < widest + 2u; pad++) {
                vsh_sb_putc(&e->out, ' ');
            }
        }
    }
    if (shown < l->n) {
        snprintf(t, sizeof(t), "... e altri %zu\r\n", l->n - shown);
        vsh_sb_puts(&e->out, t);
    }
    refresh(e);
}

/* Where the word that starts at `at` ends: its quotes are the word's. */
static size_t word_end(const vsh_edit_t *e, size_t at) {
    char inside = 0;

    while (at < e->len) {
        const char c = e->b[at];
        size_t takes = 1;

        if (inside) {
            inside = c == inside ? 0 : inside;
        } else if (c == '\\' && at + 1u < e->len) {
            takes = 2;
        } else if (c == '\'' || c == '"') {
            inside = c;
        } else if (strchr(" \t;|&()<>", c)) {
            break;
        }
        at += takes;
    }
    return at;
}

/* `name` for what is typed of it. With the cursor inside a word, what follows and
 * is the name's own end is not written twice; anything else stays, joined to it
 * (#295). */
static void replace_word(vsh_edit_t *e, size_t start, const char *name, int finished) {
    vsh_sb_t o = {0, 0, 0};
    size_t n = strlen(name), end = word_end(e, start), typed, k = 0, at;
    char *prefix = word_text(e->b + start, e->pos - start), *whole;
    const char *more, *rest;

    end = end < e->pos ? e->pos : end;
    whole = word_text(e->b + start, end - start);
    typed = strlen(prefix);
    more = typed <= n ? name + typed : "";
    rest = strncmp(whole, prefix, typed) == 0 ? whole + typed : "";
    while (more[k] && more[k] == rest[k]) {
        k++;
    }
    rest += !more[k] || !rest[k] ? k : 0u;

    vsh_sb_putn(&o, "", 0u);
    put_quoted(&o, name);
    if (finished && !rest[0] && (n == 0u || name[n - 1u] != '/')) {
        vsh_sb_putc(&o, ' ');
    }
    at = o.n;
    if (end - e->pos >= strlen(rest) && memcmp(e->b + end - strlen(rest), rest, strlen(rest)) == 0) {
        vsh_sb_puts(&o, rest);      /* as it was written: a $x in it is still one */
    } else {
        put_quoted(&o, rest);
    }
    cut(e, start, end);
    insert(e, o.b, o.n);
    e->pos = start + at;
    vsh_sb_free(&o);
    free(prefix);
    free(whole);
    refresh(e);
}

static void complete_word(vsh_edit_t *e) {
    vsh_names_t l = {0, 0, 0};
    int first = 0, again = e->tabbed;
    size_t start = word_start(e, &first), common, i;
    char *prefix = word_text(e->b + start, e->pos - start);

    e->tabbed = 0;
    if (e->complete) {
        e->complete(e->complete_user, prefix, first, &l);
    }
    if (l.n == 1u) {
        replace_word(e, start, l.items[0], 1);
    } else if (l.n > 1u) {
        qsort(l.items, l.n, sizeof(l.items[0]), by_name);
        common = strlen(l.items[0]);
        for (i = 1; i < l.n; i++) {
            size_t k = 0;

            while (k < common && l.items[i][k] == l.items[0][k]) {
                k++;
            }
            common = k;
        }
        /* Never half a character. */
        while (common > 0u && is_cont(l.items[0][common])) {
            common--;
        }
        if (common > strlen(prefix)) {
            l.items[0][common] = 0;
            replace_word(e, start, l.items[0], 0);
        } else {
            /* At once, not at the second Tab as bash has it: a first Tab that
             * printed nothing read as a shell that had stopped (S7, in the
             * VM). */
            (void)again;
            if (e->word) {
                e->menu = l;
                e->menu_on = 1;
                e->menu_at = l.n;
                e->menu_word = start;
                free(prefix);
                refresh(e);
                return;
            }
            list_names(e, &l);
        }
    }
    free(prefix);
    names_free(&l);
}

/* ---- keys ---------------------------------------------------------------------- */

static void key_left(vsh_edit_t *e) { e->pos = prev_char(e, e->pos); refresh(e); }
/* The suggestion taken: all of it, or its next word. */
static int take_ghost(vsh_edit_t *e, int word) {
    const char *s = e->ghost ? suggestion(e) : 0;
    size_t n = 0;

    if (!s) {
        return 0;
    }
    while (word && s[n] && !in_word(s[n])) {
        n++;
    }
    while (word && s[n] && in_word(s[n])) {
        n++;
    }
    insert(e, s, word ? n : strlen(s));
    refresh(e);
    return 1;
}

static void key_right(vsh_edit_t *e) {
    if (!take_ghost(e, 0)) {
        e->pos = next_char(e, e->pos);
        refresh(e);
    }
}
static void key_home(vsh_edit_t *e) { e->pos = 0; refresh(e); }
static void key_end(vsh_edit_t *e) {
    if (!take_ghost(e, 0)) {
        e->pos = e->len;
        refresh(e);
    }
}
static void key_word_left(vsh_edit_t *e) { e->pos = word_left(e, e->pos); refresh(e); }
static void key_word_right(vsh_edit_t *e) {
    if (!take_ghost(e, 1)) {
        e->pos = word_right(e, e->pos);
        refresh(e);
    }
}

static void menu_close(vsh_edit_t *e) {
    e->menu_on = 0;
    names_free(&e->menu);
    memset(&e->menu, 0, sizeof(e->menu));
    refresh(e);
}

static void menu_take(vsh_edit_t *e) {
    char *name = copy_of(e->menu.items[e->menu_at]);

    menu_close(e);
    replace_word(e, e->menu_word, name, 1);
    free(name);
}

/* An arrow or Tab in the menu: the first move chooses the first name. */
static void menu_move(vsh_edit_t *e, long by) {
    size_t n = e->menu.n;

    if (e->menu_at >= n) {
        e->menu_at = by < 0 ? n - 1u : 0u;
    } else if (by == 1 || by == -1) {
        e->menu_at = (e->menu_at + n + (size_t)by) % n;
    } else if (by > 0 ? e->menu_at + (size_t)by < n : e->menu_at >= (size_t)-by) {
        e->menu_at += (size_t)by;
    }
    refresh(e);
}

static void key_up(vsh_edit_t *e) {
    if (e->hist_at > 0u) {
        show_hist(e, e->hist_at - 1u);
    }
}

static void key_down(vsh_edit_t *e) {
    if (e->hist_at < e->hist->n) {
        show_hist(e, e->hist_at + 1u);
    }
}

static void key_delete(vsh_edit_t *e) {
    if (e->pos < e->len) {
        cut(e, e->pos, next_char(e, e->pos));
        refresh(e);
    }
}

static void key_backspace(vsh_edit_t *e) {
    if (e->pos > 0u) {
        cut(e, prev_char(e, e->pos), e->pos);
        refresh(e);
    }
}

static void key_kill_word_left(vsh_edit_t *e) {
    cut(e, word_left(e, e->pos), e->pos);
    refresh(e);
}

static void key_kill_word_right(vsh_edit_t *e) {
    cut(e, e->pos, word_right(e, e->pos));
    refresh(e);
}

/* ESC [ ... or ESC O ...: the sequence is whole. Modifier 5 is Ctrl, 3 Alt. */
static void sequence(vsh_edit_t *e) {
    char last = e->seq[e->seq_len - 1u];
    int code = 0, mod = 1;

    e->seq[e->seq_len] = 0;
    if (e->seq[1] == '[') {
        return;     /* the Linux console's F1 to F5: ESC [ [ A is not an arrow */
    }
    (void)sscanf(e->seq + 1, "%d;%d", &code, &mod);
    if (e->menu_on) {
        long row = (long)e->menu_per_row;

        switch (last) {
            case 'A': menu_move(e, row == 1 ? -1 : -row); return;
            case 'B': menu_move(e, row); return;
            case 'C': menu_move(e, 1); return;
            case 'D': case 'Z': menu_move(e, -1); return;
            default: menu_close(e); break;
        }
    }
    if (last == '~') {
        int fast = mod == 5 || mod == 3;

        switch (code) {
            case 1: case 7: key_home(e); break;
            case 4: case 8: key_end(e); break;
            case 3: if (fast) { key_kill_word_right(e); } else { key_delete(e); } break;
            default: break;
        }
        return;
    }
    /* rxvt spells Ctrl+arrow ESC O c and ESC O d. */
    if (e->seq[0] == 'O' && last == 'c') { key_word_right(e); return; }
    if (e->seq[0] == 'O' && last == 'd') { key_word_left(e); return; }
    switch (last) {
        case 'A': key_up(e); break;
        case 'B': key_down(e); break;
        case 'C': if (mod == 5 || mod == 3) { key_word_right(e); } else { key_right(e); } break;
        case 'D': if (mod == 5 || mod == 3) { key_word_left(e); } else { key_left(e); } break;
        case 'H': key_home(e); break;
        case 'F': key_end(e); break;
        default: break;
    }
}

static vsh_ed_result_t accept(vsh_edit_t *e) {
    /* Only if something has to change: a line typed to its end is on the
     * screen already, and printing it again shows it twice to whatever reads
     * the terminal. */
    if (e->searching || e->pos != e->len) {
        e->searching = 0;
        e->pos = e->len;
        refresh(e);
    }
    leave_line(e);
    return VSH_ED_LINE;
}

static vsh_ed_result_t search_key(vsh_edit_t *e, unsigned char c) {
    if (c == CTRL('R')) {
        search_from(e, e->found < e->hist->n ? e->found : e->hist->n);
    } else if (c == 0x7f || c == '\b') {
        if (e->query_len > 0u) {
            do {
                e->query_len--;
            } while (e->query_len > 0u && is_cont(e->query[e->query_len]));
            e->query[e->query_len] = 0;
            search_from(e, e->hist->n);
        }
    } else if (c == '\r' || c == '\n') {
        return accept(e);
    } else if (c == CTRL('C') || c == CTRL('G')) {
        e->searching = 0;
        set_text(e, e->draft ? e->draft : "");
        refresh(e);
    } else if (c == 0x1b) {
        search_leave(e);
        e->esc = 1;
    } else if (c < 0x20u) {
        search_leave(e);
        return vsh_edit_feed(e, c);
    } else if (e->query_len + 1u < sizeof(e->query)) {
        e->query[e->query_len++] = (char)c;
        e->query[e->query_len] = 0;
        search_from(e, e->hist->n);
    }
    return VSH_ED_MORE;
}

void vsh_edit_begin(vsh_edit_t *e, const char *prompt, vsh_hist_t *hist, size_t cols,
                    vsh_complete_fn complete, void *user) {
    size_t pw;

    memset(e, 0, sizeof(*e));
    e->prompt = prompt;
    e->hist = hist;
    e->hist_at = hist->n;
    e->found = hist->n;
    e->cols = cols >= 8u ? cols : 80u;
    e->complete = complete;
    e->complete_user = user;
    reserve(e, 64u);
    e->b[0] = 0;
    vsh_sb_putn(&e->out, "", 0u);
    /* Printed and not redrawn: a redraw starts by clearing the row, and a
     * program's last line without a newline is on it. */
    vsh_sb_puts(&e->out, prompt);
    e->prompt_up = 1;
    pw = cells(0, prompt, strlen(prompt), e->cols);
    e->cursor_row = pw / e->cols;
    if (pw % e->cols == 0u) {
        vsh_sb_puts(&e->out, "\r\n");
    }
}

void vsh_edit_style(vsh_edit_t *e, vsh_word_fn word, size_t rows) {
    e->word = word;
    e->rows = rows;
}

void vsh_edit_esc_alone(vsh_edit_t *e) {
    if (e->menu_on) {
        menu_close(e);
    }
    e->esc = 0;
    e->seq_len = 0;
}

void vsh_edit_end(vsh_edit_t *e) {
    free(e->b);
    free(e->draft);
    vsh_sb_free(&e->out);
    free(e->cls);
    free(e->guess);
    e->guess = 0;
    names_free(&e->menu);
    memset(&e->menu, 0, sizeof(e->menu));
    e->b = e->draft = 0;
    e->cls = 0;
}

/* A character typed at the end can be printed alone when it changed no colour
 * before it, and the suggestion on the screen, if any, goes on being the one. */
static int same_but_last(vsh_edit_t *e, size_t last) {
    unsigned char was[256];
    const char *s;

    if (!e->word) {
        return 1;
    }
    if (e->len > sizeof(was)) {
        return 0;
    }
    if (e->len > last) {
        memcpy(was, e->cls, e->len - last);
    }
    classify(e);
    if (e->len > last && memcmp(was, e->cls, e->len - last) != 0) {
        return 0;
    }
    s = suggestion(e);
    if (e->ghost ? s != e->ghost + last : s != 0) {
        return 0;
    }
    e->ghost = s;
    return 1;
}

vsh_ed_result_t vsh_edit_feed(vsh_edit_t *e, unsigned char c) {
    if (e->esc == 1) {
        e->esc = 0;
        if (c == '[' || c == 'O') {
            e->esc = 2;
            e->seq[0] = (char)c;
            e->seq_len = 1;
            return VSH_ED_MORE;
        }
        /* Alt+letter, as a terminal sends it. */
        if (c == 'b') { key_word_left(e); return VSH_ED_MORE; }
        if (c == 'f') { key_word_right(e); return VSH_ED_MORE; }
        if (c == 'd') { key_kill_word_right(e); return VSH_ED_MORE; }
        if (c == 0x7f) { key_kill_word_left(e); return VSH_ED_MORE; }
        /* The key before was Esc itself; this one is a key of its own. */
    } else if (e->esc == 2) {
        if (e->seq_len + 1u < sizeof(e->seq)) {
            e->seq[e->seq_len++] = (char)c;
        }
        /* A final byte ends it, even one too long to have been kept. */
        if (c >= 0x40u && c <= 0x7eu && !(c == '[' && e->seq_len == 2u)) {
            e->esc = 0;
            if (e->seq_len + 1u < sizeof(e->seq)) {
                sequence(e);
            }
            e->seq_len = 0;
        }
        return VSH_ED_MORE;
    }
    if (e->searching) {
        return search_key(e, c);
    }
    if (e->menu_on && c != 0x1b) {
        if (c == '\t') {
            menu_move(e, 1);
            return VSH_ED_MORE;
        }
        if ((c == '\r' || c == '\n') && e->menu_at < e->menu.n) {
            menu_take(e);
            return VSH_ED_MORE;
        }
        menu_close(e);      /* and the key is the line's */
    }
    if (c != '\t') {
        e->tabbed = 0;
    }
    switch (c) {
        case '\r': case '\n': return accept(e);
        case CTRL('C'):
            e->pos = e->len;
            refresh(e);
            vsh_sb_puts(&e->out, "^C");
            leave_line(e);
            return VSH_ED_CANCEL;
        case CTRL('D'):
            if (e->len == 0u) {
                return VSH_ED_EOF;
            }
            key_delete(e);
            break;
        case 0x7f: case '\b': key_backspace(e); break;
        case CTRL('A'): key_home(e); break;
        case CTRL('E'): key_end(e); break;
        case CTRL('B'): key_left(e); break;
        case CTRL('F'): key_right(e); break;
        case CTRL('P'): key_up(e); break;
        case CTRL('N'): key_down(e); break;
        case CTRL('K'): e->len = e->pos; e->b[e->len] = 0; refresh(e); break;
        case CTRL('U'): cut(e, 0, e->pos); refresh(e); break;
        case CTRL('W'): key_kill_word_left(e); break;
        case CTRL('L'):
            vsh_sb_puts(&e->out, "\x1b[H\x1b[2J");
            e->cursor_row = 0;
            e->prompt_up = 0;
            refresh(e);
            break;
        case CTRL('R'):
            free(e->draft);
            e->draft = copy_of(e->b);
            e->searching = 1;
            e->query[0] = 0;
            e->query_len = 0;
            e->found = e->hist->n;
            refresh(e);
            break;
        case '\t': complete_word(e); break;
        case 0x1b: e->esc = 1; break;
        default:
            if (c >= 0x20u) {
                char one = (char)c;
                int at_end = e->pos == e->len;
                size_t total, from, step, w, lead;

                insert(e, &one, 1u);
                for (from = e->pos - 1u; from > 0u && is_cont(e->b[from]); from--) {
                }
                lead = (unsigned char)e->b[from];
                w = char_width(e->b + from, e->pos - from, &step);
                if (step < (lead >= 0xF0u ? 4u : lead >= 0xE0u ? 3u : lead >= 0xC0u ? 2u : 1u) &&
                    from + step == e->pos) {
                    e->undrawn = e->undrawn ? e->undrawn : from + 1u;
                    break;      /* drawn when the rest of it has come */
                }
                total = cells(cells(0, e->prompt, strlen(e->prompt), e->cols), e->b, e->len, e->cols);
                if (at_end && w == 1u && from + step == e->len && total % e->cols != 0u &&
                    (e->undrawn == 0u || e->undrawn == from + 1u) && same_but_last(e, step)) {
                    e->undrawn = 0;
                    if (e->word) {
                        pen(e, e->cls[e->len - 1u]);
                    }
                    vsh_sb_putn(&e->out, e->b + from, step);
                    e->cursor_row = total / e->cols;
                } else {
                    refresh(e);
                }
            }
            break;
    }
    return VSH_ED_MORE;
}
