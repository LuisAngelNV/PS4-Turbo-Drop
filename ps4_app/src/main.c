#include "display.h"
#include "ps4_sandbox.h"
#include "server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __ORBIS__
#include <orbis/Net.h>
#include <orbis/NetCtl.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>
#endif

#define SERVER_PORT 8080

static TurboServer g_server;

static void *server_thread_fn(void *arg) {
    (void)arg;
    turbo_server_start_blocking(&g_server);
    return NULL;
}

static void detect_local_ip(char *out, size_t out_sz) {
    snprintf(out, out_sz, "0.0.0.0");

#ifdef __ORBIS__
    if (sceNetCtlInit() >= 0) {
        OrbisNetCtlInfo info;
        memset(&info, 0, sizeof(info));
#ifdef ORBIS_NET_CTL_INFO_IP_ADDRESS
        if (sceNetCtlGetInfo(ORBIS_NET_CTL_INFO_IP_ADDRESS, &info) == 0 && info.ip_address[0] != '\0') {
            snprintf(out, out_sz, "%s", info.ip_address);
            sceNetCtlTerm();
            return;
        }
#elif defined(SCE_NET_CTL_INFO_IP_ADDRESS)
        if (sceNetCtlGetInfo(SCE_NET_CTL_INFO_IP_ADDRESS, &info) == 0 && info.ip_address[0] != '\0') {
            snprintf(out, out_sz, "%s", info.ip_address);
            sceNetCtlTerm();
            return;
        }
#endif
        sceNetCtlTerm();
    }
#endif

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s >= 0) {
        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(80);
        inet_pton(AF_INET, "192.0.2.1", &dst.sin_addr);
        if (connect(s, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
            struct sockaddr_in local;
            socklen_t len = sizeof(local);
            if (getsockname(s, (struct sockaddr *)&local, &len) == 0) {
                inet_ntop(AF_INET, &local.sin_addr, out, (socklen_t)out_sz);
            }
        }
        close(s);
    }
}

int main(int argc, char *argv[]) {
    int port = SERVER_PORT;
    const char *root_prefix = "";

#ifndef __ORBIS__
    if (argc > 1) port = atoi(argv[1]);
    if (argc > 2) root_prefix = argv[2];
#else
    (void)argc;
    (void)argv;
#endif

    int sandbox_escaped = ps4_escape_sandbox();

    char ip[64];
    detect_local_ip(ip, sizeof(ip));

    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d", ip, port);

    turbo_server_init(&g_server, port, root_prefix, ip, sandbox_escaped);

    pthread_t srv_thread;
    if (pthread_create(&srv_thread, NULL, server_thread_fn, NULL) != 0) {
        ps4_display_notify("PS4 TurboDrop: Error iniciando servidor");
        return 1;
    }

    char toast[160];
    snprintf(toast, sizeof(toast), "PS4 TurboDrop activo: %s", url);
    ps4_display_notify(toast);

    int display_ok = (ps4_display_init() == 0);

#ifdef __ORBIS__
    int pad_handle = -1;
    OrbisUserServiceInitializeParams uparams;
    uparams.priority = 0x2BC;
    if (sceUserServiceInitialize(&uparams) == 0) {
        int user_id = -1;
        if (sceUserServiceGetInitialUser(&user_id) == 0 && user_id >= 0) {
            if (scePadInit() == 0) {
                pad_handle = scePadOpen(user_id, 0, 0, NULL);
            }
        }
    }

    int running = 1;
    while (running) {
        if (pad_handle >= 0) {
            OrbisPadData pad;
            memset(&pad, 0, sizeof(pad));
            if (scePadReadState(pad_handle, &pad) == 0 && pad.connected) {
                if ((pad.buttons & ORBIS_PAD_BUTTON_CIRCLE) ||
                    (pad.buttons & ORBIS_PAD_BUTTON_OPTIONS)) {
                    running = 0;
                }
            }
        }
        if (display_ok) {
            uint64_t rx = 0, tx = 0;
            double mbps = 0.0;
            char evt[128];
            turbo_server_get_stats(&g_server, &rx, &tx, &mbps, evt, sizeof(evt));
            ps4_display_render(url, sandbox_escaped, rx, tx, mbps, evt);
        }
        usleep(100000);
    }

    if (pad_handle >= 0) scePadClose(pad_handle);
    turbo_server_stop(&g_server);
    pthread_join(srv_thread, NULL);
    if (display_ok) ps4_display_shutdown();
#else
    printf("PS4 TurboDrop (Host build) -> %s\n", url);
    (void)display_ok;
    pthread_join(srv_thread, NULL);
#endif

    return 0;
}
