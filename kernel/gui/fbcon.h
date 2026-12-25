#pragma once
namespace gui {
void fbcon_init();     // start mirroring the kernel log to the framebuffer
void fbcon_disable();  // stop (the compositor owns the screen)
void fbcon_resume();   // the compositor released the screen: show the log again
void fbcon_display_changing();  // a mode change is about to free the framebuffer: stop drawing
void fbcon_display_changed();   // a new display driver or mode: start again on it
}
