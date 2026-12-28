/*
 * Guest shutdown/force-off overlay for Quit. Drawn by the compositor (a scene buffer above every client), modal: while
 * visible every key press belongs to the prompt and nothing reaches a client. The built-in 5x7 uppercase font means
 * the PS5 build needs no font or text library.
 */
#ifndef PS5WL_QUITPROMPT_H
#define PS5WL_QUITPROMPT_H

#include <stdbool.h>
#include <stdint.h>

enum ps5wl_prompt_key {
	PS5WL_PROMPT_NONE,      /* swallowed, nothing happens */
	PS5WL_PROMPT_CONFIRM,
	PS5WL_PROMPT_FORCE,
	PS5WL_PROMPT_MANAGER,
	PS5WL_PROMPT_CANCEL,
};

/* Pure: Return/KP_Enter/y/Y = shut down; f/F = force off; m/M = the InnerOS manager's page; Escape/n/N/BackSpace = cancel. */
enum ps5wl_prompt_key ps5wl_prompt_key(uint32_t keysym);

/* Pure: render lines of text (letters, space and ? = / . -; anything else draws a box) into an ARGB8888 buffer.
 * Returns a malloc'd w*h array (premultiplied, opaque box with a border) or NULL.  Used by the overlay and by the test. */
uint32_t *ps5wl_prompt_render(const char *const *lines, unsigned nlines, unsigned scale, int *width, int *height);

struct wlr_scene;
struct wlr_output_layout;
struct ps5wl_quit_prompt;

struct ps5wl_quit_prompt *ps5wl_quit_prompt_create(struct wlr_scene *scene, struct wlr_output_layout *layout);
void ps5wl_quit_prompt_show(struct ps5wl_quit_prompt *prompt, bool session_running);
void ps5wl_quit_prompt_hide(struct ps5wl_quit_prompt *prompt);
bool ps5wl_quit_prompt_visible(const struct ps5wl_quit_prompt *prompt);
void ps5wl_quit_prompt_destroy(struct ps5wl_quit_prompt *prompt);

#endif
