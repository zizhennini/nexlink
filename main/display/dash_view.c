#include "dash_view.h"
#include "oled_ssd1306.h"
#include "cjk_font.h"
#include <stdio.h>
#include <string.h>

#define ROW_TITLE   0
#define ROW_A       16
#define ROW_B       32
#define ROW_ACTION  48
/* ================================================================== */
/*  Mixed ASCII / CJK text                                            */
/* ================================================================== */
static const cjk_glyph_t *cjk_find(uint16_t cp)
{
    for (size_t i = 0; i < CJK_GLYPH_COUNT; i++)
        if (cjk_table[i].cp == cp) return &cjk_table[i];
    return NULL;
}

/* Decode one UTF-8 code point from *pp, advancing the pointer. */
static uint32_t utf8_next(const uint8_t **pp)
{
    const uint8_t *p = *pp;
    uint32_t cp; int n;
    if (*p < 0x80) { cp = *p; n = 1; }
    else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; n = 2; }
    else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; n = 3; }
    else { cp = 0xFFFD; n = 1; }
    bool bad = false;
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xC0) == 0x80) cp = (cp << 6) | (p[i] & 0x3F);
        else { bad = true; n = 1; break; }
    }
    *pp = p + n;
    return bad ? 0xFFFD : cp;
}

/* Pixel width of a mixed string: ASCII cells 8px, CJK cells 16px. */
static int mix_width(const char *s)
{
    int x = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        x += (cp < 0x80) ? 8 : 16;
    }
    return x;
}

/* Draw a UTF-8 string at x; ASCII cells 8px, CJK 16px. Returns ending x.
 * Glyphs past the right edge are clipped; a missing CJK glyph still keeps
 * its 16px cell so following text never shifts. inv = inverse video. */
static int draw_mix_inv(int x, int y, const char *s, bool inv)
{
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (cp < 0x80) {
            if (x + 8 <= OLED_WIDTH) oled_char(x, y, (char)cp, inv);
            x += 8;
        } else {
            const cjk_glyph_t *g = cjk_find((uint16_t)cp);
            if (g && x + 16 <= OLED_WIDTH)
                oled_bitmap(x, y, 16, 16, g->d, inv);
            x += 16;
        }
    }
    return x;
}

static int draw_mix(int x, int y, const char *s)
{
    return draw_mix_inv(x, y, s, false);
}


/* Scope trace, page title and six position marks. */
static void title_row(const char *name, int idx)
{
    oled_fill_rect(0, 0, OLED_WIDTH, 16, false);
    oled_hline(0, 10, 5, true);
    oled_vline(4, 4, 7, true);
    oled_hline(4, 4, 7, true);
    oled_vline(10, 4, 7, true);
    oled_hline(10, 10, 5, true);
    oled_text(19, 0, name, false);
    for (int i = 0; i < SCR_COUNT; ++i) {
        int h = i == idx - 1 ? 10 : 3;
        oled_fill_rect(87 + 7*i, (16-h)/2, 5, h, true);
    }
}

/* One full-width content row; always cleared first so nothing can smear. */
static void content_row(int y, const char *s)
{
    oled_fill_rect(0, y, OLED_WIDTH, 16, false);
    draw_mix(0, y, s);
}


/* The left keycap identifies the physical action button. */
static void action_bar(const char *text)
{
    if (!strncmp(text, "> ", 2)) text += 2;
    oled_fill_rect(0, ROW_ACTION, OLED_WIDTH, 16, false);
    oled_fill_rect(0, ROW_ACTION, 30, 16, true);
    oled_text(3, ROW_ACTION, "SW2", true);
    int w = mix_width(text);
    draw_mix(32 + (96-w)/2, ROW_ACTION, text);
}

/* Signal-strength bars for the WiFi row. */
static void sig_bars(int x, int rssi)
{
    int n = rssi >= -55 ? 5 : rssi >= -62 ? 4 : rssi >= -70 ? 3 :
            rssi >= -80 ? 2 : 1;
    for (int i = 0; i < 5; i++) {
        int h = 3 + i * 2;
        if (i < n) oled_fill_rect(x + i * 4, ROW_A + 14 - h, 2, h, true);
    }
}

/* IDCODE row shared by the SWD and TARGET screens. */
static void idcode_row(const dash_frame_t *v, int y)
{
    char line[20];
    if (v->idcode_ok) snprintf(line, sizeof(line), "ID 0x%08lX",
                              (unsigned long)v->idcode);
    else             snprintf(line, sizeof(line), "ID 无目标");
    content_row(y, line);
}

/* ================================================================== */
/*  SCREEN 1 - STATUS                                                 */
/* ================================================================== */

static void scr_overview(const dash_frame_t *v)
{
    title_row("NexLink", 1);
    content_row(ROW_A, v->network);
    if (v->has_rssi) sig_bars(32, v->rssi);
    oled_vline(61, ROW_A + 3, 10, true);
    oled_text(70, ROW_A, "USB", false);
    oled_text(102, ROW_A, v->usb, false);

    /* A full dotted IPv4 address takes 120 pixels by itself. */
    const char *ip = v->ip;
    if (!ip[0] || !strcmp(ip, "0.0.0.0") || !strcmp(ip, "-"))
        ip = "NO IP";
    oled_fill_rect(0, ROW_B, OLED_WIDTH, 16, true);
    oled_text((OLED_WIDTH - (int)strlen(ip)*8)/2, ROW_B, ip, true);
    action_bar("重连 WiFi");
}

/* ================================================================== */
/*  SCREEN 2 - UART                                                   */
/* ================================================================== */
static void scr_serial(const dash_frame_t *v)
{
    title_row("UART", 2);

    static const int ys[RX_LINES] = { ROW_A, ROW_B };
    for (int i = 0; i < RX_LINES; i++) {
        if (v->lines == 0 && i == 0) content_row(ys[i], "等待数据...");
        else                 content_row(ys[i], v->rx[i]);
    }

    action_bar(v->hex ? "> 切换为文本" : "> 切换为 HEX");
}

/* ================================================================== */
/*  SCREEN 3 - SWD                                                    */
/* ================================================================== */
static void scr_swd(const dash_frame_t *v)
{
    char line[22];
    title_row("SWD", 3);

    snprintf(line, sizeof(line), "SWD CLK%d DIO%d",
             v->swclk, v->swdio);
    content_row(ROW_A, line);
    idcode_row(v, ROW_B);

    action_bar("> 读取 IDCODE");
}

/* ================================================================== */
/*  SCREEN 4 - TARGET                                                 */
/* ================================================================== */
static void scr_target(const dash_frame_t *v)
{
    char line[20];
    title_row("TARGET", 4);

    snprintf(line, sizeof(line), "NRST IO%d", v->nrst);
    content_row(ROW_A, line);
    idcode_row(v, ROW_B);

    action_bar("> 复位目标");
}

/* ================================================================== */
/*  SCREEN 5 - PWM                                                    */
/* ================================================================== */
static void scr_pwm(const dash_frame_t *v)
{
    char line[20];
    title_row("PWM", 5);

    if (v->pwm_unassigned && !v->running) {
        content_row(ROW_A, "PWM: NO PIN");
        content_row(ROW_B, "/api/pins");
        content_row(ROW_ACTION, "SW2  --");
        return;
    }
    float f = v->frequency, d = v->duty;
    if (f <= 0) {
        content_row(ROW_A, "频率 --");
    } else if (f >= 1000000) {
        snprintf(line, sizeof(line), "频率 %.2f MHz", f / 1000000.0);
        content_row(ROW_A, line);
    } else if (f >= 1000) {
        snprintf(line, sizeof(line), "频率 %.2f kHz", f / 1000.0);
        content_row(ROW_A, line);
    } else {
        snprintf(line, sizeof(line), "频率 %.0f Hz", f);
        content_row(ROW_A, line);
    }

    snprintf(line, sizeof(line), "占空 %.1f%%", d);
    content_row(ROW_B, line);

    action_bar(v->running ? "> 停止输出" : "> 输出 1kHz");
}

/* ================================================================== */
/*  SCREEN 6 - USB                                                    */
/* ================================================================== */
static void scr_usb(const dash_frame_t *v)
{
    char line[20];
    title_row("USB", 6);

    snprintf(line, sizeof(line), "角色 %s", v->usb);
    content_row(ROW_A, line);
    content_row(ROW_B, !strcmp(v->usb, "OFF") ? "OFF -> ON" : "切换后重启");

    snprintf(line, sizeof(line), "> 切换为 %s", v->next_usb);
    action_bar(line);
}

void dash_view_draw(const dash_frame_t *v)
{
    switch (v->page) {
    case SCR_OVERVIEW: scr_overview(v); break;
    case SCR_SERIAL:   scr_serial(v);   break;
    case SCR_SWD:      scr_swd(v);      break;
    case SCR_TARGET:   scr_target(v);   break;
    case SCR_PWM:      scr_pwm(v);      break;
    case SCR_USB:      scr_usb(v);      break;
    default: break;
    }

    if (v->toast) content_row(ROW_ACTION, v->toast);
}
