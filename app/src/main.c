#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <signal.h>
#include <stdbool.h>
#include <gpiod.h>
#include <unistd.h>
#include <sys/wait.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <fcntl.h>

#include "hal/button.h"
#include "hal/encoder.h"
#include "hal/light_sensor.h"
#include "grabber.h"
#include "web/web_server.h"
#include "gesture.h"
#include "booth_settings.h"

#define FLASH_THRESHOLD_V 0.20
#define ADC_REFERENCE_V 3.3

#define GPIO_CHIP "gpiochip1"
#define TRIGGER_LINE 10

#define CANCEL_PULSE_MS 50
#define NO_FLASH_PULSE_MS 200
#define FLASH_PULSE_MS 800

#define COUNTDOWN_MS 3000
#define FLASH_DURATION_MS 2500
#define R5_MARGIN_MS 100
#define POLL_INTERVAL_MS 20
#define LIGHT_READ_MS 500

#define WEB_PORT 8080

// Settings message to the R5 (format in r5/include/booth_settings.h)
#define SETTINGS_ZERO_MS 4
#define SETTINGS_ONE_MS 16
#define SETTINGS_GAP_MS 4
#define SETTINGS_REPEAT 3
#define SETTINGS_SETTLE_MS 300

#define STRINGIFY2(x) #x
#define STRINGIFY(x) STRINGIFY2(x)

static volatile sig_atomic_t running = 1;
static pid_t previewPid = -1;
static char previewCaptionDir[] = "/tmp/photobooth-preview-XXXXXX";
static char previewCaptionPath[sizeof(previewCaptionDir) + sizeof("/caption")];

// Countdown tracking
static bool countdownActive = false;
static bool finishingFlash = false;
static int captureCount = 1;
static int64_t countdownStart = 0;
static int64_t countdownLengthMs = COUNTDOWN_MS;
static int64_t r5BusyUntil = 0;

// Preview mode currently running (true = also feeding wave-to-start)
static bool previewGesture = false;

// Shared with the web server threads
static pthread_mutex_t boothLock = PTHREAD_MUTEX_INITIALIZER;
static WebStatus boothStatus = {
    .state = WEB_STATE_IDLE,
    .lightLevel = -1
};
static WebSettings boothSettings = {
    .countdownSeconds = COUNTDOWN_MS / 1000,
    .burstCount = BOOTH_BURST_DEFAULT_COUNT,
    .flashMode = WEB_FLASH_AUTO,
    .ringMode = WEB_RING_TRAFFIC_LIGHT,
    .ringRed = 255,
    .ringGreen = 255,
    .ringBlue = 255,
    .ringBrightness = 33,
    .gestureEnabled = false
};
typedef enum {
    CAPTURE_NONE,
    CAPTURE_SINGLE,
    CAPTURE_BURST
} CaptureRequest;

static CaptureRequest webCaptureRequest = CAPTURE_NONE;
static bool webCancelRequested = false;

// Settings the R5 is using, and changes still to send or apply
static WebSettings r5Settings;
static bool r5SettingsPending = true;
static bool previewRestartPending = false;

// Get monotonic time in milliseconds
static int64_t get_time_ms(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);

    return (int64_t)now.tv_sec * 1000
           + now.tv_nsec / 1000000;
}

static int set_preview_caption(const char *caption)
{
    if (previewCaptionPath[0] == '\0')
        return 0;

    // FFmpeg reloads this file while running. Publish the whole caption at once.
    char pending[sizeof(previewCaptionDir) + sizeof("/caption.new")];
    snprintf(pending, sizeof(pending), "%s/caption.new", previewCaptionDir);
    FILE *file = fopen(pending, "w");
    if (file == NULL) {
        perror("[PREVIEW] Failed to open caption");
        return -1;
    }

    bool written = fputs(caption, file) != EOF;
    if (fclose(file) == EOF || !written || rename(pending, previewCaptionPath) < 0) {
        perror("[PREVIEW] Failed to update caption");
        unlink(pending);
        return -1;
    }
    return 0;
}

static void prepare_preview_caption(void)
{
    if (mkdtemp(previewCaptionDir) == NULL) {
        perror("[PREVIEW] Failed to create caption directory");
        return;
    }

    snprintf(previewCaptionPath, sizeof(previewCaptionPath), "%s/caption", previewCaptionDir);
    if (set_preview_caption(" ") < 0) {
        previewCaptionPath[0] = '\0';
        rmdir(previewCaptionDir);
    }
}

// Start FFmpeg live camera preview
static void start_preview(void)
{
    if (previewPid > 0) {
        return;
    }

    pthread_mutex_lock(&boothLock);
    bool gesture = boothSettings.gestureEnabled;
    pthread_mutex_unlock(&boothLock);

    const char previewGeometry[] =
        "scale=1024:600:force_original_aspect_ratio=decrease,"
        "pad=1024:600:(ow-iw)/2:(oh-ih)/2,settb=1/30,setpts=N";
    char captionFilter[256] = "";
    if (previewCaptionPath[0] != '\0') {
        snprintf(captionFilter, sizeof(captionFilter),
                 ",drawtext=font=Sans:textfile=%s:reload=5:fontsize=36:"
                 "fontcolor=white:borderw=3:x=(w-text_w)/2:y=24",
                 previewCaptionPath);
    }

    char previewFilter[512];
    snprintf(previewFilter, sizeof(previewFilter), "%s%s",
             previewGeometry, captionFilter);

    char gestureFilter[1024];
    snprintf(gestureFilter, sizeof(gestureFilter),
             "[0:v]%s,split=2[preview][small];"
             "[preview]drawbox=x=" STRINGIFY(GESTURE_X) ":y=" STRINGIFY(GESTURE_Y)
             ":w=" STRINGIFY(GESTURE_BOX_WIDTH) ":h=" STRINGIFY(GESTURE_BOX_HEIGHT)
             ":color=yellow:t=3,drawtext=font=Sans:text=Wave here:"
             "fontcolor=yellow:fontsize=22:borderw=2:x="
             STRINGIFY(GESTURE_X) "+(" STRINGIFY(GESTURE_BOX_WIDTH) "-text_w)/2:y="
             STRINGIFY(GESTURE_Y) "-26%s[screen];"
             "[small]crop=" STRINGIFY(GESTURE_BOX_WIDTH) ":" STRINGIFY(GESTURE_BOX_HEIGHT)
             ":" STRINGIFY(GESTURE_X) ":" STRINGIFY(GESTURE_Y)
             ",fps=" STRINGIFY(GESTURE_FPS)
             ",scale=" STRINGIFY(GESTURE_WIDTH) ":" STRINGIFY(GESTURE_HEIGHT)
             ":flags=area,format=gray[gesture]", previewGeometry, captionFilter);

    // With wave-to-start on, FFmpeg also sends a small gray copy to a pipe
    int frames[2] = {-1, -1};

    if (gesture) {
        if (pipe(frames) != 0) {
            perror("[GESTURE] Failed to create pipe");
            gesture = false;
        } else {
            fcntl(frames[0], F_SETFD, FD_CLOEXEC);
            fcntl(frames[1], F_SETFD, FD_CLOEXEC);
        }
    }

    const char *camera = Grabber_cameraDevice();
    previewPid = fork();

    if (previewPid < 0) {
        perror("[PREVIEW] Failed to start preview");

        if (gesture) {
            close(frames[0]);
            close(frames[1]);
        }

        return;
    }

    if (previewPid == 0 && gesture) {

        if (dup2(frames[1], STDOUT_FILENO) < 0) {
            perror("[GESTURE] Could not redirect the frame pipe");
            _exit(1);
        }

        execlp("ffmpeg", "ffmpeg",
               "-hide_banner",
               "-loglevel", "warning",
               "-nostdin",
               "-f", "video4linux2",
               "-i", camera,
               "-filter_complex_threads", "1",
               "-filter_complex", gestureFilter,
               "-map", "[screen]",
               "-enc_time_base", "1:30",
               "-fps_mode", "passthrough",
               "-c:v", "rawvideo",
               "-pix_fmt", "bgra",
               "-f", "fbdev",
               "/dev/fb0",
               "-map", "[gesture]",
               "-threads:v", "1",
               "-c:v", "rawvideo",
               "-pix_fmt", "gray",
               "-f", "rawvideo",
               "-flush_packets", "1",
               "pipe:1",
               (char *)NULL);

        perror("[PREVIEW] Failed to execute FFmpeg");
        _exit(1);
    }

    if (previewPid == 0) {

        execlp("ffmpeg", "ffmpeg",
               "-hide_banner",
               "-loglevel", "warning",
               "-nostdin",
               "-f", "video4linux2",
               "-i", camera,
               "-vf", previewFilter,
               "-enc_time_base", "1:30",
               "-fps_mode", "passthrough",
               "-c:v", "rawvideo",
               "-pix_fmt", "bgra",
               "-f", "fbdev",
               "/dev/fb0",
               (char *)NULL);

        perror("[PREVIEW] Failed to execute FFmpeg");
        _exit(1);
    }

    previewGesture = gesture;

    if (gesture) {
        close(frames[1]);
        Gesture_start(frames[0]);
    }

    printf("[PREVIEW] Camera preview process started.\n");

    if (gesture) {
        printf("[GESTURE] Wave inside the yellow box for about one second to start.\n");
    }
}

// Stop FFmpeg and release the camera
static void stop_preview(void)
{
    if (previewPid <= 0) {
        return;
    }

    kill(previewPid, SIGTERM);

    while (waitpid(previewPid, NULL, 0) < 0) {
        if (errno != EINTR) {
            break;
        }
    }

    previewPid = -1;

    // FFmpeg has exited, so the gesture pipe is closed
    Gesture_stop();
    previewGesture = false;

    printf("[PREVIEW] Camera preview stopped.\n");
}

static void clear_display(void)
{
    FILE *fb = fopen("/dev/fb0", "wb");

    if (fb == NULL) {
        perror("[DISPLAY] Failed to open framebuffer");
        return;
    }

    char zeros[4096] = {0};

    while (fwrite(zeros, 1, sizeof(zeros), fb)
           == sizeof(zeros)) {
        // Continue until framebuffer is filled
    }

    fclose(fb);

    printf("[DISPLAY] Framebuffer cleared.\n");
}

static void capture_photo(int count)
{
    int64_t captureStart = get_time_ms();

    printf("[CAPTURE] Capture requested: %d photo(s).\n", count);

    printf("[PREVIEW] Pausing live preview...\n");
    stop_preview();

    printf("[CAPTURE] Starting camera capture...\n");
    if (count == 1) {
        Grabber_capture();
    } else {
        Grabber_captureBurst(count);
    }

    printf("[CAPTURE] Waiting for image processing...\n");
    Grabber_cleanup();

    printf("[CAPTURE] Capture operation finished.\n");

    printf("[TIMING] Total capture duration: %lld ms\n",
           (long long)(get_time_ms() - captureStart));

    if (running) {
        printf("[PREVIEW] Restoring live preview...\n");
        start_preview();
    }
}

// Handle application termination
static void handle_signal(int signal)
{
    (void)signal;
    running = 0;
}

// Millisecond delay
static void delay_ms(long milliseconds)
{
    struct timespec delay = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (milliseconds % 1000) * 1000000L
    };

    nanosleep(&delay, NULL);
}

// Send command pulse to R5
static int send_pulse(struct gpiod_line *trigger,
                      long duration_ms)
{
    if (gpiod_line_set_value(trigger, 1) < 0) {
        perror("[GPIO] Failed to set GPIO HIGH");
        return -1;
    }

    delay_ms(duration_ms);

    if (gpiod_line_set_value(trigger, 0) < 0) {
        perror("[GPIO] Failed to set GPIO LOW");
        return -1;
    }

    return 0;
}

// ---- Web server hooks (called from the web server's threads) ----

static void web_get_status(WebStatus *status)
{
    pthread_mutex_lock(&boothLock);
    *status = boothStatus;
    pthread_mutex_unlock(&boothLock);
}

static void web_get_settings(WebSettings *settings)
{
    pthread_mutex_lock(&boothLock);
    *settings = boothSettings;
    pthread_mutex_unlock(&boothLock);
}

static bool ring_settings_differ(const WebSettings *a, const WebSettings *b)
{
    return a->countdownSeconds != b->countdownSeconds
           || a->ringMode != b->ringMode
           || a->ringRed != b->ringRed
           || a->ringGreen != b->ringGreen
           || a->ringBlue != b->ringBlue
           || a->ringBrightness != b->ringBrightness;
}

// New settings are sent to the R5 the next time it's idle
static bool web_apply_settings(const WebSettings *settings,
                               bool updateBurstCount, char *error, int errorSize)
{
    if (settings->countdownSeconds < (int)COUNTDOWN_MIN_SECONDS
        || settings->countdownSeconds > (int)COUNTDOWN_MAX_SECONDS
        || settings->ringBrightness < 0
        || settings->ringBrightness > 100) {

        if (errorSize > 0) {
            snprintf(error, (size_t)errorSize,
                     "Countdown must be 1 to 10 seconds and brightness 0 to 100.");
        }

        return false;
    }

    if (updateBurstCount && (settings->burstCount < BOOTH_BURST_MIN_COUNT
                            || settings->burstCount > BOOTH_BURST_MAX_COUNT)) {
        if (errorSize > 0) {
            snprintf(error, (size_t)errorSize, "Burst size must be %d to %d photos.",
                     BOOTH_BURST_MIN_COUNT, BOOTH_BURST_MAX_COUNT);
        }
        return false;
    }

    pthread_mutex_lock(&boothLock);

    if (ring_settings_differ(settings, &boothSettings)) {
        r5SettingsPending = true;
    }

    if (settings->gestureEnabled != boothSettings.gestureEnabled) {
        previewRestartPending = true;
    }

    int burstCount = updateBurstCount ? settings->burstCount : boothSettings.burstCount;
    boothSettings = *settings;
    boothSettings.burstCount = burstCount;

    pthread_mutex_unlock(&boothLock);

    return true;
}

static bool update_burst_from_encoder(EncoderInput *encoder)
{
    int steps[ENCODER_EVENT_BATCH];
    int count = encoder_poll(encoder, steps);
    if (count <= 0)
        return count == 0;

    pthread_mutex_lock(&boothLock);
    int previous = boothSettings.burstCount;
    int burstCount = previous;
    for (int i = 0; i < count; ++i) {
        int next = burstCount + steps[i];
        if (next >= BOOTH_BURST_MIN_COUNT && next <= BOOTH_BURST_MAX_COUNT)
            burstCount = next;
    }
    boothSettings.burstCount = burstCount;
    pthread_mutex_unlock(&boothLock);

    if (burstCount != previous)
        printf("[ENCODER] Burst size: %d photo(s).\n", burstCount);
    return true;
}

static bool queue_web_capture(CaptureRequest request)
{
    bool accepted = false;

    pthread_mutex_lock(&boothLock);

    if (boothStatus.state == WEB_STATE_IDLE &&
        webCaptureRequest == CAPTURE_NONE && !webCancelRequested) {
        webCaptureRequest = request;
        accepted = true;
    }

    pthread_mutex_unlock(&boothLock);

    return accepted;
}

static bool web_request_capture(void)
{
    return queue_web_capture(CAPTURE_SINGLE);
}

static bool web_request_burst(void)
{
    return queue_web_capture(CAPTURE_BURST);
}

static void web_request_cancel(void)
{
    pthread_mutex_lock(&boothLock);
    webCaptureRequest = CAPTURE_NONE;
    webCancelRequested = true;
    pthread_mutex_unlock(&boothLock);
}

// ---- Booth status shown on the website ----

static void set_state(WebBoothState state, int remaining, int total)
{
    pthread_mutex_lock(&boothLock);
    boothStatus.state = state;
    boothStatus.countdownRemaining = remaining;
    boothStatus.countdownTotal = total;
    pthread_mutex_unlock(&boothLock);
}

static void update_status(void)
{
    int64_t now = get_time_ms();

    if (countdownActive) {
        int remaining =
            (int)((countdownLengthMs - (now - countdownStart) + 999) / 1000);

        if (remaining < 1) {
            remaining = 1;
        }

        set_state(WEB_STATE_COUNTDOWN, remaining,
                  (int)(countdownLengthMs / 1000));

    } else if (finishingFlash && now < r5BusyUntil) {
        set_state(WEB_STATE_SAVING, 0, 0);

    } else {
        finishingFlash = false;
        set_state(WEB_STATE_IDLE, 0, 0);
    }
}

// Flash decision using the website's flash mode
static bool flash_required(double voltage)
{
    pthread_mutex_lock(&boothLock);
    WebFlashMode mode = boothSettings.flashMode;
    pthread_mutex_unlock(&boothLock);

    return mode == WEB_FLASH_ON
           || (mode == WEB_FLASH_AUTO && voltage < FLASH_THRESHOLD_V);
}

static void update_light(double voltage)
{
    int level = -1;
    bool flash = false;

    if (voltage >= 0.0) {
        level = (int)(voltage / ADC_REFERENCE_V * 100.0 + 0.5);

        if (level > 100) {
            level = 100;
        }

        flash = flash_required(voltage);
    }

    pthread_mutex_lock(&boothLock);
    boothStatus.lightLevel = level;
    boothStatus.flashWillFire = flash;
    pthread_mutex_unlock(&boothLock);
}

// Website files are copied next to the executable by the build
static void get_www_dir(char *dir, size_t size)
{
    char exe[512];
    ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);

    if (len <= 0) {
        snprintf(dir, size, "./www");
        return;
    }

    exe[len] = '\0';

    char *slash = strrchr(exe, '/');

    if (slash) {
        *slash = '\0';
    }

    snprintf(dir, size, "%s/www", exe);
}

// ---- Settings message to the R5 ----

static uint8_t brightness_level(int percent)
{
    return (uint8_t)((percent * (int)COUNTDOWN_MAX_LEVEL + 50) / 100);
}

static void build_settings_message(const WebSettings *settings,
                                   uint8_t message[SETTINGS_BYTES])
{
    message[0] = SETTINGS_MAGIC;
    message[1] = (uint8_t)settings->countdownSeconds;

    if (settings->ringMode == WEB_RING_TRAFFIC_LIGHT) {
        message[1] |= SETTINGS_TRAFFIC_LIGHT;
    }

    message[2] = settings->ringRed;
    message[3] = settings->ringGreen;
    message[4] = settings->ringBlue;
    message[5] = brightness_level(settings->ringBrightness);

    uint32_t sum = 0;

    for (uint32_t i = 0; i < SETTINGS_BYTES - 1U; i++) {
        sum += message[i];
    }

    message[6] = (uint8_t)~sum;
}

// Only call while the R5 is idle. Returns -1 on a GPIO failure.
static int send_settings(struct gpiod_line *trigger,
                         const WebSettings *settings)
{
    uint8_t message[SETTINGS_BYTES];
    build_settings_message(settings, message);

    // Real-time priority keeps the short pulses accurate
    struct sched_param realtime = { .sched_priority = 50 };
    bool raised =
        pthread_setschedparam(pthread_self(), SCHED_FIFO, &realtime) == 0;

    int result = 0;

    // Sent three times; the R5 ignores a copy that arrives garbled
    for (int copy = 0; copy < SETTINGS_REPEAT && result == 0; copy++) {

        for (uint32_t bit = 0; bit < SETTINGS_BYTES * 8U; bit++) {

            bool one = message[bit / 8U] & (0x80U >> (bit % 8U));

            if (send_pulse(trigger,
                           one ? SETTINGS_ONE_MS : SETTINGS_ZERO_MS) < 0) {
                result = -1;
                break;
            }

            delay_ms(SETTINGS_GAP_MS);
        }

        // Quiet line ends the message
        delay_ms(2 * SETTINGS_END_MS);
    }

    if (raised) {
        struct sched_param normal = { .sched_priority = 0 };
        pthread_setschedparam(pthread_self(), SCHED_OTHER, &normal);
    }

    if (result == 0) {
        printf("[R5] Settings sent: %d s countdown, %s ring, brightness %d%%.\n",
               settings->countdownSeconds,
               settings->ringMode == WEB_RING_TRAFFIC_LIGHT
                   ? "traffic light" : "solid colour",
               settings->ringBrightness);
    }

    return result;
}

// Send any changed settings to the R5. Returns -1 on a GPIO failure.
static int sync_settings(struct gpiod_line *trigger)
{
    pthread_mutex_lock(&boothLock);
    bool pending = r5SettingsPending;
    WebSettings settings = boothSettings;
    r5SettingsPending = false;
    pthread_mutex_unlock(&boothLock);

    if (!pending) {
        return 0;
    }

    if (send_settings(trigger, &settings) < 0) {
        return -1;
    }

    r5Settings = settings;

    return 0;
}

// ---- Countdown control ----

// Returns -1 on a GPIO or sensor failure
static int start_countdown(struct gpiod_line *trigger,
                           CaptureRequest request)
{
    // Prevent overlapping countdowns
    if (countdownActive) {
        printf("[R5] Countdown already active.\n");
        return 0;
    }

    // Ensure R5 has finished the previous flash
    if (get_time_ms() < r5BusyUntil) {
        printf("[R5] Still completing previous sequence.\n");
        printf("[SYSTEM] Please try again shortly.\n");
        return 0;
    }

    pthread_mutex_lock(&boothLock);
    CaptureRequest pending = webCaptureRequest;
    if (pending != CAPTURE_NONE) {
        request = pending;
        webCaptureRequest = CAPTURE_NONE;
    }
    if (request == CAPTURE_NONE) {
        pthread_mutex_unlock(&boothLock);
        return 0;
    }
    bool burstRequested = request == CAPTURE_BURST;
    int count = burstRequested ? boothSettings.burstCount : 1;
    boothStatus.state = WEB_STATE_COUNTDOWN;
    boothStatus.countdownTotal = boothSettings.countdownSeconds;
    boothStatus.countdownRemaining = boothStatus.countdownTotal;
    pthread_mutex_unlock(&boothLock);

    if (pending != CAPTURE_NONE) {
        printf("[WEB] %s requested from the website.\n", burstRequested ? "Burst" : "Photo");
    }
    Gesture_setCaptureAllowed(false);

    // Make sure the R5 has the latest settings
    if (sync_settings(trigger) < 0) {
        return -1;
    }

    // Read ambient light
    double voltage = LightSensor_readVoltage();

    if (voltage < 0.0) {

        fprintf(stderr,
                "[SENSOR] Failed to read light sensor.\n");

        return -1;
    }

    update_light(voltage);

    // Determine whether flash is required
    bool flashRequired = flash_required(voltage);

    printf("[SENSOR] Ambient light: %.3f V\n",
           voltage);

    printf("[SENSOR] Flash required: %s\n",
           flashRequired ? "YES" : "NO");

    // Trigger R5 countdown
    printf("[R5] Sending countdown trigger...\n");

    if (send_pulse(trigger,
                   flashRequired
                       ? FLASH_PULSE_MS
                       : NO_FLASH_PULSE_MS) < 0) {

        return -1;
    }

    countdownStart = get_time_ms();
    countdownLengthMs = (int64_t)r5Settings.countdownSeconds * 1000;
    countdownActive = true;
    captureCount = count;
    if (burstRequested) {
        char caption[32];
        snprintf(caption, sizeof(caption), "%d-photo burst", count);
        set_preview_caption(caption);
    }
    printf("[CAPTURE] Countdown for %d photo(s).\n", captureCount);

    r5BusyUntil = countdownStart
                  + countdownLengthMs
                  + (flashRequired ? FLASH_DURATION_MS : 0)
                  + R5_MARGIN_MS;

    printf("[R5] Countdown triggered.\n");
    printf("[COUNTDOWN] %d-second countdown started.\n",
           r5Settings.countdownSeconds);

    update_status();

    return 0;
}

// Returns -1 on a GPIO failure
static int cancel_countdown(struct gpiod_line *trigger)
{
    if (!countdownActive) {

        printf("[R5] No active countdown to cancel.\n");

        return 0;
    }

    printf("[R5] Cancelling countdown...\n");

    if (send_pulse(trigger, CANCEL_PULSE_MS) < 0) {
        return -1;
    }

    countdownActive = false;
    set_preview_caption(" ");
    r5BusyUntil = get_time_ms() + R5_MARGIN_MS;

    update_status();

    printf("[R5] Cancel command sent.\n");
    printf("[CAPTURE] Photo capture cancelled.\n");
    printf("[SYSTEM] Waiting for command...\n");

    return 0;
}

// Take photos, showing CAPTURING on the website meanwhile
static void take_photos(int count)
{
    Gesture_setCaptureAllowed(false);
    set_state(WEB_STATE_CAPTURING, 0, 0);

    capture_photo(count);

    finishingFlash = get_time_ms() < r5BusyUntil;
    update_status();
}

int main(void)
{
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);

    printf("Autonomous Photo Booth\n");

    // Initialize ambient light sensor
    if (LightSensor_init() != 0) {

        fprintf(stderr,
                "[SENSOR] Failed to initialize light sensor.\n");

        return 1;
    }

    printf("[SENSOR] Light sensor initialized.\n");

    // Open GPIO chip
    struct gpiod_chip *chip =
        gpiod_chip_open_by_name(GPIO_CHIP);

    if (!chip) {

        perror("[GPIO] Failed to open GPIO chip");

        LightSensor_cleanup();

        return 1;
    }

    // Configure R5 trigger GPIO
    struct gpiod_line *trigger =
        gpiod_chip_get_line(chip, TRIGGER_LINE);

    if (!trigger ||
        gpiod_line_request_output(
            trigger, "photobooth", 0) < 0) {

        perror("[GPIO] Failed to request GPIO24");

        gpiod_chip_close(chip);
        LightSensor_cleanup();

        return 1;
    }

    printf("[GPIO] GPIO24 initialized.\n");

    ButtonInput *buttons = button_open();
    if (buttons == NULL) {
        perror("[BUTTONS] Failed to open Start (GPIO4) and Stop (GPIO6)");
    }

    EncoderInput *encoder = encoder_open();
    if (encoder == NULL) {
        perror("[ENCODER] Failed to open GPIO17 and GPIO18");
    }

    // Start the website
    char wwwDir[512];
    get_www_dir(wwwDir, sizeof(wwwDir));

    WebConfig webConfig = {
        .photoDir = GRABBER_PHOTO_DIR,
        .wwwDir = wwwDir,
        .port = WEB_PORT,
        .allowDelete = true
    };
    WebHooks webHooks = {
        .getStatus = web_get_status,
        .getSettings = web_get_settings,
        .applySettings = web_apply_settings,
        .requestCapture = web_request_capture,
        .requestCancel = web_request_cancel,
        .requestBurst = web_request_burst
    };

    if (!WebServer_init(&webConfig, &webHooks)) {
        fprintf(stderr,
                "[WEB] Website failed to start. Continuing without it.\n");
    }

    // Give the R5 the current settings (it may still have older ones)
    r5Settings = boothSettings;

    if (sync_settings(trigger) < 0) {
        fprintf(stderr, "[R5] Couldn't send settings to the R5.\n");
    }

    // Start live camera preview
    prepare_preview_caption();
    start_preview();

    // Monitor terminal input without blocking
    struct pollfd keyboard = {
        .fd = STDIN_FILENO,
        .events = POLLIN
    };

    printf("\nPhoto Booth Controls:\n");
    if (buttons != NULL) {
        printf("Start button: Tap and release for one photo\n");
        printf("Encoder push switch: Press for a burst\n");
        printf("Stop button: Cancel active countdown\n");
    }
    printf("B + Enter: Burst countdown\n");
    printf("Burst size: %d photo(s) initially. Change it with the encoder or website.\n",
           BOOTH_BURST_DEFAULT_COUNT);
    printf("P + Enter: Capture test photo\n");
    printf("Ctrl+C: Exit\n");

    char input[32];
    int64_t lastLightRead = 0;
    bool lightReadsEnabled = true;

    printf("\n[SYSTEM] Waiting for command...\n");

    while (running) {

        int result = poll(&keyboard, 1, POLL_INTERVAL_MS);

        if (result < 0) {

            if (errno == EINTR) {
                continue;
            }

            perror("[SYSTEM] Poll failed");
            break;
        }

        if (!running) {
            break;
        }

        if (encoder != NULL && !update_burst_from_encoder(encoder)) {
            perror("[ENCODER] Failed to read encoder");
            encoder_close(encoder);
            encoder = NULL;
        }

        if (buttons != NULL) {
            bool startEnabled = !countdownActive && get_time_ms() >= r5BusyUntil;
            int action = button_poll(buttons, startEnabled);
            if (action < 0 && errno != EINTR) {
                perror("[BUTTONS] Failed to read switches");
                button_close(buttons);
                buttons = NULL;
            } else if (action == BUTTON_STOP) {
                if (cancel_countdown(trigger) < 0) {
                    break;
                }
                continue;
            } else if (action == BUTTON_START || action == BUTTON_BURST) {
                if (start_countdown(trigger, action == BUTTON_BURST ? CAPTURE_BURST : CAPTURE_SINGLE) < 0) {
                    break;
                }
            }
        }

        // Process keyboard commands
        if (result > 0 && (keyboard.revents & POLLIN)) {

            if (!running) {
                break;
            }

            if (fgets(input, sizeof(input), stdin) == NULL) {

                // No terminal: keep running for the website
                printf("[SYSTEM] Keyboard input closed. Website still available.\n");
                keyboard.fd = -1;

                continue;
            }

            // Manual photo capture
            if (input[0] == 'p' || input[0] == 'P') {

                if (countdownActive) {

                    printf("[CAPTURE] Countdown already active.\n");

                    continue;
                }

                if (get_time_ms() < r5BusyUntil) {
                    printf("[R5] Still completing previous sequence.\n");
                    continue;
                }

                take_photos(1);

                printf("[SYSTEM] Waiting for command...\n");

                continue;
            }

            if (input[0] == 'b' || input[0] == 'B') {
                if (start_countdown(trigger, CAPTURE_BURST) < 0) {
                    break;
                }
            } else if (input[0] != '\n') {
                printf("[SYSTEM] Unknown command.\n");
            }
        }

        if (keyboard.fd >= 0 &&
            (keyboard.revents & (POLLHUP | POLLERR | POLLNVAL))) {

            printf("[SYSTEM] Keyboard input closed. Website still available.\n");
            keyboard.fd = -1;
        }

        // Process website requests
        pthread_mutex_lock(&boothLock);
        bool webCancel = webCancelRequested;
        bool webCapture = webCaptureRequest != CAPTURE_NONE;
        webCancelRequested = false;
        pthread_mutex_unlock(&boothLock);

        if (webCancel) {

            printf("[WEB] Cancel requested from the website.\n");

            if (cancel_countdown(trigger) < 0) {
                break;
            }
        }

        // A website request waits until the R5 is ready
        if (webCapture && !countdownActive && get_time_ms() >= r5BusyUntil) {
            if (start_countdown(trigger, CAPTURE_NONE) < 0) {
                break;
            }
        }

        // Check whether countdown has finished
        if (countdownActive &&
            get_time_ms() - countdownStart >= countdownLengthMs) {

            countdownActive = false;
            set_preview_caption(" ");

            printf("[COUNTDOWN] Countdown timer completed.\n");

            take_photos(captureCount);

            printf("[SYSTEM] Waiting for command...\n");
        }

        // Keep the light level on the website current
        if (lightReadsEnabled && !countdownActive &&
            get_time_ms() - lastLightRead >= LIGHT_READ_MS) {

            double voltage = LightSensor_readVoltage();

            // Stop background reads if the sensor fails
            if (voltage < 0.0) {
                lightReadsEnabled = false;
            }

            update_light(voltage);
            lastLightRead = get_time_ms();
        }

        pthread_mutex_lock(&boothLock);
        bool gestureReady = boothSettings.gestureEnabled &&
                            webCaptureRequest == CAPTURE_NONE && !webCancelRequested;
        pthread_mutex_unlock(&boothLock);

        Gesture_setCaptureAllowed(gestureReady && previewGesture &&
                                  !countdownActive && get_time_ms() >= r5BusyUntil);
        if (Gesture_takeWave()) {
            printf("[GESTURE] Wave detected.\n");

            if (start_countdown(trigger, CAPTURE_SINGLE) < 0) {
                break;
            }
        }

        // Apply settings changes while the R5 is idle
        if (!countdownActive &&
            get_time_ms() >= r5BusyUntil + SETTINGS_SETTLE_MS) {

            if (sync_settings(trigger) < 0) {
                break;
            }

            pthread_mutex_lock(&boothLock);
            bool restartPreview = previewRestartPending;
            previewRestartPending = false;
            pthread_mutex_unlock(&boothLock);

            if (restartPreview) {
                printf("[PREVIEW] Restarting preview for wave-to-start setting.\n");
                stop_preview();
                start_preview();
            }
        }

        update_status();
    }

    // Stop the website
    WebServer_cleanup();

    printf("\n[SYSTEM] Shutting down...\n");

    // Cancel any remaining R5 countdown
    send_pulse(trigger, CANCEL_PULSE_MS);

    // Release GPIO resources
    encoder_close(encoder);
    button_close(buttons);
    gpiod_line_set_value(trigger, 0);
    gpiod_line_release(trigger);
    gpiod_chip_close(chip);

    // Clean up camera and light sensor
    stop_preview();
    if (previewCaptionPath[0] != '\0') {
        unlink(previewCaptionPath);
        rmdir(previewCaptionDir);
    }
    clear_display();
    Grabber_cleanup();
    LightSensor_cleanup();

    printf("[SYSTEM] Photo booth stopped.\n");

    return 0;
}