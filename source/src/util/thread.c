#include "util/thread.h"

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct { void (*fn)(void *); void *arg; } Start;

static unsigned __stdcall tramp(void *p)
{
    Start s = *(Start *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}

int vf_thread_start(VfThread *t, void (*fn)(void *), void *arg)
{
    if (!t || !fn || t->started) return -1;
    Start *s = (Start *)malloc(sizeof *s);
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, tramp, s, 0, NULL);
    if (h == 0) { free(s); return -1; }
    t->handle = (void *)h;
    t->started = 1;
    return 0;
}

void vf_thread_join(VfThread *t)
{
    if (!t || !t->started) return;
    if (t->handle) {
        WaitForSingleObject((HANDLE)t->handle, INFINITE);
        CloseHandle((HANDLE)t->handle);
        t->handle = NULL;
    }
    t->started = 0;
}
#else
#include <pthread.h>
#include <stdlib.h>

typedef struct { void (*fn)(void *); void *arg; } Start;

static void *tramp(void *p)
{
    Start s = *(Start *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}

int vf_thread_start(VfThread *t, void (*fn)(void *), void *arg)
{
    if (!t || !fn || t->started) return -1;
    Start *s = (Start *)malloc(sizeof *s);
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    if (pthread_create(&t->pt, NULL, tramp, s) != 0) { free(s); return -1; }
    t->handle = NULL;
    t->started = 1;
    return 0;
}

void vf_thread_join(VfThread *t)
{
    if (!t || !t->started) return;
    pthread_join(t->pt, NULL);
    t->handle = NULL;
    t->started = 0;
}
#endif
