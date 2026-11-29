#define _POSIX_C_SOURCE 200809L

#include "hal/button.h"

#include <errno.h>
#include <gpiod.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

enum { START, STOP, BUTTON_COUNT, DEBOUNCE_MS = 25 };
static const char *const line_names[] = { "GPIO4", "GPIO6" };

struct ButtonState {
    bool down;
    bool sampled_down;
    int64_t changed_at_ms;
};

struct ButtonInput {
    struct gpiod_line *lines[BUTTON_COUNT];
    struct ButtonState state[BUTTON_COUNT];
    bool start_pending;
    int64_t start_at_ms;
};

ButtonInput *button_open(void)
{
    ButtonInput *buttons = calloc(1, sizeof(*buttons));
    if (buttons == NULL)
        return NULL;

    for (size_t i = 0; i < BUTTON_COUNT; ++i) {
        buttons->lines[i] = gpiod_line_find(line_names[i]);
        if (buttons->lines[i] == NULL)
            goto fail;

        if (gpiod_line_request_input_flags(buttons->lines[i], "photobooth-buttons",
                GPIOD_LINE_REQUEST_FLAG_BIAS_PULL_UP) < 0)
            goto fail;

        int value = gpiod_line_get_value(buttons->lines[i]);
        if (value < 0)
            goto fail;

        buttons->state[i].down = value == 0;
        buttons->state[i].sampled_down = value == 0;
    }
    return buttons;

fail: {
        int saved_errno = errno;
        button_close(buttons);
        errno = saved_errno;
        return NULL;
    }
}

static bool update_state(struct ButtonState *state, bool down, int64_t now_ms)
{
    if (down != state->sampled_down) {
        state->sampled_down = down;
        state->changed_at_ms = now_ms;
    }

    if (state->down != down && now_ms - state->changed_at_ms >= DEBOUNCE_MS) {
        state->down = down;
        return true;
    }
    return false;
}

int button_poll(ButtonInput *buttons, bool start_enabled)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    int64_t now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;

    bool changed[BUTTON_COUNT];
    for (size_t i = 0; i < BUTTON_COUNT; ++i) {
        int value = gpiod_line_get_value(buttons->lines[i]);
        if (value < 0)
            return -1;
        changed[i] = update_state(&buttons->state[i], value == 0, now_ms);
    }

    // Stop cancels an in-progress hold as well as taking priority over Start.
    if (buttons->state[STOP].down) {
        buttons->start_pending = false;
        return changed[STOP] ? BUTTON_STOP : 0;
    }

    if (!start_enabled) {
        buttons->start_pending = false;
        return 0;
    }

    const struct ButtonState *start = &buttons->state[START];
    if (changed[START] && start->down) {
        buttons->start_pending = true;
        buttons->start_at_ms = start->changed_at_ms;
    }

    if (!buttons->start_pending)
        return 0;

    if (changed[START] && !start->down) {
        buttons->start_pending = false;
        int64_t held_ms = start->changed_at_ms - buttons->start_at_ms;
        return held_ms >= BUTTON_HOLD_MS ? BUTTON_BURST : BUTTON_START;
    }

    if (start->sampled_down && now_ms - buttons->start_at_ms >= BUTTON_HOLD_MS) {
        buttons->start_pending = false;
        return BUTTON_BURST;
    }
    return 0;
}

void button_close(ButtonInput *buttons)
{
    if (buttons == NULL)
        return;

    for (size_t i = 0; i < BUTTON_COUNT; ++i) {
        if (buttons->lines[i] != NULL)
            gpiod_line_close_chip(buttons->lines[i]);
    }
    free(buttons);
}
