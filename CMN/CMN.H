// Common definitions and error handling for 16-bit DOS mode.
// Provides a shared error channel used by most libraries.
//
// Contracts:
// - LAST_ERROR is a process-global error channel shared by libraries that opt in.
// - The pointed-to message is library-owned, callers must not modify or free it.
// - Any later failing call may overwrite the previous message immediately.
// - get_last_error() always returns a non-NULL string, defaulting to "No error".

#ifndef CMN_H
#define CMN_H

// last error message shared across all libraries
extern const char *LAST_ERROR;

// retrieve the most recent shared error message set by any subsystem
// returns: descriptive error message string (never NULL, may be "No error")
// note: this global message is overwritten by the latest reported failure
const char *get_last_error(void);

#endif
