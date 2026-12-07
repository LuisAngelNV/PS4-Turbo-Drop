#ifndef PS4_SANDBOX_H
#define PS4_SANDBOX_H

/* Safe check: returns 1 if /data is writable, 0 otherwise (never crashes). */
int ps4_check_data_access(void);

/* Attempts sandbox escape via ps4-libjbc on demand.
 * Returns 1 if /data becomes writable, 0 otherwise. */
int ps4_escape_sandbox(void);

/* Restores original process credentials saved before ps4_escape_sandbox().
 * Must be called before exiting so Orbis OS does not throw CE-34878-0. */
void ps4_restore_sandbox(void);

#endif /* PS4_SANDBOX_H */
