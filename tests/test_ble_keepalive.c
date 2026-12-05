#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ble_keepalive_policy.h"

static void test_usb_mode(void)
{
    ble_keepalive_input_t in = {
        .sleep_pending = false,
        .usb_present = true,
        .connected = false,
        .now_ms = 500000,
        .boot_ready_ms = 1000,
        .boot_ready_valid = true,
        .last_activity_ms = 0,
        .disconnect_grace_until_ms = 520000,
    };
    ble_keepalive_decision_t d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_USB);
    assert(!d.should_disconnect);
    assert(d.should_advertise);
    assert(!d.use_battery_adv_interval);
    assert(d.clear_disconnect_grace);

    in.connected = true;
    in.disconnect_grace_until_ms = 0;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_USB);
    assert(!d.should_disconnect);
    assert(!d.should_advertise);
    assert(!d.use_battery_adv_interval);
    printf("[PASS] test_usb_mode\n");
}

static void test_boot_window(void)
{
    ble_keepalive_input_t in = {
        .sleep_pending = false,
        .usb_present = false,
        .connected = false,
        .now_ms = 1000,
        .boot_ready_ms = 1000,
        .boot_ready_valid = true,
        .last_activity_ms = 0,
        .disconnect_grace_until_ms = 0,
    };

    ble_keepalive_decision_t d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BOOT_WINDOW);
    assert(d.should_advertise);
    assert(!d.should_disconnect);
    assert(d.use_battery_adv_interval);
    assert(d.remaining_ms == BLE_KEEPALIVE_BOOT_WINDOW_MS);

    in.now_ms = 1000 + BLE_KEEPALIVE_BOOT_WINDOW_MS - 1;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BOOT_WINDOW);
    assert(d.should_advertise);
    assert(d.remaining_ms == 1);

    in.now_ms = 1000 + BLE_KEEPALIVE_BOOT_WINDOW_MS;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BATTERY_IDLE);
    assert(!d.should_advertise);
    assert(!d.should_disconnect);
    assert(d.remaining_ms == 0);
    printf("[PASS] test_boot_window\n");
}

static void test_battery_connected_and_idle_timeout(void)
{
    ble_keepalive_input_t in = {
        .sleep_pending = false,
        .usb_present = false,
        .connected = true,
        .now_ms = 250000, /* past 180s boot window */
        .boot_ready_ms = 1000,
        .boot_ready_valid = true,
        .last_activity_ms = 100000,
        .disconnect_grace_until_ms = 0,
    };

    /* Connected past boot window, within 600s idle limit -> keep alive */
    ble_keepalive_decision_t d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BATTERY_CONNECTED);
    assert(!d.should_disconnect);
    assert(!d.should_advertise);
    assert(d.remaining_ms == BLE_KEEPALIVE_IDLE_TIMEOUT_MS - 150000);

    /* 1ms before 600s idle timeout -> still connected */
    in.now_ms = 100000 + BLE_KEEPALIVE_IDLE_TIMEOUT_MS - 1;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BATTERY_CONNECTED);
    assert(!d.should_disconnect);
    assert(d.remaining_ms == 1);

    /* GATT read/write refreshes last_activity_ms -> extends another 600s */
    in.last_activity_ms = in.now_ms;
    in.now_ms += 300000;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BATTERY_CONNECTED);
    assert(!d.should_disconnect);
    assert(d.remaining_ms == 300000);

    /* Reach 600s idle timeout -> disconnect and suppress grace */
    in.now_ms = in.last_activity_ms + BLE_KEEPALIVE_IDLE_TIMEOUT_MS;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_IDLE_TIMEOUT);
    assert(d.should_disconnect);
    assert(!d.should_advertise);
    assert(d.clear_disconnect_grace);

    /* Idle-timeout disconnect must NOT open a 30s grace window */
    uint64_t grace_until = ble_keepalive_compute_disconnect_grace_until(
        in.now_ms, false, false, true);
    assert(grace_until == 0);

    /* After disconnect completes, immediately battery idle (no advertising) */
    in.connected = false;
    in.disconnect_grace_until_ms = grace_until;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BATTERY_IDLE);
    assert(!d.should_advertise);
    printf("[PASS] test_battery_connected_and_idle_timeout\n");
}

static void test_disconnect_grace(void)
{
    uint64_t disconnect_ms = 300000;
    uint64_t grace_until = ble_keepalive_compute_disconnect_grace_until(
        disconnect_ms, false, false, false);
    assert(grace_until == disconnect_ms + BLE_KEEPALIVE_DISCONNECT_GRACE_MS);

    ble_keepalive_input_t in = {
        .sleep_pending = false,
        .usb_present = false,
        .connected = false,
        .now_ms = disconnect_ms,
        .boot_ready_ms = 1000,
        .boot_ready_valid = true,
        .last_activity_ms = 290000,
        .disconnect_grace_until_ms = grace_until,
    };

    ble_keepalive_decision_t d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_DISCONNECT_GRACE);
    assert(d.should_advertise);
    assert(d.use_battery_adv_interval);
    assert(d.remaining_ms == BLE_KEEPALIVE_DISCONNECT_GRACE_MS);

    in.now_ms = grace_until - 1;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_DISCONNECT_GRACE);
    assert(d.should_advertise);
    assert(d.remaining_ms == 1);

    in.now_ms = grace_until;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BATTERY_IDLE);
    assert(!d.should_advertise);
    assert(d.clear_disconnect_grace);

    /* Disconnect at 170s inside boot window -> grace extends to 200s past 180s boot window */
    uint64_t disc_in_boot = 171000;
    in.disconnect_grace_until_ms = ble_keepalive_compute_disconnect_grace_until(
        disc_in_boot, false, false, false);
    in.now_ms = 185000; /* past 1000 + 180000 = 181000 */
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_DISCONNECT_GRACE);
    assert(d.should_advertise);
    assert(d.remaining_ms == (disc_in_boot + BLE_KEEPALIVE_DISCONNECT_GRACE_MS) - 185000);
    printf("[PASS] test_disconnect_grace\n");
}

static void test_usb_unplug_transitions(void)
{
    /* Case A: Unplug while connected (even after long USB session) -> reset idle timer & keep link */
    ble_keepalive_input_t in = {
        .sleep_pending = false,
        .usb_present = false,
        .connected = true,
        .now_ms = 900000,
        .boot_ready_ms = 1000,
        .boot_ready_valid = true,
        .last_activity_ms = 900000, /* control task refreshes on USB true->false edge */
        .disconnect_grace_until_ms = 0,
    };
    ble_keepalive_decision_t d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BATTERY_CONNECTED);
    assert(!d.should_disconnect);
    assert(d.remaining_ms == BLE_KEEPALIVE_IDLE_TIMEOUT_MS);

    /* Case B: Unplug while disconnected & past boot window -> stop advertising immediately */
    in.connected = false;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BATTERY_IDLE);
    assert(!d.should_advertise);

    /* Case C: Unplug while disconnected & still inside boot window -> battery adv interval */
    in.now_ms = 60000;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_BOOT_WINDOW);
    assert(d.should_advertise);
    assert(d.use_battery_adv_interval);
    printf("[PASS] test_usb_unplug_transitions\n");
}

static void test_sleep_pending_highest_priority(void)
{
    /* Even with USB present and connected, sleep_pending forces disconnect & stop adv */
    ble_keepalive_input_t in = {
        .sleep_pending = true,
        .usb_present = true,
        .connected = true,
        .now_ms = 5000,
        .boot_ready_ms = 1000,
        .boot_ready_valid = true,
        .last_activity_ms = 5000,
        .disconnect_grace_until_ms = 35000,
    };
    ble_keepalive_decision_t d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_SLEEP_FORCED);
    assert(d.should_disconnect);
    assert(!d.should_advertise);
    assert(d.clear_disconnect_grace);

    /* Sleep pending while disconnected in boot window / grace -> no advertising, no grace */
    in.usb_present = false;
    in.connected = false;
    d = ble_keepalive_evaluate(&in);
    assert(d.mode == BLE_KEEPALIVE_MODE_SLEEP_FORCED);
    assert(!d.should_disconnect);
    assert(!d.should_advertise);
    assert(d.clear_disconnect_grace);

    uint64_t grace = ble_keepalive_compute_disconnect_grace_until(5000, false, true, false);
    assert(grace == 0);
    printf("[PASS] test_sleep_pending_highest_priority\n");
}

int main(void)
{
    assert(BLE_KEEPALIVE_BOOT_WINDOW_MS == 180000ULL);
    assert(BLE_KEEPALIVE_DISCONNECT_GRACE_MS == 30000ULL);
    assert(BLE_KEEPALIVE_IDLE_TIMEOUT_MS == 600000ULL);
    assert(BLE_KEEPALIVE_BATTERY_ADV_ITVL_MIN == 160U);
    assert(BLE_KEEPALIVE_BATTERY_ADV_ITVL_MAX == 240U);

    test_usb_mode();
    test_boot_window();
    test_battery_connected_and_idle_timeout();
    test_disconnect_grace();
    test_usb_unplug_transitions();
    test_sleep_pending_highest_priority();
    printf("ALL BLE KEEPALIVE C TESTS PASSED!\n");
    return 0;
}
