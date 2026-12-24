#include "../wifi_select.h"

#include <stdio.h>
#include <string.h>

static int checks = 0;
static int fails = 0;

#define CHECK(expr) do { \
    checks++; \
    if (!(expr)) { \
        fails++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
    } \
} while (0)

static WifiSaved mk(int number, const char *name, const char *ssid, int kind) {
    WifiSaved s = { .number = number, .kind = kind };
    snprintf(s.name, sizeof(s.name), "%s", name);
    snprintf(s.network, sizeof(s.network), "%s", ssid);
    return s;
}

static void collectOrder(const WifiSel *orig, char *out, size_t cap) {
    WifiSel w = *orig;
    size_t pos = 0;
    out[0] = 0;
    int i;
    while ((i = wifiSelNext(&w)) >= 0) {
        pos += (size_t)snprintf(out + pos, pos < cap ? cap - pos : 0,
                                "%s%d", pos ? " " : "", w.saved[i].number);
        wifiSelTry(&w, i);
        wifiSelFailed(&w, WIFI_WHY_JOINING);
    }
}

int main(void) {
    WifiSel w;
    char order[64];

    /* Hint=1 (old default) when PSP only has slot 2 -> automatically selects 2. */
    wifiSelInit(&w, 1);
    WifiSaved only2[] = { mk(2, "Home", "home-net", 2) };
    wifiSelSetList(&w, only2, 1);
    collectOrder(&w, order, sizeof(order));
    CHECK(!strcmp(order, "2"));
    CHECK(!wifiSelHasOnlyProhibitedOpen(&w));

    /* Hint=2 preferred over slot 1, then fallback to 1. */
    wifiSelInit(&w, 2);
    WifiSaved both[] = {
        mk(1, "Backup", "backup-net", 2),
        mk(2, "Home", "home-net", 2),
    };
    wifiSelSetList(&w, both, 2);
    collectOrder(&w, order, sizeof(order));
    CHECK(!strcmp(order, "2 1"));

    /* Open Wi-Fi with SAME SSID as a protected network is strictly prohibited. */
    wifiSelInit(&w, 1);
    WifiSaved evil_twin[] = {
        mk(1, "Home Open", "home-net", 0),
        mk(2, "Home WPA", "home-net", 2),
    };
    wifiSelSetList(&w, evil_twin, 2);
    CHECK(wifiSelOpenProhibited(&w, 0) == 1);
    CHECK(wifiSelOpenProhibited(&w, 1) == 0);
    collectOrder(&w, order, sizeof(order));
    CHECK(!strcmp(order, "2"));

    /* Open Wi-Fi with different SSID is also prohibited when a protected net exists. */
    wifiSelInit(&w, 0);
    WifiSaved cafe_and_home[] = {
        mk(1, "Cafe", "cafe-free", 0),
        mk(3, "Home", "home-net", 2),
    };
    wifiSelSetList(&w, cafe_and_home, 2);
    CHECK(wifiSelOpenProhibited(&w, 0) == 1);
    collectOrder(&w, order, sizeof(order));
    CHECK(!strcmp(order, "3"));

    /* Multiple open networks are all prohibited. */
    wifiSelInit(&w, 0);
    WifiSaved two_open[] = {
        mk(1, "Open A", "open-a", 0),
        mk(2, "Open B", "open-b", 0),
    };
    wifiSelSetList(&w, two_open, 2);
    CHECK(wifiSelHasOnlyProhibitedOpen(&w) == 1);
    collectOrder(&w, order, sizeof(order));
    CHECK(!strcmp(order, ""));

    /* Single protected network replaced later by open network with same SSID -> prohibited. */
    wifiSelInit(&w, 0);
    wifiSelSetList(&w, only2, 1);
    wifiSelUp(&w, 0);
    WifiSaved replaced_open[] = { mk(2, "Home", "home-net", 0) };
    wifiSelSetList(&w, replaced_open, 1);
    CHECK(w.last == -1);
    CHECK(wifiSelOpenProhibited(&w, 0) == 1);
    CHECK(wifiSelHasOnlyProhibitedOpen(&w) == 1);
    collectOrder(&w, order, sizeof(order));
    CHECK(!strcmp(order, ""));

    /* Single open network with no protected history is allowed. */
    wifiSelInit(&w, 0);
    WifiSaved single_open[] = { mk(4, "Lab", "lab-open", 0) };
    wifiSelSetList(&w, single_open, 1);
    CHECK(wifiSelOpenProhibited(&w, 0) == 0);
    collectOrder(&w, order, sizeof(order));
    CHECK(!strcmp(order, "4"));

    /* State ranking: GOT_IP (3) comes after key exchange (5, 6). */
    CHECK(wifiSelFurther(5, 3) == 3);
    CHECK(wifiSelFurther(3, 6) == 3);
    CHECK(wifiSelFurther(2, 5) == 5);

    /* Failure reasons. */
    CHECK(wifiSelWhy(2, 0, 0) == WIFI_WHY_SWITCH);
    CHECK(wifiSelWhy(1, 0, 1) == WIFI_WHY_UNSEEN);
    CHECK(wifiSelWhy(5, 0, 1) == WIFI_WHY_KEY);
    CHECK(wifiSelWhy(3, 0, 1) == WIFI_WHY_ADDRESS);

    printf("test_wifi_select: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
