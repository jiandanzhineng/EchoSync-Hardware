#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_KEEPALIVE_BOOT_WINDOW_MS        (180000ULL)
#define BLE_KEEPALIVE_DISCONNECT_GRACE_MS   (30000ULL)
#define BLE_KEEPALIVE_IDLE_TIMEOUT_MS       (600000ULL)

/* Battery-mode advertising interval in 0.625 ms units: 100 ms ~ 150 ms */
#define BLE_KEEPALIVE_BATTERY_ADV_ITVL_MIN  (160U)
#define BLE_KEEPALIVE_BATTERY_ADV_ITVL_MAX  (240U)

typedef enum {
    BLE_KEEPALIVE_MODE_SLEEP_FORCED = 0,
    BLE_KEEPALIVE_MODE_USB,
    BLE_KEEPALIVE_MODE_BOOT_WINDOW,
    BLE_KEEPALIVE_MODE_BATTERY_CONNECTED,
    BLE_KEEPALIVE_MODE_DISCONNECT_GRACE,
    BLE_KEEPALIVE_MODE_IDLE_TIMEOUT,
    BLE_KEEPALIVE_MODE_BATTERY_IDLE,
} ble_keepalive_mode_t;

typedef struct {
    bool sleep_pending;
    bool usb_present;
    bool connected;
    uint64_t now_ms;
    uint64_t boot_ready_ms;
    bool boot_ready_valid;
    uint64_t last_activity_ms;
    uint64_t disconnect_grace_until_ms;
} ble_keepalive_input_t;

typedef struct {
    ble_keepalive_mode_t mode;
    bool should_disconnect;
    bool should_advertise;
    bool use_battery_adv_interval;
    bool clear_disconnect_grace;
    uint32_t remaining_ms;
} ble_keepalive_decision_t;

static inline const char *ble_keepalive_mode_name(ble_keepalive_mode_t mode)
{
    switch (mode) {
    case BLE_KEEPALIVE_MODE_SLEEP_FORCED:
        return "sleep_forced";
    case BLE_KEEPALIVE_MODE_USB:
        return "usb";
    case BLE_KEEPALIVE_MODE_BOOT_WINDOW:
        return "boot_window";
    case BLE_KEEPALIVE_MODE_BATTERY_CONNECTED:
        return "battery_connected";
    case BLE_KEEPALIVE_MODE_DISCONNECT_GRACE:
        return "disconnect_grace";
    case BLE_KEEPALIVE_MODE_IDLE_TIMEOUT:
        return "idle_timeout";
    case BLE_KEEPALIVE_MODE_BATTERY_IDLE:
    default:
        return "battery_idle";
    }
}

static inline uint64_t ble_keepalive_compute_disconnect_grace_until(
    uint64_t now_ms,
    bool usb_present,
    bool sleep_pending,
    bool suppress_grace)
{
    if (usb_present || sleep_pending || suppress_grace) {
        return 0;
    }
    return now_ms + BLE_KEEPALIVE_DISCONNECT_GRACE_MS;
}

static inline ble_keepalive_decision_t ble_keepalive_evaluate(
    const ble_keepalive_input_t *in)
{
    ble_keepalive_decision_t out;
    out.mode = BLE_KEEPALIVE_MODE_BATTERY_IDLE;
    out.should_disconnect = false;
    out.should_advertise = false;
    out.use_battery_adv_interval = true;
    out.clear_disconnect_grace = false;
    out.remaining_ms = 0;

    if (!in) {
        return out;
    }

    /* 1. Highest priority: low-battery / sleep pending immediately stops BLE. */
    if (in->sleep_pending) {
        out.mode = BLE_KEEPALIVE_MODE_SLEEP_FORCED;
        out.should_disconnect = in->connected;
        out.should_advertise = false;
        out.use_battery_adv_interval = true;
        out.clear_disconnect_grace = true;
        return out;
    }

    /* 2. USB present: keep fast advertising whenever not connected. */
    if (in->usb_present) {
        out.mode = BLE_KEEPALIVE_MODE_USB;
        out.should_disconnect = false;
        out.should_advertise = !in->connected;
        out.use_battery_adv_interval = false;
        out.clear_disconnect_grace = (in->disconnect_grace_until_ms != 0);
        return out;
    }

    /* 3. Battery mode, connected: keep alive until 10-minute idle timeout. */
    if (in->connected) {
        uint64_t idle_elapsed_ms = 0;
        if (in->now_ms >= in->last_activity_ms) {
            idle_elapsed_ms = in->now_ms - in->last_activity_ms;
        }
        if (idle_elapsed_ms >= BLE_KEEPALIVE_IDLE_TIMEOUT_MS) {
            out.mode = BLE_KEEPALIVE_MODE_IDLE_TIMEOUT;
            out.should_disconnect = true;
            out.should_advertise = false;
            out.use_battery_adv_interval = true;
            out.clear_disconnect_grace = true;
            out.remaining_ms = 0;
            return out;
        }
        out.mode = BLE_KEEPALIVE_MODE_BATTERY_CONNECTED;
        out.should_disconnect = false;
        out.should_advertise = false;
        out.use_battery_adv_interval = true;
        out.clear_disconnect_grace = (in->disconnect_grace_until_ms != 0);
        out.remaining_ms = (uint32_t)(BLE_KEEPALIVE_IDLE_TIMEOUT_MS - idle_elapsed_ms);
        return out;
    }

    /* 4. Battery mode, disconnected: allow boot window (180s). */
    if (in->boot_ready_valid) {
        uint64_t boot_elapsed_ms = 0;
        if (in->now_ms >= in->boot_ready_ms) {
            boot_elapsed_ms = in->now_ms - in->boot_ready_ms;
        }
        if (boot_elapsed_ms < BLE_KEEPALIVE_BOOT_WINDOW_MS) {
            out.mode = BLE_KEEPALIVE_MODE_BOOT_WINDOW;
            out.should_disconnect = false;
            out.should_advertise = true;
            out.use_battery_adv_interval = true;
            out.clear_disconnect_grace = false;
            out.remaining_ms = (uint32_t)(BLE_KEEPALIVE_BOOT_WINDOW_MS - boot_elapsed_ms);
            return out;
        }
    }

    /* 5. Battery mode, disconnected: allow disconnect grace window (30s). */
    if (in->disconnect_grace_until_ms != 0 && in->now_ms < in->disconnect_grace_until_ms) {
        out.mode = BLE_KEEPALIVE_MODE_DISCONNECT_GRACE;
        out.should_disconnect = false;
        out.should_advertise = true;
        out.use_battery_adv_interval = true;
        out.clear_disconnect_grace = false;
        out.remaining_ms = (uint32_t)(in->disconnect_grace_until_ms - in->now_ms);
        return out;
    }

    /* 6. Battery mode, no window active: stay idle to save power. */
    out.mode = BLE_KEEPALIVE_MODE_BATTERY_IDLE;
    out.should_disconnect = false;
    out.should_advertise = false;
    out.use_battery_adv_interval = true;
    out.clear_disconnect_grace = (in->disconnect_grace_until_ms != 0);
    out.remaining_ms = 0;
    return out;
}

#ifdef __cplusplus
}
#endif
