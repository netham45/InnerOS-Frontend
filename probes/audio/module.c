/* P8 compares a standalone module against a sibling DT_NEEDED dependency. */
#ifdef STANDALONE
int ps5wl_audio_module_probe(int value) { return value + 7; }
#else
extern int ps5wl_audio_probe_add(int);
int ps5wl_audio_module_probe(int value) { return ps5wl_audio_probe_add(value); }
#endif
