#include <stdint.h>
#include <stdbool.h>
#include <zephyr/kernel.h>
#include "neopixel.h"
#include "booth_settings.h"

#define GPIO_BASE 0x04201000U
#define GPIO_DIR   (*(volatile uint32_t *)(GPIO_BASE + 0x10))
#define GPIO_INPUT (*(volatile uint32_t *)(GPIO_BASE + 0x20))

#define TRIGGER_MASK (1U << 10)

#define CANCEL_THRESHOLD_CYCLES 80000000U
#define FLASH_THRESHOLD_CYCLES 320000000U

#define CYCLES_PER_MS 800000U
#define SETTINGS_PULSE_MAX_CYCLES (SETTINGS_PULSE_MAX_MS * CYCLES_PER_MS)
#define SETTINGS_END_CYCLES (SETTINGS_END_MS * CYCLES_PER_MS)

static uint32_t read_cycles(void)
{
    uint32_t value;

    __asm__ volatile("mrc p15, 0, %0, c9, c13, 0"
                     : "=r"(value) :: "memory");

    return value;
}

// Receive a settings message that started with a short pulse.
// Returns the length of a longer command pulse that arrived instead,
// or 0 once the message has been handled.
static uint32_t receive_settings(uint32_t firstPulseCycles)
{
    SettingsMessage message;
    SettingsMessage_reset(&message);

    uint32_t pulseCycles = firstPulseCycles;

    while (1) {

        // A normal command, not part of the message
        if (pulseCycles >= SETTINGS_PULSE_MAX_CYCLES) {
            return pulseCycles;
        }

        SettingsMessage_addPulse(&message, pulseCycles, CYCLES_PER_MS);

        // Wait for the next pulse, or the end of the message
        uint32_t lowStart = read_cycles();

        while (!(GPIO_INPUT & TRIGGER_MASK)) {

            if (read_cycles() - lowStart >= SETTINGS_END_CYCLES) {

                BoothSettings settings;

                if (SettingsMessage_decode(&message, &settings)) {
                    NeoPixel_configure(&settings);
                }

                return 0;
            }
        }

        uint32_t pulseStart = read_cycles();

        while (GPIO_INPUT & TRIGGER_MASK) {
        }

        pulseCycles = read_cycles() - pulseStart;
    }
}

int main(void)
{
    NeoPixel_init();

    // GPIO24 as input
    GPIO_DIR |= TRIGGER_MASK;

    NeoPixel_clear();

    while (1) {

        // Wait for GPIO24 to go HIGH
        while (!(GPIO_INPUT & TRIGGER_MASK)) {
        }

        // Measure pulse duration
        uint32_t pulseStart = read_cycles();

        while (GPIO_INPUT & TRIGGER_MASK) {
        }

        uint32_t pulseCycles =
            read_cycles() - pulseStart;

        // Very short pulses = settings message from Linux
        if (pulseCycles < SETTINGS_PULSE_MAX_CYCLES) {

            pulseCycles = receive_settings(pulseCycles);

            if (pulseCycles == 0) {
                continue;
            }
        }

        // Ignore cancel commands while idle
        if (pulseCycles < CANCEL_THRESHOLD_CYCLES) {
            continue;
        }

        // Long pulse = flash, short pulse = no flash
        bool flashRequired =
            pulseCycles >= FLASH_THRESHOLD_CYCLES;

        NeoPixel_startCountdown(flashRequired);
    }

    return 0;
}