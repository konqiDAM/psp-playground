/*
 * Host tests for the portable GPS screen logic.
 *
 * These run on the build machine with a normal C compiler; no PSP SDK needed.
 */

#include <stdio.h>
#include <string.h>

#include "gps.h"

static int failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define CHECK_STR(actual, expected)                                            \
    do {                                                                       \
        const char *a_ = (actual);                                             \
        const char *e_ = (expected);                                           \
        if (strcmp(a_, e_) != 0) {                                             \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__,        \
                    __LINE__, a_, e_);                                         \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static gps_fix make_fix(void)
{
    gps_fix f;

    memset(&f, 0, sizeof f);
    f.valid = 1;
    f.quality = 1;
    f.mode = 2;
    f.latitude = 40.420083;
    f.longitude = -3.703778;
    f.altitude_m = 654.0;
    f.speed_kmh = 12.4;
    f.course_deg = 91.0;
    f.hdop = 1.2;
    f.sats_used = 8;
    f.sats_view = 12;
    f.year = 2026;
    f.month = 12;
    f.day = 10;
    f.hour = 15;
    f.minute = 0;
    f.second = 0;
    return f;
}

static void test_decimal(void)
{
    char buf[32];

    gps_format_decimal(40.420083, 6, buf, sizeof buf);
    CHECK_STR(buf, "40.420083");

    gps_format_decimal(-3.703778, 6, buf, sizeof buf);
    CHECK_STR(buf, "-3.703778");

    gps_format_decimal(0.0, 6, buf, sizeof buf);
    CHECK_STR(buf, "0.000000");

    gps_format_decimal(-0.0, 6, buf, sizeof buf);
    CHECK_STR(buf, "0.000000");

    gps_format_decimal(654.0, 0, buf, sizeof buf);
    CHECK_STR(buf, "654");

    gps_format_decimal(12.4, 1, buf, sizeof buf);
    CHECK_STR(buf, "12.4");

    gps_format_decimal(12.34, 1, buf, sizeof buf);
    CHECK_STR(buf, "12.3");

    gps_format_decimal(1.25, 1, buf, sizeof buf);
    CHECK_STR(buf, "1.3");

    gps_format_decimal(0.05, 1, buf, sizeof buf);
    CHECK_STR(buf, "0.1");

    gps_format_decimal(-0.0000001, 6, buf, sizeof buf);
    CHECK_STR(buf, "0.000000");

    gps_format_decimal(1234567.5, 0, buf, sizeof buf);
    CHECK_STR(buf, "1234568");
}

static void test_dms(void)
{
    char buf[32];

    gps_format_dms(40.420083, 1, buf, sizeof buf);
    CHECK_STR(buf, "40 25 12.3 N");

    gps_format_dms(-3.703778, 0, buf, sizeof buf);
    CHECK_STR(buf, "3 42 13.6 W");

    gps_format_dms(0.0, 1, buf, sizeof buf);
    CHECK_STR(buf, "0 00 00.0 N");

    gps_format_dms(90.0, 1, buf, sizeof buf);
    CHECK_STR(buf, "90 00 00.0 N");

    gps_format_dms(-180.0, 0, buf, sizeof buf);
    CHECK_STR(buf, "180 00 00.0 W");

    /* 59.96 seconds must carry into the minutes, not print 60.0. */
    gps_format_dms(12.999999, 1, buf, sizeof buf);
    CHECK_STR(buf, "13 00 00.0 N");

    gps_format_dms(0.0166667, 1, buf, sizeof buf); /* 1 minute */
    CHECK_STR(buf, "0 01 00.0 N");
}

static void test_gga(void)
{
    gps_fix f = make_fix();
    char buf[GPS_NMEA_MAX];
    const char *sentence;
    unsigned checksum;

    CHECK(gps_build_gga(&f, buf, sizeof buf) > 0);
    CHECK_STR(buf,
              "$GPGGA,150000,4025.205,N,00342.227,W,1,08,1.2,654.0,M,,M,,"
              "*40");

    /* The checksum field must match the bytes between '$' and '*'. */
    sentence = buf + 1;
    checksum = 0;
    for (const char *p = sentence; *p && *p != '*'; p++)
        checksum ^= (unsigned char)*p;
    CHECK(checksum == gps_nmea_checksum(sentence));
    CHECK(strstr(buf, "*40") != NULL);

    /* A receiver that is running without a fix reports empty coordinates. */
    memset(&f, 0, sizeof f);
    f.sats_view = 5;
    CHECK(gps_build_gga(&f, buf, sizeof buf) > 0);
    CHECK_STR(buf, "$GPGGA,000000,,,,,0,00,,,M,,M,,*66");

    /* A small buffer fails instead of truncating a sentence. */
    CHECK(gps_build_gga(&f, buf, 8) == 0);
    CHECK(buf[0] == '\0');
}

static void test_validity(void)
{
    gps_fix f = make_fix();

    CHECK(gps_fix_is_valid(&f) == 1);

    f.quality = 0;
    CHECK(gps_fix_is_valid(&f) == 0);

    f = make_fix();
    f.mode = 0;
    CHECK(gps_fix_is_valid(&f) == 0);

    f = make_fix();
    f.latitude = 91.0;
    CHECK(gps_fix_is_valid(&f) == 0);

    f = make_fix();
    f.longitude = -181.0;
    CHECK(gps_fix_is_valid(&f) == 0);

    /* Null Island with a real fix flag is a valid position. */
    f = make_fix();
    f.latitude = 0.0;
    f.longitude = 0.0;
    CHECK(gps_fix_is_valid(&f) == 1);

    CHECK(gps_fix_is_valid(NULL) == 0);
}

static void test_messages(void)
{
    CHECK(strcmp(gps_status_label(GPS_STATUS_FIX), "FIX") == 0);
    CHECK(strcmp(gps_status_label(GPS_STATUS_NO_FIX), "NO FIX") == 0);
    CHECK(strcmp(gps_status_label(GPS_STATUS_NO_GPS), "NO GPS") == 0);
    CHECK(strcmp(gps_status_label(GPS_STATUS_ERROR), "ERROR") == 0);

    for (int s = GPS_STATUS_BOOT; s <= GPS_STATUS_ERROR; s++) {
        CHECK(gps_status_label((gps_status)s) != NULL);
        CHECK(gps_status_headline((gps_status)s) != NULL);
        CHECK(gps_status_hint((gps_status)s) != NULL);
    }

    CHECK(strcmp(gps_status_headline(GPS_STATUS_NO_GPS),
                 "NO GPS RECEIVER") == 0);
    CHECK(strstr(gps_status_hint(GPS_STATUS_NO_GPS), "PSP-290") != NULL);

    CHECK(gps_classify_load_error(0x80010002u) == GPS_LOAD_MISSING);
    CHECK(gps_classify_load_error(0x80020148u) == GPS_LOAD_REFUSED);
    CHECK(gps_classify_load_error(0x8002013Cu) == GPS_LOAD_REFUSED);
    CHECK(gps_classify_load_error(0x80020130u) == GPS_LOAD_OTHER);

    CHECK_STR(gps_load_headline(GPS_STEP_FLASH_ACC, GPS_LOAD_MISSING),
              "NO USBACC.PRX");
    CHECK_STR(gps_load_headline(GPS_STEP_APP_GPS, GPS_LOAD_REFUSED),
              "USBGPS.PRX REFUSED");
    CHECK_STR(gps_load_headline(GPS_STEP_START_ACC, GPS_LOAD_OTHER),
              "USBACC START FAILED");
    CHECK_STR(gps_load_headline(GPS_STEP_START_GPS, GPS_LOAD_OTHER),
              "USBGPS START FAILED");
    CHECK(strstr(gps_load_hint(GPS_STEP_START_GPS, GPS_LOAD_OTHER),
                 "ARK-4") != NULL);
    CHECK(strstr(gps_load_hint(GPS_STEP_OPEN, GPS_LOAD_OTHER), "PSP-290") !=
          NULL);
    CHECK(strstr(gps_load_hint(GPS_STEP_FLASH_GPS, GPS_LOAD_MISSING),
                 "USBGPS") != NULL);
    CHECK(strstr(gps_load_hint(GPS_STEP_FLASH_ACC, GPS_LOAD_REFUSED),
                 "FIRMWARE") != NULL);
    CHECK_STR(gps_receiver_state_text(0), "NO RECEIVER");
    CHECK_STR(gps_receiver_state_text(1), "NOT A PSP ACCESSORY");
    CHECK_STR(gps_receiver_state_text(2), "RECEIVER STARTING");
    CHECK(gps_receiver_state_text(3) == NULL);

    for (int s = GPS_STEP_NONE; s <= GPS_STEP_GET_DATA; s++)
        CHECK(gps_step_name((gps_step)s) != NULL);
}

static void test_log(void)
{
    gps_state st;
    char line[GPS_LOG_LINE_MAX];

    memset(&st, 0, sizeof st);
    st.status = GPS_STATUS_FIX;
    st.fix = make_fix();

    gps_format_log_line(line, sizeof line, 12345ul, &st);
    CHECK(strstr(line, "t=12345ms") != NULL);
    CHECK(strstr(line, "state=FIX") != NULL);
    CHECK(strstr(line, "lat=40.420083") != NULL);
    CHECK(strstr(line, "lon=-3.703778") != NULL);
    CHECK(strstr(line, "sats=8/12") != NULL);
    CHECK(strstr(line, "q=1") != NULL);
    CHECK(strstr(line, "m=2") != NULL);
    CHECK(strstr(line, "utc=150000") != NULL);

    memset(&st, 0, sizeof st);
    st.status = GPS_STATUS_ERROR;
    st.failed_step = GPS_STEP_FLASH_GPS;
    st.error_code = 0x80010002u;
    gps_format_log_line(line, sizeof line, 42ul, &st);
    CHECK(strstr(line, "state=ERROR") != NULL);
    CHECK(strstr(line, "step=USBGPS FLASH0") != NULL);
    CHECK(strstr(line, "rc=80010002") != NULL);

    CHECK(gps_log_should_rotate(0, GPS_LOG_CAP) == 0);
    CHECK(gps_log_should_rotate(GPS_LOG_CAP - 1, GPS_LOG_CAP) == 0);
    CHECK(gps_log_should_rotate(GPS_LOG_CAP, GPS_LOG_CAP) == 1);
    CHECK(gps_log_should_rotate(100, 0) == 0);
}

int main(void)
{
    test_decimal();
    test_dms();
    test_gga();
    test_validity();
    test_messages();
    test_log();

    if (failures != 0) {
        fprintf(stderr, "FAILED: %d check(s)\n", failures);
        return 1;
    }
    printf("OK: gps logic tests pass\n");
    return 0;
}
