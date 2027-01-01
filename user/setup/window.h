/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A page of questions drawn on the screen, answered with the keyboard or a mouse:
 * the guided installation's (giano_setup.c), on a medium that has no desktop. It is
 * drawn as login's screen is, and knows nothing of what is asked. */
#ifndef GIANO_WINDOW_H
#define GIANO_WINDOW_H

#include <stddef.h>

#define WINDOW_FIELDS 3

typedef struct {
    const char *label;
    char *value;
    size_t cap;
    int secret;             /* drawn as dots */
} window_field_t;

typedef struct {
    const char *title;
    int step, steps;        /* shown as "2 of 8"; steps 0: not shown */
    const char *text;       /* lines; one that begins with ! is a warning */
    const char *choice[32];
    int choices, pick;
    window_field_t field[WINDOW_FIELDS];
    int fields;
    const char *wrong;      /* of the last answer; 0 for nothing */
    const char *next;       /* what the button says */
    int back;               /* there is a page before this one */
    int text_key;           /* T leaves for the questions on the terminal */
} window_page_t;

enum { WINDOW_NEXT, WINDOW_BACK, WINDOW_TEXT, WINDOW_END };

/* 1, or 0 where there is no screen to draw on, or too small a one. */
int window_open(void);
void window_close(void);
/* Until it is answered: one of the above, with `pick` and the fields' values as left.
 * WINDOW_END when nobody can answer any more. */
int window_page(window_page_t *page);
/* Step `at` of `steps` is being done; `percent` of it, or -1. */
void window_progress(const char *title, const char *const *step, int steps, int at, int percent);

#endif
