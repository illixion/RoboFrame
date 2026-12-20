#ifndef PSPKIOSK_CAMERA_H
#define PSPKIOSK_CAMERA_H

/* Go!Cam (PSP-300/450) motion detector.
 * Captures 160x120 JPEG frames at 3.75 fps on a background thread, decodes
 * grayscale luma with libjpeg-turbo, and compares consecutive frames to
 * detect motion. Gracefully disables itself if no camera is attached. */

typedef struct {
    int active;             /* 1 if camera initialized and streaming */
    int error_code;         /* last sceUsb* error, 0 if none */
    char state[48];         /* human-readable status */
    unsigned long frames;   /* total captured frames */
    int last_motion_pct;    /* 0..100% pixels exceeding threshold */
    int motion_detected;    /* 1 while inside idle hold window */
    int sec_since_motion;   /* seconds since last motion edge */
} CameraStatus;

extern CameraStatus g_cam_status;

/* Start the background camera motion thread. Safe to call even if no
 * camera is plugged in. */
void cameraStart(const volatile int *running_flag);

/* Simulate a motion event (for netdbg testing without waving at the lens). */
void cameraSimulateMotion(void);

/* Poll whether the camera currently wants the screen on (1) or off (0).
 * Returns -1 when camera is inactive/unavailable (caller keeps screen on). */
int  cameraWantDisplayOn(void);

#endif
