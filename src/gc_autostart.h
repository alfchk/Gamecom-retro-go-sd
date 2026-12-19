/* license:BSD-3-Clause
 * Tap CARTRIDGE on the Game.com main menu automatically after power-on.
 * From nugget-tgc's frontend/autostart.c, reading pixels straight from the emulated video RAM.
 */
#ifndef GC_AUTOSTART_H
#define GC_AUTOSTART_H

/* Call after each reset: enabled = start the cartridge without the user tapping it */
void gc_autostart_arm(int enabled);
/* Call once per emulated frame. Returns 1 while the stylus should be held at (*x, *y). */
int  gc_autostart_frame(int *x, int *y);
/* 1 when the main menu is on screen (CARTRIDGE not tapped yet) */
int  gc_autostart_menu_visible(void);
/* 1 until the tap is done (or given up) */
int  gc_autostart_active(void);

#endif
