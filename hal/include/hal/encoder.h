#ifndef PHOTOBOOTH_ENCODER_H
#define PHOTOBOOTH_ENCODER_H

typedef struct EncoderInput EncoderInput;

enum { ENCODER_EVENT_BATCH = 32 };

/* Open the rotary encoder phases on GPIO17 (A) and GPIO18 (B). */
EncoderInput *encoder_open(void);

/* Read completed detents without blocking. Each step is +1 clockwise or
 * -1 counterclockwise. Returns the number of steps or -1 on error. */
int encoder_poll(EncoderInput *encoder, int steps[ENCODER_EVENT_BATCH]);

/* Release the phases. Accepts null. */
void encoder_close(EncoderInput *encoder);

#endif
