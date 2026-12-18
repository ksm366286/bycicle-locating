#include <stdio.h>
#include <string.h>

#include "gnss_parse.h"

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                  \
        }                                                                  \
    } while (0)

typedef struct {
    int lat;
    int lon;
    unsigned speed;
    unsigned course;
    int alt;
    int fix;
    unsigned satellites;
    long long ts;
} expected_t;

static int load_fixture(const char *path, char *raw, size_t raw_cap, expected_t *exp)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return -1;
    }

    char line[512];
    int have_raw = 0;
    int have_expect = 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        if (strncmp(line, "# raw: ", 7) == 0) {
            size_t n = strlen(line + 7);
            while (n > 0) {
                char c = line[7 + n - 1];
                if (c != '\n' && c != '\r') {
                    break;
                }
                n--;
            }
            if (n >= raw_cap) {
                break;
            }
            memcpy(raw, line + 7, n);
            raw[n] = '\0';
            have_raw = 1;
        } else if (strncmp(line, "# expect: ", 10) == 0) {
            int n = sscanf(line + 10,
                           "lat_e7=%d lon_e7=%d speed_mm_s=%u course_cdeg=%u "
                           "alt_cm=%d fix=%d satellites=%u ts=%lld",
                           &exp->lat, &exp->lon, &exp->speed, &exp->course,
                           &exp->alt, &exp->fix, &exp->satellites, &exp->ts);
            have_expect = n == 8;
        }
    }
    fclose(f);
    return (have_raw && have_expect) ? 0 : -1;
}

int main(void)
{
    char raw[256] = {0};
    expected_t exp;
    memset(&exp, 0, sizeof(exp));
    CHECK(load_fixture("test/host/fixtures/qgpsloc_outdoor.txt", raw, sizeof(raw),
                       &exp) == 0);

    bkl_point_t p;
    uint8_t satellites = 0;
    memset(&p, 0, sizeof(p));
    CHECK(bkl_gnss_parse_qgpsloc(raw, &p, &satellites) == ESP_OK);
    CHECK(p.lat == exp.lat);
    CHECK(p.lon == exp.lon);
    CHECK(p.speed_mm_s == exp.speed);
    CHECK(p.course_cdeg == exp.course);
    CHECK(p.alt_cm == exp.alt);
    CHECK(p.fix == exp.fix);
    CHECK(satellites == exp.satellites);
    CHECK(p.ts_s == exp.ts);
    CHECK(p.hdop_x10 == 47);
    CHECK(p.seq == 0); /* seq 由采样任务分配，解析器不得写入 */

    /* 南纬 / 西经，负海拔，3D fix。 */
    const char *south_west =
        "+QGPSLOC: 235959.000,3350.0000S,07011.0000W,1.2,-12.5,3,187.50,12.3,6.6,010124,09";
    memset(&p, 0, sizeof(p));
    satellites = 0;
    CHECK(bkl_gnss_parse_qgpsloc(south_west, &p, &satellites) == ESP_OK);
    CHECK(p.lat == -338333333);
    CHECK(p.lon == -701833333);
    CHECK(p.speed_mm_s == 3417);
    CHECK(p.course_cdeg == 18750);
    CHECK(p.alt_cm == -1250);
    CHECK(p.hdop_x10 == 12);
    CHECK(p.fix == 3);
    CHECK(satellites == 9);
    CHECK(p.ts_s == 1704153599LL);

    /* 模式 2：带符号十进制度。 */
    const char *decimal =
        "+QGPSLOC: 130618.000,31.846780,117.198380,0.8,89.5,3,0.00,0.0,0.0,110926,12";
    memset(&p, 0, sizeof(p));
    satellites = 0;
    CHECK(bkl_gnss_parse_qgpsloc(decimal, &p, &satellites) == ESP_OK);
    CHECK(p.lat == 318467800);
    CHECK(p.lon == 1171983800);
    CHECK(p.fix == 3);

    /* 未定位与格式错误。 */
    CHECK(bkl_gnss_parse_qgpsloc("+CME ERROR: 516", &p, &satellites) ==
          ESP_ERR_NOT_FOUND);
    CHECK(bkl_gnss_parse_qgpsloc("", &p, &satellites) == ESP_ERR_INVALID_ARG);
    CHECK(bkl_gnss_parse_qgpsloc(NULL, &p, &satellites) == ESP_ERR_INVALID_ARG);
    CHECK(bkl_gnss_parse_qgpsloc(raw, NULL, &satellites) == ESP_ERR_INVALID_ARG);
    CHECK(bkl_gnss_parse_qgpsloc(raw, &p, NULL) == ESP_ERR_INVALID_ARG);

    const char *missing_field =
        "+QGPSLOC: 130618.000,3150.8076N,11711.9039E,0.8,89.5,2,0.00,0.0,0.0,110926";
    CHECK(bkl_gnss_parse_qgpsloc(missing_field, &p, &satellites) ==
          ESP_ERR_INVALID_ARG);

    const char *bad_minutes =
        "+QGPSLOC: 130618.000,3160.0000N,11711.9039E,0.8,89.5,2,0.00,0.0,0.0,110926,12";
    CHECK(bkl_gnss_parse_qgpsloc(bad_minutes, &p, &satellites) ==
          ESP_ERR_INVALID_ARG);

    const char *bad_lat =
        "+QGPSLOC: 130618.000,9100.0000N,11711.9039E,0.8,89.5,2,0.00,0.0,0.0,110926,12";
    CHECK(bkl_gnss_parse_qgpsloc(bad_lat, &p, &satellites) == ESP_ERR_INVALID_ARG);

    const char *bad_fix =
        "+QGPSLOC: 130618.000,3150.8076N,11711.9039E,0.8,89.5,1,0.00,0.0,0.0,110926,12";
    CHECK(bkl_gnss_parse_qgpsloc(bad_fix, &p, &satellites) == ESP_ERR_INVALID_ARG);

    /* 更高小数精度（如海拔 2 位小数）与正北航向 360.00 应正常解析而非丢点。 */
    const char *extra_prec =
        "+QGPSLOC: 130618.000,31.8467801,117.1983802,1.234,31.15,3,360.00,1.0336,0.558,110926,12";
    memset(&p, 0, sizeof(p));
    satellites = 0;
    CHECK(bkl_gnss_parse_qgpsloc(extra_prec, &p, &satellites) == ESP_OK);
    CHECK(p.alt_cm == 3120);
    CHECK(p.hdop_x10 == 12);
    CHECK(p.course_cdeg == 0);
    CHECK(p.fix == 3);

    const char *bad_course =
        "+QGPSLOC: 130618.000,3150.8076N,11711.9039E,0.8,89.5,2,360.01,0.0,0.0,110926,12";
    CHECK(bkl_gnss_parse_qgpsloc(bad_course, &p, &satellites) == ESP_ERR_INVALID_ARG);

    const char *bad_date =
        "+QGPSLOC: 130618.000,3150.8076N,11711.9039E,0.8,89.5,2,0.00,0.0,0.0,310226,12";
    CHECK(bkl_gnss_parse_qgpsloc(bad_date, &p, &satellites) == ESP_ERR_INVALID_ARG);

    if (g_failures == 0) {
        printf("GNSS parser tests passed\n");
        return 0;
    }
    fprintf(stderr, "failed %d checks\n", g_failures);
    return 1;
}
