#pragma once
namespace gui {
void fbcon_init();     // start mirroring the kernel log to the framebuffer
void fbcon_disable();  // stop (the compositor owns the screen)
}
