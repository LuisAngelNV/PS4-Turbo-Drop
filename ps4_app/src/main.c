#include "display.h"
#include "ps4_sandbox.h"
#include "server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __ORBIS__
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>

static int load_sprx_any(const char *name) {
    char p1[128], p2[128], p3[128];
    snprintf(p1, sizeof(p1), "%s", name);
    snprintf(p2, sizeof(p2), "/common/lib/%s", name);
    snprintf(p3, sizeof(p3), "/system/common/lib/%s", name);
    const char *cands[3] = {p1, p2, p3};
    for (int i = 0; i < 3; i++) {
        int m = sceKernelLoadStartModule(cands[i], 0, NULL, 0, NULL, NULL);
        if (m >= 0) return m;
    }
    return -1;
}
#endif

#define SERVER_PORT 8080

static TurboServer g_server;
static volatile sig_atomic_t g_quit_requested = 0;

static void on_quit_signal(int sig) {
    (void)sig;
    g_quit_requested = 1;
}

static void *server_thread_fn(void *arg) {
    (void)arg;
    turbo_server_start_blocking(&g_server);
    return NULL;
}

static void detect_local_ip(char *out, size_t out_sz) {
    snprintf(out, out_sz, "0.0.0.0");

    /* Pure BSD socket probe works via kernel syscalls without extra SPRX dependencies */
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
                if (strcmp(out, "0.0.0.0") != 0) {
                    close(s);
                    return;
                }
            }
        }
        close(s);
    }

#ifdef __ORBIS__
    int nctl_mod = load_sprx_any("libSceNetCtl.sprx");
    if (nctl_mod >= 0) {
        typedef int (*fn_nctl_init_t)(void);
        typedef int (*fn_nctl_get_info_t)(int code, void *info);
        typedef void (*fn_nctl_term_t)(void);
        fn_nctl_init_t fn_init = NULL;
        fn_nctl_get_info_t fn_info = NULL;
        fn_nctl_term_t fn_term = NULL;
        if (sceKernelDlsym(nctl_mod, "sceNetCtlInit", (void **)&fn_init) == 0 &&
            sceKernelDlsym(nctl_mod, "sceNetCtlGetInfo", (void **)&fn_info) == 0 &&
            fn_init && fn_info && fn_init() >= 0) {
            char info_buf[256];
            memset(info_buf, 0, sizeof(info_buf));
            if (fn_info(14, info_buf) == 0 && info_buf[0] != '\0') {
                snprintf(out, out_sz, "%s", info_buf);
            }
            if (sceKernelDlsym(nctl_mod, "sceNetCtlTerm", (void **)&fn_term) == 0 && fn_term) {
                fn_term();
            }
        }
    }
#endif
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

    ps4_display_notify("PS4 TurboDrop: Iniciando...");
    signal(SIGTERM, on_quit_signal);
    signal(SIGINT, on_quit_signal);
    atexit(ps4_restore_sandbox);

    /* 1. Initialize TV VideoOut first */
    int display_ok = (ps4_display_init() == 0);
    if (display_ok) {
        ps4_display_render("INICIANDO RED...", 0, 0, 0, 0.0, "CARGANDO SERVIDOR");
    }

    /* 2. Detect PS4 IP safely */
    char ip[64];
    detect_local_ip(ip, sizeof(ip));

    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d", ip, port);

    /* 3. Escape sandbox so /data and /mnt/usb0 are immediately accessible */
    if (display_ok) {
        ps4_display_render(url, 0, 0, 0, 0.0, "ACTIVANDO ACCESO /DATA...");
    }
    int sandbox_escaped = ps4_escape_sandbox();

    /* 4. Start high-speed HTTP/TAR server */
    turbo_server_init(&g_server, port, root_prefix, ip, sandbox_escaped);

    pthread_t srv_thread;
    if (pthread_create(&srv_thread, NULL, server_thread_fn, NULL) != 0) {
        ps4_display_notify("PS4 TurboDrop: Error iniciando servidor");
        if (display_ok) {
            ps4_display_render(url, sandbox_escaped, 0, 0, 0.0, "ERROR INICIANDO SERVIDOR");
            sleep(5);
            ps4_display_shutdown();
        }
        return 1;
    }

    char toast[160];
    snprintf(toast, sizeof(toast), "PS4 TurboDrop listo: %s", url);
    ps4_display_notify(toast);

#ifdef __ORBIS__
    typedef int (*fn_usvc_init_t)(const OrbisUserServiceInitializeParams *);
    typedef int (*fn_usvc_user_t)(int *);
    typedef int (*fn_pad_init_t)(void);
    typedef int (*fn_pad_open_t)(int, int, int, const void *);
    typedef int (*fn_pad_read_t)(int, OrbisPadData *);
    typedef int (*fn_pad_close_t)(int);

    fn_pad_read_t fn_pad_read = NULL;
    fn_pad_close_t fn_pad_close = NULL;
    int pad_handle = -1;

    int usvc_mod = load_sprx_any("libSceUserService.sprx");
    int pad_mod = load_sprx_any("libScePad.sprx");
    if (usvc_mod >= 0 && pad_mod >= 0) {
        fn_usvc_init_t fn_uinit = NULL;
        fn_usvc_user_t fn_uget = NULL;
        fn_pad_init_t fn_pinit = NULL;
        fn_pad_open_t fn_popen = NULL;

        sceKernelDlsym(usvc_mod, "sceUserServiceInitialize", (void **)&fn_uinit);
        sceKernelDlsym(usvc_mod, "sceUserServiceGetInitialUser", (void **)&fn_uget);
        sceKernelDlsym(pad_mod, "scePadInit", (void **)&fn_pinit);
        sceKernelDlsym(pad_mod, "scePadOpen", (void **)&fn_popen);
        sceKernelDlsym(pad_mod, "scePadReadState", (void **)&fn_pad_read);
        sceKernelDlsym(pad_mod, "scePadClose", (void **)&fn_pad_close);

        if (fn_uinit && fn_uget && fn_pinit && fn_popen && fn_pad_read) {
            OrbisUserServiceInitializeParams uparams;
            uparams.priority = 0x2BC;
            int urc = fn_uinit(&uparams);
            if (urc == 0 || (unsigned int)urc == 0x80960003u) {
                int user_id = -1;
                if (fn_uget(&user_id) == 0 && user_id >= 0 && fn_pinit() >= 0) {
                    pad_handle = fn_popen(user_id, 0, 0, NULL);
                }
            }
        }
    }

    int running = 1;
    int poll_tick = 0;
    uint32_t prev_buttons = 0;
    while (running && !g_quit_requested) {
        if (pad_handle >= 0 && fn_pad_read) {
            OrbisPadData pad;
            memset(&pad, 0, sizeof(pad));
            if (fn_pad_read(pad_handle, &pad) == 0 && pad.connected) {
                uint32_t pressed = pad.buttons & ~prev_buttons;
                prev_buttons = pad.buttons;
                if ((pressed & ORBIS_PAD_BUTTON_CIRCLE) ||
                    (pressed & ORBIS_PAD_BUTTON_OPTIONS)) {
                    running = 0;
                }
                if ((pressed & ORBIS_PAD_BUTTON_TRIANGLE) && !sandbox_escaped) {
                    sandbox_escaped = ps4_escape_sandbox();
                    g_server.sandbox_escaped = sandbox_escaped;
                    ps4_display_notify(sandbox_escaped ? "Acceso /data activado!" : "No se pudo escapar del sandbox");
                }
            }
        }
        if ((++poll_tick % 10) == 0) {
            turbo_server_poll_install(&g_server);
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

    if (pad_handle >= 0 && fn_pad_close) fn_pad_close(pad_handle);
    turbo_server_stop(&g_server);
    pthread_join(srv_thread, NULL);
    if (display_ok) ps4_display_shutdown();
    ps4_restore_sandbox();

    int sys_mod = load_sprx_any("libSceSystemService.sprx");
    if (sys_mod >= 0) {
        typedef int (*fn_load_exec_t)(const char *path, char *const argv[]);
        fn_load_exec_t fn_load_exec = NULL;
        if (sceKernelDlsym(sys_mod, "sceSystemServiceLoadExec", (void **)&fn_load_exec) == 0 && fn_load_exec) {
            fn_load_exec("exit", NULL);
            for (int i = 0; i < 30; i++) usleep(100000);
        }
    }
#else
    printf("PS4 TurboDrop (Host build) -> %s\n", url);
    while (!g_quit_requested) {
        usleep(100000);
    }
    turbo_server_stop(&g_server);
    pthread_join(srv_thread, NULL);
#endif

    return 0;
}
