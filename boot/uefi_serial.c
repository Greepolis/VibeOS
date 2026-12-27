/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "uefi_serial.h"
#include "uefi_protocol.h"
#include "uefi_boot.h"
#include <stdarg.h>

#define SERIAL_BUFFER_SIZE 1024
#define UEFI_COM1_BASE 0x3F8u
#define UEFI_UART_RBR 0x00u
#define UEFI_UART_THR 0x00u
#define UEFI_UART_IER 0x01u
#define UEFI_UART_FCR 0x02u
#define UEFI_UART_LCR 0x03u
#define UEFI_UART_MCR 0x04u
#define UEFI_UART_LSR 0x05u
#define UEFI_UART_LSR_THRE 0x20u
#define UEFI_UART_IIR 0x02u
#define UEFI_UART_IIR_FIFO 0xC0u
#define UEFI_UART_FIFO_BYTES 16u

static EFI_SERIAL_IO_PROTOCOL *g_serial_protocol = NULL;
static int g_direct_serial_ready = 0;
/* Bytes an empty transmitter takes - sixteen with a FIFO, one without - and
 * how many of them are left since it was last seen empty (#129). */
static uint32_t g_direct_serial_depth = 1u;
static uint32_t g_direct_serial_room = 0u;

static inline void uefi_outb(uint16_t port, uint8_t value) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
#else
    (void)port;
    (void)value;
#endif
}

static inline uint8_t uefi_inb(uint16_t port) {
#if defined(__x86_64__) || defined(__i386__)
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
#else
    (void)port;
    return 0;
#endif
}

static void uefi_direct_serial_init(void) {
    uefi_outb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_IER), 0x00u);
    uefi_outb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_LCR), 0x80u);
    /* Divisor 1, 115200 baud, what a terminal is set to today. At 3, the 38400
     * this was, a boot's worth of messages held the loader three times as
     * long on a real line (#129). */
    uefi_outb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_THR), 0x01u);
    uefi_outb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_IER), 0x00u);
    uefi_outb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_LCR), 0x03u);
    uefi_outb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_FCR), 0xC7u);
    uefi_outb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_MCR), 0x0Bu);
    /* An 8250 has no FIFO and reads back zeros here. */
    g_direct_serial_depth = (uefi_inb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_IIR)) & UEFI_UART_IIR_FIFO) ==
                                    UEFI_UART_IIR_FIFO
                                ? UEFI_UART_FIFO_BYTES : 1u;
    g_direct_serial_room = 0u;
    g_direct_serial_ready = 1;
}

static void uefi_direct_serial_putc(uint8_t ch) {
    if (!g_direct_serial_ready) {
        return;
    }
    if (g_direct_serial_room == 0u) {
        /* Bounded, as the kernel's is (M-196): a UART that never says ready
         * hung the loader at its first print. Past the bound the port is
         * written off and the boot goes on without serial output. */
        uint32_t polls = 0;

        while ((uefi_inb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_LSR)) & UEFI_UART_LSR_THRE) == 0u) {
            if (++polls >= 50000000u) {
                g_direct_serial_ready = 0;
                return;
            }
        }
        g_direct_serial_room = g_direct_serial_depth;
    }
    g_direct_serial_room--;
    uefi_outb((uint16_t)(UEFI_COM1_BASE + UEFI_UART_THR), ch);
}

int uefi_serial_init(EFI_SYSTEM_TABLE *st) {
    if (!st) {
        return -1;
    }
    g_serial_protocol = NULL;
    uefi_direct_serial_init();
    return 0;
}

int uefi_serial_putc(int c) {
    if (c == '\n') {
        uefi_direct_serial_putc('\r');
    }
    uefi_direct_serial_putc((uint8_t)c);
    if (!g_serial_protocol || !g_serial_protocol->Write) {
        return c;
    }
    {
        uint8_t ch = (uint8_t)c;
        size_t size = 1;
        (void)g_serial_protocol->Write(g_serial_protocol, &size, &ch);
    }
    return c;
}

int uefi_serial_puts(const char *str) {
    if (!str) {
        return -1;
    }
    
    for (const char *p = str; *p; ++p) {
        (void)uefi_serial_putc((int)*p);
    }

    if (!g_serial_protocol || !g_serial_protocol->Write) {
        return 0;
    }
    {
        size_t len = 0;
        /* Bound first: the old order read str[len] before checking that len
         * was still inside the buffer, so an unterminated string could be
         * read one past the limit. */
        while (len < SERIAL_BUFFER_SIZE - 1 && str[len]) {
            len++;
        }
        if (len > 0) {
            (void)g_serial_protocol->Write(g_serial_protocol, &len, (void *)str);
        }
    }
    return 0;
}

int uefi_serial_printf(const char *fmt, ...) {
    /* Placeholder for formatted output */
    char buffer[SERIAL_BUFFER_SIZE];
    va_list args;
    
    (void)buffer;  /* Suppress unused variable warning */
    (void)args;
    
    if (!fmt) {
        return -1;
    }
    
    /* Simple implementation: just print format string, ignore varargs */
    uefi_serial_puts(fmt);
    
    return 0;
}
