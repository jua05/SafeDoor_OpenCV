#ifndef SAFEDOOR_EVENT_H
#define SAFEDOOR_EVENT_H

#include <stdint.h>
#include <time.h>

/* SysV message queue requires the first field to be a positive long. */
typedef struct {
    long mtype;
    int32_t code;
    int32_t source;
    int64_t realtime_sec;
    int32_t realtime_nsec;
    uint64_t monotonic_ns;
    double value1;
    double value2;
    double value3;
    char detail[128];
} EventMessage;

#define EVENT_MESSAGE_SIZE (sizeof(EventMessage) - sizeof(long))

enum EventCode {
    EVENT_NONE = 0,
    EVENT_PRESENCE_ON = 1,
    EVENT_PRESENCE_OFF = 2,
    EVENT_KNOCK = 3,
    EVENT_STRONG_KNOCK = 4,
    EVENT_REPEATED_KNOCK = 5,
    EVENT_HANDLE_ROTATION = 6,
    EVENT_BUTTON_PRESS = 7,
    EVENT_SENSOR_ERROR = 8
};

enum EventSource {
    SOURCE_SYSTEM = 0,
    SOURCE_ULTRASONIC = 1,
    SOURCE_HANDLE_ADXL345 = 2,
    SOURCE_DOOR_ADXL345 = 3,
    SOURCE_BUTTON = 4,
    SOURCE_VISION_PLACEHOLDER = 5
};

#endif
