/* SPDX-License-Identifier: GPL-3.0-or-later */
/* login's questions drawn on the screen, for a system whose session is a desktop.
 * What it asks goes to the terminal too, as it does without a screen. */
#ifndef GIANO_SCREEN_H
#define GIANO_SCREEN_H

#include <stddef.h>

#include "picture.h"

/* The screen taken: 1, or 0 where there is none to draw on and the terminal is all. */
int screen_open(void);
void screen_close(void);
/* Its pixels, and a part of them that was drawn on put on the screen: for who draws
 * pages of its own (user/setup/window.c). */
const picture_t *screen_picture(void);
void screen_show(int x, int y, int w, int h);
/* A form of two fields, the first being asked. `message` is drawn in red. */
void screen_form(const char *title, const char *label0, const char *label1, const char *message);
/* Field `n` of it, asked for with `prompt` on the terminal; a secret is drawn as dots.
 * 1, 0 at end of file, or 2 where Tab asks for the first field again: the next call for
 * it goes on from what `buf` still holds. */
int screen_ask(int n, const char *prompt, int secret, char *buf, size_t cap);
void screen_message(const char *message);
/* Until `until` ends or is written to: that the desktop is on its way, for as long as
 * nobody else has the screen. */
void screen_loading(int until);

#endif
