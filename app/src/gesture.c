#include "gesture.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PIXEL_CHANGE 18
#define MIN_MOTION_PIXELS 45
#define MAX_MOTION_PIXELS (GESTURE_PIXELS * 9 / 10)
#define WARMUP_FRAMES GESTURE_FPS
#define CLEAR_FRAMES (GESTURE_FPS * 2 / 3)
#define MOTION_WINDOW_FRAMES 12
#define REQUIRED_MOTION_FRAMES 6
#define MOTION_WINDOW_MASK ((1u << MOTION_WINDOW_FRAMES) - 1u)

static pthread_t readerThread;
static bool readerRunning;
static int readerFd = -1;
static WaveDetector readerDetector;
static pthread_mutex_t waveLock = PTHREAD_MUTEX_INITIALIZER;
static bool captureAllowed;
static bool waveSeen;

static int measure_difference(const uint8_t *frame,
                              const uint8_t *reference)
{
    int histogram[2 * UINT8_MAX + 1] = {0};
    for (int i = 0; i < GESTURE_PIXELS; ++i) {
        int delta = frame[i] - reference[i];
        ++histogram[delta + UINT8_MAX];
    }

    int median = 0;
    int counted = histogram[median];
    while (counted < (GESTURE_PIXELS + 1) / 2) {
        counted += histogram[++median];
    }
    int brightnessChange = median - UINT8_MAX;

    int changedPixels = 0;
    for (int i = 0; i < GESTURE_PIXELS; ++i) {
        int delta = frame[i] - reference[i] - brightnessChange;
        if (abs(delta) >= PIXEL_CHANGE) {
            ++changedPixels;
        }
    }
    return changedPixels;
}

void WaveDetector_init(WaveDetector *detector)
{
    memset(detector, 0, sizeof(*detector));
    detector->warmupFrames = WARMUP_FRAMES;
    detector->armed = true;
}

bool WaveDetector_frame(WaveDetector *detector, const uint8_t *frame)
{
    int changedPixels = detector->hasPrevious ?
        measure_difference(frame, detector->previous) : 0;
    memcpy(detector->previous, frame, GESTURE_PIXELS);
    detector->hasPrevious = true;
    detector->changedPixels = changedPixels;

    if (detector->warmupFrames > 0) {
        --detector->warmupFrames;
        return false;
    }

    bool moving = changedPixels >= MIN_MOTION_PIXELS &&
                  changedPixels <= MAX_MOTION_PIXELS;
    if (!detector->armed) {
        detector->clearFrames = changedPixels < MIN_MOTION_PIXELS ?
            detector->clearFrames + 1 : 0;
        if (detector->clearFrames >= CLEAR_FRAMES) {
            detector->armed = true;
            detector->clearFrames = 0;
            detector->motionHistory = 0;
        }
        return false;
    }

    detector->motionHistory = ((detector->motionHistory << 1) |
                              (moving ? 1u : 0u)) & MOTION_WINDOW_MASK;
    unsigned int history = detector->motionHistory;
    int motionFrames = 0;
    while (history != 0) {
        motionFrames += (int)(history & 1u);
        history >>= 1;
    }

    if (motionFrames >= REQUIRED_MOTION_FRAMES) {
        detector->armed = false;
        detector->clearFrames = 0;
        detector->motionHistory = 0;
        return true;
    }
    return false;
}

static void *reader_thread(void *arg)
{
    (void)arg;
    uint8_t frame[GESTURE_PIXELS];
    size_t received = 0;
    unsigned int frameCount = 0;

    for (;;) {
        ssize_t count = read(readerFd, frame + received, sizeof(frame) - received);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            break;
        }

        received += (size_t)count;
        if (received == sizeof(frame)) {
            ++frameCount;
            pthread_mutex_lock(&waveLock);
            if (frameCount == 1) {
                fprintf(stderr, "[GESTURE] Camera frames received. Motion-box detector ready.\n");
            }
            if (captureAllowed && WaveDetector_frame(&readerDetector, frame)) {
                waveSeen = true;
            }
            if (frameCount % (2 * GESTURE_FPS) == 0) {
                fprintf(stderr, "[GESTURE] %s; movement %d%%\n",
                        !captureAllowed ? "Paused during capture or while disabled" :
                        readerDetector.warmupFrames > 0 ? "Warming up" :
                        readerDetector.armed ? "Ready for a wave" : "Waiting for movement to stop",
                        readerDetector.changedPixels * 100 / GESTURE_PIXELS);
            }
            pthread_mutex_unlock(&waveLock);
            received = 0;
        }
    }

    pthread_mutex_lock(&waveLock);
    waveSeen = false;
    pthread_mutex_unlock(&waveLock);
    fprintf(stderr, "[GESTURE] Camera frame stream closed.\n");
    return NULL;
}

void Gesture_start(int frameFd)
{
    if (readerRunning) {
        close(frameFd);
        return;
    }

    readerFd = frameFd;
    WaveDetector_init(&readerDetector);
    if (pthread_create(&readerThread, NULL, reader_thread, NULL) != 0) {
        fprintf(stderr, "[GESTURE] Could not start frame reader.\n");
        close(readerFd);
        readerFd = -1;
        return;
    }
    readerRunning = true;
}

void Gesture_stop(void)
{
    Gesture_setCaptureAllowed(false);
    if (!readerRunning) {
        return;
    }

    pthread_join(readerThread, NULL);
    close(readerFd);
    readerFd = -1;
    readerRunning = false;
}

void Gesture_setCaptureAllowed(bool allowed)
{
    pthread_mutex_lock(&waveLock);
    if (captureAllowed != allowed) {
        WaveDetector_init(&readerDetector);
        waveSeen = false;
    }
    captureAllowed = allowed;
    pthread_mutex_unlock(&waveLock);
}

bool Gesture_takeWave(void)
{
    pthread_mutex_lock(&waveLock);
    bool seen = waveSeen;
    waveSeen = false;
    pthread_mutex_unlock(&waveLock);
    return seen;
}
