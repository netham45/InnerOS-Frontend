/* Asks the InnerOS manager (loopback port 9640, no access code) to put its own page on the screen, as its dashboard tile does.
 * Linux goes on in the background. Waits for the manager's socket for at most half a second, and for no answer:
 * false means that no manager took the request. */
#ifndef PS5WL_MANAGER_PAGE_H
#define PS5WL_MANAGER_PAGE_H
#include <stdbool.h>

bool ps5wl_manager_page_open(void);
#endif
