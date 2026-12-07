#ifndef JAILBREAK_H
#define JAILBREAK_H

/* Attempts sandbox escape (via libjbc when available) and checks /data write access.
 * Returns 1 if /data is writable (sandbox escaped / unjailed), 0 otherwise. */
int ps4_escape_sandbox(void);

#endif /* JAILBREAK_H */
