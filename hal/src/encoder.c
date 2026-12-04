#define _POSIX_C_SOURCE 200809L

#include "hal/encoder.h"

#include <errno.h>
#include <fcntl.h>
#include <gpiod.h>
#include <linux/gpio.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

enum {
    PHASE_COUNT = 2,
    PHASE_A = 2,
    PHASE_B = 1,
    BOTH_PHASES = PHASE_A | PHASE_B,
    EDGES_PER_DETENT = 4
};

struct EncoderInput {
    int fd;
    unsigned a_offset;
    unsigned phase;
    unsigned known_phases;
    int edges;
    uint32_t last_sequence;
};

static int request_phase_events(unsigned *a_offset)
{
    const char *const names[PHASE_COUNT] = {"GPIO17", "GPIO18"};
    struct gpiod_line *lines[PHASE_COUNT] = {NULL};
    struct gpio_v2_line_request request = {
        .consumer = "photobooth-encoder",
        .num_lines = PHASE_COUNT,
        .event_buffer_size = 128,
        .config.flags = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP
                      | GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING
    };
    const char *chip = NULL;
    request.fd = -1;

    // Request both phases together so the kernel orders the edge events.
    for (int i = 0; i < PHASE_COUNT; ++i) {
        lines[i] = gpiod_line_find(names[i]);
        if (lines[i] == NULL)
            goto done;
        const char *name = gpiod_chip_name(gpiod_line_get_chip(lines[i]));
        if (chip != NULL && strcmp(chip, name) != 0) {
            errno = ENODEV;
            goto done;
        }
        chip = name;
        request.offsets[i] = gpiod_line_offset(lines[i]);
    }

    char path[64];
    snprintf(path, sizeof(path), "/dev/%s", chip);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (ioctl(fd, GPIO_V2_GET_LINE_IOCTL, &request) < 0)
            request.fd = -1;
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
    }
    *a_offset = request.offsets[0];

done: {
        int saved_errno = errno;
        for (int i = 0; i < PHASE_COUNT; ++i) {
            if (lines[i] != NULL)
                gpiod_line_close_chip(lines[i]);
        }
        errno = saved_errno;
        return request.fd;
    }
}

EncoderInput *encoder_open(void)
{
    EncoderInput *encoder = calloc(1, sizeof(*encoder));
    if (encoder == NULL)
        return NULL;

    encoder->fd = request_phase_events(&encoder->a_offset);
    struct gpio_v2_line_values levels = {.mask = BOTH_PHASES};
    if (encoder->fd < 0 || fcntl(encoder->fd, F_SETFL, O_NONBLOCK) < 0
        || ioctl(encoder->fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &levels) < 0) {
        int saved_errno = errno;
        encoder_close(encoder);
        errno = saved_errno;
        return NULL;
    }
    encoder->phase = ((levels.bits & 1U) << 1) | ((levels.bits & 2U) >> 1);
    encoder->known_phases = BOTH_PHASES;
    return encoder;
}

int encoder_poll(EncoderInput *encoder, int steps[ENCODER_EVENT_BATCH])
{
    // Negative transitions are clockwise with A/B wired as in the Beatbox.
    static const int transitions[] = {
         0,  1, -1,  0,
        -1,  0,  0,  1,
         1,  0,  0, -1,
         0, -1,  1,  0
    };
    struct gpio_v2_line_event events[ENCODER_EVENT_BATCH];
    ssize_t bytes = read(encoder->fd, events, sizeof(events));
    if (bytes < 0)
        return errno == EAGAIN || errno == EINTR ? 0 : -1;
    if (bytes == 0 || bytes % sizeof(events[0]) != 0) {
        errno = EIO;
        return -1;
    }

    int count = 0;
    for (size_t i = 0; i < (size_t)bytes / sizeof(events[0]); ++i) {
        const struct gpio_v2_line_event *event = &events[i];
        if (event->seqno != encoder->last_sequence + 1U) {
            // Missing edges make the old phase unreliable until both pins change.
            encoder->known_phases = 0;
            encoder->edges = 0;
        }
        encoder->last_sequence = event->seqno;

        unsigned previous = encoder->phase;
        unsigned mask = event->offset == encoder->a_offset ? PHASE_A : PHASE_B;
        if (event->id == GPIO_V2_LINE_EVENT_RISING_EDGE)
            encoder->phase |= mask;
        else
            encoder->phase &= ~mask;

        if (encoder->known_phases != BOTH_PHASES) {
            encoder->known_phases |= mask;
            continue;
        }
        encoder->edges += transitions[(previous << 2) | encoder->phase];
        if (abs(encoder->edges) >= EDGES_PER_DETENT) {
            steps[count++] = encoder->edges < 0 ? 1 : -1;
            encoder->edges = 0;
        }
    }
    return count;
}

void encoder_close(EncoderInput *encoder)
{
    if (encoder == NULL)
        return;
    if (encoder->fd >= 0)
        close(encoder->fd);
    free(encoder);
}
