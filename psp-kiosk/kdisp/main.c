/*
 * kdisp — kernel-mode display power helper for the RoboFrame PSP kiosk.
 *
 * sceDisplayEnable/Disable live in sceDisplay_driver and are kernel-only;
 * this module wraps them behind a user-callable syscall export so the
 * kiosk EBOOT can cut the panel for HA-driven displayState. The display
 * engine alone does not kill the backlight, so the real power cut goes
 * through sceSysconCtrlLcdPower — resolved at runtime out of
 * sceSYSCON_Driver's export table rather than a link-time import, so the
 * module still loads on firmware where the NID moved and merely degrades
 * to display-engine-off there.
 *
 * Needs CFW (PRO, ARK-4 etc.) — OFW and PPSSPP won't load user-launched
 * kernel modules, and the app falls back to a soft black screen there.
 */
#include <pspkernel.h>
#include <pspsdk.h>
#include <psploadcore.h>
#include <pspdisplay_kernel.h>
#include <stdio.h>
#include <string.h>

PSP_MODULE_INFO("kdisp", 0x1006, 1, 3);
PSP_MAIN_THREAD_ATTR(0);

/* Kernel-only exports of sceDisplay_driver — no SDK header declares them. */
int sceDisplayEnable(void);
int sceDisplayDisable(void);

/* CFW SystemCtrlForKernel::sctrlKernelLoadExecVSHMs2 NID. */
#define NID_LOADEXEC_VSH_MS2 0xABA7F1B0

struct KdispLoadExecVSHParam {
    SceSize size;
    SceSize args;
    void *argp;
    const char *key;
    u32 vshmain_args_size;
    void *vshmain_args;
    char *configfile;
    u32 unk4;
    u32 unk5;
};

static int (*g_loadExecVSHMs2)(const char *file, struct KdispLoadExecVSHParam *param) = NULL;
static int g_savedBright = 40;
static int g_savedUnk = 0;

static void *findExport(const char *modname, const char *libname, u32 nid) {
    SceModule *mod = sceKernelFindModuleByName(modname);
    if (!mod) return NULL;
    u8 *p = (u8 *)mod->ent_top;
    u8 *end = p + mod->ent_size;
    while (p < end) {
        SceLibraryEntryTable *ent = (SceLibraryEntryTable *)p;
        if (ent->len == 0) break;
        if (ent->libname && strcmp(ent->libname, libname) == 0) {
            int total = ent->stubcount + ent->vstubcount;
            u32 *table = (u32 *)ent->entrytable;
            int i;
            for (i = 0; i < ent->stubcount; i++)
                if (table[i] == nid) return (void *)table[total + i];
        }
        p += ent->len * 4;
    }
    return NULL;
}

/* on=0: cut backlight brightness + disable display engine; on=1: reverse.
 * Avoid calling sceSysconCtrlLcdPower(0) directly: cutting the panel rail
 * without a full display-driver resume leaves the LCD out of sync (corrupted
 * stripes) on wake until a real console sleep/resume cycle. */
int kdispSetDisplay(int on) {
    int k1 = pspSdkSetK1(0);
    int rc;
    if (on) {
        rc = sceDisplayEnable();
        sceKernelDelayThread(20 * 1000);
        sceDisplaySetBrightness(g_savedBright > 0 ? g_savedBright : 40, g_savedUnk);
    } else {
        int lvl = 0, unk = 0;
        sceDisplayGetBrightness(&lvl, &unk);
        if (lvl > 0 && lvl <= 100) {
            g_savedBright = lvl;
            g_savedUnk = unk;
        }
        sceDisplaySetBrightness(0, 0);
        rc = sceDisplayDisable();
    }
    pspSdkSetK1(k1);
    return rc;
}

int kdispGetBrightness(void) {
    int k1 = pspSdkSetK1(0);
    int lvl = -1, unk = 0;
    sceDisplayGetBrightness(&lvl, &unk);
    pspSdkSetK1(k1);
    return lvl;
}

int kdispSetBrightness(int level) {
    int k1 = pspSdkSetK1(0);
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    if (level > 0) g_savedBright = level;
    sceDisplaySetBrightness(level, g_savedUnk);
    pspSdkSetK1(k1);
    return level;
}

/* Always 1 now that hardware backlight control uses sceDisplaySetBrightness. */
int kdispHasLcdPower(void) {
    return 1;
}

int kdispRelaunch(const char *path) {
    int k1 = pspSdkSetK1(0);
    int rc = -1;
    if (g_loadExecVSHMs2 && path && path[0]) {
        static char pbuf[128];
        strncpy(pbuf, path, sizeof(pbuf) - 1);
        pbuf[sizeof(pbuf) - 1] = 0;
        struct KdispLoadExecVSHParam param;
        memset(&param, 0, sizeof(param));
        param.size = sizeof(param);
        param.args = (SceSize)(strlen(pbuf) + 1);
        param.argp = pbuf;
        param.key = "game";
        rc = g_loadExecVSHMs2(pbuf, &param);
    }
    pspSdkSetK1(k1);
    return rc;
}

int kdispWlanInfo(char *out, int outlen) {
    int k1 = pspSdkSetK1(0);
    int n = 0;
    SceModule *mod = sceKernelFindModuleByName("sceWlan_Driver");
    if (!mod) {
        n = snprintf(out, outlen, "sceWlan_Driver: not found\n");
    } else {
        n = snprintf(out, outlen,
                     "sceWlan_Driver text=0x%08X size=0x%X data=0x%X bss=0x%X\n",
                     (unsigned)mod->text_addr, (unsigned)mod->text_size,
                     (unsigned)mod->data_size, (unsigned)mod->bss_size);
        u8 *p = (u8 *)mod->ent_top;
        u8 *end = p + mod->ent_size;
        while (p < end && n < outlen - 32) {
            SceLibraryEntryTable *ent = (SceLibraryEntryTable *)p;
            if (ent->len == 0) break;
            if (ent->libname) {
                n += snprintf(out + n, outlen - n, "lib %s (%d):",
                              ent->libname, ent->stubcount);
                int total = ent->stubcount + ent->vstubcount;
                u32 *table = (u32 *)ent->entrytable;
                int i;
                for (i = 0; i < ent->stubcount && n < outlen - 24; i++) {
                    n += snprintf(out + n, outlen - n, " %08X@%X",
                                  (unsigned)table[i],
                                  (unsigned)(table[total + i] - mod->text_addr));
                }
                if (n < outlen - 2) { out[n++] = '\n'; out[n] = 0; }
            }
            p += ent->len * 4;
        }
    }
    pspSdkSetK1(k1);
    return n;
}

/* 6.60 sceWlan_Driver offsets (verified by text_size == 0x1925C):
 *   text_addr + 0x192A0 -> g_wlan_mac; *(g_wlan_mac + 0x184) -> g_hal_ctx
 *   text_addr + 0xCD5C  -> int wlanHalIoctl(void *hal_ctx, int cmd, void *arg)
 *     cmd 261 (0x105): SET RF TX POWER — arg[1] = level 0..7 (3..10 dBm)
 *     cmd 263 (0x107): SET PS_MODE     — u32 arg[2] = { enable, param }
 *     cmd 264 (0x108): SET PS_MODE alt — u32 arg[1] = { mode (0->sub2, 1->sub3) }
 */
static int wlanHalIoctl660(int cmd, void *arg) {
    SceModule *mod = sceKernelFindModuleByName("sceWlan_Driver");
    if (!mod || mod->text_size != 0x1925C) return -1;
    u32 *mac_ptr = (u32 *)(mod->text_addr + 0x192A0);
    if (!*mac_ptr) return -2;
    u32 hal_ctx = *(u32 *)(*mac_ptr + 0x184);
    if (!hal_ctx) return -3;
    int (*ioctl_fn)(u32, int, void *) = (int (*)(u32, int, void *))(mod->text_addr + 0xCD5C);
    return ioctl_fn(hal_ctx, cmd, arg);
}

int kdispWlanSetTxPower(int level) {
    int k1 = pspSdkSetK1(0);
    if (level < 0) level = 0;
    if (level > 7) level = 7;
    u8 arg[8];
    memset(arg, 0, sizeof(arg));
    arg[1] = (u8)level;
    int rc = wlanHalIoctl660(261, arg);
    pspSdkSetK1(k1);
    return rc;
}

int kdispWlanSetPsMode(int mode, int param) {
    int k1 = pspSdkSetK1(0);
    int rc;
    if (mode == 0 || mode == 1) {
        u32 arg[2] = { (u32)mode, (u32)param };
        rc = wlanHalIoctl660(263, arg);
    } else if (mode == 2 || mode == 3) {
        u32 arg[1] = { (u32)(mode - 2) };
        rc = wlanHalIoctl660(264, arg);
    } else {
        rc = -4;
    }
    pspSdkSetK1(k1);
    return rc;
}

/* 6.60 sceWlan_Driver: ignore physical WLAN switch flaps.
 * Patches sceSysconGetWlanSwitch stub (0x18360), sceWlanGetSwitchState (0x3C58),
 * and the SYSCON switch-change callback (0x2A00: bnezl a0, 0x2a6c -> b 0x2a6c)
 * so switch-OFF events never tear down the link. */
static void wlanIgnoreSwitch660(void) {
    SceModule *mod = sceKernelFindModuleByName("sceWlan_Driver");
    if (!mod || mod->text_size != 0x1925C) return;
    u32 base = mod->text_addr;
    *(volatile u32 *)(base + 0x18360) = 0x03E00008; /* jr ra */
    *(volatile u32 *)(base + 0x18364) = 0x24020001; /* li v0, 1 */
    *(volatile u32 *)(base + 0x3C58)  = 0x03E00008; /* jr ra */
    *(volatile u32 *)(base + 0x3C5C)  = 0x24020001; /* li v0, 1 */
    *(volatile u32 *)(base + 0x2A00)  = 0x1000001A; /* b 0x2a6c (always ON path) */
    u32 *mac_ptr = (u32 *)(base + 0x192A0);
    if (*mac_ptr) *(volatile u32 *)(*mac_ptr + 0x1D0) = 1;
    sceKernelDcacheWritebackAll();
    sceKernelIcacheClearAll();
}

int module_start(SceSize args, void *argp) {
    g_loadExecVSHMs2 = findExport("SystemControl", "SystemCtrlForKernel",
                                  NID_LOADEXEC_VSH_MS2);
    wlanIgnoreSwitch660();
    return 0;
}

int module_stop(SceSize args, void *argp) {
    return 0;
}
