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
    if (!cfg.cam_enabled || !g_cam_status.active) return -1;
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
    rc = sceUtilityLoadUsbModule(PSP_USB_MODULE_MIC);
    if (rc < 0 && rc != (int)0x80110F02) {
        netdbgLog("cam: load USB_MIC rc=0x%08X (non-fatal)", rc);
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
    int mic_rc = sceUsbStart(PSP_USBCAMMIC_DRIVERNAME, 0, 0);
    netdbgLog("cam: start USBCAMMIC rc=0x%08X", mic_rc);

    int st0 = sceUsbGetState();
    netdbgLog("cam: state=0x%08X drv(bus=%d acc=%d cam=%d)",
              st0,
              sceUsbGetDrvState(PSP_USBBUS_DRIVERNAME),
              sceUsbGetDrvState(PSP_USBACC_DRIVERNAME),
              sceUsbGetDrvState(PSP_USBCAM_DRIVERNAME));

    rc = sceUsbActivate(PSP_USBCAM_PID);
    netdbgLog("cam: sceUsbActivate(0x%X) rc=0x%08X state=0x%08X",
              PSP_USBCAM_PID, rc, sceUsbGetState());
    if (rc == (int)0x80243002) {
        /* Try cycling deactivation once in case CFW left a stale state. */
        int drc = sceUsbDeactivate(PSP_USBCAM_PID);
        sceKernelDelayThread(150 * 1000);
        rc = sceUsbActivate(PSP_USBCAM_PID);
        netdbgLog("cam: deactivate=0x%08X reactivate=0x%08X state=0x%08X",
                  drc, rc, sceUsbGetState());
    }

    /* Wait up to 6 seconds for Go!Cam USB enumeration (state & 0x002). */
    int last_st = -1;
    int established = 0;
    for (int i = 0; i < 60 && (!g_running || *g_running); i++) {
        int state = sceUsbGetState();
        if (state != last_st) {
            netdbgLog("cam: wait state=0x%08X (t=%dms)", state, i * 100);
            last_st = state;
        }
        if (state & PSP_USB_CONNECTION_ESTABLISHED) {
            established = 1;
            break;
        }
        sceKernelDelayThread(100 * 1000);
    }
    int lens = sceUsbCamGetLensDirection();
    netdbgLog("cam: ready established=%d state=0x%08X lens=0x%08X",
              established, sceUsbGetState(), lens);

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
    netdbgLog("cam: SetupVideo rc=0x%08X", rc);
    if (rc < 0) {
        PspUsbCamSetupVideoExParam ex;
        memset(&ex, 0, sizeof(ex));
        ex.size = sizeof(ex);
        ex.unk = 9;
        ex.resolution = PSP_USBCAM_RESOLUTION_EX_160_120;
        ex.framerate = PSP_USBCAM_FRAMERATE_3_75_FPS;
        ex.unk2 = 2;
        ex.unk3 = 3;
        ex.wb = PSP_USBCAM_WB_AUTO;
        ex.saturation = 128;
        ex.brightness = 128;
        ex.contrast = 128;
        ex.sharpness = 0;
        ex.unk5 = 1;
        ex.effectmode = PSP_USBCAM_EFFECTMODE_NORMAL;
        ex.unk7 = 1;
        ex.unk8 = 10;
        ex.unk9 = 2;
        ex.unk10 = 500;
        ex.unk11 = 1000;
        ex.framesize = CAM_FRAME_BUF_SIZE;
        ex.evlevel = PSP_USBCAM_EVLEVEL_0_0;
        rc = sceUsbCamSetupVideoEx(&ex, workarea, CAM_WORKAREA_SIZE);
        netdbgLog("cam: SetupVideoEx rc=0x%08X", rc);
        if (rc < 0) {
            sceUsbDeactivate(PSP_USBCAM_PID);
            return rc;
        }
    }
    rc = sceUsbCamStartVideo();
    netdbgLog("cam: StartVideo rc=0x%08X", rc);
    if (rc < 0) {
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
            /* Compare 2x2 block-averaged luma to suppress single-pixel CCD
             * grain while keeping real motion sharp. */
            for (int y = 4; y < CAM_H - 4; y += 2) {
                const unsigned char *p0 = prev + y * CAM_W;
                const unsigned char *p1 = p0 + CAM_W;
                const unsigned char *c0 = curr + y * CAM_W;
                const unsigned char *c1 = c0 + CAM_W;
                for (int x = 4; x < CAM_W - 4; x += 2) {
                    int pa = (p0[x] + p0[x + 1] + p1[x] + p1[x + 1]) >> 2;
                    int ca = (c0[x] + c0[x + 1] + c1[x] + c1[x + 1]) >> 2;
                    int diff = ca - pa;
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
    static int started = 0;
    if (!cfg.cam_enabled) {
        if (!started)
            snprintf(g_cam_status.state, sizeof(g_cam_status.state), "disabled by config");
        return;
    }
    if (started) return;
    started = 1;
    g_running = running_flag;
    SceUID th = sceKernelCreateThread("camera", cameraThread, 0x2A,
                                      0x10000, PSP_THREAD_ATTR_USER, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
}
