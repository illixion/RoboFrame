#ifndef PSPKIOSK_AUDIO_H
#define PSPKIOSK_AUDIO_H

/* Speaker audio thread using PSP sceAudio.
 * Supports:
 *   - Looping synthesized alarm chime (works offline, independent of WiFi)
 *   - Network `playAudio { url }` playback for WAV (PCM) and MP3 (libmpg123),
 *     capped at 30 seconds per protocol convention. */

void audioStart(const volatile int *running_flag);

/* Start / stop the looping alarm chime. */
void audioSetAlarmRinging(int on);

/* Queue a remote audio URL (absolute http://... or relative /...). */
void audioPlayUrl(const char *url);

/* Stop active network audio playback (does not stop a ringing alarm). */
void audioStopUrl(void);

int  audioIsPlayingUrl(void);

#endif
