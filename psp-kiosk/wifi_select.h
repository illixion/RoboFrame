/* Automatic selection among the PSP's saved Wi-Fi connections.
 * Pure C with no PSP SDK dependency so it can be unit-tested on the host. */
#ifndef PSPKIOSK_WIFI_SELECT_H
#define PSPKIOSK_WIFI_SELECT_H

#include <stddef.h>

enum { WIFI_SEL_MOST = 10 };

typedef enum {
    WIFI_WHY_FINE = 0,
    WIFI_WHY_SWITCH,
    WIFI_WHY_UNSEEN,
    WIFI_WHY_JOINING,
    WIFI_WHY_KEY,
    WIFI_WHY_ADDRESS,
    WIFI_WHY_OTHER
} WifiWhy;

typedef struct {
    int  number;       /* PSP netparam slot (1..32), 0 = none */
    int  kind;         /* PSP_NETPARAM_SECURE: 0 = open, 1 = WEP, 2 = WPA */
    char name[132];
    char network[68];  /* SSID */
} WifiSaved;

typedef struct {
    WifiSaved saved[WIFI_SEL_MOST];
    WifiWhy   why[WIFI_SEL_MOST];
    int       count;
    int       hint;                  /* preferred slot from config.txt, 0 = auto */
    int       at;                    /* index currently being tried or in use, -1 = none */
    int       last;                  /* index that last connected, -1 = none */
    unsigned  tried;                 /* bitmask of indices tried in the current round */
    int       last_was_protected;
    char      last_protected_ssid[68];
} WifiSel;

void wifiSelInit(WifiSel *w, int hint);
void wifiSelSetList(WifiSel *w, const WifiSaved *list, int n);
int  wifiSelFind(const WifiSel *w, const WifiSaved *s);
int  wifiSelOpenProhibited(const WifiSel *w, int i);
int  wifiSelHasOnlyProhibitedOpen(const WifiSel *w);
int  wifiSelNext(const WifiSel *w);
void wifiSelTry(WifiSel *w, int i);
void wifiSelFailed(WifiSel *w, WifiWhy why);
void wifiSelRoundReset(WifiSel *w);
void wifiSelUp(WifiSel *w, int i);

/* furthest: highest-progress PSP_NET_APCTL_STATE_ reached */
int         wifiSelFurther(int a, int b);
WifiWhy     wifiSelWhy(int furthest, unsigned error, int switch_on);
const char *wifiSelReason(WifiWhy why, int protected_net);
void        wifiSelCleanText(const char *s, char *out, size_t cap);

#endif
