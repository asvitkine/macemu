// sdl_hot_insert.h - Shared SDL2/SDL3 hot-insert floppy & CD-ROM image helpers
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef SDL_HOT_INSERT_H
#define SDL_HOT_INSERT_H

struct SDL_Window;

void hot_insert_init(void);
void hot_insert_exit(void);
void hot_insert_request_dialog(void);
void hot_insert_enqueue_path(const char *path);
void hot_insert_poll(SDL_Window *window, void (*release_fullscreen)(void));

#endif // SDL_HOT_INSERT_H
