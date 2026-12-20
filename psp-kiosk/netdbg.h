#ifndef PSPKIOSK_NETDBG_H
#define PSPKIOSK_NETDBG_H

/* Lightweight TCP network debug console + ring-buffer logger.
 * Connect with `nc <psp-ip> <debug_port>` to view live logs, replay recent
 * history, run diagnostic/control commands, and optionally upload files
 * (EBOOT.PBP / kdisp.prx / config.txt) while the Mini-USB port is occupied
 * by the PSP camera. */

typedef void (*NetDbgCmdHandler)(const char *cmd, char *reply, int reply_len);

void netdbgInit(int port, const char *psk_hex, int allow_insecure,
                NetDbgCmdHandler handler);
void netdbgLog(const char *fmt, ...);
void netdbgStart(const volatile int *running_flag,
                 const volatile int *net_ready_flag);
void netdbgRequestRelaunch(void);
int  netdbgShouldRelaunch(void);
int  netdbgIsEncrypted(void);

#endif
