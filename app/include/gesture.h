#ifndef GESTURE_H
#define GESTURE_H

#include <stdbool.h>
#include <stdint.h>

#define GESTURE_X 672
#define GESTURE_Y 72
#define GESTURE_BOX_WIDTH 216
#define GESTURE_BOX_HEIGHT 168
#define GESTURE_WIDTH 36
#define GESTURE_HEIGHT 28
#define GESTURE_FPS 15
#define GESTURE_PIXELS (GESTURE_WIDTH * GESTURE_HEIGHT)

typedef struct {
    uint8_t previous[GESTURE_PIXELS];
    bool hasPrevious;
    bool armed;
    int warmupFrames;
    int clearFrames;
    int changedPixels;
    unsigned int motionHistory;
} WaveDetector;

void WaveDetector_init(WaveDetector *detector);
bool WaveDetector_frame(WaveDetector *detector, const uint8_t *frame);

void Gesture_start(int frameFd);
void Gesture_stop(void);
void Gesture_setCaptureAllowed(bool allowed);
bool Gesture_takeWave(void);

#endif
