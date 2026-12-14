#define _POSIX_C_SOURCE 200809L
#include "processes.h"
#include "ipc.h"
#include "config.h"
#include "console.h"

#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>

static volatile sig_atomic_t decision_running = 1;

static void stop_decision(int signo)
{
    (void)signo;
    decision_running = 0;
}

static void short_pause(void)
{
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR && decision_running) {
    }
}

static void forward_to_logger(int queue_id, const EventMessage *event)
{
    if (ipc_send_event(queue_id, DECISION_TO_LOGGER_MTYPE, event) < 0)
        fprintf(stderr, "[P3 DECISION] Failed to forward event to logger\n");
}

/* P1 vision: presence turns the camera on/off; door events feed its alarm rules. */
static void forward_to_vision(int queue_id, const EventMessage *event)
{
    if (ipc_send_event(queue_id, DECISION_TO_VISION_MTYPE, event) < 0)
        fprintf(stderr, "[P3 DECISION] Failed to forward event to vision\n");
}

void run_decision_process(int queue_id)
{
    int presence_active = 0;
    unsigned int knock_count = 0;
    uint64_t first_knock_ns = 0;
    int repeat_reported = 0;

    signal(SIGINT, stop_decision);
    signal(SIGTERM, stop_decision);

    VLOG("[P3 DECISION] Decision process started\n");
    fflush(stdout);

    while (decision_running) {
        EventMessage event;
        int rc = ipc_receive_event(queue_id,
                                   SENSOR_TO_DECISION_MTYPE,
                                   &event);

        if (rc == 0) {
            short_pause();
            continue;
        }
        if (rc < 0) {
            if (decision_running)
                fprintf(stderr, "[P3 DECISION] Message queue stopped or failed\n");
            break;
        }

        switch (event.code) {
        case EVENT_PRESENCE_ON:
            presence_active = 1;
            knock_count = 0;
            first_knock_ns = 0;
            repeat_reported = 0;
            forward_to_logger(queue_id, &event);
            forward_to_vision(queue_id, &event);
            VLOG("[P3 DECISION] Presence condition met: motion analysis enabled, camera on\n");
            break;

        case EVENT_PRESENCE_OFF:
            presence_active = 0;
            knock_count = 0;
            first_knock_ns = 0;
            repeat_reported = 0;
            forward_to_logger(queue_id, &event);
            forward_to_vision(queue_id, &event);
            VLOG("[P3 DECISION] Visit ended: motion/button/camera off, ultrasonic on\n");
            break;

        case EVENT_BUTTON_PRESS:
            /* Button works only in 감시 모드 (after the 3-s ultrasonic presence). */
            if (!presence_active)
                break;
            forward_to_logger(queue_id, &event);
            forward_to_vision(queue_id, &event);
            break;

        case EVENT_KNOCK:
        case EVENT_STRONG_KNOCK:
            if (!presence_active)
                break;
            forward_to_logger(queue_id, &event);
            forward_to_vision(queue_id, &event);

            if (first_knock_ns == 0 ||
                event.monotonic_ns < first_knock_ns ||
                event.monotonic_ns - first_knock_ns > KNOCK_REPEAT_WINDOW_NS) {
                first_knock_ns = event.monotonic_ns;
                knock_count = 1;
                repeat_reported = 0;
            } else {
                knock_count++;
            }

            if (knock_count >= KNOCK_REPEAT_COUNT && !repeat_reported) {
                EventMessage repeated = event;
                repeated.code = EVENT_REPEATED_KNOCK;
                repeated.source = SOURCE_DOOR_ADXL345;
                repeated.value1 = (double)knock_count;
                snprintf(repeated.detail, sizeof(repeated.detail),
                         "%u independent impacts within %.0f ms; possible repeated knocking pattern",
                         knock_count,
                         (double)KNOCK_REPEAT_WINDOW_NS / 1000000.0);
                forward_to_logger(queue_id, &repeated);
                repeat_reported = 1;
            }
            break;

        case EVENT_HANDLE_ROTATION:
            if (presence_active) {
                forward_to_logger(queue_id, &event);
                forward_to_vision(queue_id, &event);
            }
            break;

        case EVENT_SENSOR_ERROR:
        default:
            forward_to_logger(queue_id, &event);
            break;
        }
    }

    VLOG("[P3 DECISION] Stopped\n");
    fflush(stdout);
}
