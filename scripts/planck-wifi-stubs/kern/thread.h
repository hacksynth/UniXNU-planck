#ifndef PLANCK_WIFI_STUB_KERN_THREAD_H
#define PLANCK_WIFI_STUB_KERN_THREAD_H

#include <stdint.h>

typedef uintptr_t vm_offset_t;
typedef uintptr_t vm_size_t;
typedef void *thread_t;
typedef int wait_result_t;

#define THREAD_NULL ((thread_t)0)
#define KERN_SUCCESS 0

extern int kernel_thread_start(void (*routine)(void *, wait_result_t),
    void *argument, thread_t *thread);
extern void thread_deallocate(thread_t thread);
extern void thread_terminate(thread_t thread);
extern thread_t current_thread(void);

#endif
