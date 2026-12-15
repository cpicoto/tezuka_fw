#ifndef DVBT_RTMUTEX_H
#define DVBT_RTMUTEX_H

#include <pthread.h>

// A lock shared by a real-time thread and ordinary ones: whoever holds it runs at the priority of the thread that
// waits for it, so a busy thread of a priority in between cannot keep the real-time one waiting.
static inline void rt_mutex_init(pthread_mutex_t* m) {
    pthread_mutexattr_t a;
    if (pthread_mutexattr_init(&a) != 0) { pthread_mutex_init(m, NULL); return; }
    if (pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT) != 0 || pthread_mutex_init(m, &a) != 0)
        pthread_mutex_init(m, NULL);
    pthread_mutexattr_destroy(&a);
}

#endif // DVBT_RTMUTEX_H
