/* Linux: glibc's malloc.h, and Darwin's malloc_size under its glibc name. */
#pragma once
#include <malloc.h>
#define malloc_size(p) malloc_usable_size((const void *)(p))