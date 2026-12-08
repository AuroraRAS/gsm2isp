#ifndef GSM2SIP_AUDIO_PACE_H
#define GSM2SIP_AUDIO_PACE_H

#include <errno.h>
#include <stdint.h>
#include <time.h>

static inline void audio_pace_frame(struct timespec *next, uint64_t period_ns)
{
    const uint64_t ns_per_second = 1000000000;
    uint64_t deadline = (uint64_t)next->tv_sec * ns_per_second + next->tv_nsec + period_ns;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t current = (uint64_t)now.tv_sec * ns_per_second + now.tv_nsec;
    if (deadline < current)
        deadline = current;
    next->tv_sec = (time_t)(deadline / ns_per_second);
    next->tv_nsec = (long)(deadline % ns_per_second);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, next, NULL) == EINTR) {}
}

#endif /* GSM2SIP_AUDIO_PACE_H */
