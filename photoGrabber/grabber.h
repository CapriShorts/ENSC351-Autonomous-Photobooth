#ifndef GRABBER_H
#define GRABBER_H

#include <stdbool.h>

#define GRABBER_PHOTO_DIR "/var/lib/photobooth/photos"

// Resolve the camera input for still capture and live preview.
char *Grabber_cameraDevice(void);

// Start an asynchronous single photo capture
void Grabber_capture(void);

// Start an asynchronous burst of photos
void Grabber_captureBurst(int count);

// Check if a photo capture is in progress
bool Grabber_isCapturing(void);

// Wait for any active capture to finish
void Grabber_cleanup(void);

#endif