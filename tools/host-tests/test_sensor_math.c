/*
 * Host tests for the sensor conversions.
 *
 * What matters on the gauge: the thermocouple maths agrees with the NIST type K table (a wrong
 * coefficient would read hundreds of degrees off and nothing on the bench would notice until a
 * probe is hot), the inverse really inverts, cold-junction compensation adds rather than
 * subtracts, and register decoding handles negative values.
 */

#include "sensor_math.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
static int g_checks   = 0;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            printf("  FAIL %s:%d: ", __func__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

#define NEAR(a, b, tol) (fabs((double)(a) - (double)(b)) <= (tol))

/*
 * NIST ITS-90 type K table values, mV, reference junction at 0 C. The table is published to
 * 0.001 mV, so agreement within half a digit is exact agreement.
 */
static const struct {
    double t_c;
    double mv;
} k_table[] = {
    {-200.0, -5.891}, {-40.0, -1.527}, {-10.0, -0.392}, {0.0, 0.000},    {25.0, 1.000},
    {100.0, 4.096},   {250.0, 10.153}, {500.0, 20.644}, {750.0, 31.213}, {900.0, 37.326},
    {1000.0, 41.276}, {1200.0, 48.838}, {1372.0, 54.886},
};

#define TABLE_LEN (sizeof(k_table) / sizeof(k_table[0]))

static void test_type_k_forward_matches_nist(void)
{
    for (size_t i = 0; i < TABLE_LEN; i++) {
        double mv = sensor_math_type_k_mv(k_table[i].t_c);
        CHECK(NEAR(mv, k_table[i].mv, 0.0006), "E(%.0f) = %.4f, NIST %.3f", k_table[i].t_c, mv,
              k_table[i].mv);
    }
}

static void test_type_k_inverse_matches_nist(void)
{
    /* 0.001 mV is ~0.025 C at the steepest, so the table only pins the inverse to ~0.03 C. */
    for (size_t i = 0; i < TABLE_LEN; i++) {
        double t;
        bool   ok = sensor_math_type_k_celsius(k_table[i].mv, &t);
        CHECK(ok || k_table[i].t_c == 1372.0, "%.3f mV reported out of range", k_table[i].mv);
        CHECK(NEAR(t, k_table[i].t_c, 0.05), "T(%.3f mV) = %.3f, NIST %.0f", k_table[i].mv, t,
              k_table[i].t_c);
    }
}

static void test_type_k_round_trip(void)
{
    for (double t = -250.0; t <= 1370.0; t += 7.3) {
        double back;
        sensor_math_type_k_celsius(sensor_math_type_k_mv(t), &back);
        CHECK(NEAR(back, t, 0.001), "round trip %.2f -> %.4f", t, back);
    }
}

static void test_type_k_out_of_range(void)
{
    double t;
    CHECK(!sensor_math_type_k_celsius(60.0, &t), "60 mV accepted");
    CHECK(t == SENSOR_MATH_TYPE_K_MAX_C, "60 mV clamped to %.1f", t);
    CHECK(!sensor_math_type_k_celsius(-7.0, &t), "-7 mV accepted");
    CHECK(t == SENSOR_MATH_TYPE_K_MIN_C, "-7 mV clamped to %.1f", t);
}

static void test_cold_junction_compensation(void)
{
    /* Probe at 500 C, connector at 25 C: the probe sees E(500) - E(25). */
    float probe_v = (float)((20.644 - 1.000) / 1000.0);
    float egt;
    CHECK(sensor_math_egt_celsius(probe_v, 25.0f, &egt), "in range");
    CHECK(NEAR(egt, 500.0, 0.1), "EGT %.2f, expected 500", egt);

    /* Probe and connector at the same temperature: no voltage, and the reading is ambient. */
    CHECK(sensor_math_egt_celsius(0.0f, 31.5f, &egt), "in range");
    CHECK(NEAR(egt, 31.5, 0.01), "shorted probe reads %.3f, expected the cold junction", egt);

    /* A freezing morning: a cold junction below 0 C uses the other polynomial. */
    probe_v = (float)((20.644 - -0.392) / 1000.0);
    CHECK(sensor_math_egt_celsius(probe_v, -10.0f, &egt), "in range");
    CHECK(NEAR(egt, 500.0, 0.1), "EGT %.2f at -10 C cold junction, expected 500", egt);
}

static void test_ads1115_scaling(void)
{
    CHECK(NEAR(sensor_math_ads1115_volts(32767, 4.096f), 4.095875, 1e-5), "full scale");
    CHECK(NEAR(sensor_math_ads1115_volts(8000, 4.096f), 1.0, 1e-6), "1 V");
    CHECK(NEAR(sensor_math_ads1115_volts(-32768, 4.096f), -4.096, 1e-6), "negative full scale");
    /* 0.256 V range: 7.8125 uV per count. */
    CHECK(NEAR(sensor_math_ads1115_volts(128, 0.256f), 0.001, 1e-7), "1 mV at 0.256 V FSR");
}

static void test_tmp1075_decoding(void)
{
    CHECK(sensor_math_tmp1075_celsius(0x0000) == 0.0f, "0 C");
    CHECK(sensor_math_tmp1075_celsius(0x1900) == 25.0f, "25 C");
    CHECK(sensor_math_tmp1075_celsius(0x0010) == 0.0625f, "one LSB");
    CHECK(sensor_math_tmp1075_celsius(0xFFF0) == -0.0625f, "minus one LSB");
    CHECK(sensor_math_tmp1075_celsius(0xE700) == -25.0f, "-25 C");
    CHECK(sensor_math_tmp1075_celsius(0x7FF0) == 127.9375f, "maximum");
}

static void test_map_transfer(void)
{
    /* 0.5-4.5V over 0-8 bar abs: 0.5 V = 0 kPa abs, 4.5 V = 800 kPa abs. */
    CHECK(NEAR(sensor_math_linear(0.5f, 0.5f, 0.0f, 4.5f, 800.0f), 0.0, 1e-4), "bottom");
    CHECK(NEAR(sensor_math_linear(4.5f, 0.5f, 0.0f, 4.5f, 800.0f), 800.0, 1e-3), "top");
    CHECK(NEAR(sensor_math_linear(1.0f, 0.5f, 0.0f, 4.5f, 800.0f), 100.0, 1e-3),
          "1.0 V is about atmospheric");
    /* Degenerate span must not divide by zero. */
    CHECK(sensor_math_linear(1.0f, 2.0f, 5.0f, 2.0f, 9.0f) == 5.0f, "zero span");

    /* 0-5V over 0-8 bar abs: atmosphere is 0.63 V. */
    CHECK(NEAR(sensor_math_linear(0.625f, 0.0f, 0.0f, 5.0f, 800.0f), 100.0, 1e-3), "0-5V abs");
    /* Compound gauge sensor, -30 inHg to 30 psi on 0.5-4.5V: 0 psi g sits a third of the way up. */
    CHECK(NEAR(sensor_math_linear(0.5f + 4.0f * 101.59f / 308.43f, 0.5f, -101.59f, 4.5f, 206.84f),
               0.0, 1e-2),
          "compound zero");
}

static void test_map_open_threshold(void)
{
    /* Floors of 10 kPa abs, or 91 kPa of vacuum for a gauge sensor. */
    CHECK(NEAR(sensor_math_map_open_v(0.5f, 0.0f, 4.5f, 800.0f, 10.0f), 0.25, 1e-6),
          "0.5-4.5V abs: capped at 0.25 V");
    CHECK(NEAR(sensor_math_map_open_v(0.0f, 0.0f, 5.0f, 800.0f, 10.0f), 0.03125, 1e-6),
          "0-5V abs: half the 10 kPa output");
    CHECK(NEAR(sensor_math_map_open_v(0.0f, 0.0f, 5.0f, 1450.0f, 10.0f), 0.0172414, 1e-6),
          "0-5V abs 14.5 bar: still detectable (an unplugged input reads ~2 mV)");
    CHECK(NEAR(sensor_math_map_open_v(0.0f, 0.0f, 5.0f, 2000.0f, 10.0f), 0.0125, 1e-6),
          "0-5V abs 20 bar, the widest range: still detectable");
    CHECK(sensor_math_map_open_v(0.0f, 0.0f, 5.0f, 413.69f, -91.0f) == 0.0f,
          "0-5V gauge: 0 V at rest, undetectable");
    CHECK(NEAR(sensor_math_map_open_v(0.5f, 0.0f, 4.5f, 413.69f, -91.0f), 0.25, 1e-6),
          "0.5-4.5V gauge: floor clamps to the 0.5 V bottom");
    CHECK(NEAR(sensor_math_map_open_v(0.5f, -101.59f, 4.5f, 206.84f, -91.0f), 0.25, 1e-6),
          "compound: capped");
    CHECK(sensor_math_map_open_v(0.0f, 0.0f, 5.0f, 0.0f, 0.0f) == 0.0f, "zero span");
}

static void test_lowpass(void)
{
    CHECK(sensor_math_lowpass(0.0f, 10.0f, 10.0f, 0.0f) == 10.0f, "tau 0 passes through");
    /* After one time constant a step has covered 1 - 1/e of the way. */
    float y = 0.0f;
    for (int i = 0; i < 100; i++) {
        y = sensor_math_lowpass(y, 1.0f, 1.0f, 100.0f);
    }
    CHECK(NEAR(y, 1.0 - exp(-1.0), 1e-3), "one tau: %.4f", y);
}

/* Feed n samples of value v, 100 ms apart; returns the last verdict and output. */
static sensor_math_egt_verdict_t gate_feed(sensor_math_egt_gate_t *g, float v, int n, float *out)
{
    sensor_math_egt_verdict_t r = SENSOR_MATH_EGT_IMPLAUSIBLE;
    for (int i = 0; i < n; i++) {
        r = sensor_math_egt_gate(g, v, 100.0f, out);
    }
    return r;
}

static void test_egt_gate(void)
{
    sensor_math_egt_gate_t g;
    float                  out = 0.0f;

    /* First sample is trusted; a real climb at 180 C/s passes untouched. */
    sensor_math_egt_gate_reset(&g);
    CHECK(sensor_math_egt_gate(&g, 300.0f, 100.0f, &out) == SENSOR_MATH_EGT_ACCEPT && out == 300.0f,
          "first sample");
    for (int i = 1; i <= 10; i++) {
        float v = 300.0f + 18.0f * (float)i;
        CHECK(sensor_math_egt_gate(&g, v, 100.0f, &out) == SENSOR_MATH_EGT_ACCEPT && out == v,
              "climb step %d", i);
    }

    /* A single spike (wet connector) is held over, and the next sane sample carries on. */
    sensor_math_egt_gate_reset(&g);
    gate_feed(&g, 450.0f, 5, &out);
    CHECK(sensor_math_egt_gate(&g, 1180.0f, 100.0f, &out) == SENSOR_MATH_EGT_HOLD && out == 450.0f,
          "spike held at %.0f", out);
    CHECK(sensor_math_egt_gate(&g, 452.0f, 100.0f, &out) == SENSOR_MATH_EGT_ACCEPT && out == 452.0f,
          "back after spike");

    /* Erratic readings: held for a second, then implausible, and they never settle. */
    sensor_math_egt_gate_reset(&g);
    gate_feed(&g, 450.0f, 5, &out);
    static const float wild[] = {1100.0f, -20.0f, 900.0f, 30.0f, 1240.0f, 200.0f};
    int holds = 0, implausible = 0;
    for (int i = 0; i < 60; i++) {
        sensor_math_egt_verdict_t v = sensor_math_egt_gate(&g, wild[i % 6], 100.0f, &out);
        holds += v == SENSOR_MATH_EGT_HOLD;
        implausible += v == SENSOR_MATH_EGT_IMPLAUSIBLE;
        if (v == SENSOR_MATH_EGT_HOLD) {
            CHECK(out == 450.0f, "held value %.0f", out);
        }
    }
    CHECK(holds == 10 && implausible == 50, "erratic: %d holds, %d implausible", holds, implausible);

    /* Once they settle for a second, the new level is taken up. */
    CHECK(gate_feed(&g, 380.0f, 9, &out) == SENSOR_MATH_EGT_IMPLAUSIBLE, "not settled at 0.9 s");
    CHECK(sensor_math_egt_gate(&g, 381.0f, 100.0f, &out) == SENSOR_MATH_EGT_ACCEPT && out == 381.0f,
          "settled at 1 s");

    /* A real step faster than the limit costs under a second of held needle, never invalid. */
    sensor_math_egt_gate_reset(&g);
    gate_feed(&g, 200.0f, 5, &out);
    CHECK(gate_feed(&g, 700.0f, 9, &out) == SENSOR_MATH_EGT_HOLD && out == 200.0f, "step held");
    CHECK(sensor_math_egt_gate(&g, 700.0f, 100.0f, &out) == SENSOR_MATH_EGT_ACCEPT && out == 700.0f,
          "step taken up");

    /* A climb at 350 C/s: held, taken up within a second each time, never invalid. */
    sensor_math_egt_gate_reset(&g);
    gate_feed(&g, 300.0f, 5, &out);
    int fast_holds = 0, fast_accepts = 0, fast_bad = 0;
    for (int i = 1; i <= 30; i++) {
        sensor_math_egt_verdict_t v = sensor_math_egt_gate(&g, 300.0f + 35.0f * (float)i, 100.0f, &out);
        fast_holds += v == SENSOR_MATH_EGT_HOLD;
        fast_accepts += v == SENSOR_MATH_EGT_ACCEPT;
        fast_bad += v == SENSOR_MATH_EGT_IMPLAUSIBLE;
    }
    CHECK(fast_bad == 0 && fast_accepts >= 3, "fast climb: %d accepted, %d held, %d invalid",
          fast_accepts, fast_holds, fast_bad);

    /* A step after a long steady spell still waits: steady samples do not count towards settling. */
    sensor_math_egt_gate_reset(&g);
    gate_feed(&g, 400.0f, 30, &out);
    CHECK(sensor_math_egt_gate(&g, 440.0f, 100.0f, &out) == SENSOR_MATH_EGT_HOLD, "40 C jump held");

    /* After a fault, the next readings must settle; with nothing accepted yet, they need not. */
    sensor_math_egt_gate_distrust(&g);
    CHECK(sensor_math_egt_gate(&g, 650.0f, 100.0f, &out) == SENSOR_MATH_EGT_IMPLAUSIBLE,
          "distrusted gate refuses");
    sensor_math_egt_gate_reset(&g);
    sensor_math_egt_gate_distrust(&g);
    CHECK(sensor_math_egt_gate(&g, 25.0f, 100.0f, &out) == SENSOR_MATH_EGT_ACCEPT,
          "fault before any reading costs nothing");
}

static void test_units(void)
{
    float v;
    CHECK(sensor_math_to_unit(SENSOR_MATH_QTY_PRESSURE_KPA, 100.0f, "psi", &v) &&
              NEAR(v, 14.5038, 1e-3),
          "psi %.4f", v);
    CHECK(sensor_math_to_unit(SENSOR_MATH_QTY_PRESSURE_KPA, 100.0f, "PSI", &v), "case");
    CHECK(sensor_math_to_unit(SENSOR_MATH_QTY_PRESSURE_KPA, 150.0f, "bar", &v) && NEAR(v, 1.5, 1e-6),
          "bar");
    CHECK(sensor_math_to_unit(SENSOR_MATH_QTY_PRESSURE_KPA, 7.0f, "kPa", &v) && v == 7.0f, "kPa");
    CHECK(sensor_math_to_unit(SENSOR_MATH_QTY_TEMP_C, 100.0f, "F", &v) && NEAR(v, 212.0, 1e-4),
          "F");
    CHECK(sensor_math_to_unit(SENSOR_MATH_QTY_TEMP_C, 100.0f, "\xC2\xB0" "C", &v) && v == 100.0f,
          "degree sign");
    CHECK(!sensor_math_to_unit(SENSOR_MATH_QTY_TEMP_C, 42.0f, "furlongs", &v) && v == 42.0f,
          "unknown unit stays native");
    CHECK(!sensor_math_to_unit(SENSOR_MATH_QTY_TEMP_C, 42.0f, "", &v) && v == 42.0f, "empty");
    CHECK(!sensor_math_to_unit(SENSOR_MATH_QTY_PRESSURE_KPA, 1.0f, "psia", &v), "prefix only");
}

static void test_map_trim(void)
{
    /* The fitted 0-5 V, 0-14.5 bar absolute sensor reading half: scale 2 keeps the range. */
    float v_lo = 0.0f, p_lo = 0.0f, v_hi = 5.0f, p_hi = 1450.0f;
    CHECK(sensor_math_map_trim(&v_lo, &p_lo, &v_hi, &p_hi, 2.0f, 0.0f, 0.0f), "x2 accepted");
    CHECK(p_lo == 0.0f && p_hi == 1450.0f, "x2 keeps the pressures");
    CHECK(NEAR(v_lo, 0.0, 1e-5) && NEAR(v_hi, 2.5, 1e-5), "x2 voltages %.4f-%.4f", v_lo, v_hi);
    /* The trimmed line reads scale x old + offset everywhere. */
    for (float v = 0.3f; v < 2.5f; v += 0.37f) {
        float before = sensor_math_linear(v, 0.0f, 0.0f, 5.0f, 1450.0f);
        float after  = sensor_math_linear(v, v_lo, p_lo, v_hi, p_hi);
        CHECK(NEAR(after, 2.0 * before, 0.05), "x2 at %.2f V: %.2f vs %.2f", v, after, 2.0 * before);
    }

    /* Scale and offset together. */
    v_lo = 0.5f; p_lo = 0.0f; v_hi = 4.5f; p_hi = 800.0f;
    CHECK(sensor_math_map_trim(&v_lo, &p_lo, &v_hi, &p_hi, 1.1f, -5.0f, 0.0f), "1.1, -5 accepted");
    for (float v = 0.6f; v < 4.4f; v += 0.5f) {
        float before = sensor_math_linear(v, 0.5f, 0.0f, 4.5f, 800.0f);
        float after  = sensor_math_linear(v, v_lo, p_lo, v_hi, p_hi);
        CHECK(NEAR(after, 1.1 * before - 5.0, 0.05), "1.1,-5 at %.2f V: %.2f", v, after);
    }

    /* Reading high: the voltages would pass 5 V, so the pressures move instead. */
    v_lo = 0.0f; p_lo = 0.0f; v_hi = 5.0f; p_hi = 800.0f;
    CHECK(sensor_math_map_trim(&v_lo, &p_lo, &v_hi, &p_hi, 0.8f, 0.0f, 0.0f), "x0.8 accepted");
    CHECK(v_lo == 0.0f && v_hi == 5.0f && NEAR(p_hi, 640.0, 1e-3), "x0.8 moves p_hi to %.1f", p_hi);

    /* Nothing changes on a refusal. */
    v_lo = 0.0f; p_lo = 0.0f; v_hi = 5.0f; p_hi = 800.0f;
    CHECK(!sensor_math_map_trim(&v_lo, &p_lo, &v_hi, &p_hi, 7.0f, 0.0f, 0.0f), "scale 7 refused");
    CHECK(!sensor_math_map_trim(&v_lo, &p_lo, &v_hi, &p_hi, NAN, 0.0f, 0.0f), "NaN refused");
    CHECK(v_lo == 0.0f && p_lo == 0.0f && v_hi == 5.0f && p_hi == 800.0f, "unchanged");
}

int main(void)
{
    struct {
        const char *name;
        void (*fn)(void);
    } tests[] = {
        {"type_k_forward_matches_nist", test_type_k_forward_matches_nist},
        {"map_trim",                    test_map_trim},
        {"type_k_inverse_matches_nist", test_type_k_inverse_matches_nist},
        {"type_k_round_trip",           test_type_k_round_trip},
        {"type_k_out_of_range",         test_type_k_out_of_range},
        {"cold_junction_compensation",  test_cold_junction_compensation},
        {"ads1115_scaling",             test_ads1115_scaling},
        {"tmp1075_decoding",            test_tmp1075_decoding},
        {"map_transfer",                test_map_transfer},
        {"map_open_threshold",          test_map_open_threshold},
        {"lowpass",                     test_lowpass},
        {"egt_gate",                    test_egt_gate},
        {"units",                       test_units},
    };

    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int before = g_failures;
        tests[i].fn();
        printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", tests[i].name);
    }

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
