/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's functions Wine's tests stopped at after W7 step 4 (WO-060 to
 * WO-074, WO-098): DOS dates, version conditions, drives, long names, the
 * locale's data, hard links. Each answers as Windows does for the one volume,
 * one locale and one version there is; what does not exist here fails with
 * Windows' error for it. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

typedef struct {
    uint16_t year, month, weekday, day, hour, minute, second, ms;
} systime_t;

#define ERR_FILE_NOT_FOUND 2u
#define ERR_ACCESS_DENIED 5u
#define ERR_NOT_SUPPORTED 50u
#define ERR_INVALID_PARAMETER 87u
#define ERR_CALL_NOT_IMPLEMENTED 120u
#define ERR_INSUFFICIENT_BUFFER 122u
#define ERR_BAD_ARGUMENTS 160u
#define ERR_FILENAME_EXCED_RANGE 206u
#define ERR_INVALID_FLAGS 1004u
#define ERR_OLD_WIN_VERSION 1150u
#define ERR_PRIVILEGE_NOT_HELD 1314u
#define INVALID_H ((uint64_t)-1)
#define PATH_UNITS 260u

void SetLastError(uint32_t e);
BOOL32 CloseHandle(uint64_t h);
uint64_t CreateFileW(const uint16_t *name, uint32_t access, uint32_t share, const void *sa,
                     uint32_t disposition, uint32_t flags, uint64_t template_file);
uint32_t GetFileAttributesW(const uint16_t *name);
uint32_t GetShortPathNameA(const char *path, char *buf, uint32_t size);
uint32_t GetShortPathNameW(const uint16_t *path, uint16_t *buf, uint32_t size);
BOOL32 GetVersionExW(void *info);
BOOL32 SystemTimeToFileTime(const systime_t *st, int64_t *ft);
BOOL32 FileTimeToSystemTime(const int64_t *ft, systime_t *st);
int32_t MultiByteToWideChar(uint32_t cp, uint32_t flags, const char *s, int32_t sn, uint16_t *out, int32_t cap);

static BOOL32 refuse(uint32_t e) {
    SetLastError(e);
    return 0;
}

/* ---- time ---------------------------------------------------------------------------- */

/* A DOS date and time: 1980 on, two seconds at a time. A field out of range
 * makes a SYSTEMTIME out of range, which SystemTimeToFileTime refuses. */
BOOL32 DosDateTimeToFileTime(uint16_t date, uint16_t time, int64_t *ft) {
    systime_t st;

    st.year = (uint16_t)(1980u + (date >> 9));
    st.month = (uint16_t)((date >> 5) & 15u);
    st.day = (uint16_t)(date & 31u);
    st.hour = (uint16_t)(time >> 11);
    st.minute = (uint16_t)((time >> 5) & 63u);
    st.second = (uint16_t)((time & 31u) * 2u);
    st.weekday = 0;
    st.ms = 0;
    return SystemTimeToFileTime(&st, ft);
}

BOOL32 FileTimeToDosDateTime(const int64_t *ft, uint16_t *date, uint16_t *time) {
    systime_t st;

    if (!ft || !date || !time) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (!FileTimeToSystemTime(ft, &st)) {
        return 0;
    }
    if (st.year < 1980u || st.year > 2107u) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    *date = (uint16_t)((st.year - 1980u) << 9 | (uint32_t)st.month << 5 | st.day);
    *time = (uint16_t)((uint32_t)st.hour << 11 | (uint32_t)st.minute << 5 | st.second / 2u);
    return 1;
}

/* The clock is the machine's and no program sets it, Linux's either: refused
 * as Windows refuses a caller without SeSystemtimePrivilege, once the time
 * given has been judged. */
BOOL32 SetSystemTime(const systime_t *st) {
    int64_t ft;

    return SystemTimeToFileTime(st, &ft) ? refuse(ERR_PRIVILEGE_NOT_HELD) : 0;
}

BOOL32 SetLocalTime(const systime_t *st) {
    return SetSystemTime(st);
}

/* ---- the version (WO-062) ------------------------------------------------------------ */

/* Three bits a field, at the place of the field's own bit in the type mask:
 * minor, major, build, platform, service pack minor and major, suite, product
 * type. The highest bit named is the one that counts. */
uint64_t VerSetConditionMask(uint64_t mask, uint32_t type, uint8_t condition) {
    uint32_t i;

    condition &= 7u;
    for (i = 8u; i > 0u; i--) {
        if (type & (1u << (i - 1u))) {
            return mask | (uint64_t)condition << (3u * (i - 1u));
        }
    }
    return mask;
}

enum { V_MINOR, V_MAJOR, V_BUILD, V_PLATFORM, V_SPMINOR, V_SPMAJOR, V_SUITE, V_PRODUCT, V_FIELDS };

/* VER_EQUAL 1, GREATER 2, GREATER_EQUAL 3, LESS 4, LESS_EQUAL 5: 1 if it
 * holds, 0 if not, -1 if the condition is none of them. */
static int holds(uint32_t have, uint32_t want, uint32_t condition) {
    switch (condition) {
        case 1u: return have == want;
        case 2u: return have > want;
        case 3u: return have >= want;
        case 4u: return have < want;
        case 5u: return have <= want;
        default: return -1;
    }
}

/* Major, minor and service pack are one number read from the left: the next
 * is looked at only while the ones before are equal, with the condition of the
 * first unless a later one is of the same direction. */
static int verify_version(const uint32_t *want, uint32_t type, uint64_t mask) {
    static const uint8_t order[4] = { V_MAJOR, V_MINOR, V_SPMAJOR, V_SPMINOR };
    uint32_t info[71], have[V_FIELDS], i, last = 0;
    const uint8_t *p = (const uint8_t *)info;
    int ok = 1;

    info[0] = 284u;
    (void)GetVersionExW(info);
    have[V_MAJOR] = info[1];
    have[V_MINOR] = info[2];
    have[V_BUILD] = info[3];
    have[V_PLATFORM] = info[4];
    have[V_SPMAJOR] = *(const uint16_t *)(const void *)(p + 276);
    have[V_SPMINOR] = *(const uint16_t *)(const void *)(p + 278);
    have[V_SUITE] = *(const uint16_t *)(const void *)(p + 280);
    have[V_PRODUCT] = p[282];
    if ((type & 0xFFu) == 0u || mask == 0u) {
        return -1;
    }
    for (i = 0; i < V_FIELDS; i++) {
        uint32_t c = (uint32_t)(mask >> (3u * i)) & 7u;

        if (!(type & (1u << i)) || i == V_MAJOR || i == V_MINOR || i == V_SPMAJOR || i == V_SPMINOR) {
            continue;
        }
        if (i == V_SUITE) {   /* VER_AND, VER_OR */
            if (c != 6u && c != 7u) {
                return -1;
            }
            ok = c == 6u ? (want[i] & have[i]) == want[i] : want[i] == 0u || (want[i] & have[i]) != 0u;
        } else {
            ok = holds(have[i], want[i], c);
        }
        if (ok != 1) {
            return ok;
        }
    }
    for (i = 0; i < 4u; i++) {
        uint32_t f = order[i], c = (uint32_t)(mask >> (3u * f)) & 7u;

        if (!(type & (1u << f))) {
            continue;
        }
        if (last == 0u || last == 1u || (last <= 3u && c >= 1u && c <= 3u) ||
            (last >= 4u && (c == 1u || c == 4u || c == 5u))) {
            last = c;
        }
        ok = holds(have[f], want[f], last);
        if (ok < 0 || have[f] != want[f]) {
            return ok;
        }
    }
    return ok;
}

static BOOL32 verify_info(const uint8_t *info, uint32_t tail, uint32_t type, uint64_t mask) {
    uint32_t want[V_FIELDS];
    int r;

    want[V_MAJOR] = *(const uint32_t *)(const void *)(info + 4);
    want[V_MINOR] = *(const uint32_t *)(const void *)(info + 8);
    want[V_BUILD] = *(const uint32_t *)(const void *)(info + 12);
    want[V_PLATFORM] = *(const uint32_t *)(const void *)(info + 16);
    want[V_SPMAJOR] = *(const uint16_t *)(const void *)(info + tail);
    want[V_SPMINOR] = *(const uint16_t *)(const void *)(info + tail + 2u);
    want[V_SUITE] = *(const uint16_t *)(const void *)(info + tail + 4u);
    want[V_PRODUCT] = info[tail + 6u];
    r = verify_version(want, type, mask);
    return r > 0 ? 1 : refuse(r < 0 ? ERR_BAD_ARGUMENTS : ERR_OLD_WIN_VERSION);
}

BOOL32 VerifyVersionInfoA(const void *info, uint32_t type, uint64_t mask) {
    return verify_info((const uint8_t *)info, 148u, type, mask);
}

BOOL32 VerifyVersionInfoW(const void *info, uint32_t type, uint64_t mask) {
    return verify_info((const uint8_t *)info, 276u, type, mask);
}

/* ---- names and drives ------------------------------------------------------------------ */

/* No volume here keeps 8.3 names, so the long name and the short one are the
 * same (WO-039). */
uint32_t GetLongPathNameW(const uint16_t *path, uint16_t *buf, uint32_t size) {
    return GetShortPathNameW(path, buf, size);
}

uint32_t GetLongPathNameA(const char *path, char *buf, uint32_t size) {
    return GetShortPathNameA(path, buf, size);
}

/* DRIVE_FIXED for C: and for the current drive's root, DRIVE_NO_ROOT_DIR for
 * everything else: only a root has a type. */
uint32_t GetDriveTypeW(const uint16_t *root) {
    if (!root) {
        return 3u;
    }
    if ((root[0] == '\\' || root[0] == '/') && root[1] == 0) {
        return 3u;
    }
    if ((root[0] == 'C' || root[0] == 'c') && root[1] == ':' &&
        (root[2] == 0 || ((root[2] == '\\' || root[2] == '/') && root[3] == 0))) {
        return 3u;
    }
    return 1u;
}

uint32_t GetDriveTypeA(const char *root) {
    uint16_t w[4];
    uint32_t i;

    if (!root) {
        return GetDriveTypeW(0);
    }
    for (i = 0; i < 4u; i++) {   /* a root is three characters at most */
        w[i] = (uint8_t)root[i];
        if (root[i] == 0) {
            return GetDriveTypeW(w);
        }
    }
    return 1u;
}

/* The drives are the machine's: there is no device namespace to add one to. */
BOOL32 DefineDosDeviceW(uint32_t flags, const uint16_t *name, const uint16_t *target) {
    (void)flags;
    (void)name;
    (void)target;
    return refuse(ERR_NOT_SUPPORTED);
}

BOOL32 DefineDosDeviceA(uint32_t flags, const char *name, const char *target) {
    (void)name;
    (void)target;
    return DefineDosDeviceW(flags, 0, 0);
}

/* A machine without WoW64 has no such directory, and Windows says so. */
uint32_t GetSystemWow64DirectoryW(uint16_t *buf, uint32_t size) {
    (void)buf;
    (void)size;
    return (uint32_t)refuse(ERR_CALL_NOT_IMPLEMENTED);
}

uint32_t GetSystemWow64DirectoryA(char *buf, uint32_t size) {
    (void)buf;
    return GetSystemWow64DirectoryW(0, size);
}

/* FileLinkInformation on an open of the file there is (WO-070). */
BOOL32 CreateHardLinkW(const uint16_t *link, const uint16_t *target, const void *sa) {
    uint8_t info[20u + 2u * (PATH_UNITS + 8u)];
    vibeos_ustring_t nt;
    vibeos_nt_iosb_t iosb;
    NTSTATUS_T st;
    uint32_t i;
    uint64_t h;

    (void)sa;
    if (!link || !target || !RtlDosPathNameToNtPathName_U(link, &nt, 0, 0)) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (nt.Length > 2u * (PATH_UNITS + 8u)) {
        RtlFreeUnicodeString(&nt);
        return refuse(ERR_FILENAME_EXCED_RANGE);
    }
    for (i = 0; i < 20u; i++) {
        info[i] = 0;
    }
    *(uint32_t *)(void *)(info + 16) = nt.Length;
    for (i = 0; i < nt.Length; i++) {
        info[20u + i] = ((const uint8_t *)nt.Buffer)[i];
    }
    i = 20u + nt.Length;
    RtlFreeUnicodeString(&nt);
    /* OPEN_EXISTING, everything shared, FILE_WRITE_ATTRIBUTES alone. */
    h = CreateFileW(target, 0x100u, 7u, 0, 3u, 0u, 0);
    if (h == INVALID_H) {
        return 0;
    }
    st = NtSetInformationFile(h, &iosb, info, i, 11u);
    (void)CloseHandle(h);
    if (st != 0) {
        return refuse(RtlNtStatusToDosError((vibeos_ntstatus_t)st));
    }
    return 1;
}

BOOL32 CreateHardLinkA(const char *link, const char *target, const void *sa) {
    uint16_t wl[PATH_UNITS], wt[PATH_UNITS];

    if (!link || !target) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (MultiByteToWideChar(0, 0, link, -1, wl, (int32_t)PATH_UNITS) == 0 ||
        MultiByteToWideChar(0, 0, target, -1, wt, (int32_t)PATH_UNITS) == 0) {
        return refuse(ERR_FILENAME_EXCED_RANGE);
    }
    return CreateHardLinkW(wl, wt, sa);
}

/* ---- the locale (WO-073) ------------------------------------------------------------------
 * en-US, the one there is, whatever locale is named. */

typedef struct {
    uint32_t type;
    const char *text;
} locale_row_t;

static const locale_row_t g_locale[] = {
    { 0x01u, "0409" }, { 0x02u, "English (United States)" }, { 0x03u, "ENU" }, { 0x04u, "English" },
    { 0x05u, "1" }, { 0x06u, "United States" }, { 0x07u, "USA" }, { 0x08u, "United States" },
    { 0x09u, "0409" }, { 0x0Au, "1" }, { 0x0Bu, "437" }, { 0x0Cu, "," }, { 0x0Du, "1" }, { 0x0Eu, "." },
    { 0x0Fu, "," }, { 0x10u, "3;0" }, { 0x11u, "2" }, { 0x12u, "1" }, { 0x13u, "0123456789" },
    { 0x14u, "$" }, { 0x15u, "USD" }, { 0x16u, "." }, { 0x17u, "," }, { 0x18u, "3;0" }, { 0x19u, "2" },
    { 0x1Au, "2" }, { 0x1Bu, "0" }, { 0x1Cu, "0" }, { 0x1Du, "/" }, { 0x1Eu, ":" }, { 0x1Fu, "M/d/yyyy" },
    { 0x20u, "dddd, MMMM d, yyyy" }, { 0x21u, "0" }, { 0x22u, "2" }, { 0x23u, "0" }, { 0x24u, "1" },
    { 0x25u, "0" }, { 0x26u, "0" }, { 0x27u, "0" }, { 0x28u, "AM" }, { 0x29u, "PM" },
    { 0x2Au, "Monday" }, { 0x2Bu, "Tuesday" }, { 0x2Cu, "Wednesday" }, { 0x2Du, "Thursday" },
    { 0x2Eu, "Friday" }, { 0x2Fu, "Saturday" }, { 0x30u, "Sunday" },
    { 0x31u, "Mon" }, { 0x32u, "Tue" }, { 0x33u, "Wed" }, { 0x34u, "Thu" }, { 0x35u, "Fri" },
    { 0x36u, "Sat" }, { 0x37u, "Sun" },
    { 0x38u, "January" }, { 0x39u, "February" }, { 0x3Au, "March" }, { 0x3Bu, "April" }, { 0x3Cu, "May" },
    { 0x3Du, "June" }, { 0x3Eu, "July" }, { 0x3Fu, "August" }, { 0x40u, "September" }, { 0x41u, "October" },
    { 0x42u, "November" }, { 0x43u, "December" },
    { 0x44u, "Jan" }, { 0x45u, "Feb" }, { 0x46u, "Mar" }, { 0x47u, "Apr" }, { 0x48u, "May" },
    { 0x49u, "Jun" }, { 0x4Au, "Jul" }, { 0x4Bu, "Aug" }, { 0x4Cu, "Sep" }, { 0x4Du, "Oct" },
    { 0x4Eu, "Nov" }, { 0x4Fu, "Dec" },
    { 0x50u, "" }, { 0x51u, "-" }, { 0x59u, "en" }, { 0x5Au, "US" }, { 0x5Cu, "en-US" }, { 0x79u, "h:mm tt" },
    { 0x1001u, "English" }, { 0x1002u, "United States" }, { 0x1003u, "h:mm:ss tt" }, { 0x1004u, "1252" },
    { 0x1005u, "0" }, { 0x1006u, "MMMM yyyy" }, { 0x1007u, "US Dollar" }, { 0x1008u, "US Dollar" },
    { 0x1009u, "1" }, { 0x100Cu, "6" }, { 0x1010u, "1" },
};

static uint32_t digits(const char *s, uint32_t base) {
    uint32_t v = 0;

    for (; *s >= '0' && *s <= '9'; s++) {
        v = v * base + (uint32_t)(*s - '0');
    }
    return v;
}

/* The row's text, or - with LOCALE_RETURN_NUMBER - its value in the first two
 * characters; the count, terminator included. */
int GetLocaleInfoW(uint32_t lcid, uint32_t type, uint16_t *out, int cap) {
    const uint32_t which = type & 0xFFFFu;
    const char *text = 0;
    uint32_t i;
    int n;

    (void)lcid;
    if (cap < 0 || (cap > 0 && !out)) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    for (i = 0; i < sizeof(g_locale) / sizeof(g_locale[0]); i++) {
        if (g_locale[i].type == which) {
            text = g_locale[i].text;
        }
    }
    if (!text) {
        return refuse(ERR_INVALID_FLAGS);
    }
    if (type & 0x20000000u) {
        /* LOCALE_ILANGUAGE and IDEFAULTLANGUAGE are written in hexadecimal. */
        uint32_t v = digits(text, which == 0x01u || which == 0x09u ? 16u : 10u);

        if (text[0] < '0' || text[0] > '9') {
            return refuse(ERR_INVALID_FLAGS);
        }
        if (cap == 0) {
            return 2;
        }
        if (cap < 2) {
            return refuse(ERR_INSUFFICIENT_BUFFER);
        }
        out[0] = (uint16_t)v;
        out[1] = (uint16_t)(v >> 16);
        return 2;
    }
    for (n = 0; text[n]; n++) {
    }
    n++;
    if (cap == 0) {
        return n;
    }
    if (cap < n) {
        return refuse(ERR_INSUFFICIENT_BUFFER);
    }
    for (i = 0; i < (uint32_t)n; i++) {
        out[i] = (uint8_t)text[i];
    }
    return n;
}

int GetLocaleInfoA(uint32_t lcid, uint32_t type, char *out, int cap) {
    uint16_t w[32];
    int n = GetLocaleInfoW(lcid, type, w, 32), i;

    if (n == 0) {
        return 0;
    }
    if (cap < 0 || (cap > 0 && !out)) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (type & 0x20000000u) {
        n = 4;   /* the number's bytes, as the A form counts */
    }
    if (cap == 0) {
        return n;
    }
    if (cap < n) {
        return refuse(ERR_INSUFFICIENT_BUFFER);
    }
    for (i = 0; i < n; i++) {
        out[i] = (type & 0x20000000u) ? ((const char *)w)[i] : (char)w[i];
    }
    return n;
}
