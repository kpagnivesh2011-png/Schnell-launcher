#ifndef LAUNCHER_COMMON_H
#define LAUNCHER_COMMON_H

/*
 * Shared conventions for LAUNCHER foundational utilities (plan §4.1).
 * This header defines no types or functions; it records the rules every
 * utility module follows so call sites stay predictable.
 *
 * Error handling
 * - Functions that can fail return `bool`: true on success, false on
 *   failure. On failure, output parameters and container contents are
 *   left unchanged unless a function's documentation says otherwise.
 * - Functions returning a pointer return NULL on failure (including a
 *   NULL argument, unless documented otherwise).
 * - Allocation wrappers never abort; NULL means allocation failed (or a
 *   size multiplication overflowed, in which case errno is ENOMEM).
 *   Callers must check for failure and add their own context.
 * - Library utilities never call exit() and never print directly;
 *   reporting goes through launcher/logging.h where needed.
 *
 * Ownership and lifetime
 * - Every owning type has an init/zero-init state and a matching
 *   deinit function. Deinit frees owned memory and resets the object
 *   to its zero state, so it is safe to repeat and safe on NULL.
 * - Pointers documented as "borrowed" must not be freed by the callee
 *   and are invalidated as documented (typically by the next mutating
 *   call on the owner, e.g. dynamic-array/string-buffer growth).
 * - Pointers documented as "owned" are released with free() unless a
 *   matching deinit exists.
 * - NULL is an invalid argument unless a function explicitly documents
 *   that NULL is accepted (deinit functions, cstr-style accessors).
 *
 * Allocation discipline
 * - No hidden allocations: the only allocating operations are the
 *   documented ones (array/strbuf growth, strdup/strndup, and
 *   strbuf_append_format's growth to fit the formatted text).
 * - Growth (array push/reserve, strbuf append) may reallocate; stored
 *   element pointers/indices by pointer into the buffer are invalid
 *   after such a call. Lengths and capacities stay valid.
 *
 * Style
 * - No global mutable state except the logging configuration, which is
 *   set once at startup before any threads are created.
 */

#endif /* LAUNCHER_COMMON_H */
