/* MOS system information: OS, CPUs, memory usage and live process list. */
#include <stdio.h>
#include <string.h>
#include <mos/mos.h>
#include <mos/mosgui.h>
#define UI mgui_font_ui()

static mgui_window* g_win;

static void bar(mgui_canvas* c, int x, int y, int w, double frac, uint32_t color) {
    mgui_fill_rect(c, x, y, w, 14, 0xD8DCE4);
    mgui_fill_rect(c, x, y, (int)(w * frac), 14, color);
    mgui_rect(c, x, y, w, 14, 0x8890A0);
}

static void draw(void) {
    mgui_canvas c = mgui_canvas_of(g_win);
    mgui_clear(&c, MGUI_BG);
    mos_sysinfo si;
    mos_utsname u;
    mos_get_sysinfo(&si);
    mos_uname(&u);
    char buf[160];
    int y = 10;
    mgui_draw_text(&c, mgui_font_ui_bold(), 12, y, "Operating system", MGUI_ACCENT);
    y += 20;
    snprintf(buf, sizeof buf, "%s %s (%s)", u.sysname, u.release, u.machine);
    mgui_draw_text(&c, UI, 24, y, buf, MGUI_FG);
    y += 18;
    long up = (long)(si.uptime_ms / 1000);
    snprintf(buf, sizeof buf, "Uptime %ldh %02ldm %02lds, %u processes", up / 3600, up / 60 % 60, up % 60, si.procs);
    mgui_draw_text(&c, UI, 24, y, buf, MGUI_FG);
    y += 28;
    mgui_draw_text(&c, mgui_font_ui_bold(), 12, y, "Processor", MGUI_ACCENT);
    y += 20;
    snprintf(buf, sizeof buf, "%u x %s", si.cpus, si.cpu_brand[0] ? si.cpu_brand : si.cpu_vendor);
    mgui_draw_text(&c, UI, 24, y, buf, MGUI_FG);
    y += 28;
    mgui_draw_text(&c, mgui_font_ui_bold(), 12, y, "Memory", MGUI_ACCENT);
    y += 20;
    double used = si.total_mem ? (double)(si.total_mem - si.free_mem) / (double)si.total_mem : 0;
    bar(&c, 24, y, c.w - 48, used, 0x4A90D0);
    y += 20;
    snprintf(buf, sizeof buf, "%lu MiB used of %lu MiB (kernel heap %lu KiB)",
             (unsigned long)((si.total_mem - si.free_mem) >> 20), (unsigned long)(si.total_mem >> 20),
             (unsigned long)(si.kernel_heap >> 10));
    mgui_draw_text(&c, UI, 24, y, buf, MGUI_FG);
    y += 28;
    mgui_draw_text(&c, mgui_font_ui_bold(), 12, y, "Processes", MGUI_ACCENT);
    y += 20;
    static mgui_font* mono;
    if (!mono) mono = mgui_font_open(MGUI_FONT_MONO, 14);
    int lh = mgui_font_height(mono);
    mgui_draw_text(&c, mono, 24, y, "  PID  PPID THR  CPU(ms)  NAME", 0x505060);
    y += lh + 2;
    mos_procinfo p[32];
    int n = mos_proc_list(p, 32);
    for (int i = 0; i < n && y < c.h - lh - 2; i++, y += lh) {
        snprintf(buf, sizeof buf, "%5d %5d %3u %8lu  %s", p[i].pid, p[i].ppid, p[i].threads,
                 (unsigned long)p[i].cpu_ticks, p[i].name);
        mgui_draw_text(&c, mono, 24, y, buf, MGUI_FG);
    }
    mgui_present(g_win);
}

int main(void) {
    g_win = mgui_create("System Information", -1, -1, 520, 500, MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
    if (!g_win) return 1;
    draw();
    for (;;) {
        mos_event ev;
        int r = mgui_next_event(g_win, &ev, 1000);
        if (r > 0 && ev.type == MOS_EV_CLOSE) break;
        if (r > 0 && ev.type == MOS_EV_RESIZE) mgui_resize(g_win, (int)ev.w, (int)ev.h);
        draw();
    }
    mgui_destroy(g_win);
    return 0;
}
