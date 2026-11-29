#ifndef PHOTOBOOTH_BUTTON_H
#define PHOTOBOOTH_BUTTON_H

#include <stdbool.h>

typedef struct ButtonInput ButtonInput;

enum ButtonPress {
    BUTTON_START = 1 << 0,
    BUTTON_STOP = 1 << 1,
    BUTTON_BURST = 1 << 2,
};

enum { BUTTON_HOLD_MS = 2000 };

/* Open Start (GPIO4) and Stop (GPIO6). Returns null on error with errno set. */
ButtonInput *button_open(void);

/* Poll both inputs without blocking. Returns one action, 0 for no action,
 * or -1 on error. Pass false for start_enabled while the booth is busy. */
int button_poll(ButtonInput *buttons, bool start_enabled);

/* Release both GPIO lines. Accepts null. */
void button_close(ButtonInput *buttons);

#endif
