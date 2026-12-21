#include <pthread.h>

#include "gate.h"

static pthread_mutex_t g_gate = PTHREAD_MUTEX_INITIALIZER;
static __thread int g_held = 0;
static __thread int g_yielded = 0;

void engine_gate_enter(void)
{
    pthread_mutex_lock(&g_gate);
    g_held = 1;
    g_yielded = 0;
}

void engine_gate_leave(void)
{
    if (g_held)
    {
        g_held = 0;
        pthread_mutex_unlock(&g_gate);
    }
}

void engine_gate_leave_for_wait(void)
{
    if (g_held && !g_yielded)
    {
        g_held = 0;
        g_yielded = 1;
        pthread_mutex_unlock(&g_gate);
    }
}

void engine_gate_reenter_after_wait(void)
{
    if (g_yielded)
    {
        pthread_mutex_lock(&g_gate);
        g_yielded = 0;
        g_held = 1;
    }
}