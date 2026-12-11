/*
 * PSP GPS Info - live coordinates from a Sony PSP-290 receiver.
 *
 * What it does
 *   Loads the firmware's USB accessory and GPS modules (usbacc.prx, then
 *   usbgps.prx), starts the three USB drivers, opens the receiver and polls
 *   sceUsbGpsGetData() while drawing the position at 480x272 with the shared
 *   3x5 font scaled up.
 *
 * Why kernel mode
 *   sceKernelLoadModule() only reaches flash0:/kd from kernel mode (PSPSDK's
 *   own note on pspmodulemgr.h), and the app-folder fallback needs it too.
 *   The first choice is still sceUtilityLoadUsbModule(), the firmware loader
 *   Map This! has used since 0.5.05, because it works without any privilege
 *   and is the cleanest path to the same two PRX files.
 *
 * Read-only by design: no write to flash0, no command to the receiver.
 * The only file written is the bounded log under PSP/SAVEDATA/PSPGPS/.
 *
 * Controls: START (or HOME) exits.
 */

#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <psputility_usbmodules.h>
#include <pspusb.h>
#include <pspusbacc.h>
#include <pspusbgps.h>
#include <psppower.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "font.h"
#include "gps.h"

PSP_MODULE_INFO("PSPGPS", PSP_MODULE_KERNEL, 1, 0);
PSP_MAIN_THREAD_ATTR(0);
PSP_HEAP_SIZE_KB(1024);

#define SCREEN_W 480
#define SCREEN_H 272
#define BUF_W 512
#define FB_SIZE (BUF_W * SCREEN_H * 4)

#define MAX_VERTS 8192

#define COL_BG 0xFF0B0F14u
#define COL_HEADER 0xFF16202Cu
#define COL_TEXT 0xFFE6EEF6u
#define COL_DIM 0xFF7F93A6u
#define COL_LINE 0xFF2A3A4Au
#define COL_GREEN 0xFF3FE07Fu
#define COL_AMBER 0xFFFFC24Du
#define COL_RED 0xFFFF5566u
#define COL_BLUE 0xFF6FB2FFu

#define LOG_DIR "ms0:/PSP/SAVEDATA/PSPGPS"
#define LOG_PATH LOG_DIR "/gps.log"
#define LOG_OLD_PATH LOG_DIR "/gps.old"

typedef struct {
    uint32_t color;
    float x, y, z;
} Vtx;

typedef enum {
    LOAD_NONE = 0,
    LOAD_UTIL,
    LOAD_KERNEL
} load_kind;

static uint32_t display_list[65536] __attribute__((aligned(64)));
static Vtx verts[MAX_VERTS] __attribute__((aligned(16)));
static int vert_count;

static gps_state g_state;
static volatile int g_running = 1;

static struct {
    load_kind acc_kind;
    load_kind gps_kind;
    SceUID acc_mod;
    SceUID gps_mod;
    int bus_started;
    int acc_started;
    int gps_started;
    int gps_opened;
    int usb_activated;
} g_stack;

static char g_app_dir[128] = "ms0:/PSP/GAME/PSPGPS";

static SceUID g_log_fd = -1;
static unsigned long g_log_bytes;
static unsigned g_log_lines;
static int g_log_failed;

static gps_status g_logged_status = GPS_STATUS_BOOT;
static unsigned long g_last_log_ms;

static struct {
    char lat_dms[32];
    char lon_dms[32];
    char lat_dec[24];
    char lon_dec[24];
    char sats[24];
    char alt[24];
    char speed[32];
    char hdop[64];
    char headline[48];
    char hint[56];
    char detail[64];
} g_text;

/* --------------------------------------------------------------- logging */

static void log_close(void)
{
    if (g_log_fd >= 0) {
        sceIoClose(g_log_fd);
        g_log_fd = -1;
    }
}

/* Writes as much as it can and returns the number of bytes that made it. */
static int log_write_bytes(const char *data, int len)
{
    int done = 0;

    while (done < len) {
        int wrote = sceIoWrite(g_log_fd, data + done,
                               (SceSize)(len - done));
        if (wrote <= 0)
            break;
        done += wrote;
    }
    return done;
}

static void log_rotate(void)
{
    log_close();
    sceIoRemove(LOG_OLD_PATH);
    sceIoRename(LOG_PATH, LOG_OLD_PATH);
    g_log_fd = sceIoOpen(LOG_PATH, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC,
                         0777);
    g_log_bytes = 0;
    g_log_failed = 0;
}

static void log_open(void)
{
    SceIoStat st;

    sceIoMkdir("ms0:/PSP/SAVEDATA", 0777);
    sceIoMkdir(LOG_DIR, 0777);

    g_log_fd = sceIoOpen(LOG_PATH, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND,
                         0777);
    if (g_log_fd < 0)
        return;

    g_log_failed = 0;
    if (sceIoGetstat(LOG_PATH, &st) >= 0) {
        g_log_bytes = (unsigned long)st.st_size;
        if (gps_log_should_rotate(g_log_bytes, GPS_LOG_CAP))
            log_rotate();
    }
}

static void log_printf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    int n;

    if (g_log_fd < 0)
        return;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof buf)
        n = (int)sizeof buf - 1;

    {
        int wrote = log_write_bytes(buf, n);

        g_log_bytes += (unsigned long)wrote;
        if (wrote != n || log_write_bytes("\n", 1) != 1) {
            /* A half-written record must not merge with the next one.
               Terminate it if the card lets us, then stop appending for this
               session and say so in the footer. */
            (void)log_write_bytes("\n", 1);
            if (g_log_fd >= 0) {
                sceIoClose(g_log_fd);
                g_log_fd = -1;
            }
            g_log_failed = 1;
            return;
        }
    }
    g_log_bytes += 1;
    g_log_lines++;
    g_log_failed = 0;

    if (gps_log_should_rotate(g_log_bytes, GPS_LOG_CAP))
        log_rotate();
}

/* ------------------------------------------------------------ PSP stack */

/*
 * Loads one module. Order of preference:
 *   1. sceUtilityLoadUsbModule: the firmware's own loader, user-mode safe,
 *      reads flash0:/kd/<name>.prx itself.
 *   2. sceKernelLoadModule("flash0:/kd/<name>.prx"): needs kernel mode.
 *   3. sceKernelLoadModule("<app dir>/<name>.prx"): the legacy fallback.
 * Returns 0 and sets *kind on success. On failure returns -1 and reports the
 * flash0 attempt (the primary one) through *fail_step and *fail_code.
 */
static int load_subsystem(const char *name, int util_id, gps_step flash_step,
                          gps_step start_step, load_kind *kind, SceUID *mod,
                          gps_step *fail_step, uint32_t *fail_code)
{
    char path[192];
    int r;

    r = sceUtilityLoadUsbModule(util_id);
    log_printf("load %s: utility rc=%08X", name, (unsigned)r);
    if (r >= 0) {
        *kind = LOAD_UTIL;
        return 0;
    }

    *fail_step = flash_step;
    *fail_code = (uint32_t)r;

    snprintf(path, sizeof path, "flash0:/kd/%s.prx", name);
    r = sceKernelLoadModule(path, 0, NULL);
    if (r >= 0) {
        int status = 0;
        int start = sceKernelStartModule((SceUID)r, 0, NULL, &status, NULL);
        log_printf("load %s: %s start rc=%08X", name, path,
                   (unsigned)start);
        if (start >= 0) {
            *kind = LOAD_KERNEL;
            *mod = (SceUID)r;
            return 0;
        }
        sceKernelUnloadModule((SceUID)r);
        *fail_step = start_step;
        *fail_code = (uint32_t)start;
    } else {
        log_printf("load %s: %s rc=%08X", name, path, (unsigned)r);
        *fail_step = flash_step;
        *fail_code = (uint32_t)r;
    }

    snprintf(path, sizeof path, "%s/%s.prx", g_app_dir, name);
    r = sceKernelLoadModule(path, 0, NULL);
    if (r >= 0) {
        int status = 0;
        int start = sceKernelStartModule((SceUID)r, 0, NULL, &status, NULL);
        log_printf("load %s: %s start rc=%08X", name, path,
                   (unsigned)start);
        if (start >= 0) {
            *kind = LOAD_KERNEL;
            *mod = (SceUID)r;
            return 0;
        }
        sceKernelUnloadModule((SceUID)r);
    } else {
        log_printf("load %s: %s rc=%08X", name, path, (unsigned)r);
    }

    return -1;
}

static void fail_step(gps_step step, uint32_t code)
{
    g_state.status = GPS_STATUS_ERROR;
    g_state.failed_step = step;
    g_state.error_code = code;
    log_printf("FAIL step=%s rc=%08X", gps_step_name(step), (unsigned)code);
}

static void bring_up(void)
{
#ifdef GPS_SCREENSHOT_NO_RECEIVER
    /*
     * Screenshot-only build (CMake option GPS_SCREENSHOT_NO_RECEIVER). The
     * emulator's HLE always reports a working receiver, so this is how the
     * NO GPS screen is captured for the docs. The shipped EBOOT never
     * defines this macro.
     */
    g_state.status = GPS_STATUS_NO_GPS;
    g_state.failed_step = GPS_STEP_NONE;
    g_state.error_code = 0;
    log_printf("NO GPS: receiver probe skipped (screenshot build)");
    return;
#endif

    gps_step step = GPS_STEP_NONE;
    uint32_t code = 0;
    int r;

    if (load_subsystem("usbacc", PSP_USB_MODULE_ACC, GPS_STEP_FLASH_ACC,
                       GPS_STEP_START_ACC, &g_stack.acc_kind,
                       &g_stack.acc_mod, &step, &code) < 0) {
        fail_step(step, code);
        return;
    }

    if (load_subsystem("usbgps", PSP_USB_MODULE_GPS, GPS_STEP_FLASH_GPS,
                       GPS_STEP_START_GPS, &g_stack.gps_kind,
                       &g_stack.gps_mod, &step, &code) < 0) {
        fail_step(step, code);
        return;
    }

    r = sceUsbStart(PSP_USBBUS_DRIVERNAME, 0, NULL);
    log_printf("start usb bus: rc=%08X", (unsigned)r);
    if (r < 0) {
        fail_step(GPS_STEP_START_BUS, (uint32_t)r);
        return;
    }
    g_stack.bus_started = 1;

    r = sceUsbStart(PSP_USBACC_DRIVERNAME, 0, NULL);
    log_printf("start usbacc: rc=%08X", (unsigned)r);
    if (r < 0) {
        fail_step(GPS_STEP_START_ACC, (uint32_t)r);
        return;
    }
    g_stack.acc_started = 1;

    r = sceUsbStart(PSP_USBGPS_DRIVERNAME, 0, NULL);
    log_printf("start usbgps: rc=%08X", (unsigned)r);
    if (r < 0) {
        fail_step(GPS_STEP_START_GPS, (uint32_t)r);
        return;
    }
    g_stack.gps_started = 1;

    r = sceUsbGpsOpen();
    log_printf("gps open: rc=%08X", (unsigned)r);
    if (r < 0) {
        g_state.status = GPS_STATUS_NO_GPS;
        g_state.failed_step = GPS_STEP_OPEN;
        g_state.error_code = (uint32_t)r;
        return;
    }
    g_stack.gps_opened = 1;

    r = sceUsbActivate(PSP_USBGPS_PID);
    log_printf("usb activate %04X: rc=%08X", (unsigned)PSP_USBGPS_PID,
               (unsigned)r);
    g_stack.usb_activated = r >= 0;
}

static void stack_shutdown(void)
{
    if (g_stack.gps_opened) {
        int r = sceUsbGpsClose();
        log_printf("gps close: rc=%08X", (unsigned)r);
        g_stack.gps_opened = 0;
    }

    if (g_stack.usb_activated) {
        int r = sceUsbDeactivate(PSP_USBGPS_PID);
        log_printf("usb deactivate: rc=%08X", (unsigned)r);
        g_stack.usb_activated = 0;
    }
    if (g_stack.gps_started) {
        int r = sceUsbStop(PSP_USBGPS_DRIVERNAME, 0, NULL);
        log_printf("stop usbgps: rc=%08X", (unsigned)r);
    }
    if (g_stack.acc_started) {
        int r = sceUsbStop(PSP_USBACC_DRIVERNAME, 0, NULL);
        log_printf("stop usbacc: rc=%08X", (unsigned)r);
    }
    if (g_stack.bus_started) {
        int r = sceUsbStop(PSP_USBBUS_DRIVERNAME, 0, NULL);
        log_printf("stop usb bus: rc=%08X", (unsigned)r);
    }

    if (g_stack.gps_kind == LOAD_UTIL) {
        int r = sceUtilityUnloadUsbModule(PSP_USB_MODULE_GPS);
        log_printf("unload usbgps (utility): rc=%08X", (unsigned)r);
    } else if (g_stack.gps_kind == LOAD_KERNEL) {
        int r = sceKernelStopModule(g_stack.gps_mod, 0, NULL, NULL, NULL);
        log_printf("stop usbgps (kernel): rc=%08X", (unsigned)r);
        sceKernelUnloadModule(g_stack.gps_mod);
    }

    if (g_stack.acc_kind == LOAD_UTIL) {
        int r = sceUtilityUnloadUsbModule(PSP_USB_MODULE_ACC);
        log_printf("unload usbacc (utility): rc=%08X", (unsigned)r);
    } else if (g_stack.acc_kind == LOAD_KERNEL) {
        int r = sceKernelStopModule(g_stack.acc_mod, 0, NULL, NULL, NULL);
        log_printf("stop usbacc (kernel): rc=%08X", (unsigned)r);
        sceKernelUnloadModule(g_stack.acc_mod);
    }
}

/* --------------------------------------------------------------- polling */

static void fill_fix(const SceUsbGpsPositionData *pos,
                     const SceUsbGpsSatelliteData *sat)
{
    gps_fix *fix = &g_state.fix;
    int used = 0;
    int view = sat->num_sv_view;

    if (view < 0)
        view = 0;
    if (view > PSP_USBGPS_NUM_SATELLITE)
        view = PSP_USBGPS_NUM_SATELLITE;
    for (int i = 0; i < view; i++) {
        if (sat->sv_view[i].used)
            used++;
    }

    fix->quality = pos->quality;
    fix->mode = pos->mode;
    fix->hdop = pos->hdop;
    fix->latitude = pos->latitude;
    fix->longitude = pos->longitude;
    fix->altitude_m = pos->altitude;
    fix->speed_kmh = pos->speed;
    fix->course_deg = pos->course;
    fix->year = pos->datetime.year;
    fix->month = pos->datetime.month;
    fix->day = pos->datetime.day;
    fix->hour = pos->datetime.hour;
    fix->minute = pos->datetime.minute;
    fix->second = pos->datetime.second;
    fix->sats_view = view;
    fix->sats_used = used;
    fix->valid = gps_fix_is_valid(fix);

    gps_build_gga(fix, g_state.nmea, sizeof g_state.nmea);
}

static void poll_gps(void)
{
    SceUsbGpsPositionData pos;
    SceUsbGpsSatelliteData sat;
    uint32_t state = 0;
    int r;

    if (g_state.status == GPS_STATUS_ERROR)
        return;

    r = sceUsbGpsGetState(&state);
    if (r < 0) {
        g_state.status = GPS_STATUS_NO_GPS;
        g_state.failed_step = GPS_STEP_GET_STATE;
        g_state.error_code = (uint32_t)r;
        memset(&g_state.fix, 0, sizeof g_state.fix);
        g_state.nmea[0] = '\0';
        return;
    }

    if (state != 3) {
        g_state.status =
            (state <= 1) ? GPS_STATUS_NO_GPS : GPS_STATUS_NO_FIX;
        g_state.failed_step = GPS_STEP_NONE;
        g_state.error_code = state;
        memset(&g_state.fix, 0, sizeof g_state.fix);
        g_state.nmea[0] = '\0';
        return;
    }

    memset(&pos, 0, sizeof pos);
    memset(&sat, 0, sizeof sat);
    r = sceUsbGpsGetData(&pos, &sat);
    if (r < 0) {
        g_state.status = GPS_STATUS_NO_GPS;
        g_state.failed_step = GPS_STEP_GET_DATA;
        g_state.error_code = (uint32_t)r;
        memset(&g_state.fix, 0, sizeof g_state.fix);
        g_state.nmea[0] = '\0';
        return;
    }

    g_state.failed_step = GPS_STEP_NONE;
    g_state.error_code = 0;
    fill_fix(&pos, &sat);
    g_state.status = g_state.fix.valid ? GPS_STATUS_FIX : GPS_STATUS_NO_FIX;
}

static void log_state_if_due(unsigned long now_ms)
{
    int due = 0;

    if (g_state.status != g_logged_status)
        due = 1;
    else if (g_state.status == GPS_STATUS_FIX &&
             now_ms - g_last_log_ms >= 1000u)
        due = 1;
    else if (g_state.status != GPS_STATUS_FIX &&
             now_ms - g_last_log_ms >= 5000u)
        due = 1;

    if (!due)
        return;

    {
        char line[GPS_LOG_LINE_MAX];
        gps_format_log_line(line, sizeof line, now_ms, &g_state);
        log_printf("%s", line);
    }
    g_logged_status = g_state.status;
    g_last_log_ms = now_ms;
}

/* --------------------------------------------------------------- drawing */

static void push_rect(float x, float y, float w, float h, uint32_t color)
{
    if (vert_count + 2 > MAX_VERTS)
        return;
    verts[vert_count++] = (Vtx){color, x, y, 0.0f};
    verts[vert_count++] = (Vtx){color, x + w, y + h, 0.0f};
}

/*
 * The shared font is uppercase 3x5. It has no comma, dollar or star, which
 * the NMEA line needs, so they live here instead of touching src/font.c.
 */
static const uint8_t g_comma[5] = {0, 0, 0, 1, 2};
static const uint8_t g_dollar[5] = {7, 6, 7, 3, 7};
static const uint8_t g_star[5] = {5, 2, 7, 2, 5};

static const uint8_t *glyph_for(char c)
{
    const uint8_t *g = font_glyph(c);

    if (g != NULL)
        return g;
    switch (c) {
    case ',': return g_comma;
    case '$': return g_dollar;
    case '*': return g_star;
    default: return NULL;
    }
}

static void draw_text(const char *text, float x, float y, int scale,
                      uint32_t color)
{
    if (scale < 1)
        scale = 1;
    for (const char *p = text; *p; p++) {
        const uint8_t *glyph = glyph_for(*p);
        if (glyph != NULL) {
            for (int row = 0; row < 5; row++) {
                for (int col = 0; col < 3; col++) {
                    if (glyph[row] & (1u << (2 - col))) {
                        push_rect(x + (float)col * (float)scale,
                                  y + (float)row * (float)scale,
                                  (float)scale, (float)scale, color);
                    }
                }
            }
        }
        x += 4.0f * (float)scale;
    }
}

static void draw_text_centered(const char *text, float y, int scale,
                               uint32_t color)
{
    float w = (float)font_text_width(text, scale);
    draw_text(text, (SCREEN_W - w) / 2.0f, y, scale, color);
}

static int scale_to_fit(const char *text, int max_scale, int max_width)
{
    int scale = max_scale;

    while (scale > 1 && font_text_width(text, scale) > max_width)
        scale--;
    return scale;
}

static uint32_t status_color(gps_status status)
{
    switch (status) {
    case GPS_STATUS_FIX: return COL_GREEN;
    case GPS_STATUS_NO_FIX:
    case GPS_STATUS_BOOT: return COL_AMBER;
    case GPS_STATUS_NO_GPS:
    case GPS_STATUS_ERROR: return COL_RED;
    default: return COL_DIM;
    }
}

static void draw_header(void)
{
    const char *label = gps_status_label(g_state.status);
    int scale = 3;
    float w = (float)font_text_width(label, scale);
    float chip_x = SCREEN_W - 10.0f - w - 16.0f;

    push_rect(0.0f, 0.0f, SCREEN_W, 30.0f, COL_HEADER);
    push_rect(0.0f, 30.0f, SCREEN_W, 2.0f, COL_LINE);

    draw_text("PSP-290 GPS", 12.0f, 9.0f, 2, COL_TEXT);

    push_rect(chip_x, 3.0f, w + 16.0f, 24.0f, status_color(g_state.status));
    draw_text(label, chip_x + 8.0f, 7.0f, scale, 0xFF081018u);
}

static void draw_footer(void)
{
    char log_s[40];

    push_rect(0.0f, 240.0f, SCREEN_W, 1.0f, COL_LINE);
    draw_text("START = EXIT", 12.0f, 248.0f, 2, COL_TEXT);

    if (g_state.log_ok)
        snprintf(log_s, sizeof log_s, "LOG %u LINES", g_state.log_lines);
    else
        snprintf(log_s, sizeof log_s, "%s", "LOG OFF");
    draw_text(log_s, SCREEN_W - 12.0f - (float)font_text_width(log_s, 1),
              252.0f, 1, COL_DIM);
}

static void draw_fix_screen(void)
{
    int dim = COL_DIM;
    int text = COL_TEXT;

    draw_text("LAT", 12.0f, 41.0f, 2, dim);
    draw_text(g_text.lat_dms, 84.0f, 36.0f, 4,
              g_state.fix.valid ? text : dim);
    draw_text(g_text.lat_dec, 84.0f, 62.0f, 2, dim);

    draw_text("LON", 12.0f, 93.0f, 2, dim);
    draw_text(g_text.lon_dms, 84.0f, 88.0f, 4,
              g_state.fix.valid ? text : dim);
    draw_text(g_text.lon_dec, 84.0f, 114.0f, 2, dim);

    draw_text(g_text.sats, 12.0f, 148.0f, 3, COL_BLUE);
    draw_text(g_text.alt, 150.0f, 148.0f, 3, text);
    draw_text(g_text.speed, 290.0f, 148.0f, 3, text);

    draw_text(g_text.hdop, 12.0f, 172.0f, 2, dim);

    push_rect(12.0f, 194.0f, SCREEN_W - 24.0f, 1.0f, COL_LINE);
    draw_text("NMEA GGA (REBUILT, NOT RAW)", 12.0f, 200.0f, 1, dim);

    if (g_state.nmea[0] != '\0') {
        /* The sentence is ~60 characters, so 2x needs two rows. Split at a
           comma near the middle; each half stays under 33 characters. */
        char first[40];
        char second[40];
        size_t len = strlen(g_state.nmea);
        size_t cut = len;

        if (len > 33) {
            cut = 33;
            while (cut > 12 && g_state.nmea[cut] != ',')
                cut--;
            if (cut <= 12)
                cut = 33;
        }
        if (cut >= sizeof first)
            cut = sizeof first - 1;
        memcpy(first, g_state.nmea, cut);
        first[cut] = '\0';
        snprintf(second, sizeof second, "%s", g_state.nmea + cut);

        draw_text(first, 12.0f, 208.0f, 2, text);
        if (second[0] != '\0')
            draw_text(second, 12.0f, 222.0f, 2, text);
    } else {
        draw_text("NO DATA FROM THE RECEIVER", 12.0f, 212.0f, 2, dim);
    }
}

static void draw_message_screen(void)
{
    int hscale = scale_to_fit(g_text.headline, 4, SCREEN_W - 32);

    draw_text_centered(g_text.headline, 58.0f, hscale,
                       g_state.status == GPS_STATUS_BOOT ? COL_AMBER
                                                        : COL_RED);
    draw_text_centered(g_text.hint, 108.0f,
                       scale_to_fit(g_text.hint, 2, SCREEN_W - 32), COL_TEXT);

    if (g_text.detail[0] != '\0')
        draw_text_centered(g_text.detail, 140.0f,
                           scale_to_fit(g_text.detail, 2, SCREEN_W - 32),
                           COL_DIM);

    draw_text_centered("LOG: PSP/SAVEDATA/PSPGPS/GPS.LOG", 214.0f, 1,
                       COL_DIM);
}

static void render_init(void)
{
    void *draw_buf = (void *)0;
    void *disp_buf = (void *)(uintptr_t)FB_SIZE;

    sceGuInit();
    sceGuStart(GU_DIRECT, display_list);
    sceGuDrawBuffer(GU_PSM_8888, draw_buf, BUF_W);
    sceGuDispBuffer(SCREEN_W, SCREEN_H, disp_buf, BUF_W);
    sceGuOffset(2048 - SCREEN_W / 2, 2048 - SCREEN_H / 2);
    sceGuViewport(2048, 2048, SCREEN_W, SCREEN_H);
    sceGuScissor(0, 0, SCREEN_W, SCREEN_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_TEXTURE_2D);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
}

static void rebuild_text(void)
{
    if (g_state.fix.valid) {
        gps_format_dms(g_state.fix.latitude, 1, g_text.lat_dms,
                       sizeof g_text.lat_dms);
        gps_format_dms(g_state.fix.longitude, 0, g_text.lon_dms,
                       sizeof g_text.lon_dms);
        gps_format_decimal(g_state.fix.latitude, 6, g_text.lat_dec,
                           sizeof g_text.lat_dec);
        gps_format_decimal(g_state.fix.longitude, 6, g_text.lon_dec,
                           sizeof g_text.lon_dec);
    } else {
        snprintf(g_text.lat_dms, sizeof g_text.lat_dms, "-- -- --.- -");
        snprintf(g_text.lon_dms, sizeof g_text.lon_dms, "--- -- --.- -");
        snprintf(g_text.lat_dec, sizeof g_text.lat_dec, "---.------");
        snprintf(g_text.lon_dec, sizeof g_text.lon_dec, "----.------");
    }

    if (g_state.fix.valid)
        snprintf(g_text.sats, sizeof g_text.sats, "SAT %02d/%02d",
                 g_state.fix.sats_used, g_state.fix.sats_view);
    else
        snprintf(g_text.sats, sizeof g_text.sats, "%s", "SAT --/--");

    if (g_state.fix.valid) {
        char alt[16];
        char spd[16];
        gps_format_decimal(g_state.fix.altitude_m, 0, alt, sizeof alt);
        gps_format_decimal(g_state.fix.speed_kmh, 1, spd, sizeof spd);
        snprintf(g_text.alt, sizeof g_text.alt, "ALT %s M", alt);
        snprintf(g_text.speed, sizeof g_text.speed, "SPD %s KM/H", spd);
    } else {
        snprintf(g_text.alt, sizeof g_text.alt, "ALT --- M");
        snprintf(g_text.speed, sizeof g_text.speed, "SPD ---.- KM/H");
    }

    {
        char hdop[16];
        char hh[4];
        char mm[4];
        char ss[4];
        int hour = (g_state.fix.hour > 0 && g_state.fix.hour < 24)
                       ? g_state.fix.hour
                       : 0;
        int minute = (g_state.fix.minute > 0 && g_state.fix.minute < 60)
                         ? g_state.fix.minute
                         : 0;
        int second = (g_state.fix.second > 0 && g_state.fix.second < 60)
                         ? g_state.fix.second
                         : 0;

        hh[0] = (char)('0' + (hour / 10) % 10);
        hh[1] = (char)('0' + hour % 10);
        hh[2] = '\0';
        mm[0] = (char)('0' + (minute / 10) % 10);
        mm[1] = (char)('0' + minute % 10);
        mm[2] = '\0';
        ss[0] = (char)('0' + (second / 10) % 10);
        ss[1] = (char)('0' + second % 10);
        ss[2] = '\0';

        gps_format_decimal(g_state.fix.hdop, 1, hdop, sizeof hdop);
        if (g_state.fix.valid)
            snprintf(g_text.hdop, sizeof g_text.hdop,
                     "HDOP %.8s  QUAL %d  MODE %d  UTC %.2s:%.2s:%.2s", hdop,
                     g_state.fix.quality, g_state.fix.mode, hh, mm, ss);
        else
            snprintf(g_text.hdop, sizeof g_text.hdop, "%s",
                     gps_status_hint(GPS_STATUS_NO_FIX));
    }

    if (g_state.status == GPS_STATUS_ERROR) {
        gps_load_error kind = gps_classify_load_error(g_state.error_code);
        gps_step step = g_state.failed_step;

        snprintf(g_text.headline, sizeof g_text.headline, "%s",
                 gps_load_headline(step, kind));
        snprintf(g_text.hint, sizeof g_text.hint, "%s",
                 gps_load_hint(step, kind));
        snprintf(g_text.detail, sizeof g_text.detail, "STEP %s  RC %08X",
                 gps_step_name(step), (unsigned)g_state.error_code);
    } else if (g_state.status == GPS_STATUS_NO_GPS) {
        gps_step step = g_state.failed_step;

        if (step == GPS_STEP_OPEN || step == GPS_STEP_GET_STATE ||
            step == GPS_STEP_GET_DATA) {
            gps_load_error kind = gps_classify_load_error(g_state.error_code);

            snprintf(g_text.headline, sizeof g_text.headline, "%s",
                     gps_load_headline(step, kind));
            snprintf(g_text.hint, sizeof g_text.hint, "%s",
                     gps_load_hint(step, kind));
            snprintf(g_text.detail, sizeof g_text.detail, "STEP %s  RC %08X",
                     gps_step_name(step), (unsigned)g_state.error_code);
        } else {
            const char *state_text =
                gps_receiver_state_text(g_state.error_code);

            snprintf(g_text.headline, sizeof g_text.headline, "%s",
                     gps_status_headline(GPS_STATUS_NO_GPS));
            snprintf(g_text.hint, sizeof g_text.hint, "%s",
                     gps_status_hint(GPS_STATUS_NO_GPS));
            if (state_text != NULL)
                snprintf(g_text.detail, sizeof g_text.detail, "%s",
                         state_text);
            else
                snprintf(g_text.detail, sizeof g_text.detail,
                         "RECEIVER STATE %u", (unsigned)g_state.error_code);
        }
    } else {
        snprintf(g_text.headline, sizeof g_text.headline, "%s",
                 gps_status_headline(g_state.status));
        snprintf(g_text.hint, sizeof g_text.hint, "%s",
                 gps_status_hint(g_state.status));
        g_text.detail[0] = '\0';
    }

    g_state.log_lines = g_log_lines;
    g_state.log_ok = g_log_fd >= 0 && !g_log_failed;
}

static void render(void)
{
    vert_count = 0;

    sceGuStart(GU_DIRECT, display_list);
    sceGuClearColor(COL_BG);
    sceGuClear(GU_COLOR_BUFFER_BIT);

    draw_header();

    if (g_state.status == GPS_STATUS_FIX || g_state.status == GPS_STATUS_NO_FIX)
        draw_fix_screen();
    else
        draw_message_screen();

    draw_footer();

    if (vert_count > 0) {
        /* The GE reads RAM directly, so submit a copy in the uncached GU
           buffer instead of the cached static array. */
        size_t bytes = (size_t)vert_count * sizeof(Vtx);
        Vtx *gu_verts = (Vtx *)sceGuGetMemory((int)bytes);

        if (gu_verts != NULL) {
            memcpy(gu_verts, verts, bytes);
            sceGuDrawArray(GU_SPRITES,
                           GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                           vert_count, 0, gu_verts);
        }
    }

    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuSwapBuffers();
}

/* ------------------------------------------------------------------ main */

static int exit_callback(int arg1, int arg2, void *common)
{
    (void)arg1;
    (void)arg2;
    (void)common;
    g_running = 0;
    return 0;
}

static int callback_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;

    int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, NULL);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}

static void setup_callbacks(void)
{
    int thid = sceKernelCreateThread("update_thread", callback_thread, 0x11,
                                     0xFA0, 0, NULL);
    if (thid >= 0)
        sceKernelStartThread(thid, 0, NULL);
}

static void derive_app_dir(int argc, char *argv[])
{
    const char *path;
    const char *slash;
    size_t len;

    if (argc < 1 || argv == NULL || argv[0] == NULL || argv[0][0] == '\0')
        return;
    path = argv[0];
    slash = strrchr(path, '/');
    if (slash == NULL)
        return;

    len = (size_t)(slash - path);
    if (len < 4 || len + 1 > sizeof g_app_dir)
        return;
    memcpy(g_app_dir, path, len);
    g_app_dir[len] = '\0';
}

int main(int argc, char *argv[])
{
    unsigned long last_poll = 0;
    unsigned long last_tick = 0;

    derive_app_dir(argc, argv);
    setup_callbacks();
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);

    render_init();
    log_open();
    log_printf("--- psp gps 1.0 ---");
    log_printf("boot: argv0=%s", (argc > 0 && argv[0]) ? argv[0] : "(none)");
    log_printf("boot: app dir=%s", g_app_dir);

    /* Draw the boot screen before the first blocking call, so a slow module
       load can never leave a black display. */
    g_state.status = GPS_STATUS_BOOT;
    rebuild_text();
    render();

    bring_up();
    rebuild_text();
    render();

    for (;;) {
        SceCtrlData pad;
        unsigned long now_ms;

        if (!g_running)
            break;

        sceCtrlPeekBufferPositive(&pad, 1);
        if (pad.Buttons & PSP_CTRL_START) {
            log_printf("exit: START pressed");
            break;
        }

        now_ms = (unsigned long)(sceKernelGetSystemTimeLow() / 1000u);

        /* Waiting for a cold fix produces no input for minutes; keep the
           display and the system awake while this screen is up. */
        if (last_tick == 0 || now_ms - last_tick >= 1000u) {
            scePowerTick(PSP_POWER_TICK_ALL);
            last_tick = now_ms;
        }

        if (now_ms - last_poll >= 200u || last_poll == 0) {
            poll_gps();
            log_state_if_due(now_ms);
            rebuild_text();
            last_poll = now_ms;
        }

        render();
    }

    log_printf("exit: shutting the stack down");
    stack_shutdown();
    log_printf("exit: done");
    log_close();
    sceKernelExitGame();
    return 0;
}
