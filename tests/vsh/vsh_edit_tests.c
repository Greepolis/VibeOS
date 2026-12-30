/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vsh's line editor on the host (docs/shell/s4.md step 4): each key, then random
 * keys against a model of a terminal that shares no code with the editor. After
 * every key the screen has to show the prompt and the line, with the cursor on
 * the character the editor says it is on. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vsh_edit.h"

static int g_failed, g_checks;

static void check(int ok, const char *what, const char *detail) {
    g_checks++;
    if (!ok) {
        g_failed++;
        printf("FAIL:edit %s%s%s\n", what, detail ? " -> " : "", detail ? detail : "");
    }
}

/* ---- a terminal -------------------------------------------------------------- */

#define SCR_ROWS 60
#define SCR_COLS 64

typedef struct {
    char cell[SCR_ROWS][SCR_COLS];
    int cols, row, col;
    int pending;    /* written in the last column: the wrap waits for the next */
} screen_t;

static void scr_init(screen_t *s, int cols) {
    memset(s, ' ', sizeof(s->cell));
    s->cols = cols;
    s->row = s->col = s->pending = 0;
}

static void scr_down(screen_t *s) {
    if (s->row + 1 < SCR_ROWS) {
        s->row++;
    } else {
        memmove(s->cell[0], s->cell[1], (SCR_ROWS - 1) * SCR_COLS);
        memset(s->cell[SCR_ROWS - 1], ' ', SCR_COLS);
    }
}

static void scr_feed(screen_t *s, const char *b, size_t n) {
    size_t i = 0;

    while (i < n) {
        unsigned char c = (unsigned char)b[i++];

        if (c == '\r') {
            s->col = s->pending = 0;
        } else if (c == '\n') {
            scr_down(s);
            s->pending = 0;
        } else if (c == 0x1b && i < n && b[i] == '[') {
            int v = 0, have = 0;
            size_t j = ++i;

            while (j < n && ((b[j] >= '0' && b[j] <= '9') || b[j] == ';')) {
                j++;
            }
            if (j < n && b[j] == 'm') {
                i = j + 1;      /* colours: nothing moves */
                continue;
            }
            while (i < n && b[i] >= '0' && b[i] <= '9') {
                v = v * 10 + (b[i++] - '0');
                have = 1;
            }
            v = have ? v : 1;
            s->pending = 0;
            switch (i < n ? b[i++] : 0) {
                case 'A': s->row = s->row >= v ? s->row - v : 0; break;
                case 'B': s->row = s->row + v < SCR_ROWS ? s->row + v : SCR_ROWS - 1; break;
                case 'C': s->col = s->col + v < s->cols ? s->col + v : s->cols - 1; break;
                case 'D': s->col = s->col >= v ? s->col - v : 0; break;
                case 'H': s->row = s->col = 0; break;
                case 'J': {
                    int r;

                    if (have && v == 2) {
                        memset(s->cell, ' ', sizeof(s->cell));
                        break;
                    }
                    memset(s->cell[s->row] + s->col, ' ', (size_t)(SCR_COLS - s->col));
                    for (r = s->row + 1; r < SCR_ROWS; r++) {
                        memset(s->cell[r], ' ', SCR_COLS);
                    }
                    break;
                }
                default: check(0, "the editor sent a sequence the model does not know", 0); break;
            }
        } else if ((c & 0xC0u) == 0x80u || c == 0xCC) {
            /* the rest of a character already placed, or an accent over it */
        } else {
            const int wide = c == 0xE7;     /* the tests' one */

            if (s->pending || (wide && s->col + 1 == s->cols)) {
                s->col = s->pending = 0;
                scr_down(s);
            }
            s->cell[s->row][s->col] = (char)c;
            if (wide) {
                s->cell[s->row][++s->col] = 1;
            }
            if (s->col + 1 == s->cols) {
                s->pending = 1;
            } else {
                s->col++;
            }
        }
    }
}

/* ---- driving it --------------------------------------------------------------- */

typedef struct {
    vsh_edit_t e;
    screen_t s;
    vsh_ed_result_t last;
} rig_t;

static void pump(rig_t *r) {
    scr_feed(&r->s, r->e.out.b, r->e.out.n);
    r->e.out.n = 0;
}

static void start(rig_t *r, vsh_hist_t *h, int cols, vsh_complete_fn fn) {
    scr_init(&r->s, cols);
    vsh_edit_begin(&r->e, "\x1b[1;36mp\x1b[0m\x1b[1;33m>\x1b[0m ", h, (size_t)cols, fn, 0);
    r->last = VSH_ED_MORE;
    pump(r);
}

static void keys(rig_t *r, const char *k) {
    for (; *k; k++) {
        r->last = vsh_edit_feed(&r->e, (unsigned char)*k);
        pump(r);
    }
}

static void line_is(rig_t *r, const char *want, size_t pos, const char *what) {
    check(strcmp(r->e.b, want) == 0, what, r->e.b);
    check(r->e.pos == pos, what, "the cursor is elsewhere");
}

/* The screen against the editor: one character a column, from the row the
 * prompt is on. */
static void screen_agrees(rig_t *r, const char *what) {
    char want[4096];
    size_t n = 0, at = 0, i;
    const char *p = "p> ";
    int top;

    if (r->e.searching) {
        return;     /* its prompt is the editor's to spell */
    }
    for (i = 0; p[i]; i++) {
        want[n++] = p[i];
    }
    at = n;
    for (i = 0; i < r->e.len && n + 3 < sizeof(want); i++) {
        const unsigned char c = (unsigned char)r->e.b[i];

        if (c == 0xE7 && n % (size_t)r->s.cols == (size_t)r->s.cols - 1u) {
            want[n++] = ' ';
        }
        if (i == r->e.pos) {
            at = n;
        }
        if ((c & 0xC0u) != 0x80u && c != 0xCC) {
            want[n++] = (char)c;
        }
        if (c == 0xE7) {
            want[n++] = 1;
        }
    }
    if (r->e.pos >= r->e.len) {
        at = n;
    }
    top = r->s.row - (int)(at / (size_t)r->s.cols);
    if (top < 0) {
        check(0, what, "the cursor is above where the line starts");
        return;
    }
    for (i = 0; i < n; i++) {
        int row = top + (int)(i / (size_t)r->s.cols), col = (int)(i % (size_t)r->s.cols);

        if (row >= SCR_ROWS || r->s.cell[row][col] != want[i]) {
            check(0, what, "the screen does not show the line");
            return;
        }
    }
    check(r->s.col == (int)(at % (size_t)r->s.cols) && !r->s.pending, what, "the cursor is not on its character");
}

/* ---- each key ------------------------------------------------------------------ */

static void fake_complete(void *user, const char *prefix, int first, vsh_names_t *out) {
    static const char *const names[] = {"alfa", "alto", "my file", "dir/", "solo.txt", "zeta-lunga", "zeta", 0};
    int i;

    (void)user;
    for (i = 0; names[i]; i++) {
        if (first && names[i][0] == 'm') {
            continue;
        }
        if (strncmp(names[i], prefix, strlen(prefix)) == 0) {
            vsh_names_add(out, names[i]);
        }
    }
}

#define LEFT "\x1b[D"
#define RIGHT "\x1b[C"
#define UP "\x1b[A"
#define DOWN "\x1b[B"
#define CLEFT "\x1b[1;5D"
#define CRIGHT "\x1b[1;5C"

static void test_moving(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    start(&r, &h, 40, 0);
    keys(&r, "abc" LEFT LEFT "X");
    line_is(&r, "aXbc", 2, "insert in the middle");
    keys(&r, "\x1b[H");
    line_is(&r, "aXbc", 0, "Home");
    keys(&r, "\x1b[F");
    line_is(&r, "aXbc", 4, "End");
    keys(&r, "\x01");
    line_is(&r, "aXbc", 0, "Ctrl+A");
    keys(&r, "\x05");
    line_is(&r, "aXbc", 4, "Ctrl+E");
    keys(&r, "\x7f");
    line_is(&r, "aXb", 3, "Backspace");
    keys(&r, "\x01\x1b[3~");
    line_is(&r, "Xb", 0, "Delete");
    vsh_edit_end(&r.e);

    start(&r, &h, 40, 0);
    keys(&r, "uno due-tre  quattro");
    keys(&r, CLEFT);
    line_is(&r, "uno due-tre  quattro", 13, "Ctrl+Left to the word's start");
    keys(&r, CLEFT);
    line_is(&r, "uno due-tre  quattro", 8, "Ctrl+Left over the gap");
    keys(&r, CLEFT CLEFT);
    line_is(&r, "uno due-tre  quattro", 0, "Ctrl+Left to the line's start");
    keys(&r, CLEFT);
    line_is(&r, "uno due-tre  quattro", 0, "Ctrl+Left stops at the start");
    keys(&r, CRIGHT);
    line_is(&r, "uno due-tre  quattro", 3, "Ctrl+Right to the word's end");
    keys(&r, CRIGHT CRIGHT);
    line_is(&r, "uno due-tre  quattro", 11, "Ctrl+Right over a dash");
    keys(&r, CRIGHT CRIGHT);
    line_is(&r, "uno due-tre  quattro", 20, "Ctrl+Right stops at the end");
    keys(&r, "\x1b" "b");
    line_is(&r, "uno due-tre  quattro", 13, "Alt+b");
    keys(&r, "\x1b" "f");
    line_is(&r, "uno due-tre  quattro", 20, "Alt+f");
    keys(&r, "\x1bOd");
    line_is(&r, "uno due-tre  quattro", 13, "rxvt's Ctrl+Left");
    keys(&r, "\x1b[3;5~");
    line_is(&r, "uno due-tre  ", 13, "Ctrl+Delete");
    keys(&r, "\x17");
    line_is(&r, "uno due-", 8, "Ctrl+W");
    keys(&r, "\x15");
    line_is(&r, "", 0, "Ctrl+U");
    vsh_edit_end(&r.e);

    start(&r, &h, 40, 0);
    keys(&r, "perch\xc3\xa9 s\xc3\xac");
    keys(&r, LEFT);
    line_is(&r, "perch\xc3\xa9 s\xc3\xac", 9, "Left over a two-byte character");
    keys(&r, "\x7f");
    line_is(&r, "perch\xc3\xa9 \xc3\xac", 8, "Backspace of one byte");
    keys(&r, LEFT LEFT);
    line_is(&r, "perch\xc3\xa9 \xc3\xac", 5, "Left lands on a character's start");
    keys(&r, "\x7f");
    line_is(&r, "perc\xc3\xa9 \xc3\xac", 4, "Backspace before a wide one");
    keys(&r, "\x01" CRIGHT);
    line_is(&r, "perc\xc3\xa9 \xc3\xac", 6, "a word with an accent is one word");
    screen_agrees(&r, "the cursor counts characters, not bytes");
    keys(&r, "\x05");
    screen_agrees(&r, "the end of a line with accents");
    keys(&r, CLEFT CLEFT);
    line_is(&r, "perc\xc3\xa9 \xc3\xac", 0, "and back over it");
    keys(&r, "\x1b[3~\x1b[3~\x1b[3~\x1b[3~\x1b[3~");
    line_is(&r, " \xc3\xac", 0, "Delete takes the whole character");
    vsh_edit_end(&r.e);

    /* A key this editor does not know is not text. */
    (void)vsh_hist_add(&h, "storia");
    start(&r, &h, 40, 0);
    keys(&r, "a\x1b[[A\x1b[15~\x1b[99;99;99;99;99;99;99;99;99Zb");
    line_is(&r, "ab", 2, "unknown sequences insert nothing");
    vsh_edit_end(&r.e);
    vsh_hist_clear(&h);
}

static void test_ends(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    start(&r, &h, 40, 0);
    keys(&r, "x\r");
    check(r.last == VSH_ED_LINE, "Enter ends the line", 0);
    vsh_edit_end(&r.e);
    start(&r, &h, 40, 0);
    keys(&r, "x\x03");
    check(r.last == VSH_ED_CANCEL, "Ctrl+C cancels", 0);
    vsh_edit_end(&r.e);
    start(&r, &h, 40, 0);
    keys(&r, "\x04");
    check(r.last == VSH_ED_EOF, "Ctrl+D on nothing is the end", 0);
    vsh_edit_end(&r.e);
    start(&r, &h, 40, 0);
    keys(&r, "ab\x01\x04");
    check(r.last == VSH_ED_MORE, "Ctrl+D on text is not the end", 0);
    line_is(&r, "b", 0, "Ctrl+D deletes under the cursor");
    vsh_edit_end(&r.e);
}

static void test_history(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;
    size_t i;

    check(vsh_hist_add(&h, "uno") == 1, "history keeps a line", 0);
    check(vsh_hist_add(&h, "uno") == 0, "history skips a repeat", 0);
    check(vsh_hist_add(&h, "") == 0, "history skips nothing", 0);
    (void)vsh_hist_add(&h, "due");
    (void)vsh_hist_add(&h, "tre uno");

    start(&r, &h, 40, 0);
    keys(&r, "bozza" UP);
    line_is(&r, "tre uno", 7, "Up shows the last");
    keys(&r, UP UP UP UP);
    line_is(&r, "uno", 3, "Up stops at the first");
    keys(&r, DOWN);
    line_is(&r, "due", 3, "Down");
    keys(&r, DOWN DOWN);
    line_is(&r, "bozza", 5, "Down returns to what was being typed");
    keys(&r, "!" UP DOWN);
    line_is(&r, "bozza!", 6, "and to its latest version");

    keys(&r, "\x12uno");
    line_is(&r, "tre uno", 4, "Ctrl+R finds the newest");
    keys(&r, "\x12");
    line_is(&r, "uno", 0, "Ctrl+R again goes further back");
    keys(&r, "\x12");
    check(r.e.found == h.n, "Ctrl+R past the oldest finds none", 0);
    keys(&r, "\x07");
    line_is(&r, "bozza!", 6, "Ctrl+G gives the draft back");
    keys(&r, "\x12" "du\x1b[C");
    check(!r.e.searching, "an arrow leaves the search", 0);
    line_is(&r, "due", 1, "keeping what it found");
    keys(&r, "\r");
    check(r.last == VSH_ED_LINE && strcmp(r.e.b, "due") == 0, "Enter runs what it found", r.e.b);
    vsh_edit_end(&r.e);

    for (i = 0; i < VSH_HIST_MAX + 10u; i++) {
        char t[32];

        snprintf(t, sizeof(t), "n%zu", i);
        (void)vsh_hist_add(&h, t);
    }
    check(h.n == VSH_HIST_MAX, "history is bounded", 0);
    check(strcmp(h.items[h.n - 1u], "n1009") == 0, "and drops the oldest", h.items[h.n - 1u]);
    vsh_hist_clear(&h);
}

static void test_completion(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    start(&r, &h, 40, fake_complete);
    keys(&r, "so\t");
    line_is(&r, "solo.txt ", 9, "one match, and a space");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "d\t");
    line_is(&r, "dir/", 4, "a directory takes no space");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "a\t");
    line_is(&r, "al", 2, "as far as they agree");
    keys(&r, "\t");
    /* Since S7 the first Tab with nothing to add lists at once. */
    check(r.s.row > 0, "a Tab with nothing to add lists", 0);
    line_is(&r, "al", 2, "a list leaves the line");
    screen_agrees(&r, "the line comes back under the list");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "cat my\t");
    line_is(&r, "cat 'my file' ", 14, "a name with a space is quoted");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "my\t");
    line_is(&r, "my", 2, "the first word is asked for as a program");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "ls | so\t");
    line_is(&r, "ls | solo.txt ", 14, "after a pipe it is a first word again");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "cat 'my f\t");
    line_is(&r, "cat 'my file' ", 14, "inside an open quote");
    vsh_edit_end(&r.e);

    /* The cursor inside the word (#295). */
    start(&r, &h, 40, fake_complete);
    keys(&r, "cat solo.txt" LEFT LEFT LEFT LEFT LEFT "\t");
    line_is(&r, "cat solo.txt ", 13, "a whole name is not written twice");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "cat soxy" LEFT LEFT "\t");
    line_is(&r, "cat solo.txtxy", 12, "what is not the name's stays, and no space cuts it off");
    screen_agrees(&r, "after a completion inside a word");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "cat dir/$x" LEFT LEFT LEFT LEFT "\t");
    line_is(&r, "cat dir/$x", 8, "a variable after it is still one");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "cat 'my file'" LEFT LEFT LEFT "\t");
    line_is(&r, "cat 'my file' ", 14, "inside closed quotes");
    vsh_edit_end(&r.e);
    start(&r, &h, 40, fake_complete);
    keys(&r, "so;ls" LEFT LEFT LEFT "\t");
    line_is(&r, "solo.txt ;ls", 9, "the next command is not the word");
    vsh_edit_end(&r.e);
}

/* ---- colours, suggestions, the menu -------------------------------------------------- */

static vsh_is_t fake_word(void *user, const char *w) {
    (void)user;
    if (strcmp(w, "ls") == 0 || strcmp(w, "echo") == 0) {
        return VSH_IS_COMMAND;
    }
    if (strcmp(w, "if") == 0 || strcmp(w, "else") == 0) {
        return VSH_IS_KEYWORD;
    }
    return strncmp("echo", w, strlen(w)) == 0 ? VSH_IS_PART : VSH_IS_NOTHING;
}

static void start_styled(rig_t *r, vsh_hist_t *h, int cols, vsh_complete_fn fn) {
    start(r, h, cols, fn);
    vsh_edit_style(&r->e, fake_word, 24u);
}

/* What the last keys sent, whole. */
static void sent(rig_t *r, const char *k, const char *want, const char *what) {
    for (; *k; k++) {
        r->last = vsh_edit_feed(&r->e, (unsigned char)*k);
        if (k[1]) {
            pump(r);
        }
    }
    vsh_sb_putc(&r->e.out, 0);
    check(strstr(r->e.out.b, want) != 0, what, r->e.out.b);
    r->e.out.n--;
    pump(r);
}

static void coloured(const char *line, const char *want, const char *what) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    start_styled(&r, &h, 60, 0);
    keys(&r, line);
    /* Left and back: the whole line again. */
    sent(&r, "\x02", want, what);
    screen_agrees(&r, what);
    vsh_edit_end(&r.e);
}

static void test_colours(void) {
    coloured("ls a", "\x1b[0;1;32mls\x1b[0m a", "a command that exists");
    coloured("lx a", "\x1b[0;91mlx\x1b[0m a", "one that does not");
    coloured("ec a", "\x1b[0;91mec\x1b[0m a", "half a name that is finished");
    coloured("if ls", "\x1b[0;1;35mif\x1b[0m ls", "a keyword, and what follows it is no command");
    coloured("} else if a", "else\x1b[0m \x1b[0;1;35mif", "but else if is two");
    coloured("ls | lx", "\x1b[0;35m|\x1b[0m \x1b[0;91mlx", "after a pipe it is a command again");
    coloured("ls 'a b' c", "\x1b[0;33m'a b'\x1b[0m c", "a string");
    coloured("ls -la --x=1", "\x1b[0;36m-la\x1b[0m \x1b[0;36m--x\x1b[0m=1", "options");
    coloured("ls $ab.c", "\x1b[0;96m$ab\x1b[0m.c", "a variable");
    coloured("ls # lx", "\x1b[0;90m# lx", "a comment");
    coloured("X=1 ls", " \x1b[0;1;32mls", "a variable for one program is not its name");
    coloured("ls a{lx}", "ls\x1b[0m a{lx}", "a brace inside a word is the word's");
    {
        vsh_hist_t h = {{0}, 0};
        rig_t r;

        start_styled(&r, &h, 60, 0);
        keys(&r, "ec");
        sent(&r, "h", "h", "half a name being typed");
        check(r.e.cls[0] == 0, "is no mistake yet", 0);
        sent(&r, "o", "\x1b[0;1;32mecho", "whole, it turns green from its first letter");
        vsh_edit_end(&r.e);
    }
}

static int on_screen(const rig_t *r, const char *s);

/* The prompt is printed when the line starts and not at each key. */
static void test_prompt_once(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    start_styled(&r, &h, 60, 0);
    keys(&r, "ls -");
    (void)vsh_edit_feed(&r.e, 0x01);
    vsh_sb_putc(&r.e.out, 0);
    check(!strchr(r.e.out.b, '>'), "a redraw leaves the prompt alone", r.e.out.b);
    r.e.out.n--;
    pump(&r);
    keys(&r, "\x0c");
    check(on_screen(&r, "p> ls -"), "Ctrl+L draws it again", 0);
    screen_agrees(&r, "after Ctrl+L");
    vsh_edit_end(&r.e);
}

static int on_screen(const rig_t *r, const char *s) {
    int row;
    size_t n = strlen(s);

    for (row = 0; row < SCR_ROWS; row++) {
        size_t c;

        for (c = 0; c + n <= (size_t)r->s.cols; c++) {
            if (memcmp(r->s.cell[row] + c, s, n) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

static void test_ghost(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    (void)vsh_hist_add(&h, "ls -l /etc");
    (void)vsh_hist_add(&h, "ls /usr/bin");
    start_styled(&r, &h, 40, 0);
    keys(&r, "ls");
    line_is(&r, "ls", 2, "the suggestion is not in the line");
    check(on_screen(&r, "p> ls /usr/bin"), "the newest that begins so is shown", 0);
    screen_agrees(&r, "with the cursor before it");
    keys(&r, " -");
    check(on_screen(&r, "p> ls -l /etc") && !on_screen(&r, "bin"), "another key, another suggestion", 0);
    keys(&r, RIGHT);
    line_is(&r, "ls -l /etc", 10, "Right takes it");
    keys(&r, "\x15ls" CRIGHT);
    line_is(&r, "ls /usr", 7, "Ctrl+Right takes a word");
    keys(&r, "\x15ls\r");
    check(r.last == VSH_ED_LINE && strcmp(r.e.b, "ls") == 0, "Enter runs what was typed", r.e.b);
    check(!on_screen(&r, "bin"), "and leaves no suggestion behind", 0);
    vsh_edit_end(&r.e);

    /* Six columns of room: cut, never wrapped. */
    start_styled(&r, &h, 12, 0);
    keys(&r, "ls");
    check(on_screen(&r, "p> ls /usr/ "), "cut at the margin", 0);
    screen_agrees(&r, "a cut suggestion");
    keys(&r, RIGHT);
    line_is(&r, "ls /usr/bin", 11, "and taken whole");
    vsh_edit_end(&r.e);
    vsh_hist_clear(&h);

    (void)vsh_hist_add(&h, "ls \x1b[2J");
    start_styled(&r, &h, 40, 0);
    sent(&r, "ls", "s", "a line of history that would drive the terminal");
    check(r.e.ghost == 0, "is not shown", 0);
    vsh_edit_end(&r.e);
    vsh_hist_clear(&h);
}

static void test_mistyped(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    (void)vsh_hist_add(&h, "ls -l");
    (void)vsh_hist_add(&h, "lss -l");
    start_styled(&r, &h, 40, 0);
    keys(&r, "l");
    check(on_screen(&r, "p> ls -l"), "a mistyped command is not suggested", 0);
    keys(&r, "\x15" UP);
    line_is(&r, "lss -l", 6, "but Up still brings it back");
    vsh_edit_end(&r.e);
    vsh_hist_clear(&h);
}

/* Nothing in history: the command's own name, or the file's. */
static void test_guess(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    start_styled(&r, &h, 40, fake_complete);
    keys(&r, "s");
    check(on_screen(&r, "p> solo.txt"), "the rest of a name", 0);
    screen_agrees(&r, "a guessed name");
    keys(&r, "o" RIGHT);
    line_is(&r, "solo.txt", 8, "Right takes it");
    keys(&r, "\x15" "cat al");
    check(on_screen(&r, "p> cat alfa"), "of two as long, the first by name", 0);
    keys(&r, "t");
    check(on_screen(&r, "p> cat alto"), "a letter that rules it out brings the other", 0);
    keys(&r, "o");
    check(r.e.ghost == 0, "a name that is whole gets nothing", 0);
    keys(&r, "\x15" "cat z");
    check(on_screen(&r, "p> cat zeta") && !on_screen(&r, "lunga"), "of two, the shorter", 0);
    keys(&r, "\x15" "cat m");
    check(r.e.ghost == 0, "one that needs quotes is Tab's", 0);
    keys(&r, "\x15" "cat 'so");
    check(r.e.ghost == 0, "nor inside quotes", 0);
    keys(&r, "\x15" "cat ");
    check(r.e.ghost == 0, "nor before a word begins", 0);
    r.e.hurry = 1;
    keys(&r, "\x15" "cat a");
    check(r.e.ghost == 0, "nor while more keys wait", 0);
    r.e.hurry = 0;
    keys(&r, "l");
    check(on_screen(&r, "p> cat alfa"), "but after the last of them", 0);
    keys(&r, "\x15" "cat ");
    (void)vsh_hist_add(&h, "cat altro");
    r.e.hist_at = h.n;
    keys(&r, "a");
    check(on_screen(&r, "p> cat altro"), "history comes first", 0);
    vsh_edit_end(&r.e);
    vsh_hist_clear(&h);
}

static void test_menu(void) {
    vsh_hist_t h = {{0}, 0};
    rig_t r;

    start_styled(&r, &h, 40, fake_complete);
    keys(&r, "ls al\t");
    line_is(&r, "ls al", 5, "the menu changes nothing by itself");
    check(r.e.menu_on && on_screen(&r, " alfa ") && on_screen(&r, " alto "), "Tab shows the names", 0);
    screen_agrees(&r, "the cursor stays on the line");
    sent(&r, "\t", "\x1b[0;30;46m alfa", "Tab chooses the first");
    sent(&r, RIGHT, "\x1b[0;30;46m alto", "an arrow the next");
    keys(&r, "\r");
    line_is(&r, "ls alto ", 8, "Enter puts it in the line");
    check(r.last == VSH_ED_MORE && !r.e.menu_on && !on_screen(&r, "\xe2"), "and does not run it", 0);
    screen_agrees(&r, "after the menu");
    vsh_edit_end(&r.e);

    start_styled(&r, &h, 40, fake_complete);
    keys(&r, "ls al\t" LEFT "\r");
    line_is(&r, "ls alto ", 8, "Left from nothing is the last");
    keys(&r, "al\tt");
    line_is(&r, "ls alto alt", 11, "a letter goes on with the word");
    check(!r.e.menu_on && !on_screen(&r, "\xe2"), "and closes the menu", 0);
    keys(&r, "\x7f\t\x1b");
    vsh_edit_esc_alone(&r.e);
    pump(&r);
    check(!r.e.menu_on && !on_screen(&r, "\xe2"), "so does Esc", 0);
    keys(&r, "\t\r");
    check(r.last == VSH_ED_LINE, "Enter with nothing chosen runs the line", 0);
    vsh_edit_end(&r.e);

    /* Narrower than any name, and a terminal with few rows. */
    start_styled(&r, &h, 8, fake_complete);
    r.e.rows = 6u;
    keys(&r, "\t\t\t\t\r");
    check(!r.e.menu_on && r.e.len > 0u, "a menu in eight columns", 0);
    screen_agrees(&r, "eight columns");
    vsh_edit_end(&r.e);
}

/* Wrapped lines, exactly at the margin, edited from anywhere. */
static void test_random(void) {
    static const char *const k[] = {
        LEFT, RIGHT, CLEFT, CRIGHT, "\x7f", "\x1b[3~", "\x01", "\x05", UP, DOWN, "\x17", "\x0b",
        "\x15", "\x1b[3;5~", "a", "b c", "-", "xyz", "\xc3\xa9", "lungo ", "0123456789",
        "\xe7\x95\x8c", "e\xcc\x81",
    };
    unsigned seed;

    for (seed = 1; seed <= 300u; seed++) {
        vsh_hist_t h = {{0}, 0};
        rig_t r;
        int round, cols = 8 + (int)(seed % 25u);
        char what[64];

        srand(seed);
        (void)vsh_hist_add(&h, "una riga di storia abbastanza lunga da andare a capo");
        (void)vsh_hist_add(&h, "breve");
        if (seed % 2u) {
            start_styled(&r, &h, cols, seed % 4u == 1u ? fake_complete : 0);
        } else {
            start(&r, &h, cols, 0);
        }
        snprintf(what, sizeof(what), "seed %u cols %d", seed, cols);
        for (round = 0; round < 250; round++) {
            keys(&r, k[(size_t)rand() % (sizeof(k) / sizeof(k[0]))]);
            if (r.e.len > (size_t)cols * 5u) {
                keys(&r, "\x05\x15");
            }
            screen_agrees(&r, what);
            check(r.e.pos <= r.e.len && r.e.b[r.e.len] == 0, what, "the cursor left the text");
            check(r.e.pos == r.e.len || ((unsigned char)r.e.b[r.e.pos] & 0xC0u) != 0x80u, what,
                  "the cursor is inside a character");
            if (g_failed) {
                break;
            }
        }
        vsh_edit_end(&r.e);
        vsh_hist_clear(&h);
        if (g_failed) {
            return;
        }
    }
}

/* Whatever bytes arrive. */
static void test_noise(void) {
    unsigned seed;

    for (seed = 1; seed <= 100u; seed++) {
        vsh_hist_t h = {{0}, 0};
        vsh_edit_t e;
        int i;

        srand(seed);
        (void)vsh_hist_add(&h, "storia");
        vsh_edit_begin(&e, "p> ", &h, 20u, fake_complete, 0);
        vsh_edit_style(&e, seed % 2u ? fake_word : 0, 24u);
        for (i = 0; i < 4000; i++) {
            vsh_ed_result_t res = vsh_edit_feed(&e, (unsigned char)(rand() & 0xff));

            e.out.n = 0;
            if (res != VSH_ED_MORE) {
                vsh_edit_end(&e);
                vsh_edit_begin(&e, "p> ", &h, 20u, fake_complete, 0);
                vsh_edit_style(&e, seed % 2u ? fake_word : 0, 24u);
            }
            if (e.pos > e.len || e.b[e.len] != 0) {
                check(0, "noise broke the line", 0);
                break;
            }
        }
        vsh_edit_end(&e);
        vsh_hist_clear(&h);
    }
    check(1, "noise", 0);
}

static void prompt_is(const char *user, const char *cwd, size_t cols, int status, int colour, const char *want) {
    char p[VSH_PROMPT_MAX];

    vsh_prompt(p, sizeof(p), user, cwd, cols, status, colour);
    check(strcmp(p, want) == 0, "the prompt", p);
}

static void test_prompt(void) {
    char deep[600], p[VSH_PROMPT_MAX];
    size_t i;

    prompt_is("vibe", "/home/vibe", 80u, 0, 0, "/home/vibe > ");
    prompt_is("root", "/", 80u, 1, 0, "/ # ");
    prompt_is("vibe", "/etc", 80u, 0, 1,
              "\x1b[30;46m vibe \x1b[96;48;5;236m /etc \x1b[0m \x1b[1;35m\xe2\x9d\xaf\x1b[0m ");
    prompt_is("root", "/etc", 80u, 127, 1,
              "\x1b[30;45m root \x1b[96;48;5;236m /etc \x1b[0m \x1b[1;33m#\x1b[0m ");
    prompt_is("root", "/etc", 80u, 2, 1,
              "\x1b[30;45m root \x1b[96;48;5;236m /etc \x1b[30;41m 2 \x1b[0m \x1b[1;33m#\x1b[0m ");
    prompt_is("vibe", "/etc", 49u, 0, 1, "\x1b[96;48;5;236m /etc \x1b[0m \x1b[1;35m\xe2\x9d\xaf\x1b[0m ");
    prompt_is("a\x1b[2Jb", "/", 80u, 0, 1,
              "\x1b[30;46m a?[2Jb \x1b[96;48;5;236m / \x1b[0m \x1b[1;35m\xe2\x9d\xaf\x1b[0m ");
    prompt_is("vibe", "/usr/lib/windows/system32", 40u, 0, 0, ".../windows/system32 > ");
    prompt_is("vibe", "/a\x1b[2Jb\x7f", 80u, 0, 0, "/a?[2Jb? > ");
    /* Of the widest characters there are: whole ones, it all fits, and what is
     * kept is the end. */
    for (i = 0; i + 8u < sizeof(deep); i += 4u) {
        memcpy(deep + i, "\xF0\x9F\x98\x80", 4u);
    }
    strcpy(deep + i, "/x");
    vsh_prompt(p, sizeof(p), "root", deep, 1000u, 1, 1);
    check(strstr(p, "236m ...\xF0\x9F\x98\x80\xF0") != 0 &&
              strstr(p, "\x98\x80/x \x1b[30;41m 1 \x1b[0m \x1b[1;33m#\x1b[0m ") != 0,
          "a prompt of wide characters is cut inside one", p);
}

int main(void) {
    test_prompt();
    test_moving();
    test_ends();
    test_history();
    test_completion();
    test_colours();
    test_prompt_once();
    test_ghost();
    test_guess();
    test_mistyped();
    test_menu();
    test_random();
    test_noise();
    if (g_failed) {
        printf("FAIL:edit %d of %d checks\n", g_failed, g_checks);
        return 1;
    }
    printf("edit: %d checks\n", g_checks);
    return 0;
}
