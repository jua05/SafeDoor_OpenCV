#ifndef SAFEDOOR_SENSOR_H
#define SAFEDOOR_SENSOR_H

#include "event.h"

typedef struct SensorSystem SensorSystem;
typedef void (*SensorEventCallback)(const EventMessage *event, void *user_data);

int sensor_system_init(SensorSystem **out_system);
int sensor_system_poll(SensorSystem *system,
                       SensorEventCallback callback,
                       void *user_data);
void sensor_system_close(SensorSystem *system);

/* 감시 모드 (presence confirmed): ultrasonic off, ADXL + button on. */
int sensor_system_presence_active(const SensorSystem *system);
/* End 감시 모드 (camera saw no person for 10 s): sensors off, ultrasonic back on. */
void sensor_system_end_presence(SensorSystem *system, const char *reason,
                                SensorEventCallback callback, void *user_data);

#endif
