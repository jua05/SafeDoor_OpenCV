#define _POSIX_C_SOURCE 200809L
#include "button.h"
#include "config.h"
#include "console.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <errno.h>
#include <gpiod.h>

struct ButtonInput {
    struct gpiod_chip *chip;
    struct gpiod_line_request *request;
    int candidate_pressed;
    int stable_pressed;
    uint64_t candidate_since_ns;
};

int button_input_init(ButtonInput **out_button)
{
    ButtonInput *button;
    struct gpiod_line_settings *settings = NULL;
    struct gpiod_line_config *line_config = NULL;
    const unsigned int offset = GPIO_BUTTON;
    int result = -1;

    if (!out_button)
        return -1;
    *out_button = NULL;

    button = calloc(1, sizeof(*button));
    if (!button)
        return -1;

    button->chip = gpiod_chip_open(GPIO_CHIP_PATH);
    if (!button->chip) {
        perror("Open GPIO chip for button");
        goto out;
    }

    settings = gpiod_line_settings_new();
    line_config = gpiod_line_config_new();
    if (!settings || !line_config) {
        perror("Allocate button GPIO settings");
        goto out;
    }

    if (gpiod_line_settings_set_direction(
            settings, GPIOD_LINE_DIRECTION_INPUT) < 0 ||
        gpiod_line_settings_set_bias(
            settings, GPIOD_LINE_BIAS_PULL_UP) < 0) {
        /* Internal pull-up in addition to the external 10k: keeps the line HIGH
         * even if the external resistor contact is loose (phantom presses). */
        perror("Configure button GPIO input");
        goto out;
    }

    if (gpiod_line_config_add_line_settings(
            line_config, &offset, 1, settings) < 0) {
        perror("Add button GPIO line settings");
        goto out;
    }

    button->request = gpiod_chip_request_lines(
        button->chip, NULL, line_config);
    if (!button->request) {
        perror("Request button GPIO line");
        goto out;
    }

    enum gpiod_line_value value =
        gpiod_line_request_get_value(button->request, GPIO_BUTTON);
    if (value == GPIOD_LINE_VALUE_ERROR) {
        perror("Read initial button GPIO value");
        goto out;
    }

    /* External 10k pull-up: HIGH=idle, LOW=pressed. */
    button->stable_pressed = (value == GPIOD_LINE_VALUE_INACTIVE) ? 1 : 0;
    button->candidate_pressed = button->stable_pressed;
    button->candidate_since_ns = 0;

    VLOG("[BUTTON] GPIO%d ready; internal pull-up on (+ external 10k), debounce %llu ms.\n",
           GPIO_BUTTON, (unsigned long long)(BUTTON_DEBOUNCE_NS / 1000000ULL));
    result = 0;
    *out_button = button;
    button = NULL;

out:
    if (settings)
        gpiod_line_settings_free(settings);
    if (line_config)
        gpiod_line_config_free(line_config);
    if (button) {
        if (button->request)
            gpiod_line_request_release(button->request);
        if (button->chip)
            gpiod_chip_close(button->chip);
        free(button);
    }
    return result;
}

int button_input_poll_press(ButtonInput *button, uint64_t now_monotonic_ns)
{
    enum gpiod_line_value value;
    int raw_pressed;

    if (!button || !button->request)
        return -1;

    value = gpiod_line_request_get_value(button->request, GPIO_BUTTON);
    if (value == GPIOD_LINE_VALUE_ERROR) {
        perror("Read button GPIO");
        return -1;
    }

    raw_pressed = (value == GPIOD_LINE_VALUE_INACTIVE) ? 1 : 0;

    if (raw_pressed != button->candidate_pressed) {
        button->candidate_pressed = raw_pressed;
        button->candidate_since_ns = now_monotonic_ns;
        return 0;
    }

    if (button->candidate_pressed != button->stable_pressed &&
        button->candidate_since_ns != 0 &&
        now_monotonic_ns >= button->candidate_since_ns &&
        now_monotonic_ns - button->candidate_since_ns >= BUTTON_DEBOUNCE_NS) {
        button->stable_pressed = button->candidate_pressed;
        if (button->stable_pressed)
            return 1; /* one event per debounced press */
    }

    return 0;
}

void button_input_close(ButtonInput *button)
{
    if (!button)
        return;
    if (button->request)
        gpiod_line_request_release(button->request);
    if (button->chip)
        gpiod_chip_close(button->chip);
    free(button);
}
