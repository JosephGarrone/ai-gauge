/**
 * @file sensor_math.h
 * @brief Conversions from raw front-end readings to engineering units.
 *
 * Pure functions with no ESP-IDF dependency, so they are tested on the host
 * (tools/host-tests/test_sensor_math.c). The procedure and its sources are in
 * docs/sensor-frontend.md.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Hottest temperature the NIST type K reference function covers, degrees C. */
#define SENSOR_MATH_TYPE_K_MAX_C 1372.0

/** Coldest temperature the NIST type K reference function covers, degrees C. */
#define SENSOR_MATH_TYPE_K_MIN_C (-270.0)

/** Volts at the ADS1115 input for a conversion result at the given full-scale range. */
float sensor_math_ads1115_volts(int16_t counts, float fsr_v);

/** Degrees C from the TMP1075 temperature register (12-bit, left-justified, 0.0625 C/LSB). */
float sensor_math_tmp1075_celsius(uint16_t reg);

/**
 * @brief Type K thermoelectric voltage, in millivolts, at @p t_c with the reference junction at 0 C.
 *
 * The NIST ITS-90 reference function, including the exponential term above 0 C. Valid from
 * -270 to 1372 C; outside that range the polynomial is evaluated anyway and means nothing.
 */
double sensor_math_type_k_mv(double t_c);

/**
 * @brief Temperature, in degrees C, that produces @p emf_mv on a type K thermocouple.
 *
 * Inverts sensor_math_type_k_mv() numerically rather than using NIST's inverse polynomials, so
 * the result is exactly as accurate as the reference function. Converges in a handful of Newton
 * steps from a linear first guess.
 *
 * @return false if @p emf_mv lies outside the type K range; @p t_c is then clamped to the end.
 */
bool sensor_math_type_k_celsius(double emf_mv, double *t_c);

/**
 * @brief Hot-junction temperature from the voltage across the probe and the cold-junction temperature.
 *
 * Cold-junction compensation: the probe sees only the difference between the two junctions, so
 * the cold junction's own EMF is added back before inverting.
 *
 * @return false if the result is outside the type K range.
 */
bool sensor_math_egt_celsius(float probe_v, float cold_junction_c, float *egt_c);

/**
 * @brief Linear sensor transfer function: the pressure for an output voltage.
 *
 * @param v_out   Sensor output, volts, referred to a 5.00V supply.
 * @param v_lo    Output at @p p_lo.
 * @param v_hi    Output at @p p_hi. Must differ from @p v_lo.
 */
float sensor_math_linear(float v_out, float v_lo, float p_lo, float v_hi, float p_hi);

/**
 * @brief Re-express a linear MAP transfer function so it reads @p scale × p + @p offset.
 *
 * Used to trim a sensor against a reference (the OBD Display's MAP from the engine computer). The
 * pressure range is kept and the output voltages moved, which is how a trim already shows on the
 * settings page ("Output at min / max", a "Custom" output); only if those would leave 0-5 V, or come
 * within 0.5 V of each other, are the voltages kept and the pressures moved instead, within
 * [@p p_min, 1950] and [p_lo + 50, 2000] kPa as sensor_hub clamps them.
 *
 * @param scale  Must be finite and within 0.2-5.
 * @return false, with nothing changed, if neither form can hold the trimmed line.
 */
bool sensor_math_map_trim(float *v_lo, float *p_lo, float *v_hi, float *p_hi, float scale,
                          float offset, float p_min);

/**
 * @brief Below what output, in volts, a MAP signal counts as disconnected.
 *
 * The divider pulls a disconnected signal to 0V. That only tells a missing sensor from a real
 * reading if the sensor's output at the lowest pressure it can see, @p p_floor, sits clear of 0V:
 * true of a 0.5-4.5V sensor, and of a 0-5V absolute one, but not of a 0-5V gauge sensor, which
 * outputs 0V at rest. The threshold is half that floor output, at most 0.25V.
 *
 * @param p_floor Lowest pressure the sensor can plausibly see, in its own reference. Clamped to
 *                @p p_lo, since the output cannot go below @p v_lo.
 * @return The threshold, or 0 if a disconnected sensor cannot be detected this way.
 */
float sensor_math_map_open_v(float v_lo, float p_lo, float v_hi, float p_hi, float p_floor);

/**
 * @brief One step of a first-order low-pass filter with time constant @p tau_ms.
 *
 * @p tau_ms of 0 passes the input straight through. @p dt_ms is the time since the last sample.
 */
float sensor_math_lowpass(float prev, float in, float dt_ms, float tau_ms);

/**
 * @brief EGT plausibility gate: rejects jumps no exhaust can make, such as a wet probe or harness.
 *
 * Runs on each raw EGT sample, before smoothing. A sample within the slew allowance of the last
 * accepted one is accepted. One outside it is rejected and the last accepted value held, for at
 * most SENSOR_MATH_EGT_HOLD_MS; past that the reading is implausible (the channel goes invalid).
 * A new level is taken up once SENSOR_MATH_EGT_SETTLE_SAMPLES rejected samples in a row agree with
 * each other (within twice the rate), so a real fast change costs about a second of held needle, and erratic readings never
 * settle. The first sample after a reset (startup) is trusted, as before the gate; after an
 * implausible spell, a probe fault or a gap it must settle first. Detail and reasoning: docs/sensor-frontend.md, ADR 0023.
 */
#define SENSOR_MATH_EGT_MAX_RATE_C_S   200.0f /**< Fastest change shown at once, C per second. */
#define SENSOR_MATH_EGT_NOISE_C        5.0f   /**< Allowance on top of the rate, C. */
#define SENSOR_MATH_EGT_HOLD_MS        1000.0f
#define SENSOR_MATH_EGT_SETTLE_SAMPLES 10
#define SENSOR_MATH_EGT_SETTLE_RATE_X  2.0f /**< Settling samples may differ by this × the rate. */

typedef enum {
    SENSOR_MATH_EGT_ACCEPT,      /**< Output is this sample. */
    SENSOR_MATH_EGT_HOLD,        /**< Sample rejected; output is the last accepted value. */
    SENSOR_MATH_EGT_IMPLAUSIBLE, /**< Rejected for too long, or not yet settled: show invalid. */
} sensor_math_egt_verdict_t;

typedef struct {
    bool  locked;     /**< good_c holds an accepted value. */
    bool  suspect;    /**< Came out of an implausible spell: must settle before locking. */
    float good_c;     /**< Last accepted sample. */
    float last_raw_c; /**< Previous raw sample, accepted or not. */
    bool  have_raw;
    int   rejected;   /**< Samples rejected since good_c. */
    int   agree;      /**< Samples since the last accepted one that agree, in a row. */
} sensor_math_egt_gate_t;

/** Forget everything; the next sample is trusted. A zeroed gate is the same. */
void sensor_math_egt_gate_reset(sensor_math_egt_gate_t *g);

/**
 * Drop the accepted value and require the next readings to settle before any is shown. A gate that
 * has accepted nothing since its reset is left alone, so a probe fault at startup costs nothing.
 */
void sensor_math_egt_gate_distrust(sensor_math_egt_gate_t *g);

/**
 * @brief Judge one raw EGT sample taken @p dt_ms after the previous one.
 * @param out_c Set to the value to show for ACCEPT and HOLD; untouched for IMPLAUSIBLE.
 */
sensor_math_egt_verdict_t sensor_math_egt_gate(sensor_math_egt_gate_t *g, float in_c, float dt_ms,
                                               float *out_c);

/** The native unit a quantity is published in. */
typedef enum {
    SENSOR_MATH_QTY_PRESSURE_KPA, /**< Native kPa; converts to psi, bar, kpa, inhg. */
    SENSOR_MATH_QTY_TEMP_C,       /**< Native degrees C; converts to c, f, k. */
    SENSOR_MATH_QTY_VOLTS,        /**< Native volts; no conversion. */
} sensor_math_qty_t;

/**
 * @brief Convert a native value into the unit a gauge face asks for.
 *
 * Matching ignores case and a leading degree sign, so "psi", "PSI", "C" and "°C" all work. An
 * empty or unknown unit leaves the value in its native unit.
 *
 * @return false if @p unit was not recognised (the value is then native).
 */
bool sensor_math_to_unit(sensor_math_qty_t qty, float native, const char *unit, float *out);

#ifdef __cplusplus
}
#endif
