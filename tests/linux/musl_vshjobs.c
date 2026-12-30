/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vsh's job control, played by a person at a pseudo-terminal
 * (docs/shell/s4.md step 3): Ctrl+Z, jobs, bg, fg, Ctrl+C, kill %n, a pipeline
 * stopped and resumed, a loop interrupted, a background reader stopped by the
 * terminal. The same program on Linux and in the guest.
 *
 *     VSHJOBS.ELF /usr/bin/vsh
 *
 * Prints VSHJOBS_OK if every one held, VSHJOBS_FAIL: and which if not. What it
 * expects is never spelled the way it is typed, because the terminal echoes
 * what is typed: `echo rc=$?` cannot satisfy a wait for rc=130. */

#define _GNU_SOURCE 1

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_m = -1;
static pid_t g_shell = -1;
static char g_buf[65536];
static size_t g_len, g_at;
static const char *g_prompt = "m\xe2\x9d\xaf\x1b[0m ";    /* root's ends in # */

static void fail(const char *what) {
    char line[160];
    int n = snprintf(line, sizeof(line), "VSHJOBS_FAIL: %s\n", what);

    (void)!write(1, line, (size_t)n);
    if (g_shell > 0) {
        kill(g_shell, SIGKILL);
    }
    exit(1);
}

static long now_ms(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void send_text(const char *s) {
    size_t n = strlen(s);

    while (n > 0u) {
        ssize_t w = write(g_m, s, n);

        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("the terminal refused a keystroke");
        }
        s += w;
        n -= (size_t)w;
    }
}

/* Past the next `word` in what the terminal printed; 0 if it did not come. */
static int until(const char *word) {
    long end = now_ms() + 40000L;

    for (;;) {
        struct pollfd p;
        const char *hit;
        ssize_t n;

        g_buf[g_len] = 0;
        hit = strstr(g_buf + g_at, word);
        if (hit) {
            g_at = (size_t)(hit - g_buf) + strlen(word);
            return 1;
        }
        if (g_len + 4096u >= sizeof(g_buf)) {
            memmove(g_buf, g_buf + g_at, g_len - g_at);
            g_len -= g_at;
            g_at = 0;
        }
        if (now_ms() > end) {
            return 0;
        }
        p.fd = g_m;
        p.events = POLLIN;
        p.revents = 0;
        if (poll(&p, 1, 200) <= 0) {
            continue;
        }
        n = read(g_m, g_buf + g_len, 4095);
        if (n > 0) {
            /* A NUL from the terminal must not end the search early. */
            ssize_t i;

            for (i = 0; i < n; i++) {
                if (!g_buf[g_len + (size_t)i]) {
                    g_buf[g_len + (size_t)i] = ' ';
                }
            }
            g_len += (size_t)n;
        } else if (n == 0 || errno != EINTR) {
            return 0;
        }
    }
}

static void expect(const char *word, const char *what) {
    if (!until(word)) {
        fail(what);
    }
}

static void prompt(const char *what) {
    expect(g_prompt, what);
}

/* A keystroke meant for a program goes after the program has the terminal;
 * sent earlier it goes to the shell, which ignores it. */
static void program_has_terminal(const char *what) {
    long end = now_ms() + 30000L;

    for (;;) {
        int fg = 0;

        if (ioctl(g_m, TIOCGPGRP, &fg) == 0 && fg > 0 && fg != g_shell) {
            usleep(300000);
            return;
        }
        if (now_ms() > end) {
            fail(what);
        }
        usleep(10000);
    }
}

static void shell_has_terminal(const char *what) {
    int fg = 0;

    if (ioctl(g_m, TIOCGPGRP, &fg) != 0 || fg != g_shell) {
        fail(what);
    }
}

static void stop_and_resume(void) {
    send_text("sleep 30\n");
    program_has_terminal("sleep never got the terminal");
    send_text("\x1a");
    expect("Stopped", "Ctrl+Z did not stop the program");
    prompt("no prompt after Ctrl+Z");
    shell_has_terminal("the shell did not take the terminal back after a stop");

    send_text("jobs\n");
    expect("[1]+ Stopped", "jobs does not list the stopped job");
    prompt("no prompt after jobs");

    send_text("bg\n");
    expect("[1] sleep 30 &", "bg did not say what it resumed");
    prompt("no prompt after bg");
    send_text("jobs\n");
    expect("Running", "bg did not leave the job running");
    prompt("no prompt after the second jobs");

    send_text("fg\n");
    expect("sleep 30", "fg did not say what it resumed");
    program_has_terminal("fg did not give the job the terminal");
    send_text("\x03");
    prompt("Ctrl+C did not end the foreground job");
    shell_has_terminal("the shell did not take the terminal back after Ctrl+C");
    send_text("echo rc=$?\n");
    expect("rc=130", "a job ended by Ctrl+C is not 130");
    prompt("no prompt after the status");
}

/* bg has to have resumed it: a stopped job would never end, and the wait with
 * it. It sleeps the rest of its time, not none of it. */
static void bg_finishes(void) {
    long began;

    began = now_ms();
    send_text("sleep 3\n");
    program_has_terminal("the second sleep never got the terminal");
    send_text("\x1a");
    expect("Stopped", "Ctrl+Z did not stop the second sleep");
    prompt("no prompt after stopping the second sleep");
    send_text("bg\n");
    prompt("no prompt after the second bg");
    send_text("wait %1; echo bw=$?\n");
    expect("bw=0", "a job resumed by bg did not finish");
    prompt("no prompt after waiting for it");
    if (now_ms() - began < 2500L) {
        fail("a sleep that was stopped and continued ended early");
    }
}

static void jobs_is_empty(void) {
    size_t from;
    char saved;
    const char *found;

    send_text("jobs; echo end-$((1+1))\n");
    from = g_at;
    expect("end-2", "jobs did not finish");
    saved = g_buf[g_at];
    g_buf[g_at] = 0;
    found = strstr(g_buf + from, "[1]");
    g_buf[g_at] = saved;
    if (found) {
        fail("a finished job is still listed");
    }
    prompt("no prompt after the empty jobs");
}

static void kill_by_job(void) {
    send_text("sleep 30 &\n");
    expect("[1] ", "& did not announce the job");
    prompt("no prompt after &");
    shell_has_terminal("a background job took the terminal");
    send_text("kill %1; wait %1; echo w=$?\n");
    expect("w=143", "kill %1 and wait %1 did not report SIGTERM");
    prompt("no prompt after kill");
}

static void pipeline(void) {
    send_text("cat | cat\n");
    program_has_terminal("the pipeline never got the terminal");
    send_text("\x1a");
    expect("Stopped", "Ctrl+Z did not stop the pipeline");
    prompt("no prompt after stopping the pipeline");
    send_text("fg\n");
    expect("cat | cat", "fg did not name the pipeline");
    program_has_terminal("fg did not give the pipeline the terminal");
    send_text("through-it\n");
    expect("through-it", "the terminal did not echo the line");
    expect("through-it", "the resumed pipeline did not carry the line");
    send_text("\x04");
    prompt("end of input did not end the pipeline");
    send_text("echo back-$((2+2))\n");
    expect("back-4", "the shell lost its input after the pipeline");
    prompt("no prompt after the pipeline");
}

/* `VSHJOBS --late`: in a read of the terminal when Ctrl+Z comes, and slow to
 * stop for it - what a loaded machine makes of any program (M-413). */
static void late_now(int sig) {
    sigset_t z;

    (void)sig;
    sigemptyset(&z);
    sigaddset(&z, SIGTSTP);
    sigprocmask(SIG_UNBLOCK, &z, 0);    /* stops here, if it is to stop */
}

static int late(void) {
    struct sigaction a;
    struct itimerval t;
    sigset_t z;
    char line[64];
    ssize_t n;

    memset(&a, 0, sizeof(a));
    memset(&t, 0, sizeof(t));
    a.sa_handler = late_now;
    a.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &a, 0);
    sigemptyset(&z);
    sigaddset(&z, SIGTSTP);
    sigprocmask(SIG_BLOCK, &z, 0);
    t.it_value.tv_usec = 700000;
    setitimer(ITIMER_REAL, &t, 0);
    n = read(0, line, sizeof(line) - 6u);
    (void)!write(1, "late=", 5u);
    (void)!write(1, line, n > 0 ? (size_t)n : 0u);
    return 0;
}

static void a_stage_stops_late(void) {
    char self[256], text[300];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1u);

    self[n > 0 ? n : 0] = 0;
    snprintf(text, sizeof(text), "%s --late | cat\n", self);
    send_text(text);
    program_has_terminal("the late pipeline never got the terminal");
    send_text("\x1a");
    expect("Stopped", "Ctrl+Z did not stop the late pipeline");
    prompt("no prompt after stopping it");
    send_text("fg\n");
    expect("--late | cat", "a program yet to stop took the shell's line");
    program_has_terminal("fg did not give the late pipeline the terminal");
    send_text("mine\n");
    expect("late=mine", "the late program did not get its own line");
    prompt("no prompt after the late pipeline");
}

/* The last of a pipeline stops while the first is blocked writing to it (#288). */
static void later_stage_stops(void) {
    send_text("yes | sh -c 'kill -STOP $$'\n");
    expect("Stopped", "a pipeline whose last stage stopped was waited for");
    prompt("no prompt after a later stage stopped");
    shell_has_terminal("the shell did not take the terminal back from that pipeline");
    send_text("kill -KILL %1; wait %1; echo ls-$((5+5))\n");
    expect("ls-10", "the stopped pipeline could not be ended");
    prompt("no prompt after ending it");
}

/* A job seen to end is still there to be waited for (#289). */
static void done_then_waited(void) {
    /* No prompt waited for between the two: it may already say it ended. */
    send_text("sh -c 'exit 9' &\n");
    expect("[1] ", "& did not announce the short job");
    send_text("sleep 1\n");
    expect("Done", "the end of a job was not said");
    prompt("no prompt after a job's end");
    send_text("wait %1; echo dw=$?\n");
    expect("dw=9", "a job said to be done could not be waited for");
    prompt("no prompt after waiting for it");
    send_text("true &\n");
    expect("[1] ", "a finished job kept its number from the next");
    prompt("no prompt after the last job");
    send_text("sleep 1\n");
    prompt("no prompt after its end");
}

static void loop_interrupted(void) {
    size_t from;
    char saved;
    const char *found;

    send_text("for i in 1 2 { sleep 30; echo no-$i }\n");
    from = g_at;
    program_has_terminal("the loop's program never got the terminal");
    send_text("\x03");
    prompt("Ctrl+C did not end the loop");
    saved = g_buf[g_at];
    g_buf[g_at] = 0;
    found = strstr(g_buf + from, "no-1");
    g_buf[g_at] = saved;
    if (found) {
        fail("Ctrl+C ended the program and the loop went on");
    }
}

static void background_reader(void) {
    int tries, stopped = 0;

    send_text("cat &\n");
    expect("[1] ", "& did not announce the reader");
    prompt("no prompt after the reader");
    /* Asked again until it is so. The reader has to be started before it can
     * read, and a boot that was loading FinalCommander's 24 MiB took nine
     * seconds to: one look after a second found it running (2026-12-28). */
    for (tries = 0; !stopped; tries++) {
        size_t from = g_at;
        const char *said;

        if (tries == 30) {
            fail("a background reader was not stopped by the terminal");
        }
        send_text("sleep 1; jobs; echo e-$((3+3))\n");
        expect("e-6", "jobs did not finish after the reader");
        /* until() may have moved what it had read to the buffer's start. */
        said = strstr(g_buf + (from < g_at ? from : 0u), "Stopped");
        stopped = said != 0 && said < g_buf + g_at;
        prompt("no prompt after the reader's jobs");
    }
    send_text("kill %1; wait %1; echo k=$?\n");
    expect("k=143", "SIGTERM did not end a stopped job");
    prompt("no prompt after killing the reader");
}

static void survives_ctrl_c(void) {
    send_text("\x03");
    send_text("echo alive-$((4+4))\n");
    expect("alive-8", "Ctrl+C at the prompt ended the shell");
    prompt("no prompt after Ctrl+C at the prompt");
}

int main(int argc, char **argv) {
    char *const env[] = {(char *)"PATH=/usr/bin:/bin", (char *)"TERM=linux", 0};
    char *cargv[2];
    int st = 0;
    long end;
    pid_t got;

    if (argc == 2 && strcmp(argv[1], "--late") == 0) {
        return late();
    }
    if (argc != 2) {
        fail("usage: VSHJOBS.ELF path-of-vsh");
    }
    if (geteuid() == 0) {
        g_prompt = "m#\x1b[0m ";
    }
    signal(SIGPIPE, SIG_IGN);
    g_m = posix_openpt(O_RDWR | O_NOCTTY);
    if (g_m < 0 || grantpt(g_m) != 0 || unlockpt(g_m) != 0) {
        fail("no pseudo-terminal");
    }
    g_shell = fork();
    if (g_shell < 0) {
        fail("fork");
    }
    if (g_shell == 0) {
        int s;

        setsid();
        s = open(ptsname(g_m), O_RDWR);
        if (s < 0 || ioctl(s, TIOCSCTTY, 0) != 0) {
            _exit(120);
        }
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        if (s > 2) {
            close(s);
        }
        close(g_m);
        signal(SIGPIPE, SIG_DFL);
        cargv[0] = argv[1];
        cargv[1] = 0;
        execve(argv[1], cargv, env);
        _exit(127);
    }
    prompt("vsh printed no prompt");
    shell_has_terminal("the shell does not own its terminal");

    stop_and_resume();
    bg_finishes();
    jobs_is_empty();
    kill_by_job();
    pipeline();
    a_stage_stops_late();
    later_stage_stops();
    done_then_waited();
    loop_interrupted();
    background_reader();
    survives_ctrl_c();

    send_text("exit 7\n");
    end = now_ms() + 20000L;
    while ((got = waitpid(g_shell, &st, WNOHANG)) == 0 && now_ms() < end) {
        char drain[256];
        struct pollfd p = {g_m, POLLIN, 0};

        if (poll(&p, 1, 50) > 0) {
            (void)!read(g_m, drain, sizeof(drain));
        }
    }
    if (got != g_shell || !WIFEXITED(st) || WEXITSTATUS(st) != 7) {
        fail("exit 7 did not end the shell with 7");
    }
    g_shell = -1;
    (void)!write(1, "VSHJOBS_OK: stop, bg, fg, kill, pipeline, loop, reader\n", 55);
    return 0;
}
