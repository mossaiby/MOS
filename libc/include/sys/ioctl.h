#ifndef _SYS_IOCTL_H
#define _SYS_IOCTL_H
/* Terminal control: the window size and the foreground process group. */
#ifdef __cplusplus
extern "C" {
#endif
struct winsize {
    unsigned short ws_row;      /* rows, 0 when not known */
    unsigned short ws_col;      /* columns, 0 when not known */
    unsigned short ws_xpixel;   /* always 0 on MOS */
    unsigned short ws_ypixel;
};
#define TIOCSCTTY  0x540E
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413   /* struct winsize* */
#define TIOCSWINSZ 0x5414   /* const struct winsize*: SIGWINCH to the foreground job */
/* the requests above, and MOS_TTY_* from <mos/mos.h> with an integer argument */
int ioctl(int fd, unsigned long req, ...);
#ifdef __cplusplus
}
#endif
#endif
