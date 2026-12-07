#include "ps4_sandbox.h"

#include <unistd.h>

#ifdef HAVE_LIBJBC
#if defined(__has_include)
#if __has_include(<libjbc/jailbreak.h>)
#include <libjbc/jailbreak.h>
#else
#include <jailbreak.h>
#endif
#else
#include <jailbreak.h>
#endif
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
