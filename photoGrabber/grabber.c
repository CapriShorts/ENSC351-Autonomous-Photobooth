/* V4L2 video picture grabber
   Copyright (C) 2009 Mauro Carvalho Chehab <mchehab@infradead.org>

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   Modified by Derek Molloy (www.derekmolloy.ie)
   Modified to change resolution details and set paths for the Beaglebone.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

#include "grabber.h"
#include "booth_limits.h"

#define CAMERA_DEVICE "/dev/video3"

extern char **environ;

static pthread_mutex_t captureMutex = PTHREAD_MUTEX_INITIALIZER;
static bool captureActive = false;

char *Grabber_cameraDevice(void)
{
    char *camera = getenv("PHOTOBOOTH_CAMERA");
    return camera != NULL && camera[0] != '\0' ? camera : CAMERA_DEVICE;
}

static void capture_frames(unsigned int count)
{
    struct timespec timestamp;
    if (clock_gettime(CLOCK_REALTIME, &timestamp) < 0) {
        perror("[CAPTURE] Could not timestamp capture");
        return;
    }

    char prefix[128];
    snprintf(prefix, sizeof(prefix), GRABBER_PHOTO_DIR "/photo_%lld_%09ld",
             (long long)timestamp.tv_sec, timestamp.tv_nsec);

    char pattern[160];
    char frameCount[16];
    snprintf(pattern, sizeof(pattern), "%s_%%02d.ppm", prefix);
    snprintf(frameCount, sizeof(frameCount), "%u", count);

    // Use the camera defaults and warmup from the standalone capture test.
    char *const args[] = {
        "timeout", "--kill-after=2s", "12s",
        "ffmpeg", "-hide_banner", "-nostdin", "-loglevel", "warning",
        "-f", "v4l2", "-i", Grabber_cameraDevice(),
        "-ss", "2", "-frames:v", frameCount, "-fps_mode", "passthrough",
        "-c:v", "ppm", "-pix_fmt", "rgb24",
        "-f", "image2", "-start_number", "1", "-atomic_writing", "1",
        "-n", pattern, NULL
    };

    pid_t child;
    int error = posix_spawnp(&child, args[0], NULL, NULL, args, environ);
    if (error != 0) {
        fprintf(stderr, "[CAPTURE] Could not launch camera capture: %s\n", strerror(error));
        return;
    }

    int status;
    pid_t result;
    do {
        result = waitpid(child, &status, 0);
    } while (result < 0 && errno == EINTR);

    if (result < 0) {
        perror("[CAPTURE] Waiting for camera capture");
    } else if (!WIFEXITED(status)) {
        fprintf(stderr, "[CAPTURE] Camera capture terminated early.\n");
    } else if (WEXITSTATUS(status) != 0) {
        fprintf(stderr, "[CAPTURE] Camera capture exited with status %d.\n", WEXITSTATUS(status));
    }

    unsigned int saved = 0;
    for (unsigned int frame = 1; frame <= count; ++frame) {
        char path[160];
        struct stat info;
        snprintf(path, sizeof(path), "%s_%02u.ppm", prefix, frame);
        if (stat(path, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0) {
            printf("[CAPTURE] File: %s\n", path);
            ++saved;
        }
    }
    printf("[CAPTURE] Saved %u of %u requested photos.\n", saved, count);
}

static void *grabber_thread(void *arg)
{
    unsigned int count = *(unsigned int *)arg;
    free(arg);
    capture_frames(count);

    pthread_mutex_lock(&captureMutex);
    captureActive = false;
    pthread_mutex_unlock(&captureMutex);
    return NULL;
}

void Grabber_captureBurst(int count)
{
    pthread_t thread;

    if (count < BOOTH_BURST_MIN_COUNT || count > BOOTH_BURST_MAX_COUNT) {
        fprintf(stderr, "Invalid burst count.\n");
        return;
    }

    pthread_mutex_lock(&captureMutex);

    // Prevent overlapping camera captures
    if (captureActive) {

        pthread_mutex_unlock(&captureMutex);

        printf("Camera is already capturing.\n");
        return;
    }

    unsigned int *photoCount = malloc(sizeof(*photoCount));
    if (!photoCount) {
        pthread_mutex_unlock(&captureMutex);
        perror("malloc");
        return;
    }
    *photoCount = (unsigned int)count;
    captureActive = true;

    int result = pthread_create(&thread,
                                NULL,
                                grabber_thread,
                                photoCount);

    if (result != 0) {

        free(photoCount);
        captureActive = false;

        pthread_mutex_unlock(&captureMutex);

        fprintf(stderr,
                "Failed to create grabber thread: %s\n",
                strerror(result));

        return;
    }

    pthread_detach(thread);

    pthread_mutex_unlock(&captureMutex);
}

void Grabber_capture(void)
{
    Grabber_captureBurst(1);
}

bool Grabber_isCapturing(void)
{
    pthread_mutex_lock(&captureMutex);

    bool active = captureActive;

    pthread_mutex_unlock(&captureMutex);

    return active;
}

void Grabber_cleanup(void)
{
    // Wait for any active capture to finish
    while (1) {

        pthread_mutex_lock(&captureMutex);
        bool active = captureActive;
        pthread_mutex_unlock(&captureMutex);

        if (!active) {
            break;
        }

        struct timespec delay = {
            .tv_sec = 0,
            .tv_nsec = 10000000L
        };

        nanosleep(&delay, NULL);
    }
}