/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Asking at a terminal, and making a password's hash: login's, and the guided
 * installation's (user/setup). */
#ifndef GIANO_ASK_H
#define GIANO_ASK_H

#include <stddef.h>

void ask_say(const char *s);
/* A line from the terminal, without its newline. 1, or 0 at end of file. */
int ask_line(char *buf, size_t cap);
/* The same with the echo off, after `prompt`. */
int ask_password(const char *prompt, char *buf, size_t cap);
/* SHA-512 crypt with a salt of its own. 0 when it could not be made. */
int ask_new_hash(const char *password, char *out, size_t cap);

#endif
