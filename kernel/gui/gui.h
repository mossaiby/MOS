// Window system: compositor + window manager running in a kernel thread.
#pragma once
#include <stdint.h>
#include <mos/gui.h>

namespace proc { struct Process; }

namespace gui {

void init();                                   // input sink + compositor thread (no-op without framebuffer)
bool available();
int create_window(proc::Process* p, const mos_win_params& prm, mos_win_info* out);
int destroy_window(proc::Process* p, int wid);
int present(proc::Process* p, int wid, int x, int y, uint32_t w, uint32_t h);
int next_event(proc::Process* p, int wid, mos_event* ev, uint32_t timeout_ms); // 1 got, 0 timeout
int set_title(proc::Process* p, int wid, const char* title);
int move_resize(proc::Process* p, int wid, int x, int y, uint32_t w, uint32_t h, mos_win_info* out);
int list_windows(mos_win_entry* out, int max);
int activate(int wid, int action);
void screen_info(mos_screen_info* out);
void on_process_exit(proc::Process* p);        // destroy the process's windows
// Testing: read a composited screen pixel.
uint32_t screen_pixel(uint32_t x, uint32_t y);
void wait_idle();                              // until queued input and damage are processed

} // namespace gui
