#ifndef SAFEDOOR_IPC_H
#define SAFEDOOR_IPC_H

#include "event.h"

int ipc_send_event(int queue_id, long message_type, const EventMessage *event);
/* Returns 1 when a message is read, 0 when queue is empty, -1 on error. */
int ipc_receive_event(int queue_id, long message_type, EventMessage *event);
void event_message_init(EventMessage *event, int code, int source,
                        double value1, double value2, double value3,
                        const char *detail);

#endif
