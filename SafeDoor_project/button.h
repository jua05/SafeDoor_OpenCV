#ifndef SAFEDOOR_BUTTON_H
#define SAFEDOOR_BUTTON_H

#include <stdint.h>

typedef struct ButtonInput ButtonInput;

int button_input_init(ButtonInput **out_button);
/* Returns 1 on a debounced press, 0 otherwise, -1 on error. */
int button_input_poll_press(ButtonInput *button, uint64_t now_monotonic_ns);
void button_input_close(ButtonInput *button);

#endif
