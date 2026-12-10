/*
 * gps.c - portable logic for the PSP-290 GPS screen: number formatting, the
 * reconstructed NMEA sentence, the status messages and the log line.
 *
 * No PSP headers here on purpose. Everything is deterministic and covered by
 * tests/test_gps.c, which runs on the host with a plain C99 compiler.
 */

#include "gps.h"

#include <stdio.h>
#include <string.h>

#define GPS_MAX_DECIMALS 6

static const unsigned long g_pow10[GPS_MAX_DECIMALS + 1] = {
    1ul, 10ul, 100ul, 1000ul, 10000ul, 100000ul, 1000000ul
};

static void copy_string(char *out, size_t size, const char *text)
{
    if (size == 0)
        return;
    if (text == NULL)
        text = "";
    while (*text && size > 1) {
        *out++ = *text++;
        size--;
    }
    *out = '\0';
}

/* Unsigned decimal with at least `digits` digits. */
static void format_unsigned(char *out, size_t size, unsigned long value,
                            int digits)
{
    char tmp[24];
    int n = 0;

    do {
        if (n < (int)sizeof tmp - 1)
            tmp[n++] = (char)('0' + (value % 10ul));
        value /= 10ul;
    } while (value > 0);

    while (n < digits && n < (int)sizeof tmp - 1)
        tmp[n++] = '0';

    if ((size_t)n + 1 > size)
        n = (size > 1) ? (int)size - 1 : 0;

    for (int i = 0; i < n; i++)
        out[i] = tmp[n - 1 - i];
    out[n] = '\0';
}

void gps_format_decimal(double value, int decimals, char *out, size_t size)
{
    unsigned long scale;
    unsigned long long scaled;
    unsigned long long whole;
    unsigned long long frac;
    int negative;
    char digits[32];
    size_t pos = 0;

    if (size == 0)
        return;
    if (decimals < 0)
        decimals = 0;
    if (decimals > GPS_MAX_DECIMALS)
        decimals = GPS_MAX_DECIMALS;

    if (value != value) { /* NaN */
        copy_string(out, size, "NAN");
        return;
    }

    scale = g_pow10[decimals];
    {
        double a = value < 0.0 ? -value : value;

        /* Keep the double -> unsigned conversion inside its defined range;
           only garbage from a broken driver can reach this. */
        if (!(a < 1.0e12))
            a = 0.0;
        scaled = (unsigned long long)(a * (double)scale + 0.5);
    }
    negative = value < 0.0 && scaled != 0;
    whole = scaled / scale;
    frac = scaled % scale;

    if (negative && pos + 1 < size)
        digits[pos++] = '-';

    {
        char tmp[24];
        int n = 0;
        do {
            if (n < (int)sizeof tmp - 1)
                tmp[n++] = (char)('0' + (int)(whole % 10));
            whole /= 10;
        } while (whole > 0);
        while (n > 0 && pos + 1 < size)
            digits[pos++] = tmp[--n];
    }

    if (decimals > 0 && pos + 1 < size) {
        digits[pos++] = '.';
        for (int i = decimals - 1; i >= 0 && pos + 1 < size; i--) {
            unsigned long long div = g_pow10[i];
            digits[pos++] = (char)('0' + (int)((frac / div) % 10));
        }
    }

    if (pos >= size)
        pos = size - 1;
    memcpy(out, digits, pos);
    out[pos] = '\0';
}

void gps_format_dms(double degrees, int is_lat, char *out, size_t size)
{
    char hemi;
    double a;
    unsigned long deg;
    unsigned long min;
    unsigned long sec_tenths;
    char deg_s[12];
    char min_s[8];
    char sec_s[8];
    char ten_s[4];

    if (size == 0)
        return;
    if (degrees != degrees) { /* NaN */
        copy_string(out, size, "--- -- --.- -");
        return;
    }

    hemi = is_lat ? (degrees < 0.0 ? 'S' : 'N') : (degrees < 0.0 ? 'W' : 'E');
    a = degrees < 0.0 ? -degrees : degrees;

    deg = (unsigned long)a;
    {
        double minutes = (a - (double)deg) * 60.0;
        min = (unsigned long)minutes;
        sec_tenths = (unsigned long)((minutes - (double)min) * 600.0 + 0.5);
    }

    if (sec_tenths >= 600) {
        sec_tenths = 0;
        min++;
    }
    if (min >= 60) {
        min = 0;
        deg++;
    }

    format_unsigned(deg_s, sizeof deg_s, deg, 1);
    format_unsigned(min_s, sizeof min_s, min, 2);
    format_unsigned(sec_s, sizeof sec_s, sec_tenths / 10, 2);
    format_unsigned(ten_s, sizeof ten_s, sec_tenths % 10, 1);

    snprintf(out, size, "%s %s %s.%s %c", deg_s, min_s, sec_s, ten_s, hemi);
}

unsigned gps_nmea_checksum(const char *sentence)
{
    unsigned sum = 0;

    if (sentence == NULL)
        return 0;
    for (const char *p = sentence; *p && *p != '*'; p++)
        sum ^= (unsigned char)*p;
    return sum & 0xffu;
}

/* Receiver UTC as hhmmss, clamped to a real clock time. */
static void format_utc(const gps_fix *fix, char out[7])
{
    int hour = (fix->hour > 0 && fix->hour < 24) ? fix->hour : 0;
    int minute = (fix->minute > 0 && fix->minute < 60) ? fix->minute : 0;
    int second = (fix->second > 0 && fix->second < 60) ? fix->second : 0;

    out[0] = (char)('0' + (hour / 10) % 10);
    out[1] = (char)('0' + hour % 10);
    out[2] = (char)('0' + (minute / 10) % 10);
    out[3] = (char)('0' + minute % 10);
    out[4] = (char)('0' + (second / 10) % 10);
    out[5] = (char)('0' + second % 10);
    out[6] = '\0';
}

/* ddmm.mmm for NMEA, with the degree field padded to deg_digits. */
static void format_nmea_coord(double degrees, int deg_digits, char *out,
                              size_t size)
{
    double a = degrees < 0.0 ? -degrees : degrees;
    unsigned long deg = (unsigned long)a;
    double minutes = (a - (double)deg) * 60.0;
    unsigned long thousandths = (unsigned long)(minutes * 1000.0 + 0.5);
    char deg_s[16];
    char min_s[8];
    char frac_s[8];
    size_t n = 0;

    if (thousandths >= 60000ul) {
        thousandths -= 60000ul;
        deg++;
    }

    format_unsigned(deg_s, sizeof deg_s, deg, deg_digits);
    format_unsigned(min_s, sizeof min_s, thousandths / 1000ul, 2);
    format_unsigned(frac_s, sizeof frac_s, thousandths % 1000ul, 3);

    if (size < 8) {
        if (size > 0)
            out[0] = '\0';
        return;
    }
    while (deg_s[n] != '\0' && n < size - 7) {
        out[n] = deg_s[n];
        n++;
    }
    out[n++] = min_s[0];
    out[n++] = min_s[1];
    out[n++] = '.';
    out[n++] = frac_s[0];
    out[n++] = frac_s[1];
    out[n++] = frac_s[2];
    out[n] = '\0';
}

int gps_build_gga(const gps_fix *fix, char *out, size_t size)
{
    char body[GPS_NMEA_MAX];
    char lat[16];
    char lon[16];
    char hdop[16];
    char alt[16];
    char time_s[12];
    char sats_s[8];
    const char *hemi_lat = "";
    const char *hemi_lon = "";
    unsigned checksum;
    int n;

    if (size == 0)
        return 0;
    out[0] = '\0';
    if (fix == NULL)
        return 0;

    lat[0] = '\0';
    lon[0] = '\0';
    hdop[0] = '\0';
    alt[0] = '\0';
    format_unsigned(sats_s, sizeof sats_s, (unsigned long)fix->sats_used, 2);
    format_utc(fix, time_s);

    if (fix->valid) {
        format_nmea_coord(fix->latitude, 2, lat, sizeof lat);
        format_nmea_coord(fix->longitude, 3, lon, sizeof lon);
        hemi_lat = fix->latitude < 0.0 ? "S" : "N";
        hemi_lon = fix->longitude < 0.0 ? "W" : "E";
        gps_format_decimal(fix->hdop, 1, hdop, sizeof hdop);
        gps_format_decimal(fix->altitude_m, 1, alt, sizeof alt);
    }

    n = snprintf(body, sizeof body, "GPGGA,%s,%s,%s,%s,%s,%d,%s,%s,%s,M,,M,,",
                 time_s, lat, hemi_lat, lon, hemi_lon,
                 fix->valid ? fix->quality : 0, sats_s, hdop, alt);
    if (n <= 0 || (size_t)n >= sizeof body)
        return 0;

    checksum = gps_nmea_checksum(body);
    n = snprintf(out, size, "$%s*%02X", body, checksum);
    if (n <= 0 || (size_t)n >= size) {
        out[0] = '\0';
        return 0;
    }
    return n;
}

int gps_fix_is_valid(const gps_fix *fix)
{
    if (fix == NULL)
        return 0;
    if (fix->mode == 0 || fix->quality == 0)
        return 0;
    if (fix->latitude != fix->latitude || fix->longitude != fix->longitude)
        return 0; /* NaN */
    if (fix->latitude < -90.0 || fix->latitude > 90.0)
        return 0;
    if (fix->longitude < -180.0 || fix->longitude > 180.0)
        return 0;
    return 1;
}

const char *gps_status_label(gps_status status)
{
    switch (status) {
    case GPS_STATUS_FIX: return "FIX";
    case GPS_STATUS_NO_FIX: return "NO FIX";
    case GPS_STATUS_NO_GPS: return "NO GPS";
    case GPS_STATUS_ERROR: return "ERROR";
    case GPS_STATUS_BOOT:
    default: return "BOOT";
    }
}

const char *gps_status_headline(gps_status status)
{
    switch (status) {
    case GPS_STATUS_FIX: return "FIX";
    case GPS_STATUS_NO_FIX: return "NO FIX YET";
    case GPS_STATUS_NO_GPS: return "NO GPS RECEIVER";
    case GPS_STATUS_ERROR: return "GPS ERROR";
    case GPS_STATUS_BOOT:
    default: return "STARTING GPS";
    }
}

const char *gps_status_hint(gps_status status)
{
    switch (status) {
    case GPS_STATUS_FIX: return "POSITION IS LIVE";
    case GPS_STATUS_NO_FIX: return "SEARCHING FOR SATELLITES";
    case GPS_STATUS_NO_GPS: return "CONNECT PSP-290 TO MINI-USB";
    case GPS_STATUS_ERROR: return "SEE THE STEP BELOW";
    case GPS_STATUS_BOOT:
    default: return "LOADING THE USB STACK";
    }
}

const char *gps_step_name(gps_step step)
{
    switch (step) {
    case GPS_STEP_UTIL_ACC: return "USBACC LOAD";
    case GPS_STEP_UTIL_GPS: return "USBGPS LOAD";
    case GPS_STEP_FLASH_ACC: return "USBACC FLASH0";
    case GPS_STEP_FLASH_GPS: return "USBGPS FLASH0";
    case GPS_STEP_APP_ACC: return "USBACC MS0";
    case GPS_STEP_APP_GPS: return "USBGPS MS0";
    case GPS_STEP_START_BUS: return "USB BUS START";
    case GPS_STEP_START_ACC: return "USBACC START";
    case GPS_STEP_START_GPS: return "USBGPS START";
    case GPS_STEP_OPEN: return "GPS OPEN";
    case GPS_STEP_GET_STATE: return "GPS STATE";
    case GPS_STEP_GET_DATA: return "GPS DATA";
    case GPS_STEP_NONE:
    default: return "NONE";
    }
}

gps_load_error gps_classify_load_error(uint32_t code)
{
    switch (code) {
    case 0x80010002u: /* ENOENT */
    case 0x80010005u: /* EIO: no such device entry */
        return GPS_LOAD_MISSING;
    case 0x80020148u: /* unsupported PRX type */
    case 0x8002013Cu: /* library not found, usually a kernel-only import */
    case 0x8002013Au: /* cannot start the module */
        return GPS_LOAD_REFUSED;
    default:
        return GPS_LOAD_OTHER;
    }
}

static int step_is_acc(gps_step step)
{
    return step == GPS_STEP_UTIL_ACC || step == GPS_STEP_FLASH_ACC ||
           step == GPS_STEP_APP_ACC || step == GPS_STEP_START_ACC;
}

const char *gps_load_headline(gps_step step, gps_load_error kind)
{
    if (step == GPS_STEP_START_ACC)
        return "USBACC START FAILED";
    if (step == GPS_STEP_START_GPS)
        return "USBGPS START FAILED";

    if (step_is_acc(step)) {
        switch (kind) {
        case GPS_LOAD_MISSING: return "NO USBACC.PRX";
        case GPS_LOAD_REFUSED: return "USBACC.PRX REFUSED";
        case GPS_LOAD_OTHER: return "USBACC LOAD FAILED";
        case GPS_LOAD_OK:
        default: return "USBACC READY";
        }
    }
    if (step == GPS_STEP_UTIL_GPS || step == GPS_STEP_FLASH_GPS ||
        step == GPS_STEP_APP_GPS || step == GPS_STEP_START_GPS) {
        switch (kind) {
        case GPS_LOAD_MISSING: return "NO USBGPS.PRX";
        case GPS_LOAD_REFUSED: return "USBGPS.PRX REFUSED";
        case GPS_LOAD_OTHER: return "USBGPS LOAD FAILED";
        case GPS_LOAD_OK:
        default: return "USBGPS READY";
        }
    }

    switch (step) {
    case GPS_STEP_START_BUS: return "USB BUS START FAILED";
    case GPS_STEP_OPEN: return "NO GPS RECEIVER";
    case GPS_STEP_GET_STATE: return "GPS DRIVER SILENT";
    case GPS_STEP_GET_DATA: return "GPS DATA ERROR";
    default: return "GPS ERROR";
    }
}

const char *gps_load_hint(gps_step step, gps_load_error kind)
{
    if (kind == GPS_LOAD_MISSING) {
        if (step_is_acc(step))
            return "FLASH0:/KD/USBACC.PRX NOT FOUND";
        return "FLASH0:/KD/USBGPS.PRX NOT FOUND";
    }
    if (kind == GPS_LOAD_REFUSED) {
        if (step_is_acc(step))
            return "PRX REJECTED BY THIS FIRMWARE";
        return "PRX REJECTED BY THIS FIRMWARE";
    }

    switch (step) {
    case GPS_STEP_OPEN: return "CONNECT PSP-290 TO MINI-USB";
    case GPS_STEP_GET_STATE:
    case GPS_STEP_GET_DATA: return "RECEIVER OR DRIVER GONE";
    default: return "CHECK CUSTOM FIRMWARE (ARK-4)";
    }
}

const char *gps_receiver_state_text(uint32_t state)
{
    switch (state) {
    case 0: return "NO RECEIVER";
    case 1: return "NOT A PSP ACCESSORY";
    case 2: return "RECEIVER STARTING";
    default: return NULL;
    }
}

void gps_format_log_line(char *out, size_t size, unsigned long uptime_ms,
                         const gps_state *state)
{
    char lat[16];
    char lon[16];
    char alt[16];
    char speed[16];
    char hdop[16];
    char utc[8];

    if (size == 0)
        return;
    out[0] = '\0';
    if (state == NULL)
        return;

    gps_format_decimal(state->fix.latitude, 6, lat, sizeof lat);
    gps_format_decimal(state->fix.longitude, 6, lon, sizeof lon);
    gps_format_decimal(state->fix.altitude_m, 1, alt, sizeof alt);
    gps_format_decimal(state->fix.speed_kmh, 1, speed, sizeof speed);
    gps_format_decimal(state->fix.hdop, 1, hdop, sizeof hdop);
    format_utc(&state->fix, utc);

    snprintf(out, size,
             "t=%lums state=%s step=%s rc=%08X lat=%s lon=%s sats=%d/%d "
             "alt=%s spd=%s q=%d m=%d hdop=%s utc=%s",
             uptime_ms, gps_status_label(state->status),
             gps_step_name(state->failed_step), (unsigned)state->error_code,
             lat, lon, state->fix.sats_used, state->fix.sats_view, alt, speed,
             state->fix.quality, state->fix.mode, hdop, utc);
}

int gps_log_should_rotate(unsigned long size, unsigned long cap)
{
    if (cap == 0)
        return 0;
    return size >= cap;
}
