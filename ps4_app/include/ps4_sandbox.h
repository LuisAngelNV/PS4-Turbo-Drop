#ifndef PS4_SANDBOX_H
#define PS4_SANDBOX_H

/* Attempts sandbox escape (via ps4-libjbc when available) and checks /data write access.
 * Returns 1 if /data is writable (sandbox escaped / unjailed), 0 otherwise. */
int ps4_escape_sandbox(void);

#endif /* PS4_SANDBOX_H */
