#ifndef SKI_BUILTIN_SUSPEND_H
#define SKI_BUILTIN_SUSPEND_H

#include <string>

/* Suspension metadata for builtin entry points.
 *
 * A call "may suspend" when it parks the current fiber (waiting for I/O, a
 * task, a timer, a channel, ...).  The runtime owns the table so the
 * frontend's suspension analysis and the builtin registry share one source
 * of truth without a frontend -> exec-host dependency. */

/* True when the dotted public path (for example "std.task.sleep") may
 * suspend. */
bool builtin_path_may_suspend(const std::string &path);

/* True when a method-style builtin with this bare name may suspend on any
 * receiver (for example "recv" or "wait"). */
bool builtin_name_may_suspend(const char *name);

#endif
