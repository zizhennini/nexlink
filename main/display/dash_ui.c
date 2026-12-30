/*
 * dash_ui.c - dashboard for the 128x64 SSD1306 OLED.
 *
 * Six screens. Button model, identical on every screen:
 *
 *   SW1 short  previous screen
 *   SW3 short  next screen
 *   SW2 short  that screen's action
 *   SW2 long   back to the first screen
 *
 * Layout (128x64):
 *   y 0..15  title row   - pulse, title and six page marks
 *   y16..31  data row A
 *   y32..47  data row B
 *   y48..63  ACTION BAR   - SW2 keycap and contextual action.
 *
 * A one-time boot animation ("NexLink" 2x logo + progress bar) is played by
 * dash_boot_animation() from the UI task, before the first dashboard paint.
 *
 * Screens (titles use the professional names):
 *   1 STATUS  WiFi, USB + IP                  (action: reconnect WiFi)
 *   2 UART    two live serial lines           (action: toggle HEX/text)
 *   3 SWD     SWCLK/SWDIO pins + IDCODE       (action: read IDCODE)
 *   4 TARGET  NRST pin + IDCODE               (action: reset target)
 *   5 PWM     measured freq / duty            (action: output/stop 1 kHz)
 *   6 USB     current role DAP/TTL/OFF        (action: cycle role)
 *
 * Text mixes 8x16 ASCII with a small embedded 16x16 CJK bitmap font
 * (cjk_font.h, only the chars this UI uses, ~2 KB).
 */
#include "dash_ui.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "oled_ssd1306.h"
#include "font8x16.h"
#include "dash_view.h"
#include "pinout.h"
#include "pin_config.h"
#include "serial_bridge.h"
#include "usb_ttl.h"
#include "wifi_manager.h"
#include "swd_bridge.h"
#include "pwm_mon.h"

static const char *TAG = "dash";

/* ---- geometry ---- */
static screen_t s_screen = SCR_OVERVIEW;

/* ---- UART live ring ---- */
static char s_rx[RX_LINES][RX_LINE_SZ];
static int  s_rx_head, s_rx_used, s_rx_col;
static bool s_rx_hex, s_rx_pending_line;
static void clear_rx_locked(void);
static portMUX_TYPE s_rx_mux = portMUX_INITIALIZER_UNLOCKED;

/* ---- command ring ---- */
typedef enum { CMD_NONE=0, CMD_NEXT, CMD_PREV, CMD_HOME, CMD_ACTION } dash_cmd_t;
#define CMD_RING 8
static volatile dash_cmd_t s_cmd[CMD_RING];
static volatile int s_cmd_head, s_cmd_tail;
static portMUX_TYPE s_cmd_mux = portMUX_INITIALIZER_UNLOCKED;

/* ---- toast on last row (temporarily replaces the action bar) ---- */
static char     s_toast[20];
static int64_t  s_toast_until_us;

/* ---- cached SWD result ---- */
static uint32_t s_idcode;
static bool     s_idcode_ok;

static SemaphoreHandle_t s_kick;
static void kick(void) { if (s_kick) xSemaphoreGive(s_kick); }

/* Professional USB role name. */
static const char *usb_role_name(uint8_t m)
{
    if (m == USB_MODE_DAP) return "DAP";
    if (m == USB_MODE_TTL) return "TTL";
    return "OFF";
}

/* ================================================================== */
/*  Boot animation                                                    */
/* ================================================================== */

/* One ASCII glyph scaled 2x (16 wide x 32 tall) straight from font_8x16. */
static void draw_big(int x, int y, char ch)
{
    unsigned char c = (unsigned char)ch;
    if (c < 0x20 || c > 0x7E) return;
    const uint8_t *g = font_8x16[c - 0x20];
    for (int r = 0; r < 16; r++) {
        uint8_t row = g[r];
        for (int col = 0; col < 8; col++)
            if (row & (0x80 >> col))
                oled_fill_rect(x + col * 2, y + r * 2, 2, 2, true);
    }
}

/* "NexLink" types itself in 2x, then a progress bar fills. ~1.4 s total.
 * Runs once on the UI task; networking/USB keep booting in parallel. */
void dash_boot_animation(void)
{
    if (!oled_is_ready()) return;

    const char *logo = "NexLink";
    int n = (int)strlen(logo);
    const int gw = 16, gy = 12;
    int gx = (OLED_WIDTH - n * gw) / 2;

    oled_clear();
    oled_flush();

    for (int k = 1; k <= n; k++) {
        oled_clear();
        for (int i = 0; i < k; i++) draw_big(gx + i * gw, gy, logo[i]);
        oled_flush();
        vTaskDelay(pdMS_TO_TICKS(90));
    }

    const int px = 8, py = 50, pw = 112, ph = 6;
    oled_rect(px, py, pw, ph, true);
    oled_flush();
    for (int w = 0; w <= pw - 2; w += 2) {
        oled_fill_rect(px + 1, py + 1, w, ph - 2, true);
        oled_flush();
        vTaskDelay(pdMS_TO_TICKS(8));
    }
    vTaskDelay(pdMS_TO_TICKS(350));

    oled_clear();
    oled_flush();
}

/* ================================================================== */
/*  Render                                                            */
/* ================================================================== */
static void capture_uart(dash_frame_t *v)
{
    portENTER_CRITICAL(&s_rx_mux);
    int n = s_rx_used < RX_LINES ? s_rx_used : RX_LINES;
    v->lines = n;
    v->hex = s_rx_hex;
    for (int i = 0; i < RX_LINES; i++) {
        int idx = (s_rx_head - n + 1 + i + RX_LINES * 2) % RX_LINES;
        if (n > i) memcpy(v->rx[i], s_rx[idx], RX_LINE_SZ);
        else       v->rx[i][0] = '\0';
    }
    portEXIT_CRITICAL(&s_rx_mux);
}

static void capture_network(dash_frame_t *v)
{
    wifi_state_t st = wifi_manager_get_state();
    v->network = st == WIFI_STATE_CONNECTED_STA ? "STA" :
                      st == WIFI_STATE_AP_MODE ? "AP" :
                      st == WIFI_STATE_CONNECTING ? "JOIN" : "OFF";
    if (st == WIFI_STATE_CONNECTED_STA) {
        wifi_ap_record_t ar;
        v->has_rssi = esp_wifi_sta_get_ap_info(&ar) == ESP_OK;
        if (v->has_rssi) v->rssi = ar.rssi;
    }
    wifi_manager_get_ip_str(v->ip, sizeof(v->ip));
}

void dash_render(void)
{
    dash_frame_t frame = {.page = s_screen, .idcode = s_idcode, .idcode_ok = s_idcode_ok};
    switch (frame.page) {
    case SCR_OVERVIEW:
        capture_network(&frame);
        frame.usb = usb_role_name(pin_config_usb_mode());
        break;
    case SCR_SERIAL:
        capture_uart(&frame);
        break;
    case SCR_SWD:
        frame.swclk = pin_config_swclk();
        frame.swdio = pin_config_swdio();
        break;
    case SCR_TARGET:
        frame.nrst = pin_config_nrst();
        break;
    case SCR_PWM:
        pwm_mon_get(&frame.frequency, &frame.duty);
        frame.pwm_unassigned = pin_config_pwm() < 0;
        frame.running = pwm_out_running();
        break;
    case SCR_USB: {
        uint8_t mode = pin_config_usb_mode();
        frame.usb = usb_role_name(mode);
        frame.next_usb = usb_role_name((mode + 1) % 3);
        break;
    }
    default: return;
    }
    if (s_toast_until_us && esp_timer_get_time() < s_toast_until_us)
        frame.toast = s_toast;
    else
        s_toast_until_us = 0;
    dash_view_draw(&frame);
    oled_flush();
}

/* ================================================================== */
/*  Input                                                             */
/* ================================================================== */
static void post(dash_cmd_t c);
void dash_next_screen(void) { post(CMD_NEXT); }
void dash_prev_screen(void) { post(CMD_PREV); }
void dash_home(void)        { post(CMD_HOME); }
void dash_action(void)      { post(CMD_ACTION); }

static void toast(const char *msg, int hold_ms)
{
    snprintf(s_toast, sizeof(s_toast), "%s", msg);
    s_toast_until_us = esp_timer_get_time() + (int64_t)hold_ms * 1000;
}

static void post(dash_cmd_t c)
{
    portENTER_CRITICAL(&s_cmd_mux);
    int next = (s_cmd_tail + 1) % CMD_RING;
    if (next != s_cmd_head) { s_cmd[s_cmd_tail] = c; s_cmd_tail = next; }
    portEXIT_CRITICAL(&s_cmd_mux);
    kick();
}

static dash_cmd_t take_cmd(void)
{
    dash_cmd_t c = CMD_NONE;
    portENTER_CRITICAL(&s_cmd_mux);
    if (s_cmd_head != s_cmd_tail) {
        c = s_cmd[s_cmd_head]; s_cmd_head = (s_cmd_head + 1) % CMD_RING;
    }
    portEXIT_CRITICAL(&s_cmd_mux);
    return c;
}

static void read_idcode(void)
{
    char t[20];
    swd_bus_lock();
    swd_line_reset();
    swd_jtag_to_swd();
    swd_line_reset();
    esp_err_t e = swd_read_idcode(&s_idcode);
    s_idcode_ok = (e == ESP_OK);
    swd_bus_unlock();
    if (s_idcode_ok) snprintf(t, sizeof(t), "ID 0x%08lX", (unsigned long)s_idcode);
    else             snprintf(t, sizeof(t), "无目标");
    toast(t, 1200);
}

static void do_action(void)
{
    switch (s_screen) {
    case SCR_OVERVIEW:
        wifi_manager_connect_sta();
        toast("无线重连中", 800);
        break;

    case SCR_SERIAL:
        portENTER_CRITICAL(&s_rx_mux);
        s_rx_hex = !s_rx_hex;
        clear_rx_locked();
        portEXIT_CRITICAL(&s_rx_mux);
        toast(s_rx_hex ? "HEX模式" : "文本模式", 700);
        break;

    case SCR_SWD:
        read_idcode();
        break;

    case SCR_TARGET:
        if (usb_ttl_is_started()) {
            usb_ttl_reset_pulse(25, false);
        } else {
            swd_reset_target(true);
            vTaskDelay(pdMS_TO_TICKS(25));
            swd_reset_target(false);
        }
        toast("目标已复位", 900);
        break;

    case SCR_PWM:
        if (pwm_out_running()) {
            pwm_out_stop();
            toast("已停止", 800);
        } else {
            int gpio = pin_config_pwm();
            if (gpio < 0) { toast("无PWM", 800); break; }
            esp_err_t err = pwm_out_start(gpio, 1000, 50);
            toast(err == ESP_OK ? "开始输出" : "PWM ERROR", 800);
        }
        break;

    case SCR_USB: {
        uint8_t want = (pin_config_usb_mode() + 1) % 3;
        bool busy = false;
        extern bool dap_usb_is_started(void);
        if (dap_usb_is_started() || usb_ttl_is_started()) busy = true;
        if (pin_config_set_usb_mode(want) != ESP_OK) { toast("USB SAVE ERROR", 900); break; }
        if (busy) {
            toast("切换中", 600);
            dash_render();
            vTaskDelay(pdMS_TO_TICKS(600));
            esp_restart();
        } else {
            esp_err_t err = ESP_OK;
            if (want == USB_MODE_DAP) {
                extern esp_err_t dap_usb_start(void);
                err = dap_usb_start();
            } else if (want == USB_MODE_TTL) {
                err = usb_ttl_start();
            }
            if (err != ESP_OK) pin_config_set_usb_mode(USB_MODE_OFF);
            toast(err == ESP_OK ? "已切换" : "USB ERROR", 800);
        }
        break;
    }

    default: break;
    }
}

static void handle(void)
{
    for (;;) {
        dash_cmd_t c = take_cmd();
        if (c == CMD_NEXT || c == CMD_PREV || c == CMD_HOME) s_toast_until_us = 0;
        switch (c) {
        case CMD_NEXT: s_screen = (screen_t)((s_screen + 1) % SCR_COUNT); break;
        case CMD_PREV: s_screen = (screen_t)((s_screen + SCR_COUNT - 1) % SCR_COUNT); break;
        case CMD_HOME: s_screen = SCR_OVERVIEW; break;
        case CMD_ACTION: do_action(); break;
        default: return;
        }
    }
}

void dash_simulate_button(int btn_id, const char *action)
{
    bool is_long = action && (strcmp(action, "long") == 0 || strcmp(action, "hold") == 0);
    switch (btn_id) {
    case 1: post(CMD_PREV); break;
    case 3: post(CMD_NEXT); break;
    case 2: post(is_long ? CMD_HOME : CMD_ACTION); break;
    default: break;
    }
}

/* ================================================================== */
/*  UART live ring                                                    */
/* ================================================================== */
static void rx_newline(void)
{
    s_rx_head = (s_rx_head + 1) % RX_LINES;
    s_rx[s_rx_head][0] = '\0';
    s_rx_col = 0;
    if (s_rx_used < RX_LINES) s_rx_used++;
}

static void rx_append_byte(uint8_t b)
{
    if (s_rx_hex) {
        static const char h[] = "0123456789ABCDEF";
        /* Each pair must stay on the same line, even across packets. */
        if (s_rx_col + 3 > COLS) rx_newline();
        if (s_rx_col) s_rx[s_rx_head][s_rx_col++] = ' ';
        s_rx[s_rx_head][s_rx_col++] = h[b >> 4];
        s_rx[s_rx_head][s_rx_col++] = h[b & 0xF];
        s_rx[s_rx_head][s_rx_col] = 0;
    } else {
        char c = (b >= 0x20 && b < 0x7F) ? (char)b : '.';
        if (s_rx_col >= COLS) rx_newline();
        s_rx[s_rx_head][s_rx_col++] = c;
        s_rx[s_rx_head][s_rx_col] = '\0';
    }
}

void dash_push_rx(const uint8_t *data, uint32_t len)
{
    if (!data || !len) return;
    portENTER_CRITICAL(&s_rx_mux);
    for (uint32_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        if (!s_rx_hex && b == '\r') continue;
        if (s_rx_pending_line) {
            rx_newline();
            s_rx_pending_line = false;
        }
        if (s_rx_used == 0) s_rx_used = 1;
        /* Keep both completed lines visible until the next byte arrives. */
        if (!s_rx_hex && b == '\n') s_rx_pending_line = true;
        else rx_append_byte(b);
    }
    portEXIT_CRITICAL(&s_rx_mux);
    kick();
}

void dash_push_tx(const uint8_t *data, uint32_t len)
{
    dash_push_rx(data, len);
}

static void clear_rx_locked(void)
{
    s_rx_pending_line = false;
    s_rx_head = 0; s_rx_used = 0; s_rx_col = 0;
    memset(s_rx, 0, sizeof(s_rx));
}

void dash_clear_rx(void)
{
    portENTER_CRITICAL(&s_rx_mux);
    clear_rx_locked();
    portEXIT_CRITICAL(&s_rx_mux);
    kick();
}

/* ================================================================== */
/*  Init / plumbing                                                   */
/* ================================================================== */
void dash_init(void)
{
    s_screen = SCR_OVERVIEW;
    s_rx_hex = false;
    s_idcode_ok = false; s_idcode = 0;
    s_toast[0] = '\0'; s_toast_until_us = 0;
    s_cmd_head = 0; s_cmd_tail = 0;
    dash_clear_rx();
    if (!s_kick) s_kick = xSemaphoreCreateBinary();
    ESP_LOGI(TAG, "dashboard ready: %d screens", (int)SCR_COUNT);
}

void dash_wait(int ms)
{
    if (s_kick) xSemaphoreTake(s_kick, 0);
    handle();
    if (!s_kick) { vTaskDelay(pdMS_TO_TICKS(ms)); return; }
    xSemaphoreTake(s_kick, pdMS_TO_TICKS(ms));
    handle();
}

int dash_get_screen(void) { return (int)s_screen; }
int dash_get_screen_count(void) { return (int)SCR_COUNT; }

void dash_get_state(char *buf, unsigned len)
{
    static const char *names[SCR_COUNT] = {
        "OVERVIEW","UART","SWD","TARGET","PWM","USB"
    };
    if (!buf || !len) return;
    int s = (int)s_screen;
    snprintf(buf, len, "%s %d/%d",
             (s >= 0 && s < SCR_COUNT) ? names[s] : "?",
             s + 1, (int)SCR_COUNT);
}
