#ifndef SERVER_H
#define SERVER_H

#include <pthread.h>
#include <stdint.h>

typedef struct {
    int port;
    char root_prefix[512];
    char ip_str[64];
    int sandbox_escaped;
    volatile int running;
    int listen_fd;

    pthread_mutex_t stats_lock;
    uint64_t total_rx_bytes;
    uint64_t total_tx_bytes;
    double last_mbps;
    char last_event[128];
} TurboServer;

void turbo_server_init(TurboServer *srv, int port, const char *root_prefix, const char *ip_str, int sandbox_escaped);
int turbo_server_start_blocking(TurboServer *srv);
void turbo_server_stop(TurboServer *srv);
void turbo_server_get_stats(TurboServer *srv, uint64_t *rx, uint64_t *tx, double *mbps, char *event_out, size_t event_sz);

#endif /* SERVER_H */
