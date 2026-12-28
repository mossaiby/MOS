#pragma once
namespace gui {
void fbcon_init();     // start mirroring the kernel log to the framebuffer
void fbcon_disable();  // stop (the compositor owns the screen)
void fbcon_resume();   // the compositor released the screen: show the log again
void fbcon_display_changing();  // a mode change is about to free the framebuffer: stop drawing
void fbcon_display_changed();   // a new display driver or mode: start again on it
// Boot splash (shown unless the boot option splash=0 is given):
void fbcon_progress(unsigned done, unsigned next); // boot reached done %; next milestone at next %
void fbcon_progress_tick();     // time passes: move the bar a little
bool fbcon_splash_active();
void fbcon_splash_finish();     // show the log instead (under the display mode lock, no owner)
}
