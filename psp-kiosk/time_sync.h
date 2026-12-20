#ifndef PSPKIOSK_TIME_SYNC_H
#define PSPKIOSK_TIME_SYNC_H

#include <psprtc.h>

/* Authenticated software time sync derived from HTTP Date: headers on
 * pinned TLS 1.2 responses from the configured imagemirror server.
 * Corrects clock drift or a reset PSP RTC (e.g. after battery pull) without
 * requiring undocumented kernel RTC NIDs. */

/* Update UTC offset from an RFC 7231 HTTP Date header (e.g.
 * "Sun, 20 Dec 2026 12:14:00 GMT"). Returns 0 if parsed and applied. */
int timeSyncFromHttpDate(const char *date_hdr, int authenticated_tls);

/* Get synced local time (falls back to raw PSP RTC before first sync). */
void timeSyncGetLocal(ScePspDateTime *out);

/* Return 1 once synced at least once. */
int timeSyncIsSynced(void);

/* Return current signed correction in seconds (synced - raw). */
long timeSyncOffsetSec(void);

/* Format a short status line for netdbg. */
void timeSyncStatus(char *buf, int len);

#endif
