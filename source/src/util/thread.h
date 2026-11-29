/* Minimal thread wrapper (Windows threads / pthreads); MinGW has no C11 <threads.h>. */
#ifndef VF_THREAD_H
#define VF_THREAD_H

#ifndef _WIN32
#include <pthread.h>
#endif

typedef struct VfThread {
    void *handle;          /* HANDLE on Windows */
    int started;
#ifndef _WIN32
    pthread_t pt;
#endif
} VfThread;

int  vf_thread_start(VfThread *t, void (*fn)(void *), void *arg);   /* 0 = ok */
void vf_thread_join(VfThread *t);                                    /* no-op if not started */

#endif
