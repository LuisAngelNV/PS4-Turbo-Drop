#ifndef DISPLAY_H
#define DISPLAY_H

#include <stdint.h>

int ps4_display_init(void);
void ps4_display_notify(const char *message);
void ps4_display_render(
    const char *url,
    int sandbox_escaped,
    uint64_t rx_bytes,
    uint64_t tx_bytes,
    double last_mbps,
    const char *last_event
);
void ps4_display_shutdown(void);

#endif /* DISPLAY_H */
