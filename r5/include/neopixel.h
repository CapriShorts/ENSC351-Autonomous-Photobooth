
#ifndef NEOPIXEL_H
#define NEOPIXEL_H

#include <stdint.h>
#include <stdbool.h>

#include "booth_settings.h"

#define NEOPIXEL_COUNT 24

typedef struct {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
} NeoPixel_Color;

void NeoPixel_init(void);

void NeoPixel_setPixel(uint8_t index,
                       uint8_t red,
                       uint8_t green,
                       uint8_t blue);

void NeoPixel_setAll(uint8_t red,
                     uint8_t green,
                     uint8_t blue);

void NeoPixel_show(void);
void NeoPixel_clear(void);

// Countdown length, colours and brightness used by the next countdown
void NeoPixel_configure(const BoothSettings *settings);

// Countdown animation with optional flash
void NeoPixel_startCountdown(bool enableFlash);

#endif
