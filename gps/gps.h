/*
 * gps.h - portable logic for the PSP-290 GPS screen.
 *
 * Everything here is plain C99 with no PSP headers, so tests/test_gps.c can
 * build and run it on the host. main.c does the PSP side: module loading, the
 * sceUsbGps calls, drawing and the log file.
 */

#ifndef PSPGPS_GPS_H
#define PSPGPS_GPS_H

#include <stddef.h>
#include <stdint.h>

#define GPS_NMEA_MAX 96
#define GPS_LOG_LINE_MAX 192

/* What the header chip and the big message say. */
typedef enum {
    GPS_STATUS_BOOT = 0, /* bring-up in progress */
    GPS_STATUS_FIX,      /* receiver has a usable position */
    GPS_STATUS_NO_FIX,   /* receiver running, no position yet */
    GPS_STATUS_NO_GPS,   /* receiver absent or not answering */
    GPS_STATUS_ERROR     /* a module or driver step refused to load/start */
} gps_status;

/* Bring-up steps, in the order main.c tries them. */
typedef enum {
    GPS_STEP_NONE = 0,
    GPS_STEP_UTIL_ACC,   /* sceUtilityLoadUsbModule(PSP_USB_MODULE_ACC) */
    GPS_STEP_UTIL_GPS,   /* sceUtilityLoadUsbModule(PSP_USB_MODULE_GPS) */
    GPS_STEP_FLASH_ACC,  /* flash0:/kd/usbacc.prx */
    GPS_STEP_FLASH_GPS,  /* flash0:/kd/usbgps.prx */
    GPS_STEP_APP_ACC,    /* <app dir>/usbacc.prx */
    GPS_STEP_APP_GPS,    /* <app dir>/usbgps.prx */
    GPS_STEP_START_BUS,
    GPS_STEP_START_ACC,
    GPS_STEP_START_GPS,
    GPS_STEP_OPEN,
    GPS_STEP_GET_STATE,
    GPS_STEP_GET_DATA
} gps_step;

typedef struct {
    int valid;           /* 1 when the receiver reports a usable position */
    int quality;         /* 0 none, 1 GPS, 2 DGPS */
    int mode;            /* 0 none, 1 2D, 2 3D */
    double latitude;     /* degrees, south negative */
    double longitude;    /* degrees, west negative */
    double altitude_m;
    double speed_kmh;
    double course_deg;
    double hdop;
    int sats_used;
    int sats_view;
    int year, month, day;       /* UTC, from the receiver */
    int hour, minute, second;   /* UTC, from the receiver */
} gps_fix;

typedef struct {
    gps_status status;
    gps_step failed_step;
    uint32_t error_code;
    gps_fix fix;
    char nmea[GPS_NMEA_MAX]; /* rebuilt GGA, empty when the receiver is gone */
    unsigned log_lines;
    int log_ok;
} gps_state;

/* "40 25 12.3 N": degrees, minutes and tenths of a second. */
void gps_format_dms(double degrees, int is_lat, char *out, size_t size);

/* "-3.703778": fixed decimal places, no trailing zero trimming. */
void gps_format_decimal(double value, int decimals, char *out, size_t size);

/* NMEA checksum of the bytes between '$' and '*'. */
unsigned gps_nmea_checksum(const char *sentence);

/*
 * Rebuilds a $GPGGA sentence from the position the firmware parsed. The raw
 * NMEA bytes live inside usbgps.prx and are not exposed to user code, so this
 * line is a reconstruction, not a capture; see gps/README.md.
 * Returns the length written, or 0 when size is too small.
 */
int gps_build_gga(const gps_fix *fix, char *out, size_t size);

/* 1 when mode, quality and the coordinate ranges agree, else 0. */
int gps_fix_is_valid(const gps_fix *fix);

/* Short label for the status chip: "FIX", "NO FIX", "NO GPS", "ERROR". */
const char *gps_status_label(gps_status status);

/* Big message and its second line. Never NULL. */
const char *gps_status_headline(gps_status status);
const char *gps_status_hint(gps_status status);

/* "NO RECEIVER", "NOT A PSP ACCESSORY", "RECEIVER STARTING"; NULL for any
   other PspUsbGpsState value. */
const char *gps_receiver_state_text(uint32_t state);

/* Human name of a bring-up step: "USBACC LOAD", "GPS OPEN", ... */
const char *gps_step_name(gps_step step);

/* Which module load failed, for the on-screen message. */
typedef enum {
    GPS_LOAD_OK = 0,
    GPS_LOAD_MISSING,  /* file not found in the tried locations */
    GPS_LOAD_REFUSED,  /* file exists but the loader rejected it */
    GPS_LOAD_OTHER
} gps_load_error;

gps_load_error gps_classify_load_error(uint32_t code);

/* Headline for a failed step, e.g. "NO USBACC.PRX". */
const char *gps_load_headline(gps_step step, gps_load_error kind);
const char *gps_load_hint(gps_step step, gps_load_error kind);

/* One line for the log file, prefixed with the uptime in ms. */
void gps_format_log_line(char *out, size_t size, unsigned long uptime_ms,
                         const gps_state *state);

/* The log rotates once it holds at least this many bytes. */
#define GPS_LOG_CAP (32u * 1024u)
int gps_log_should_rotate(unsigned long size, unsigned long cap);

#endif /* PSPGPS_GPS_H */
