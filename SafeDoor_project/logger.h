#ifndef SAFEDOOR_LOGGER_H
#define SAFEDOOR_LOGGER_H

#include "event.h"

void logger_write_event(const EventMessage *event);
/* Camera alert/notice from Python (text, optional photo path). */
void logger_write_vision(const char *kind, const char *text, const char *photo);
const char *event_code_name(int code);
const char *event_source_name(int source);

#endif
