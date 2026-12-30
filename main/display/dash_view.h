#pragma once
#include <stdbool.h>
#include <stdint.h>

#define COLS        16

typedef enum {
    SCR_OVERVIEW = 0,
    SCR_SERIAL,
    SCR_SWD,
    SCR_TARGET,
    SCR_PWM,
    SCR_USB,
    SCR_COUNT
} screen_t;

#define RX_LINES 2
#define RX_LINE_SZ (COLS + 1)

/* Value snapshot for one frame. Only the selected page needs data. */
typedef struct {
    screen_t page;
    char ip[16], rx[RX_LINES][RX_LINE_SZ];
    const char *network, *usb, *next_usb, *toast;
    int rssi, lines, swclk, swdio, nrst;
    bool pwm_unassigned, has_rssi, hex, idcode_ok, running;
    uint32_t idcode;
    float frequency, duty;
} dash_frame_t;

void dash_view_draw(const dash_frame_t *frame);
