/*
Countdown Timer (MM:SS) for OBS Studio
Copyright (C) 2026

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

/* Source type id registered by this plugin. */
#define COUNTDOWN_SOURCE_ID "countdown_timer_source"

/* Procedures exposed on each countdown source's proc handler:
 *   void countdown_toggle()                  start, or pause while running
 *   void countdown_start()
 *   void countdown_pause()
 *   void countdown_reset()                   back to the set time, stopped
 *   void countdown_add(int seconds)          add / subtract time (may be negative)
 *   void countdown_set(int seconds)          set a new time, store it, reset
 *   void countdown_get_state(out int remaining_ms, out int duration_ms,
 *                            out bool running, out bool finished)
 */

#ifdef __cplusplus
extern "C" {
#endif

void register_countdown_source(void);

#ifdef __cplusplus
}
#endif
