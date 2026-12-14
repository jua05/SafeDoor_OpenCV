#define _POSIX_C_SOURCE 200809L
#include "ipc.h"

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/msg.h>
#include <time.h>

int ipc_send_event(int queue_id, long message_type, const EventMessage *event)
{
    EventMessage copy;

    if (!event || message_type <= 0) {
        errno = EINVAL;
        return -1;
    }

    copy = *event;
    copy.mtype = message_type;

    if (msgsnd(queue_id, &copy, EVENT_MESSAGE_SIZE, IPC_NOWAIT) < 0) {
        if (errno == EAGAIN) {
            fprintf(stderr, "[IPC] Queue full; event dropped (code=%d)\n", event->code);
            return 0;
        }
        perror("msgsnd");
        return -1;
    }

    return 1;
}

int ipc_receive_event(int queue_id, long message_type, EventMessage *event)
{
    ssize_t n;

    if (!event || message_type <= 0) {
        errno = EINVAL;
        return -1;
    }

    n = msgrcv(queue_id, event, EVENT_MESSAGE_SIZE, message_type, IPC_NOWAIT);
    if (n >= 0)
        return 1;

    if (errno == ENOMSG || errno == EINTR)
        return 0;

    if (errno == EIDRM || errno == EINVAL)
        return -1;

    perror("msgrcv");
    return -1;
}

void event_message_init(EventMessage *event, int code, int source,
                        double value1, double value2, double value3,
                        const char *detail)
{
    struct timespec realtime_ts;
    struct timespec monotonic_ts;

    memset(event, 0, sizeof(*event));
    event->mtype = 1;
    event->code = code;
    event->source = source;
    event->value1 = value1;
    event->value2 = value2;
    event->value3 = value3;

    if (clock_gettime(CLOCK_REALTIME, &realtime_ts) == 0) {
        event->realtime_sec = (int64_t)realtime_ts.tv_sec;
        event->realtime_nsec = (int32_t)realtime_ts.tv_nsec;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &monotonic_ts) == 0) {
        event->monotonic_ns = (uint64_t)monotonic_ts.tv_sec * 1000000000ULL
                            + (uint64_t)monotonic_ts.tv_nsec;
    }

    if (detail)
        snprintf(event->detail, sizeof(event->detail), "%s", detail);
}
