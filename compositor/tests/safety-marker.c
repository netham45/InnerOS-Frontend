/* Host fixture for backend callback phase restoration across every exit. */
#include "ps5.h"
#include <assert.h>
#include <string.h>

static struct ps5_safety_marker current;
static unsigned enters, leaves;

struct ps5_safety_marker ps5_safety_marker_enter(const char *phase) {
 struct ps5_safety_marker previous = current;
 current = (struct ps5_safety_marker){ .phase = phase, .entered_ms = ++enters };
 return previous;
}
void ps5_safety_marker_leave(struct ps5_safety_marker previous) {
 ++leaves;
 current = previous;
}
static int nested_callback(int early) {
 PS5_SAFETY_MARK_CALLBACK("nested");
 assert(strcmp(current.phase, "nested") == 0);
 if (early) return -1;
 return 0;
}
static int callback(int early) {
 PS5_SAFETY_MARK_CALLBACK("input_poll");
 assert(strcmp(current.phase, "input_poll") == 0);
 if (nested_callback(early) != (early ? -1 : 0)) return -2;
 assert(strcmp(current.phase, "input_poll") == 0);
 if (early) return -1;
 return 0;
}
int main(void) {
 current = (struct ps5_safety_marker){ .phase = "output_frame", .entered_ms = 17 };
 assert(callback(1) == -1);
 assert(current.phase && strcmp(current.phase, "output_frame") == 0);
 assert(current.entered_ms == 17);
 assert(callback(0) == 0);
 assert(current.phase && strcmp(current.phase, "output_frame") == 0);
 assert(current.entered_ms == 17);
 assert(enters == 4 && leaves == 4);
 return 0;
}
