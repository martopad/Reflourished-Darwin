/* Linux: sysctlbyname for the names the runtime asks (hw.memsize, hw.ncpu), over sysconf.
 * Linux has no sysctl; the values come from the kernel's own answers instead. */
#pragma once
#include <stddef.h>
int sysctlbyname(const char *name, void *out, size_t *len, void *newp, size_t newlen);