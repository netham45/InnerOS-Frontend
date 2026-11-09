/* Embedded so ps5/probe_ban.py can recognise the user-approved wakecheck ELFs (see wakecheck.c). */
static const char wc_marker[] __attribute__((used)) = "lklfb-wakecheck";
