/* String functions beyond the shared common/string.c, plus ctype. */
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>

char* strdup(const char* s) {
    size_t n = strlen(s) + 1;
    char* d = (char*)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

char* strndup(const char* s, size_t n) {
    size_t l = strnlen(s, n);
    char* d = (char*)malloc(l + 1);
    if (d) { memcpy(d, s, l); d[l] = 0; }
    return d;
}

size_t strlcat(char* d, const char* s, size_t n) {
    size_t dl = strnlen(d, n);
    if (dl == n) return n + strlen(s);
    return dl + strlcpy(d + dl, s, n - dl);
}

size_t strspn(const char* s, const char* a) {
    size_t n = 0;
    while (s[n] && strchr(a, s[n])) n++;
    return n;
}

size_t strcspn(const char* s, const char* r) {
    size_t n = 0;
    while (s[n] && !strchr(r, s[n])) n++;
    return n;
}

char* strpbrk(const char* s, const char* a) {
    s += strcspn(s, a);
    return *s ? (char*)s : 0;
}

char* strtok_r(char* s, const char* delim, char** save) {
    if (!s) s = *save;
    if (!s) return 0;
    s += strspn(s, delim);
    if (!*s) { *save = 0; return 0; }
    char* e = s + strcspn(s, delim);
    if (*e) { *e = 0; *save = e + 1; }
    else *save = 0;
    return s;
}

char* strtok(char* s, const char* delim) {
    static char* save;
    return strtok_r(s, delim, &save);
}

int strcoll(const char* a, const char* b) { return strcmp(a, b); }
/* only the C locale: the transformed string is the string itself */
size_t strxfrm(char* d, const char* s, size_t n) {
    size_t len = strlen(s);
    if (n) {
        size_t c = len < n - 1 ? len : n - 1;
        memcpy(d, s, c);
        d[c] = 0;
    }
    return len;
}

int strcasecmp(const char* a, const char* b) {
    for (;; a++, b++) {
        int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b);
        if (x != y || !x) return x - y;
    }
}

int strncasecmp(const char* a, const char* b, size_t n) {
    for (; n; n--, a++, b++) {
        int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b);
        if (x != y || !x) return x - y;
    }
    return 0;
}

char* strerror(int e) {
    switch (e) {
    case 0: return "Success";
    case EPERM: return "Operation not permitted";
    case ENOENT: return "No such file or directory";
    case ESRCH: return "No such process";
    case EINTR: return "Interrupted";
    case EIO: return "I/O error";
    case E2BIG: return "Argument list too long";
    case ENOEXEC: return "Exec format error";
    case EBADF: return "Bad file descriptor";
    case ECHILD: return "No child processes";
    case EAGAIN: return "Resource temporarily unavailable";
    case ENOMEM: return "Out of memory";
    case EACCES: return "Permission denied";
    case EFAULT: return "Bad address";
    case EBUSY: return "Device or resource busy";
    case ETXTBSY: return "Text file busy";
    case EEXIST: return "File exists";
    case EXDEV: return "Cross-device link";
    case ENODEV: return "No such device";
    case ENOTDIR: return "Not a directory";
    case EISDIR: return "Is a directory";
    case EINVAL: return "Invalid argument";
    case EMFILE: return "Too many open files";
    case ENOTTY: return "Not a terminal";
    case EFBIG: return "File too large";
    case ENOSPC: return "No space left on device";
    case ESPIPE: return "Illegal seek";
    case EROFS: return "Read-only file system";
    case EPIPE: return "Broken pipe";
    case ERANGE: return "Result out of range";
    case ENAMETOOLONG: return "File name too long";
    case ENOSYS: return "Function not implemented";
    case ENOTEMPTY: return "Directory not empty";
    case ENOTSOCK: return "Not a socket";
    case EMSGSIZE: return "Message too long";
    case ETOOMANYREFS: return "Too many references";
    case EPROTOTYPE: return "Wrong protocol type for socket";
    case ENOPROTOOPT: return "Protocol not available";
    case EOPNOTSUPP: return "Operation not supported";
    case EAFNOSUPPORT: return "Address family not supported";
    case EISCONN: return "Already connected";
    case EADDRINUSE: return "Address in use";
    case EADDRNOTAVAIL: return "Address not available";
    case ENETUNREACH: return "Network unreachable";
    case ECONNRESET: return "Connection reset";
    case ENOTCONN: return "Not connected";
    case ETIMEDOUT: return "Timed out";
    case ECONNREFUSED: return "Connection refused";
    case EHOSTUNREACH: return "Host unreachable";
    case EALREADY: return "Operation already in progress";
    case EINPROGRESS: return "Operation in progress";
    case ENXIO: return "No such device or address";
    case ENOTBLK: return "Block device required";
    case EMLINK: return "Too many links";
    case EDEADLK: return "Resource deadlock avoided";
    case ENOLCK: return "No locks available";
    case ELOOP: return "Too many levels of symbolic links";
    case ENOMSG: return "No message of desired type";
    case EIDRM: return "Identifier removed";
    case ENOSTR: return "Not a stream";
    case ENODATA: return "No data available";
    case ETIME: return "Timer expired";
    case ENOSR: return "Out of streams resources";
    case ENOLINK: return "Link has been severed";
    case EPROTO: return "Protocol error";
    case EBADMSG: return "Bad message";
    case EDESTADDRREQ: return "Destination address required";
    case EPROTONOSUPPORT: return "Protocol not supported";
    case ENETDOWN: return "Network is down";
    case ENETRESET: return "Connection reset by network";
    case ECONNABORTED: return "Connection aborted";
    case ENOBUFS: return "No buffer space available";
    case ECANCELED: return "Operation canceled";
    case EOWNERDEAD: return "Owner died";
    case ENOTRECOVERABLE: return "State not recoverable";
    case EDOM: return "Numerical argument out of domain";
    case EOVERFLOW: return "Value too large";
    case EILSEQ: return "Invalid or incomplete multibyte character";
    case ENFILE: return "Too many open files in system";
    case EDQUOT: return "Disk quota exceeded";
    }
    return "Unknown error";
}

int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isalpha(int c) { return (unsigned)((c | 32) - 'a') < 26; }
int isdigit(int c) { return (unsigned)(c - '0') < 10; }
int isascii(int c) { return (unsigned)c < 128; }
int toascii(int c) { return c & 0x7f; }
int isxdigit(int c) { return isdigit(c) || (unsigned)((c | 32) - 'a') < 6; }
int isspace(int c) { return c == ' ' || (unsigned)(c - '\t') < 5; }
int isupper(int c) { return (unsigned)(c - 'A') < 26; }
int islower(int c) { return (unsigned)(c - 'a') < 26; }
int isprint(int c) { return (unsigned)(c - 0x20) < 0x5F; }
int isgraph(int c) { return (unsigned)(c - 0x21) < 0x5E; }
int ispunct(int c) { return isgraph(c) && !isalnum(c); }
int iscntrl(int c) { return (unsigned)c < 0x20 || c == 0x7F; }
int isblank(int c) { return c == ' ' || c == '\t'; }
int toupper(int c) { return islower(c) ? c - 32 : c; }
int tolower(int c) { return isupper(c) ? c + 32 : c; }
