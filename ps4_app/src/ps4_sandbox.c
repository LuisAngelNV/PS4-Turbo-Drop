#include "ps4_sandbox.h"

#include <stdint.h>
#include <unistd.h>

#ifdef HAVE_LIBJBC
/* Declared directly to match ps4-libjbc ABI without pulling ps4-libjbc/defs.h
 * (which redefines pid_t/size_t differently from OpenOrbis musl headers). */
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
#endif

int ps4_escape_sandbox(void) {
    if (access("/data", W_OK) == 0) {
        return 1;
    }

#ifdef HAVE_LIBJBC
    struct jbc_cred cr;
    if (jbc_get_cred(&cr) == 0) {
        if (jbc_jailbreak_cred(&cr) == 0) {
            jbc_set_cred(&cr);
        }
    }
#endif

    return (access("/data", W_OK) == 0) ? 1 : 0;
}
