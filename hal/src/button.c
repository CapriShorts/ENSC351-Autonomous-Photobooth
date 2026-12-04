#define _POSIX_C_SOURCE 200809L

#include "hal/button.h"

#include <errno.h>
#include <gpiod.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { START, STOP, BURST, BUTTON_COUNT, DEBOUNCE_MS = 25 };
static const char *const line_names[] = { "GPIO4", "GPIO6", "GPIO22" };

struct ButtonState {
    bool down;
    bool sampled_down;
    int64_t changed_at_ms;
};

struct ButtonInput {
    struct gpiod_line *lines[BUTTON_COUNT];
    struct ButtonState state[BUTTON_COUNT];
    bool start_pending;
};

static struct gpiod_line *open_input(const char *name, struct ButtonState *state)
{
    struct gpiod_line *line = gpiod_line_find(name);
    if (line == NULL)
        return NULL;

    if (gpiod_line_request_input_flags(line, "photobooth-buttons",
            GPIOD_LINE_REQUEST_FLAG_BIAS_PULL_UP) == 0) {
        int value = gpiod_line_get_value(line);
        if (value >= 0) {
            state->down = value == 0;
            state->sampled_down = state->down;
            return line;
        }
    }
    int saved_errno = errno;
    gpiod_line_close_chip(line);
    errno = saved_errno;
    return NULL;
}

ButtonInput *button_open(void)
{
    ButtonInput *buttons = calloc(1, sizeof(*buttons));
    if (buttons == NULL)
        return NULL;

    for (size_t i = 0; i < BUTTON_COUNT; ++i) {
        buttons->lines[i] = open_input(line_names[i], &buttons->state[i]);
        if (buttons->lines[i] != NULL)
            continue;

        if (i == BURST) {
            perror("[BUTTONS] Encoder push switch GPIO22 unavailable");
            continue;
        }

        int saved_errno = errno;
        button_close(buttons);
        errno = saved_errno;
        return NULL;
    }
    return buttons;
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

    bool changed[BUTTON_COUNT] = {false};
    for (size_t i = 0; i < BUTTON_COUNT; ++i) {
        if (buttons->lines[i] == NULL)
            continue;

        int value = gpiod_line_get_value(buttons->lines[i]);
        if (value < 0) {
            if (i != BURST)
                return -1;
            perror("[BUTTONS] Failed to read encoder push switch");
            gpiod_line_close_chip(buttons->lines[i]);
            buttons->lines[i] = NULL;
            continue;
        }
        changed[i] = update_state(&buttons->state[i], value == 0, now_ms);
    }

    // Stop takes priority over both capture buttons.
    if (buttons->state[STOP].down) {
        buttons->start_pending = false;
        return changed[STOP] ? BUTTON_STOP : 0;
    }

    if (!start_enabled) {
        buttons->start_pending = false;
        return 0;
    }

    if (changed[BURST] && buttons->state[BURST].down) {
        buttons->start_pending = false;
        return BUTTON_BURST;
    }

    if (!changed[START])
        return 0;

    bool doStart = !buttons->state[START].down && buttons->start_pending;
    buttons->start_pending = buttons->state[START].down;
    return doStart ? BUTTON_START : 0;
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
