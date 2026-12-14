#ifndef SAFEDOOR_PROCESSES_H
#define SAFEDOOR_PROCESSES_H

void run_sensor_process(int queue_id);
void run_decision_process(int queue_id);
void run_logger_process(int queue_id);
void run_vision_process(int queue_id);

#endif
