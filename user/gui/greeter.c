/* Graphical login (started by init as root). Shows a full-screen background with a login
 * box; on success the process becomes the user (groups, gid, uid), changes to the home
 * directory and executes /bin/desktop, which keeps this pid. When the desktop session
 * ends, init starts the greeter again. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mos/faillock.h>
#include <pwd.h>
#include <grp.h>
#include <shadow.h>
#include <crypt.h>
#include <mos/mos.h>
#include <mos/mosgui.h>

extern char** environ;

#define BOX_W 360
#define BOX_H 230

static mgui_window *g_bg, *g_box;
static char g_user[32], g_pass[64];
static int g_field;          /* 0 user name, 1 password */
static char g_msg[64];

/* Where the box goes: the middle, or on a wide screen (a phone held sideways) high enough that
 * the on-screen keyboard leaves it free. */
static int box_y(int w, int h) { return w > h && h <= 720 ? h / 6 + 10 : (h - BOX_H) / 2; }

static void draw_bg(void) {
    mgui_canvas c = mgui_canvas_of(g_bg);
    mgui_gradient(&c, 0, 0, c.w, c.h, MGUI_RGB(22, 42, 70), MGUI_RGB(52, 104, 156));
    mgui_font* big = mgui_font_open(MGUI_FONT_SANS_BOLD, 40);
    const char* t = "MOS";
    int tw = mgui_text_width(big, t);
    mgui_draw_text(&c, big, (c.w - tw) / 2, box_y(c.w, c.h) - 80, t, 0xFFFFFF);
    mgui_present(g_bg);
}

static void field(mgui_canvas* c, int y, const char* label, const char* text, int active, int secret) {
    mgui_font* f = mgui_font_ui();
    mgui_draw_text(c, f, 24, y, label, MGUI_FG);
    int fy = y + 18;
    mgui_fill_rect(c, 24, fy, BOX_W - 48, 26, 0xFFFFFF);
    mgui_rect(c, 24, fy, BOX_W - 48, 26, active ? MGUI_ACCENT : 0xA0A0A8);
    char shown[64];
    size_t n = strlen(text);
    if (secret) { memset(shown, '*', n < 63 ? n : 63); shown[n < 63 ? n : 63] = 0; }
    else snprintf(shown, sizeof shown, "%s", text);
    int tx = 30 + mgui_draw_text(c, f, 30, fy + (26 - mgui_font_height(f)) / 2, shown, MGUI_FG);
    if (active) mgui_fill_rect(c, tx + 1, fy + 5, 1, 16, MGUI_FG);
}

static void draw_box(void) {
    mgui_canvas c = mgui_canvas_of(g_box);
    mgui_clear(&c, MGUI_BG);
    mgui_draw_text(&c, mgui_font_ui_bold(), 24, 16, "Log in to MOS", MGUI_ACCENT);
    field(&c, 48, "User name", g_user, g_field == 0, 0);
    field(&c, 104, "Password", g_pass, g_field == 1, 1);
    mgui_button(&c, BOX_W - 24 - 90, 166, 90, 28, "Log in", 0);
    if (g_msg[0]) mgui_draw_text(&c, mgui_font_ui(), 24, 172, g_msg, 0xC03030);
    mgui_present(g_box);
}

static void wipe(char* s, size_t n) {
    volatile char* p = s;
    while (n--) *p++ = 0;
}

static void try_login(void) {
    struct passwd* pw = getpwnam(g_user);
    long locked = pw ? mos_faillock_locked(g_user) : 0; /* refused even with the right password */
    struct spwd* sp = pw && !locked ? getspnam(g_user) : 0;
    int ok = sp && mos_crypt_check(g_pass, sp->sp_pwdp);
    if (pw && !locked) mos_faillock_record(g_user, ok);
    wipe(g_pass, sizeof g_pass);
    if (!ok) {
        mos_sleep_ms(800);
        if (locked < 0) snprintf(g_msg, sizeof g_msg, "Account locked: too many failed logins");
        else if (locked) snprintf(g_msg, sizeof g_msg, "Account locked; try again in %ld s", locked);
        else snprintf(g_msg, sizeof g_msg, "Wrong user name or password");
        g_field = 1;
        draw_box();
        return;
    }
    static char name[32], dir[128];
    snprintf(name, sizeof name, "%s", pw->pw_name);
    snprintf(dir, sizeof dir, "%s", pw->pw_dir);
    gid_t gid = pw->pw_gid;
    uid_t uid = pw->pw_uid;
    /* the windows belong to this process: remove them before the desktop takes over the pid */
    mgui_destroy(g_box);
    mgui_destroy(g_bg);
    if (initgroups(name, gid) || setgid(gid) || setuid(uid)) {
        perror("greeter: cannot change user");
        exit(1);
    }
    if (chdir(dir)) chdir("/");
    setenv("HOME", dir, 1);
    setenv("USER", name, 1);
    setenv("LOGNAME", name, 1);
    setenv("SHELL", "/bin/sh", 1);
    char* argv[] = {(char*)"desktop", 0};
    execve("/bin/desktop", argv, environ);
    perror("greeter: /bin/desktop");
    exit(1);
}

int main(void) {
    mos_screen_info si;
    if (mgui_screen(&si)) return 1;
    g_bg = mgui_create("login", 0, 0, (int)si.width, (int)si.height, MOS_WIN_DESKTOP);
    g_box = mgui_create("Log in", ((int)si.width - BOX_W) / 2, box_y((int)si.width, (int)si.height), BOX_W, BOX_H,
                        MOS_WIN_DECORATED | MOS_WIN_NOMINIMIZE);
    if (!g_bg || !g_box) return 1;
    draw_bg();
    draw_box();
    for (;;) {
        mos_event ev;
        if (mgui_next_event(0, &ev, 0) <= 0) continue;
        if (ev.type == MOS_EV_RESIZE && ev.wid == g_bg->wid) {   /* the screen changed size */
            if (mgui_resize(g_bg, (int)ev.w, (int)ev.h) == 0) draw_bg();
            mgui_move(g_box, ((int)ev.w - BOX_W) / 2, box_y((int)ev.w, (int)ev.h));
            continue;
        }
        if (ev.wid != g_box->wid) continue;
        if (ev.type == MOS_EV_MOUSE_DOWN) {
            if (ev.y >= 66 && ev.y < 92) g_field = 0;
            else if (ev.y >= 122 && ev.y < 148) g_field = 1;
            else if (ev.y >= 166 && ev.y < 194 && ev.x >= BOX_W - 114) { try_login(); continue; }
            draw_box();
        } else if (ev.type == MOS_EV_KEY_DOWN) {
            char* s = g_field ? g_pass : g_user;
            size_t cap = g_field ? sizeof g_pass : sizeof g_user, n = strlen(s);
            if (ev.key == MOS_KEY_ENTER) {
                if (g_field == 0) g_field = 1;
                else { try_login(); continue; }
            } else if (ev.key == MOS_KEY_TAB) {
                g_field ^= 1;
            } else if (ev.key == MOS_KEY_BACKSPACE) {
                if (n) s[n - 1] = 0;
            } else if (ev.ch >= 32 && ev.ch < 127 && n + 1 < cap) {
                s[n] = (char)ev.ch;
                s[n + 1] = 0;
            }
            g_msg[0] = 0;
            draw_box();
        } else if (ev.type == MOS_EV_CLOSE) {
            /* the login box cannot be closed */
        }
    }
}
