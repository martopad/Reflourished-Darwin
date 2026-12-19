/* Linux: the one Mach call the driver makes unguarded (its memory diagnostic), answered from
 * /proc/self/statm. Only what the shared runtime files use; the mach_vm calls are answered by
 * the driver's own Linux branch, as they are on Windows. */
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef int kern_return_t;
typedef unsigned int mach_msg_type_number_t;
typedef int task_flavor_t;
typedef int *task_info_t;
#define KERN_SUCCESS 0
#define TASK_VM_INFO 22
#define TASK_VM_INFO_COUNT 1
typedef struct { uint64_t phys_footprint; } task_vm_info_data_t;
static inline int mach_task_self(void) { return 0; }
kern_return_t tl_linux_task_info(task_vm_info_data_t *info);
#define task_info(task, flavor, info, count) ((void)(task), (void)(flavor), (void)(count), tl_linux_task_info((task_vm_info_data_t *)(info)))