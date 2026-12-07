#include "jailbreak.h"

#include <unistd.h>

#ifdef HAVE_LIBJBC
#include "libjbc/jailbreak.h"
#endif

int ps4_escape_sandbox(void) {
    if (access("/data", W_OK) == 0) {
        return 1;
    }

#ifdef HAVE_LIBJBC
    struct jbc_cred cr;
    if (jbc_get_cred(&cr) == 0) {
        if (jbc_jailbreak_cred(&cr) == 0) {
            cr.jdir = 0;
            cr.sceProcType = 0x3800000000000010ULL;
            cr.sonyCred = 0x40001c0000000000ULL;
            cr.sceProcCap = 0x900000000000ff00ULL;
            jbc_set_cred(&cr);
        }
    }
#endif

    return (access("/data", W_OK) == 0) ? 1 : 0;
}
