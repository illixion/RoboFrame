#include "camera.h"
#include "config.h"
#include "netdbg.h"

#include <pspkernel.h>
#include <psprtc.h>
#include <pspusb.h>
#include <pspusbacc.h>
#include <pspusbcam.h>
#include <psputility_usbmodules.h>
#include <turbojpeg.h>

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAM_W 160
#define CAM_H 120
#define CAM_PIXELS (CAM_W * CAM_H)
#define CAM_WORKAREA_SIZE (64 * 1024)
#define CAM_FRAME_BUF_SIZE (32 * 1024)
#define WARMUP_FRAMES 6

CameraStatus g_cam_status = {
    .active = 0,
    .error_code = 0,
    .state = "disabled",
    .frames = 0,
    .last_motion_pct = 0,
    .motion_detected = 0,
    .sec_since_motion = 0,
};

static const volatile int *g_running = NULL;
static volatile u64 g_last_motion_tick = 0;
static volatile int g_sim_motion = 0;

void cameraSimulateMotion(void) {
    g_sim_motion = 1;
}

int cameraWantDisplayOn(void) {
    if (!g_cam_status.active) return -1;
    return g_cam_status.motion_detected ? 1 : 0;
}

static int camLoadModules(void) {
    int rc;
    rc = sceUtilityLoadUsbModule(PSP_USB_MODULE_ACC);
    if (rc < 0 && rc != (int)0x80110F02) {
        netdbgLog("cam: load USB_ACC failed 0x%08X", rc);
        return rc;
    }
    rc = sceUtilityLoadUsbModule(PSP_USB_MODULE_CAM);
    if (rc < 0 && rc != (int)0x80110F02) {
        netdbgLog("cam: load USB_CAM failed 0x%08X", rc);
        return rc;
    }
    return 0;
}

static int camStartHardware(void *workarea) {
    int rc;
    rc = sceUsbStart(PSP_USBBUS_DRIVERNAME, 0, 0);
    netdbgLog("cam: start USBBUS rc=0x%08X", rc);
    if (rc < 0 && rc != (int)0x80243002) {
        return rc;
    }
    rc = sceUsbStart(PSP_USBACC_DRIVERNAME, 0, 0);
    netdbgLog("cam: start USBACC rc=0x%08X", rc);
    if (rc < 0 && rc != (int)0x80243002) {
        return rc;
    }
    rc = sceUsbStart(PSP_USBCAM_DRIVERNAME, 0, 0);
    netdbgLog("cam: start USBCAM rc=0x%08X", rc);
    if (rc < 0 && rc != (int)0x80243002) {
        return rc;
    }
    int st0 = sceUsbGetState();
    netdbgLog("cam: initial usb state=0x%08X", st0);

    rc = sceUsbActivate(PSP_USBCAM_PID);
    if (rc < 0 && rc != (int)0x80243002) {
        netdbgLog("cam: sceUsbActivate failed 0x%08X", rc);
        return rc;
    }
    netdbgLog("cam: sceUsbActivate rc=0x%08X", rc);

    /* Wait up to 4 seconds for USB activated / connected, logging state transitions. */
    int last_st = -1;
    int connected = 0;
    for (int i = 0; i < 40 && (!g_running || *g_running); i++) {
        int state = sceUsbGetState();
        if (state != last_st) {
            netdbgLog("cam: usb state=0x%08X", state);
            last_st = state;
        }
        if ((state & PSP_USB_CONNECTION_ESTABLISHED) ||
            (state & PSP_USB_ACTIVATED)) {
            if (state & PSP_USB_CONNECTION_ESTABLISHED) {
                connected = 1;
                break;
            }
            /* Some Go!Cam units stay at ACTIVATED until SetupVideo runs; give
             * it ~1s to establish, then proceed anyway. */
            if (i >= 10) {
                connected = 1;
                break;
            }
        }
        sceKernelDelayThread(100 * 1000);
    }
    if (!connected) {
        netdbgLog("cam: timeout waiting for Go!Cam (last state=0x%08X)", last_st);
        sceUsbDeactivate(PSP_USBCAM_PID);
        return -1;
    }

    sceKernelDelayThread(200 * 1000);

    PspUsbCamSetupVideoParam param;
    memset(&param, 0, sizeof(param));
    param.size = sizeof(param);
    param.resolution = PSP_USBCAM_RESOLUTION_160_120;
    param.framerate = PSP_USBCAM_FRAMERATE_3_75_FPS;
    param.wb = PSP_USBCAM_WB_AUTO;
    param.saturation = 128;
    param.brightness = 128;
    param.contrast = 128;
    param.sharpness = 0;
    param.effectmode = PSP_USBCAM_EFFECTMODE_NORMAL;
    param.framesize = CAM_FRAME_BUF_SIZE;
    param.evlevel = PSP_USBCAM_EVLEVEL_0_0;

    rc = sceUsbCamSetupVideo(&param, workarea, CAM_WORKAREA_SIZE);
    if (rc < 0) {
        netdbgLog("cam: sceUsbCamSetupVideo failed 0x%08X", rc);
        sceUsbDeactivate(PSP_USBCAM_PID);
        return rc;
    }
    rc = sceUsbCamStartVideo();
    if (rc < 0) {
        netdbgLog("cam: sceUsbCamStartVideo failed 0x%08X", rc);
        sceUsbDeactivate(PSP_USBCAM_PID);
        return rc;
    }
    return 0;
}

static int cameraThread(SceSize args, void *argp) {
    snprintf(g_cam_status.state, sizeof(g_cam_status.state), "starting");
    int rc = camLoadModules();
    if (rc < 0) {
        g_cam_status.error_code = rc;
        snprintf(g_cam_status.state, sizeof(g_cam_status.state), "no usb modules");
        return 0;
    }

    void *workarea = memalign(64, CAM_WORKAREA_SIZE);
    unsigned char *jpeg_buf = memalign(64, CAM_FRAME_BUF_SIZE);
    unsigned char *prev = malloc(CAM_PIXELS);
    unsigned char *curr = malloc(CAM_PIXELS);
    if (!workarea || !jpeg_buf || !prev || !curr) {
        free(workarea); free(jpeg_buf); free(prev); free(curr);
        snprintf(g_cam_status.state, sizeof(g_cam_status.state), "out of memory");
        netdbgLog("cam: out of memory allocating buffers");
        return 0;
    }

    rc = camStartHardware(workarea);
    if (rc < 0) {
        free(workarea); free(jpeg_buf); free(prev); free(curr);
        g_cam_status.error_code = rc;
        snprintf(g_cam_status.state, sizeof(g_cam_status.state), "not attached");
        return 0;
    }

    tjhandle tj = tjInitDecompress();
    if (!tj) {
        sceUsbCamStopVideo();
        sceUsbDeactivate(PSP_USBCAM_PID);
        free(workarea); free(jpeg_buf); free(prev); free(curr);
        snprintf(g_cam_status.state, sizeof(g_cam_status.state), "tj init failed");
        return 0;
    }

    u64 freq = sceRtcGetTickResolution();
    sceRtcGetCurrentTick((u64 *)&g_last_motion_tick);
    g_cam_status.active = 1;
    g_cam_status.motion_detected = 1;
    snprintf(g_cam_status.state, sizeof(g_cam_status.state), "streaming");
    netdbgLog("cam: Go!Cam active (160x120 @ 3.75fps, thresh=%d pct=%d%% idle=%ds)",
              cfg.cam_pixel_thresh, cfg.cam_motion_pct, cfg.cam_idle_sec);

    int have_prev = 0;
    while (!g_running || *g_running) {
        int flen = sceUsbCamReadVideoFrameBlocking(jpeg_buf, CAM_FRAME_BUF_SIZE);
        u64 now;
        sceRtcGetCurrentTick(&now);

        if (flen <= 0) {
            g_cam_status.error_code = flen;
            sceKernelDelayThread(250 * 1000);
            continue;
        }

        int dec = tjDecompress2(tj, jpeg_buf, flen, curr,
                                CAM_W, CAM_W, CAM_H,
                                TJPF_GRAY, TJFLAG_FASTDCT);
        if (dec < 0) continue;

        g_cam_status.frames++;

        if (g_sim_motion) {
            g_sim_motion = 0;
            g_last_motion_tick = now;
            g_cam_status.motion_detected = 1;
            g_cam_status.last_motion_pct = 100;
            netdbgLog("cam: simulated motion");
        } else if (have_prev && g_cam_status.frames > WARMUP_FRAMES) {
            int thresh = cfg.cam_pixel_thresh;
            int changed = 0;
            int sampled = 0;
            /* Sample every 2nd pixel in x and y (80x60 = 4800 points) for
             * low CPU usage and mild spatial noise suppression. */
            for (int y = 4; y < CAM_H - 4; y += 2) {
                const unsigned char *p = prev + y * CAM_W;
                const unsigned char *c = curr + y * CAM_W;
                for (int x = 4; x < CAM_W - 4; x += 2) {
                    int diff = (int)c[x] - (int)p[x];
                    if (diff < 0) diff = -diff;
                    if (diff > thresh) changed++;
                    sampled++;
                }
            }
            int pct = sampled > 0 ? (changed * 100) / sampled : 0;
            g_cam_status.last_motion_pct = pct;
            if (pct >= cfg.cam_motion_pct) {
                if (!g_cam_status.motion_detected) {
                    netdbgLog("cam: motion detected (%d%% >= %d%%)",
                              pct, cfg.cam_motion_pct);
                }
                g_last_motion_tick = now;
                g_cam_status.motion_detected = 1;
            }
        }

        unsigned char *tmp = prev;
        prev = curr;
        curr = tmp;
        have_prev = 1;

        int elapsed = (int)((now - g_last_motion_tick) / freq);
        g_cam_status.sec_since_motion = elapsed;
        if (g_cam_status.motion_detected && elapsed >= cfg.cam_idle_sec) {
            g_cam_status.motion_detected = 0;
            netdbgLog("cam: idle timeout (%ds) -> panel off", elapsed);
        }
    }

    tjDestroy(tj);
    sceUsbCamStopVideo();
    sceUsbDeactivate(PSP_USBCAM_PID);
    free(workarea);
    free(jpeg_buf);
    free(prev);
    free(curr);
    g_cam_status.active = 0;
    snprintf(g_cam_status.state, sizeof(g_cam_status.state), "stopped");
    return 0;
}

void cameraStart(const volatile int *running_flag) {
    if (!cfg.cam_enabled) {
        snprintf(g_cam_status.state, sizeof(g_cam_status.state), "disabled by config");
        return;
    }
    g_running = running_flag;
    SceUID th = sceKernelCreateThread("camera", cameraThread, 0x2A,
                                      0x10000, PSP_THREAD_ATTR_USER, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
}
