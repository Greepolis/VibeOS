/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The half of the layout test (linux_layout_tests.c) that Linux's uapi headers
 * cannot answer, answered by the C library's headers instead (docs/abi/ A5).
 *
 * Linux does not export struct linux_dirent64; AF_INET, SOCK_STREAM and the DT_
 * types live in the C library's headers, not uapi's; and linux/stat.h withholds
 * the S_IF types from a program built against glibc. The C library's
 * struct dirent64 is what readdir64 hands out exactly as getdents64 wrote it, so
 * its layout is the kernel's by contract.
 *
 * A separate file because the two sets of headers cannot share one: glibc's
 * sys/stat.h and uapi's asm/stat.h both define struct stat. This file includes
 * none of this project's headers either - it only reports numbers. */

#define _GNU_SOURCE 1

#include <stddef.h>
#include <string.h>

#include "linux_layout_libc.h"

#if defined(__linux__)

#include <dirent.h>
#include <sched.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/shm.h>
#include <sys/mount.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <linux/input.h>   /* it takes the C library's struct timeval */

#define F(name) { #name, offsetof(struct dirent64, name), sizeof(((struct dirent64 *)0)->name) }

static const struct { const char *name; size_t off, size; } g_dirent64[] = {
    F(d_ino), F(d_off), F(d_reclen), F(d_type), F(d_name),
};

#define SF(st, f) { #st, #f, offsetof(struct st, f), sizeof(((struct st *)0)->f) }
#define SS(st) { #st, "", 0, sizeof(struct st) }

static const struct { const char *st, *name; size_t off, size; } g_sfields[] = {
    SS(msghdr), SF(msghdr, msg_name), SF(msghdr, msg_namelen), SF(msghdr, msg_iov),
    SF(msghdr, msg_iovlen), SF(msghdr, msg_control), SF(msghdr, msg_controllen), SF(msghdr, msg_flags),
    SS(mmsghdr), SF(mmsghdr, msg_hdr), SF(mmsghdr, msg_len),
    SS(input_event), SF(input_event, input_event_sec), SF(input_event, input_event_usec),
    SF(input_event, type), SF(input_event, code), SF(input_event, value),
    SS(input_id), SF(input_id, bustype), SF(input_id, vendor), SF(input_id, product), SF(input_id, version),
    SS(cmsghdr), SF(cmsghdr, cmsg_len), SF(cmsghdr, cmsg_level), SF(cmsghdr, cmsg_type),
    SS(ucred), SF(ucred, pid), SF(ucred, uid), SF(ucred, gid),
    SS(linger), SF(linger, l_onoff), SF(linger, l_linger),
    SS(sched_param), SF(sched_param, sched_priority),
    SS(ifreq), SF(ifreq, ifr_ifrn), SF(ifreq, ifr_ifru), SF(ifreq, ifr_ifru.ifru_addr), SF(ifreq, ifr_ifru.ifru_hwaddr),
    SF(ifreq, ifr_ifru.ifru_flags), SF(ifreq, ifr_ifru.ifru_ivalue),
    SS(ifconf), SF(ifconf, ifc_len), SF(ifconf, ifc_ifcu),
    SS(sockaddr), SF(sockaddr, sa_family), SF(sockaddr, sa_data),
};

static const struct { const char *name; long long value; } g_consts[] = {
    { "IFF_UP", IFF_UP },
    { "IFF_BROADCAST", IFF_BROADCAST },
    { "IFF_LOOPBACK", IFF_LOOPBACK },
    { "IFF_RUNNING", IFF_RUNNING },
    { "ARPHRD_ETHER", ARPHRD_ETHER },
    { "ARPHRD_LOOPBACK", ARPHRD_LOOPBACK },
    { "AF_UNSPEC", AF_UNSPEC },
    { "AF_UNIX", AF_UNIX },
    { "AF_NETLINK", AF_NETLINK },
    { "SOCK_RAW", SOCK_RAW },
    { "SOCK_SEQPACKET", SOCK_SEQPACKET },
    { "SOCK_NONBLOCK", SOCK_NONBLOCK },
    { "SOCK_CLOEXEC", SOCK_CLOEXEC },
    { "MSG_OOB", MSG_OOB },
    { "MSG_PEEK", MSG_PEEK },
    { "MSG_CTRUNC", MSG_CTRUNC },
    { "MSG_TRUNC", MSG_TRUNC },
    { "MSG_DONTWAIT", MSG_DONTWAIT },
    { "MSG_WAITALL", MSG_WAITALL },
    { "MSG_ERRQUEUE", MSG_ERRQUEUE },
    { "MSG_NOSIGNAL", MSG_NOSIGNAL },
    { "MSG_WAITFORONE", MSG_WAITFORONE },
    { "MSG_CMSG_CLOEXEC", MSG_CMSG_CLOEXEC },
    { "SCM_RIGHTS", SCM_RIGHTS },
    { "SCM_CREDENTIALS", SCM_CREDENTIALS },
    { "AF_INET", AF_INET },
    { "SOCK_STREAM", SOCK_STREAM },
    { "SHM_DEST", SHM_DEST },
    { "SHM_LOCKED", SHM_LOCKED },
    { "SPLICE_F_MOVE", SPLICE_F_MOVE },
    { "SPLICE_F_NONBLOCK", SPLICE_F_NONBLOCK },
    { "SPLICE_F_MORE", SPLICE_F_MORE },
    { "SPLICE_F_GIFT", SPLICE_F_GIFT },
    { "SYNC_FILE_RANGE_WAIT_BEFORE", SYNC_FILE_RANGE_WAIT_BEFORE },
    { "SYNC_FILE_RANGE_WRITE", SYNC_FILE_RANGE_WRITE },
    { "SYNC_FILE_RANGE_WAIT_AFTER", SYNC_FILE_RANGE_WAIT_AFTER },
    { "SOCK_DGRAM", SOCK_DGRAM },
    { "SHUT_RD", SHUT_RD },
    { "SHUT_WR", SHUT_WR },
    { "SHUT_RDWR", SHUT_RDWR },
    { "SOL_SOCKET", SOL_SOCKET },
    { "SO_REUSEADDR", SO_REUSEADDR },
    { "SO_KEEPALIVE", SO_KEEPALIVE },
    { "DT_DIR", DT_DIR },
    { "DT_REG", DT_REG },
    { "DT_LNK", DT_LNK },
    { "S_IFMT", S_IFMT },
    { "S_IFBLK", S_IFBLK },
    { "S_IFLNK", S_IFLNK },
    { "S_IFIFO", S_IFIFO },
    { "S_IFCHR", S_IFCHR },
    { "S_IFDIR", S_IFDIR },
    { "S_IFREG", S_IFREG },
    { "S_IFSOCK", S_IFSOCK },
    { "S_ISUID", S_ISUID },
    { "S_ISGID", S_ISGID },
    { "S_ISVTX", S_ISVTX },
    { "R_OK", R_OK },
    { "W_OK", W_OK },
    { "X_OK", X_OK },
    { "UTIME_NOW", UTIME_NOW },
    { "UTIME_OMIT", UTIME_OMIT },
    { "ST_RDONLY", ST_RDONLY },
    { "EV_SYN", EV_SYN },
    { "EV_KEY", EV_KEY },
    { "EV_REL", EV_REL },
    { "EV_REP", EV_REP },
    { "EV_MAX", EV_MAX },
    { "KEY_MAX", KEY_MAX },
    { "KEY_SYSRQ", KEY_SYSRQ },
    { "KEY_PAUSE", KEY_PAUSE },
    { "BTN_LEFT", BTN_LEFT },
    { "BTN_RIGHT", BTN_RIGHT },
    { "BTN_MIDDLE", BTN_MIDDLE },
    { "REL_X", REL_X },
    { "REL_Y", REL_Y },
    { "SYN_REPORT", SYN_REPORT },
    { "SYN_DROPPED", SYN_DROPPED },
    { "EVIOCGRAB", EVIOCGRAB },
    { "EVIOCREVOKE", EVIOCREVOKE },
    { "EV_VERSION", EV_VERSION },
    { "BUS_I8042", BUS_I8042 },
    { "INPUT_PROP_POINTER", INPUT_PROP_POINTER },
    { "EV_ABS", EV_ABS },
    { "EV_MSC", EV_MSC },
    { "EV_SW", EV_SW },
    { "EV_LED", EV_LED },
    { "EV_SND", EV_SND },
    { "EV_FF", EV_FF },
    { "EVIOCGVERSION", EVIOCGVERSION },
    { "EVIOCGID", EVIOCGID },
    { "EVIOCGREP", EVIOCGREP },
    { "EVIOCSCLOCKID", EVIOCSCLOCKID },
    { "_IOC_NR(EVIOCGNAME(0))", _IOC_NR(EVIOCGNAME(0)) },
    { "_IOC_NR(EVIOCGPHYS(0))", _IOC_NR(EVIOCGPHYS(0)) },
    { "_IOC_NR(EVIOCGUNIQ(0))", _IOC_NR(EVIOCGUNIQ(0)) },
    { "_IOC_NR(EVIOCGPROP(0))", _IOC_NR(EVIOCGPROP(0)) },
    { "_IOC_NR(EVIOCGKEY(0))", _IOC_NR(EVIOCGKEY(0)) },
    { "_IOC_NR(EVIOCGLED(0))", _IOC_NR(EVIOCGLED(0)) },
    { "_IOC_NR(EVIOCGSND(0))", _IOC_NR(EVIOCGSND(0)) },
    { "_IOC_NR(EVIOCGSW(0))", _IOC_NR(EVIOCGSW(0)) },
    { "_IOC_NR(EVIOCGBIT(0, 0))", _IOC_NR(EVIOCGBIT(0, 0)) },
    { "ST_NOSUID", ST_NOSUID },
    { "ST_NODEV", ST_NODEV },
    { "ST_NOEXEC", ST_NOEXEC },
    { "MNT_FORCE", MNT_FORCE },
    { "MNT_DETACH", MNT_DETACH },
    { "MNT_EXPIRE", MNT_EXPIRE },
    { "UMOUNT_NOFOLLOW", UMOUNT_NOFOLLOW },
};

long linux_host_getdents(unsigned char *buf, unsigned long cap) {
    int fd = open("/", O_RDONLY | O_DIRECTORY);
    long n;

    if (fd < 0) {
        return -1;
    }
    n = syscall(SYS_getdents, fd, buf, cap);
    close(fd);
    return n;
}

int linux_libc_dirent64(const char *field, size_t *off, size_t *size) {
    size_t i;
    for (i = 0; i < sizeof(g_dirent64) / sizeof(g_dirent64[0]); i++) {
        if (strcmp(g_dirent64[i].name, field) == 0) {
            *off = g_dirent64[i].off;
            *size = g_dirent64[i].size;
            return 0;
        }
    }
    return -1;
}

int linux_libc_const(const char *name, long long *value) {
    size_t i;
    for (i = 0; i < sizeof(g_consts) / sizeof(g_consts[0]); i++) {
        if (strcmp(g_consts[i].name, name) == 0) {
            *value = g_consts[i].value;
            return 0;
        }
    }
    return -1;
}

int linux_libc_sfield(const char *st, const char *field, size_t *off, size_t *size) {
    size_t i;
    for (i = 0; i < sizeof(g_sfields) / sizeof(g_sfields[0]); i++) {
        if (strcmp(g_sfields[i].st, st) == 0 && strcmp(g_sfields[i].name, field) == 0) {
            *off = g_sfields[i].off;
            *size = g_sfields[i].size;
            return 0;
        }
    }
    return -1;
}

#else

int linux_libc_sfield(const char *st, const char *field, size_t *off, size_t *size) {
    (void)st; (void)field; (void)off; (void)size;
    return -1;
}

long linux_host_getdents(unsigned char *buf, unsigned long cap) {
    (void)buf; (void)cap;
    return -1;
}

int linux_libc_dirent64(const char *field, size_t *off, size_t *size) {
    (void)field; (void)off; (void)size;
    return -1;
}

int linux_libc_const(const char *name, long long *value) {
    (void)name; (void)value;
    return -1;
}

#endif
