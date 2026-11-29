// booth_settings.h
// Countdown settings sent from Linux to the R5 over the trigger line.
//
// Linux only sends a settings message while the R5 is idle. Every pulse in
// it is shorter than SETTINGS_PULSE_MAX_MS, so it can't be mistaken for the
// existing commands (cancel ~50 ms, start 200 ms, start with flash 800 ms).
//   bit 0 = 4 ms high, bit 1 = 16 ms high, 4 ms low between bits
//   the message ends when the line stays low for SETTINGS_END_MS
//
// Message bytes:
//   [0] 0xA5
//   [1] countdown seconds (1..10), bit 7 set = traffic light colours
//   [2] red  [3] green  [4] blue   (solid colour)
//   [5] brightness level (0..COUNTDOWN_MAX_LEVEL)
//   [6] checksum = ~(sum of bytes 0..5)

#ifndef BOOTH_SETTINGS_H
#define BOOTH_SETTINGS_H

#include <stdbool.h>
#include <stdint.h>

#define SETTINGS_PULSE_MAX_MS 40U
#define SETTINGS_ONE_MIN_MS 10U
#define SETTINGS_END_MS 30U

#define SETTINGS_BYTES 7U
#define SETTINGS_MAGIC 0xA5U
#define SETTINGS_TRAFFIC_LIGHT 0x80U

#define COUNTDOWN_MIN_SECONDS 1U
#define COUNTDOWN_MAX_SECONDS 10U

// Never brighter than the flash, which is already known to be safe
#define COUNTDOWN_MAX_LEVEL 30U

typedef struct {
    uint8_t seconds;
    bool trafficLight;
    uint8_t red;
    uint8_t green;
    uint8_t blue;
    uint8_t level;
} BoothSettings;

typedef struct {
    uint8_t bytes[SETTINGS_BYTES];
    uint32_t bits;
} SettingsMessage;

typedef struct {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
} CountdownColor;

static inline BoothSettings BoothSettings_default(void)
{
    BoothSettings settings = {
        .seconds = 3,
        .trafficLight = true,
        .red = 255,
        .green = 255,
        .blue = 255,
        .level = 10
    };
    return settings;
}

static inline void SettingsMessage_reset(SettingsMessage *message)
{
    for (uint32_t i = 0; i < SETTINGS_BYTES; i++) {
        message->bytes[i] = 0;
    }
    message->bits = 0;
}

// Adds one received bit; pulseCycles is the pulse length in counter cycles
static inline void SettingsMessage_addPulse(SettingsMessage *message,
                                            uint32_t pulseCycles,
                                            uint32_t cyclesPerMs)
{
    if (message->bits < SETTINGS_BYTES * 8U) {
        if (pulseCycles >= SETTINGS_ONE_MIN_MS * cyclesPerMs) {
            message->bytes[message->bits / 8U] |=
                (uint8_t)(0x80U >> (message->bits % 8U));
        }
    }

    if (message->bits < 0xFFFFFFFFU) {
        message->bits++;
    }
}

// Returns false (and leaves settings alone) if the message is invalid
static inline bool SettingsMessage_decode(const SettingsMessage *message,
                                          BoothSettings *settings)
{
    const uint8_t *b = message->bytes;

    if (message->bits != SETTINGS_BYTES * 8U || b[0] != SETTINGS_MAGIC) {
        return false;
    }

    uint32_t sum = 0;
    for (uint32_t i = 0; i < SETTINGS_BYTES - 1U; i++) {
        sum += b[i];
    }
    if ((uint8_t)~sum != b[6]) {
        return false;
    }

    uint8_t seconds = b[1] & 0x0FU;
    if (seconds < COUNTDOWN_MIN_SECONDS || seconds > COUNTDOWN_MAX_SECONDS
        || (b[1] & 0x70U) != 0 || b[5] > COUNTDOWN_MAX_LEVEL) {
        return false;
    }

    settings->seconds = seconds;
    settings->trafficLight = (b[1] & SETTINGS_TRAFFIC_LIGHT) != 0;
    settings->red = b[2];
    settings->green = b[3];
    settings->blue = b[4];
    settings->level = b[5];
    return true;
}

// LEDs lit with this many seconds left (3 s countdown: 24, 16, 8)
static inline uint8_t BoothSettings_ledCount(const BoothSettings *settings,
                                             uint8_t remaining,
                                             uint8_t ledCount)
{
    return (uint8_t)(((uint32_t)ledCount * remaining + settings->seconds - 1U)
                     / settings->seconds);
}

// Colour with this many seconds left
static inline CountdownColor BoothSettings_color(const BoothSettings *settings,
                                                 uint8_t remaining)
{
    uint8_t level = settings->level;
    CountdownColor color = {0, 0, 0};

    if (settings->trafficLight) {
        // Green, then yellow, then red, a third of the countdown each;
        // the last second is always red
        if (remaining <= 1U) {
            color.red = level;
        } else if (3U * remaining > 2U * settings->seconds) {
            color.green = level;
        } else if (3U * remaining > settings->seconds) {
            color.red = level;
            color.green = level;
        } else {
            color.red = level;
        }
        return color;
    }

    // Solid colour, scaled so its brightest channel equals the level
    uint8_t peak = settings->red;
    if (settings->green > peak) {
        peak = settings->green;
    }
    if (settings->blue > peak) {
        peak = settings->blue;
    }
    if (peak == 0) {
        return color;
    }

    color.red = (uint8_t)((uint32_t)settings->red * level / peak);
    color.green = (uint8_t)((uint32_t)settings->green * level / peak);
    color.blue = (uint8_t)((uint32_t)settings->blue * level / peak);
    return color;
}

#endif
