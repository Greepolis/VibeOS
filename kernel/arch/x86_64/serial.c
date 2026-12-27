/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Early serial port I/O for x86_64 boot logging.
 * Targets COM1 (I/O port 0x3F8) for early diagnostics.
 */

#include "vibeos/arch_x86_64.h"
#include "vibeos/device.h"

#define VIBEOS_X86_64_COM1_BASE 0x3F8

/* UART register offsets (when DLAB=0) */
#define UART_RBR 0x00  /* Receiver Buffer Register */
#define UART_THR 0x00  /* Transmitter Holding Register */
#define UART_IIR 0x02  /* Interrupt Identification Register (read) */
#define UART_FCR 0x02  /* FIFO Control Register (write) */
#define UART_LSR 0x05  /* Line Status Register */
#define UART_LSR_DR 0x01  /* Data Ready */
#define UART_LSR_THRE 0x20  /* Transmitter Holding Register Empty */
#define UART_LSR_TEMT 0x40  /* and the last byte gone out on the line */

static int g_serial_io_available = -1;
/* Bytes an empty transmitter takes: 1 until serial_init finds a FIFO (#131). */
static int g_tx_depth = 1;
/* What is left of that since THRE was last seen; taken by compare-exchange. */
static int g_tx_room;

static int vibeos_x86_64_detect_io_privilege(void) {
    unsigned long cs = 0;
#if defined(__x86_64__) || defined(__i386__)
    /* Read CS register to detect privilege level.
     * In kernel mode (ring 0), CS & 0x3 == 0
     * Use constraint "=&r" (early clobber) to prevent optimization issues.
     * We use 'unsigned long' to match register size on both 32/64-bit.
     */
    __asm__ __volatile__("mov %%cs, %0" : "=&r"(cs) : : "memory");
    return ((cs & 0x3u) == 0u) ? 1 : 0;
#else
    /* Non-x86 platforms: assume no I/O privilege (fail safe) */
    return 0;
#endif
}

static int vibeos_x86_64_serial_can_io(void) {
    if (g_serial_io_available < 0) {
        g_serial_io_available = vibeos_x86_64_detect_io_privilege();
    }
    return g_serial_io_available;
}

static inline void vibeos_x86_64_outb(uint16_t port, uint8_t value) {
    if (!vibeos_x86_64_serial_can_io()) {
        return;
    }
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t vibeos_x86_64_inb(uint16_t port) {
    uint8_t value;
    if (!vibeos_x86_64_serial_can_io()) {
        return 0;
    }
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

int vibeos_x86_64_serial_init(void) {
    /* Initialize COM1 to basic defaults (9600 baud, 8N1).
     * For M2, we assume bootloader has already initialized UART.
     * This is a placeholder for future hardware-specific init.
     */
    if (vibeos_x86_64_serial_can_io()) {
        /* The 16550's FIFOs on, both cleared (#131). With them off the
         * transmitter holds one byte, so every byte cost a read of the line
         * status before its write; with them on, an empty transmitter takes
         * sixteen. Kept only if the UART says it has them - an 8250 reads
         * back zeros in IIR's top bits and stays at one byte a poll.
         *
         * Not before the loader's last bytes have gone out: it fills the FIFO
         * too (#129), and clearing it would drop the end of its last line.
         * Sixteen bytes are a millisecond and a half; bounded all the same. */
        uint32_t polls = 0;

        while ((vibeos_x86_64_inb(VIBEOS_X86_64_COM1_BASE + UART_LSR) & UART_LSR_TEMT) == 0u && ++polls < 100000u) {
            __asm__ __volatile__("pause" ::: "memory");
        }
        vibeos_x86_64_outb(VIBEOS_X86_64_COM1_BASE + UART_FCR, 0x07u);
        if ((vibeos_x86_64_inb(VIBEOS_X86_64_COM1_BASE + UART_IIR) & 0xC0u) == 0xC0u) {
            __atomic_store_n(&g_tx_depth, 16, __ATOMIC_RELEASE);
        }
    }
    return 0;
}

/* Set once COM1 has failed to take a byte for far longer than any UART
 * needs (M-196); from then on serial output is dropped, not waited for. */
static int g_serial_dead;

/* Set, under the console lock, while a line is for the serial log alone. */
static int g_serial_log_only;

/* Once somebody is at the terminal - a program has read the console - the
 * screen is theirs: it shows what programs write and nothing the kernel logs.
 * Before S7 every `[SCHED] task exited` landed in the middle of whatever a
 * full-screen program had drawn, FinalCommander's panels among them. The
 * serial log keeps everything; a panic takes the screen back (hw_panic). */
static volatile int g_screen_is_users;
/* Under the console lock: the bytes being written are a program's. */
static int g_serial_user_bytes;

void vibeos_x86_64_console_screen_users(int on) {
    __atomic_store_n(&g_screen_is_users, on, __ATOMIC_RELEASE);
}

void vibeos_x86_64_console_user_bytes(int on) {
    g_serial_user_bytes = on;
}

void vibeos_x86_64_serial_putc(char c) {
    /* Everything the system says on the serial line also appears in the
     * on-screen terminal, so a machine with a monitor and no serial cable
     * shows the same thing. Done here rather than at each call site: there is
     * one console, and it should not be possible to write to half of it.
     *
     * Whichever display is registered (C7). This named the GUI through a weak
     * default, which resolved only because the two happened to be linked
     * together - and with no display at all it is the registry that says so,
     * not a stub. */
    if (!g_serial_log_only &&
        (g_serial_user_bytes || !__atomic_load_n(&g_screen_is_users, __ATOMIC_ACQUIRE))) {
        vibeos_display_putc(c);
    }

    if (!vibeos_x86_64_serial_can_io()) {
        return;
    }

    /* THRE says the transmitter is empty: one byte of room without a FIFO,
     * sixteen with one (#131). The room is spent before the line status is
     * read again, so a FIFO's worth of bytes costs one read, not sixteen.
     *
     * Compare-exchange, not the console lock: some writers hold no lock on
     * purpose (hw_raw_puts, which must speak when the locks are what broke).
     * A byte past the FIFO is a byte lost, and a lost byte splits a marker the
     * gate reads. So room is taken one byte at a time, and a refill succeeds
     * only from the empty value the refiller saw - two cores that both found
     * THRE cannot both grant sixteen. */
    for (;;) {
        int room = __atomic_load_n(&g_tx_room, __ATOMIC_ACQUIRE);

        if (room > 0) {
            if (__atomic_compare_exchange_n(&g_tx_room, &room, room - 1, 0, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                break;
            }
            continue;
        }
        {
            /* Bounded (M-196): a UART that never says ready - no COM1 behind
             * a port that reads 0, a wedged one - used to hang the first
             * print for ever. Past the bound the port is written off and the
             * console goes on without it; the framebuffer and the log ring
             * still have every line. A healthy 16550 at 9600 baud needs a
             * few thousand polls for a byte. */
            uint32_t polls = 0;

            if (__atomic_load_n(&g_serial_dead, __ATOMIC_ACQUIRE)) {
                return;
            }
            while ((vibeos_x86_64_inb(VIBEOS_X86_64_COM1_BASE + UART_LSR) & UART_LSR_THRE) == 0) {
                if (++polls >= 50000000u) {
                    __atomic_store_n(&g_serial_dead, 1, __ATOMIC_RELEASE);
                    return;
                }
            }
        }
        if (__atomic_compare_exchange_n(&g_tx_room, &room, __atomic_load_n(&g_tx_depth, __ATOMIC_ACQUIRE) - 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    vibeos_x86_64_outb(VIBEOS_X86_64_COM1_BASE + UART_THR, c);
}

/* Once more than one CPU is running, two cores writing the console byte by byte
 * would interleave mid-line. The lock below serializes them.
 *
 * It is recursive so a caller can bracket a whole multi-part message
 * (vibeos_x86_64_serial_lock/unlock) while the individual puts/print_hex calls
 * inside still take it. Ownership is by CPU id, which the arch layer provides;
 * the weak default keeps host builds (single-threaded, no per-CPU block)
 * working unchanged. */
__attribute__((weak)) uint32_t vibeos_x86_64_cpu_id(void) { return 0; }

/* Interrupts must stay masked for the whole critical section - see below. The
 * weak defaults do nothing so host tests, which run in ring 3 where cli would
 * fault, link and behave unchanged. */
__attribute__((weak)) uint64_t vibeos_x86_64_irq_save(void) { return 0; }
__attribute__((weak)) void vibeos_x86_64_irq_restore(uint64_t flags) { (void)flags; }

#define SERIAL_NO_OWNER 0xFFFFFFFFu

static volatile int g_serial_lock;
static volatile uint32_t g_serial_owner = SERIAL_NO_OWNER;
static volatile int g_serial_depth;
/* Unlock calls from a core that did not hold the lock. Should be zero; the
 * boot gate fails if it is not. */
static volatile uint64_t g_serial_bad_unlocks;
static uint64_t g_serial_flags;   /* saved by the outermost acquire */

/* How often the acquire above gave up waiting and took the lock anyway, and
 * who was holding it when that happened. Both should be zero; the boot gate
 * fails if the count is not. */
static volatile uint64_t g_serial_stuck;
static volatile uint32_t g_serial_stuck_owner;

uint64_t vibeos_x86_64_serial_stuck(void) {
    return g_serial_stuck;
}

uint32_t vibeos_x86_64_serial_stuck_owner(void) {
    return g_serial_stuck_owner;
}

/* Recursion is keyed to the CPU, so the holder must not move while it holds
 * the lock - and a task does move. With interrupts left enabled, the timer
 * could preempt a task inside the critical section and resume it on another
 * core; its next nested acquire then saw a different owner and spun forever on
 * a lock it already held. Three cores deadlocked exactly that way, with
 * interleaved bytes in the output as the first symptom. Masking interrupts
 * removes both the interleaving and the migration. */
void vibeos_x86_64_serial_lock(void) {
    uint64_t flags = vibeos_x86_64_irq_save();
    uint32_t me = vibeos_x86_64_cpu_id();

    /* g_serial_lock is checked as well as the owner: the recursive branch is
     * only reachable when somebody actually holds the lock, so a stale or
     * duplicated identity can no longer walk in behind a real owner. That is
     * belt and braces - cpu ids are unique now - but this is the path whose
     * failure mode is a boot gate reporting things that did not happen. */
    if (g_serial_lock && g_serial_depth > 0 && g_serial_owner == me) {
        /* Already ours: keep interrupts masked, the outer release restores. */
        g_serial_depth++;
        return;
    }
    {
        /* A bound, because the alternative here is silence.
         *
         * Every other lock in this kernel panics when its bound fires. This
         * one cannot: a panic prints, and printing goes through the very lock
         * whose state is in question - the comment on bad_unlocks below makes
         * the same point. So it takes the lock instead, records that it did,
         * and lets the machine carry on talking.
         *
         * That trades a correct line for a possibly interleaved one, and it is
         * the right trade twice over. Interleaving is *detected*: the boot
         * gate's first check is interleaved_lines, so a garbled line is caught
         * and named. Silence is not detectable at all - it is the failure this
         * project has spent the most time on, and the one where every piece of
         * evidence is missing rather than wrong.
         *
         * The count is asserted zero by the gate, like bad_unlocks. A machine
         * that says "the console lock was stuck, held by cpu 2" is one
         * somebody can fix; a machine that says nothing is where four
         * investigations have ended. */
        uint64_t spins = 0;

        while (__sync_lock_test_and_set(&g_serial_lock, 1)) {
            while (g_serial_lock) {
                if (++spins > 200000000ull) {
                    g_serial_stuck++;
                    g_serial_stuck_owner = g_serial_owner;
                    goto taken;
                }
                __asm__ __volatile__("pause" ::: "memory");
            }
        }
    }
taken:
    g_serial_owner = me;
    g_serial_depth = 1;
    g_serial_flags = flags;
}

/* Counted, not panicked on: this is the console lock, so a panic here would
 * try to print through the very lock whose state is in question. The count is
 * asserted on by the boot gate instead, which is the same red light one step
 * further out. */
uint64_t vibeos_x86_64_serial_bad_unlocks(void) {
    return g_serial_bad_unlocks;
}

void vibeos_x86_64_serial_unlock(void) {
    uint64_t flags;

    /* Releasing a lock this core does not hold is not a tidiness problem. It
     * frees the lock out from under whichever core *is* mid-line, lets a third
     * writer into that critical section, and restores somebody else's
     * interrupt flag on the way out. One missing serial_lock() in hw_log_emit
     * did exactly that: output interleaved mid-word, split the markers the
     * boot gate matches on, and the gate reported failures that had never
     * happened - which cost two full investigations into crashes that were a
     * marker cut in half.
     *
     * So: refuse, and count it. Returning without touching anything leaves the
     * real owner's critical section intact, which is the safe direction. */
    if (g_serial_depth <= 0 || g_serial_owner != vibeos_x86_64_cpu_id()) {
        g_serial_bad_unlocks++;
        return;
    }

    if (g_serial_depth > 1) {
        g_serial_depth--;
        return;
    }
    flags = g_serial_flags;
    g_serial_depth = 0;
    g_serial_owner = SERIAL_NO_OWNER;
    __sync_lock_release(&g_serial_lock);
    vibeos_x86_64_irq_restore(flags);
}

#define serial_lock() vibeos_x86_64_serial_lock()
#define serial_unlock() vibeos_x86_64_serial_unlock()

void vibeos_x86_64_serial_puts(const char *s);

/* The gate reads a program's output by the tag in front of it. On the screen
 * that tag landed in front of every write, so a line editor's redraw printed
 * `[HW][SYS] write(ring3): ` in the middle of the line being edited. */
void vibeos_x86_64_serial_log_only(const char *s) {
    serial_lock();
    g_serial_log_only = 1;
    vibeos_x86_64_serial_puts(s);
    g_serial_log_only = 0;
    serial_unlock();
}

void vibeos_x86_64_serial_puts(const char *s) {
    if (!s) {
        return;
    }
    if (!vibeos_x86_64_serial_can_io()) {
        return;
    }

    serial_lock();
    for (const char *p = s; *p; ++p) {
        if (*p == '\n') {
            vibeos_x86_64_serial_putc('\r');
        }
        vibeos_x86_64_serial_putc(*p);
    }
    serial_unlock();
}

/* A name somebody chose - a path given to execve, umount, a PE loader - is
 * printed with its control bytes and backslashes as \xNN (M-225). Raw, a
 * "\n[SCHED] ..." in a file name wrote a kernel line the boot gate reads as
 * the kernel's, and an ESC drove the terminal. Bytes from 0x80 up pass: they
 * are UTF-8, and a name in another script is still a name. */
void vibeos_x86_64_serial_puts_name(const char *s) {
    static const char hex[] = "0123456789abcdef";

    if (!s || !vibeos_x86_64_serial_can_io()) {
        return;
    }
    serial_lock();
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;

        if (c < 0x20u || c == 0x7Fu || c == '\\') {
            vibeos_x86_64_serial_putc('\\');
            vibeos_x86_64_serial_putc('x');
            vibeos_x86_64_serial_putc(hex[c >> 4]);
            vibeos_x86_64_serial_putc(hex[c & 0xFu]);
        } else {
            vibeos_x86_64_serial_putc((char)c);
        }
    }
    serial_unlock();
}

void vibeos_x86_64_serial_print_hex(uint64_t value) {
    const char *hex_chars = "0123456789abcdef";
    serial_lock();
    for (int i = 60; i >= 0; i -= 4) {
        vibeos_x86_64_serial_putc(hex_chars[(value >> i) & 0xF]);
    }
    serial_unlock();
}

int vibeos_x86_64_serial_available(void) {
    return vibeos_x86_64_serial_can_io();
}

int vibeos_x86_64_serial_can_read(void) {
    if (!vibeos_x86_64_serial_can_io()) {
        return 0;
    }
    return (vibeos_x86_64_inb(VIBEOS_X86_64_COM1_BASE + UART_LSR) & UART_LSR_DR) ? 1 : 0;
}

int vibeos_x86_64_serial_readc(void) {
    if (!vibeos_x86_64_serial_can_read()) {
        return -1;
    }
    return (int)vibeos_x86_64_inb(VIBEOS_X86_64_COM1_BASE + UART_RBR);
}
