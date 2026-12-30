/* termios over the MOS terminal modes (MOS_TTY_GET_MODE / MOS_TTY_SET_MODE). */
#include <termios.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <mos/mos.h>

int tcgetattr(int fd, struct termios* t) {
    int m = mos_ioctl(fd, MOS_TTY_GET_MODE, 0);
    if (m < 0) return -1;                      /* errno ENOTTY or EBADF */
    memset(t, 0, sizeof *t);
    t->c_iflag = (m & MOS_TTY_ICANON ? ICRNL : 0) | IUTF8;
    t->c_oflag = OPOST | ONLCR;
    t->c_cflag = CS8 | CREAD | B38400;
    t->c_lflag = (m & MOS_TTY_ICANON ? ICANON | ECHOE | ECHOK : 0) | (m & MOS_TTY_ECHO ? ECHO : 0) |
                 (m & MOS_TTY_ISIG ? ISIG : 0);
    t->c_cc[VINTR] = 3; t->c_cc[VQUIT] = 28; t->c_cc[VERASE] = 127; t->c_cc[VKILL] = 21;
    t->c_cc[VEOF] = 4; t->c_cc[VMIN] = 1; t->c_cc[VTIME] = 0; t->c_cc[VSUSP] = 26;
    t->c_ispeed = t->c_ospeed = B38400;
    return 0;
}

int tcsetattr(int fd, int when, const struct termios* t) {
    if (when != TCSANOW && when != TCSADRAIN && when != TCSAFLUSH) { errno = EINVAL; return -1; }
    int m = (t->c_lflag & ICANON ? MOS_TTY_ICANON : 0) | (t->c_lflag & ECHO ? MOS_TTY_ECHO : 0) |
            (t->c_lflag & ISIG ? MOS_TTY_ISIG : 0);
    return mos_ioctl(fd, MOS_TTY_SET_MODE, (unsigned long)m) < 0 ? -1 : 0;
}

void cfmakeraw(struct termios* t) {
    t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    t->c_oflag &= ~OPOST;
    t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag = (t->c_cflag & ~(CSIZE | PARENB)) | CS8;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}

speed_t cfgetispeed(const struct termios* t) { return t->c_ispeed; }
speed_t cfgetospeed(const struct termios* t) { return t->c_ospeed; }
static int bad_speed(speed_t s) { return s > B38400 && (s < B57600 || s > B921600); }
int cfsetispeed(struct termios* t, speed_t s) {
    if (bad_speed(s)) { errno = EINVAL; return -1; }
    t->c_ispeed = s;
    return 0;
}
int cfsetospeed(struct termios* t, speed_t s) {
    if (bad_speed(s)) { errno = EINVAL; return -1; }
    t->c_ospeed = s;
    return 0;
}
int cfsetspeed(struct termios* t, speed_t s) { return cfsetispeed(t, s) ? -1 : cfsetospeed(t, s); }

/* Output is written through at once and there is no line to drain, flow-control or break. */
static int tty_check(int fd) { return isatty(fd) ? 0 : -1; }
int tcflush(int fd, int queue) { (void)queue; return tty_check(fd); }
int tcdrain(int fd) { return tty_check(fd); }
int tcflow(int fd, int action) { (void)action; return tty_check(fd); }
int tcsendbreak(int fd, int duration) { (void)duration; return tty_check(fd); }
pid_t tcgetsid(int fd) { return mos_ioctl(fd, MOS_TTY_GET_SID, 0); }
