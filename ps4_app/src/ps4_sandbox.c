#include "ps4_sandbox.h"

#include <stdint.h>
#include <unistd.h>

#ifdef HAVE_LIBJBC
struct jbc_cred {
    uint32_t uid;
    uint32_t ruid;
    uint32_t svuid;
    uint32_t rgid;
    uint32_t svgid;
    uintptr_t prison;
    uintptr_t cdir;
    uintptr_t rdir;
    uintptr_t jdir;
    uint64_t sceProcType;
    uint64_t sonyCred;
    uint64_t sceProcCap;
};

int jbc_get_cred(struct jbc_cred *ans);
int jbc_jailbreak_cred(struct jbc_cred *ans);
int jbc_set_cred(const struct jbc_cred *newp);

static struct jbc_cred g_orig_cred;
static int g_has_orig_cred = 0;
#endif

int ps4_check_data_access(void) {
    return (access("/data", W_OK) == 0) ? 1 : 0;
}

int ps4_escape_sandbox(void) {
    if (ps4_check_data_access()) {
        return 1;
    }

#ifdef HAVE_LIBJBC
    struct jbc_cred orig;
    if (jbc_get_cred(&orig) == 0) {
        g_orig_cred = orig;
        struct jbc_cred cr = orig;
        if (jbc_jailbreak_cred(&cr) == 0 && jbc_set_cred(&cr) == 0) {
            g_has_orig_cred = 1;
        }
    }
#endif

    return ps4_check_data_access();
}

void ps4_restore_sandbox(void) {
#ifdef HAVE_LIBJBC
    if (g_has_orig_cred) {
        g_has_orig_cred = 0;
        jbc_set_cred(&g_orig_cred);
    }
#endif
}
