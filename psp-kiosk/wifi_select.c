#include "wifi_select.h"

#include <stdio.h>
#include <string.h>

void wifiSelInit(WifiSel *w, int hint) {
    memset(w, 0, sizeof(*w));
    w->hint = hint > 0 ? hint : 0;
    w->at = -1;
    w->last = -1;
}

/* Match a previously seen connection across list refreshes.
 * An open profile can never match a protected one, and only matches itself
 * when slot number, name, and SSID are all identical. */
int wifiSelFind(const WifiSel *w, const WifiSaved *s) {
    int best = -1;
    int most = 2;
    for (int i = 0; s->number && i < w->count; i++) {
        const WifiSaved *o = &w->saved[i];
        int alike = (strcmp(o->network, s->network) ? 0 : 4) +
                    (strcmp(o->name, s->name) ? 0 : 2) +
                    (o->number == s->number ? 1 : 0);
        if (!o->kind && (s->kind || alike < 6)) continue;
        if (o->kind && !s->kind) continue;
        if (alike > most) {
            most = alike;
            best = i;
        }
    }
    return best;
}

void wifiSelSetList(WifiSel *w, const WifiSaved *list, int n) {
    WifiSaved prev_last = w->last >= 0 ? w->saved[w->last] : (WifiSaved){ 0 };
    w->count = n < 0 ? 0 : (n > WIFI_SEL_MOST ? WIFI_SEL_MOST : n);
    memset(w->saved, 0, sizeof(w->saved));
    memset(w->why, 0, sizeof(w->why));
    if (w->count > 0) memcpy(w->saved, list, (size_t)w->count * sizeof(*list));
    w->last = wifiSelFind(w, &prev_last);
    w->at = -1;
    w->tried = 0;
}

static int hinted(const WifiSel *w) {
    if (w->hint <= 0) return -1;
    for (int i = 0; i < w->count; i++) {
        if (w->saved[i].number == w->hint) return i;
    }
    return -1;
}

/* Refuse to auto-connect to an open network whenever:
 *  - another saved network shares its SSID (prevents evil-twin fallback),
 *  - any protected network is saved,
 *  - more than one network is saved (matches RavenCore policy), or
 *  - the last successfully connected network was protected with the same SSID. */
int wifiSelOpenProhibited(const WifiSel *w, int i) {
    if (i < 0 || i >= w->count) return 1;
    if (w->saved[i].kind != 0) return 0;

    const char *ssid = w->saved[i].network;
    if (w->count > 1) return 1;
    if (w->last_was_protected && w->last_protected_ssid[0] &&
        !strcmp(w->last_protected_ssid, ssid)) {
        return 1;
    }
    for (int j = 0; j < w->count; j++) {
        if (j == i) continue;
        if (w->saved[j].kind != 0) return 1;
        if (ssid[0] && !strcmp(w->saved[j].network, ssid)) return 1;
    }
    return 0;
}

int wifiSelHasOnlyProhibitedOpen(const WifiSel *w) {
    if (w->count <= 0) return 0;
    for (int i = 0; i < w->count; i++) {
        if (!wifiSelOpenProhibited(w, i)) return 0;
    }
    return 1;
}

int wifiSelNext(const WifiSel *w) {
    int first[2] = { w->last, hinted(w) };
    for (int k = 0; k < 2; k++) {
        int i = first[k];
        if (i >= 0 && !(w->tried >> i & 1u) && !wifiSelOpenProhibited(w, i)) {
            return i;
        }
    }
    for (int i = 0; i < w->count; i++) {
        if (!(w->tried >> i & 1u) && !wifiSelOpenProhibited(w, i)) {
            return i;
        }
    }
    return -1;
}

void wifiSelTry(WifiSel *w, int i) {
    w->at = i;
}

void wifiSelFailed(WifiSel *w, WifiWhy why) {
    if (w->at >= 0 && w->at < w->count) {
        w->why[w->at] = why;
        w->tried |= 1u << w->at;
    }
    w->at = -1;
}

void wifiSelRoundReset(WifiSel *w) {
    w->tried = 0;
    w->at = -1;
}

void wifiSelUp(WifiSel *w, int i) {
    w->at = i;
    w->last = i;
    w->tried = 0;
    if (i >= 0 && i < w->count) {
        w->why[i] = WIFI_WHY_FINE;
        if (w->saved[i].kind != 0) {
            w->last_was_protected = 1;
            snprintf(w->last_protected_ssid, sizeof(w->last_protected_ssid),
                     "%s", w->saved[i].network);
        }
    }
}

/* Getting an IP (state 3) follows key exchange (states 5/6) on PSP. */
static int stateRank(int state) {
    return state == 3 ? 7 : state;
}

int wifiSelFurther(int a, int b) {
    return stateRank(a) > stateRank(b) ? a : b;
}

WifiWhy wifiSelWhy(int furthest, unsigned error, int switch_on) {
    if (!switch_on || error == 0x80410A06u) return WIFI_WHY_SWITCH;
    switch (furthest) {
    case 1: return WIFI_WHY_UNSEEN;
    case 2: return WIFI_WHY_JOINING;
    case 5:
    case 6: return WIFI_WHY_KEY;
    case 3:
    case 4: return WIFI_WHY_ADDRESS;
    default: return WIFI_WHY_OTHER;
    }
}

const char *wifiSelReason(WifiWhy why, int protected_net) {
    switch (why) {
    case WIFI_WHY_SWITCH:  return "WLAN switch off";
    case WIFI_WHY_UNSEEN:  return "network not found";
    case WIFI_WHY_JOINING: return "join failed";
    case WIFI_WHY_KEY:     return "wrong password";
    case WIFI_WHY_ADDRESS: return protected_net ? "no IP (check password)" : "no IP";
    default:               return "connect failed";
    }
}

void wifiSelCleanText(const char *s, char *out, size_t cap) {
    if (cap == 0) return;
    size_t n = 0;
    for (; s[n] && n < cap - 1; n++) {
        unsigned char c = (unsigned char)s[n];
        out[n] = (c < ' ' || c == 127) ? ' ' : (char)c;
    }
    out[n] = 0;
}
