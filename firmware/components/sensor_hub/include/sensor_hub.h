/**
 * @file sensor_hub.h
 * @brief Reads the rear sensor board (ADS1115 + TMP1075) and publishes channel readings.
 *
 * Owns the sensor I2C bus. A task on core 0 samples the ADC, converts and filters, and
 * publishes a snapshot; readers on any task take a consistent copy without blocking it
 * (docs/architecture.md, "The snapshot rule"). Nothing here touches LVGL.
 *
 * Channels, in their native units:
 *
 * | Channel         | Native | Source |
 * |---|---|---|
 * | `boost`         | kPa    | Sensor pressure minus the zero reference (gauge pressure) |
 * | `map`           | kPa    | MAP absolute (boost + 101.325 kPa for a gauge sensor) |
 * | `egt`           | C      | AIN3 thermocouple + TMP1075 cold junction |
 * | `ignition`      | V      | AIN2, the fused ignition feed |
 * | `sensor_supply` | V      | AIN1, the current-limited 5V to the MAP sensor |
 * | `cold_junction` | C      | TMP1075 |
 *
 * Circuit, scaling and fault rules: docs/sensor-frontend.md. Design choices:
 * docs/adr/0009-sensor-hub-sampling-and-calibration.md.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "sensor_math.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Where the sensor board is wired. From board_profile, so another board is a table change. */
typedef struct {
    int     i2c_port;  /**< I2C controller, e.g. 1. */
    int     sda_gpio;
    int     scl_gpio;
    int     alert_gpio; /**< ADS1115 ALERT/RDY, or -1 to poll the conversion status instead. */
    uint32_t scl_hz;
} sensor_hub_bus_t;

/**
 * Calibration and tuning. Everything a different sensor or a DMM measurement would change lives
 * here rather than in a constant (docs/sensor-frontend.md, Scaling).
 */
typedef struct {
    /*
     * MAP sensor transfer function: output volts referred to a 5.00V supply, against pressure in
     * the sensor's own reference (absolute, or relative to atmosphere if map_gauge).
     */
    float map_v_lo;      /**< Output at map_p_lo_kpa. JRP 7-bar: 0V (measured roughly in the car). */
    float map_v_hi;      /**< Output at map_p_hi_kpa. JRP 7-bar: 5V (assumed with the above). */
    float map_p_lo_kpa;  /**< Pressure at map_v_lo. Negative for a gauge sensor that reads vacuum. */
    float map_p_hi_kpa;  /**< Pressure at map_v_hi. JRP 7-bar: 800 kPa (0-8 bar abs). */
    bool  map_gauge;     /**< The sensor reads gauge pressure (vented to atmosphere), not absolute. */
    bool  ratiometric;   /**< Scale the MAP output by the measured supply (AIN1) rather than 5.00V. */

    /* Divider ratios, (Rtop + Rbottom) / Rbottom. Nominal from the schematic; trim to a DMM. */
    float map_div;       /**< R5/R6, 10k/10k: 2.0 */
    float supply_div;    /**< R8/R9, 10k/10k: 2.0 */
    float ignition_div;  /**< R11/R12, 100k/20k: 6.0 */

    /*
     * Boost zero: what the sensor reads at rest, subtracted to give boost. Atmospheric pressure
     * for an absolute sensor; close to 0 (its offset) for a gauge one.
     */
    float zero_kpa;      /**< Last zero captured by hand (or the default). */
    bool  auto_zero;     /**< Re-zero at startup if the sensor then reads plausibly at rest. */

    float egt_offset_c;  /**< Added to the computed EGT. Trim against boiling water. */

    /* First-order low-pass time constants, ms. 0 disables. The face's damping still applies. */
    float boost_tau_ms;
    float egt_tau_ms;
} sensor_hub_cal_t;

/** The calibration a fresh board starts with. */
void sensor_hub_cal_defaults(sensor_hub_cal_t *cal);

typedef enum {
    SENSOR_HUB_OFF = 0,  /**< Not started, or the bus could not be created. */
    SENSOR_HUB_SEARCHING, /**< No board has answered since startup. Probing periodically. */
    SENSOR_HUB_ONLINE,   /**< At least one device is answering. */
    SENSOR_HUB_LOST,     /**< A board was seen, then stopped answering. Channels are invalid. */
} sensor_hub_state_t;

typedef enum {
    SENSOR_HUB_CH_BOOST = 0,
    SENSOR_HUB_CH_MAP,
    SENSOR_HUB_CH_EGT,
    SENSOR_HUB_CH_IGNITION,
    SENSOR_HUB_CH_SENSOR_SUPPLY,
    SENSOR_HUB_CH_COLD_JUNCTION,
    SENSOR_HUB_CH_COUNT,
} sensor_hub_channel_t;

typedef struct {
    float   value;        /**< Native unit (see the table above). */
    bool    valid;        /**< False if absent, faulted or implausible. */
    int64_t timestamp_us; /**< esp_timer_get_time() at the sample. 0 if never sampled. */
} sensor_hub_reading_t;

/** The individual conversions behind the channels, for bench validation of a board. */
typedef enum {
    SENSOR_HUB_RAW_AIN0 = 0, /**< ADS1115 AIN0: MAP / 2 */
    SENSOR_HUB_RAW_AIN1,     /**< ADS1115 AIN1: sensor 5V / 2 */
    SENSOR_HUB_RAW_AIN2,     /**< ADS1115 AIN2: ignition / 6 */
    SENSOR_HUB_RAW_AIN3,     /**< ADS1115 AIN3: thermocouple, +-0.256V range */
    SENSOR_HUB_RAW_TMP,      /**< TMP1075 temperature register */
    SENSOR_HUB_RAW_COUNT,
} sensor_hub_raw_id_t;

typedef struct {
    int16_t  code;    /**< Last register value as read: ADS1115 counts, or the TMP1075 register. */
    float    value;   /**< ADS1115: volts at the ADC pin, before undoing any divider. TMP1075: C. */
    float    rate_hz; /**< Successful reads per second, over the last second. */
    uint32_t count;   /**< Successful reads since startup. */
} sensor_hub_raw_t;

/** Everything the task publishes. Raw values are for the settings page's diagnostics. */
typedef struct {
    sensor_hub_state_t   state;
    bool                 ads1115_ok;
    bool                 tmp1075_ok;
    bool                 alert_ok;    /**< ALERT/RDY is signalling; false means status polling. */
    sensor_hub_reading_t ch[SENSOR_HUB_CH_COUNT];

    float    map_sensor_v; /**< MAP output at the connector, volts (after undoing the divider). */
    float    tc_uv;        /**< Voltage across the thermocouple, microvolts. */
    float    map_slow_kpa; /**< Sensor pressure in its own reference, heavily filtered: what a zero captures. */
    float    zero_kpa;     /**< Zero reference in use: the display's baro while baro_ref, else the zero. */
    bool     auto_zeroed;  /**< The zero came from an auto-zero since startup. */
    bool     baro_ref;     /**< zero_kpa is the OBD Display's barometric pressure (sensor_hub_set_baro()). */
    const char *boost_fault; /**< Why boost is invalid, or NULL. Static string. */
    const char *egt_fault;   /**< Why EGT is invalid, or NULL. Static string. */
    uint32_t egt_rejected; /**< EGT samples the plausibility gate held or refused, since startup. */
    uint32_t i2c_errors;   /**< Failed transactions since startup. */
    uint32_t samples;      /**< MAP conversions since startup. */

    sensor_hub_raw_t raw[SENSOR_HUB_RAW_COUNT];
    uint8_t  i2c_found[16]; /**< Bitmap of 7-bit addresses that ACKed in the last bus scan. */
    bool     scanned;       /**< i2c_found holds a completed scan. */
} sensor_hub_snapshot_t;

/**
 * @brief Load calibration from NVS, create the bus and start the sampling task.
 *
 * Never fails because the board is missing: the task keeps probing, so a board plugged in later
 * is picked up. Fails only if the bus or task cannot be created at all.
 */
esp_err_t sensor_hub_start(const sensor_hub_bus_t *bus);

/** @brief A consistent copy of the latest snapshot. Never blocks. Safe from any task. */
void sensor_hub_get_snapshot(sensor_hub_snapshot_t *out);

/** @brief Channel index for a gauge's channel name, or SENSOR_HUB_CH_COUNT if not ours. */
sensor_hub_channel_t sensor_hub_channel_from_name(const char *name);

/** @brief The quantity a channel's native unit belongs to, for sensor_math_to_unit(). */
sensor_math_qty_t sensor_hub_channel_qty(sensor_hub_channel_t ch);

/**
 * @brief Read one channel, converted to @p unit.
 *
 * A reading older than a few sample periods is reported invalid: a stalled task must not leave a
 * frozen number on the dial.
 *
 * @return false if the hub has no say over this channel: it is not one of ours, or no board has
 *         been seen since startup. The caller may then use another source. Once a board has been
 *         seen this returns true even while it is lost, with @p valid false, so a failing sensor
 *         is shown as failed rather than silently replaced.
 */
bool sensor_hub_read(const char *channel, const char *unit, float *value, bool *valid);

/** @brief The calibration in use. */
void sensor_hub_get_cal(sensor_hub_cal_t *out);

/**
 * @brief Apply new calibration immediately. Values are clamped to sane ranges.
 *
 * Switching between absolute and gauge resets the stored zero to that reference's default. Any
 * change to the transfer function drops the zero in use back to the stored one and runs the
 * auto-zero again, since a zero taken through the old function no longer means anything.
 *
 * Not persisted until sensor_hub_save_cal(), so a stepper can apply every tap and save once on
 * release.
 */
void sensor_hub_set_cal(const sensor_hub_cal_t *cal);

/**
 * @brief Write the calibration to NVS if it has changed.
 *
 * Call from a task with an internal-RAM stack (the UI task is fine); flash writes are not
 * allowed from the sensor task's PSRAM stack.
 */
esp_err_t sensor_hub_save_cal(void);

/**
 * @brief The OBD Display's barometric pressure, kPa absolute, as its beacon carried it.
 *
 * While one has arrived in the last SENSOR_HUB_BARO_FRESH_MS, an absolute sensor's boost is MAP
 * minus this instead of minus the zero, so the gauge reads boost against the same atmosphere as the
 * display (docs/networking.md, "The OBD Display link"). Once they stop, the zero (auto-zero or
 * stored) takes over again. A gauge-reference sensor ignores it. Out-of-range values are dropped.
 * Safe from any task.
 */
void sensor_hub_set_baro(float kpa);

/** How long a barometric pressure from the display stays in use without a new one. */
#define SENSOR_HUB_BARO_FRESH_MS 5000

/**
 * @brief Take the current MAP reading as atmospheric: boost reads zero from here on.
 *
 * Refused unless the board is online, MAP is valid and the reading is plausibly at rest:
 * atmospheric for an absolute sensor, near 0 for a gauge one (so a tap while under boost cannot
 * set a wildly wrong zero). Saves on success.
 *
 * @param msg Filled with a one-line result for the user.
 */
esp_err_t sensor_hub_zero_boost(char *msg, size_t msg_len);

/**
 * @brief Trim MAP so it reads @p scale × MAP + @p offset_kpa from here on, and save.
 *
 * For a fit against a reference such as the OBD Display's MAP from the engine computer
 * (`POST /api/sensors/map-trim`, docs/networking.md). Only the transfer function and the zero
 * change, so every other calibration value (EGT offset, dividers, smoothing) is kept: the trim is
 * applied to the calibration in use and the stored blob keeps its layout and version. The zero in
 * use and the stored one are carried through the same trim, so boost does not jump and no auto-zero
 * is needed. For a gauge-reference sensor the offset is not used, since its zero absorbs any offset;
 * the scale is applied about the zero.
 *
 * @param msg Filled with a one-line result for the user.
 * @return ESP_ERR_INVALID_ARG if the trim is out of range or the transfer function cannot hold it.
 */
esp_err_t sensor_hub_trim_map(float scale, float offset_kpa, char *msg, size_t msg_len);

/**
 * @brief Ask the sensor task to scan the whole bus for devices, once, at its next tick.
 *
 * The result lands in the snapshot's i2c_found. The task also scans once at startup. Costs a few
 * tens of milliseconds of sampling, so it is for diagnostics, not for a timer.
 */
void sensor_hub_request_scan(void);

/** @brief True if @p addr ACKed in the snapshot's last scan. */
static inline bool sensor_hub_scan_found(const sensor_hub_snapshot_t *snap, uint8_t addr)
{
    return addr < 128 && (snap->i2c_found[addr >> 3] & (1u << (addr & 7))) != 0;
}

/** @brief Short user-facing word for a state, e.g. "online". */
const char *sensor_hub_state_str(sensor_hub_state_t state);

#ifdef __cplusplus
}
#endif
