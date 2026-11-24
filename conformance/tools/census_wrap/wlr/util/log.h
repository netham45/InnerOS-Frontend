/* Host-test stub of wlroots' log.h: wlr_log goes to stdout and into the capture buffer the test inspects. */
#ifndef STUB_WLR_LOG_H
#define STUB_WLR_LOG_H
enum wlr_log_importance { WLR_SILENT, WLR_ERROR, WLR_INFO, WLR_DEBUG };
void stub_wlr_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define wlr_log(verb, fmt, ...) stub_wlr_log("[wlr] " fmt "\n", ##__VA_ARGS__)
#endif
