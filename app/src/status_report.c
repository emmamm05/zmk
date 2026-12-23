/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Status report: what the keyboard is doing, readable and notified over a
 * vendor GATT service, so a companion app on the host can show it. It never
 * carries other key presses or key positions, and it accepts no writes. Active
 * modifiers go only to the host being typed on, which receives them as part of
 * the key presses anyway.
 *
 * Service f5a3d6c0-6b0e-4d0c-9a53-2f1c8e7b4a10
 * Status  f5a3d6c1-6b0e-4d0c-9a53-2f1c8e7b4a10 (read, notify; encrypted only)
 *
 * Value, 12 bytes, little-endian. Hosts must accept a longer value and ignore
 * what they don't know; `version` changes only if existing fields do.
 *
 *   0  u8   version         1
 *   1  u8   flags           STATUS_FLAG_* below
 *   2  u8   layer           highest active layer
 *   3  u32  layers          bitmask of active layers (bit 0, the default
 *                           layer, may be clear although it is always active)
 *   7  u8   active_profile  selected Bluetooth profile, from 0
 *   8  u8   host_profile    the profile of the host reading this, 0xFF unknown
 *   9  u8   battery         percent, central half
 *  10  u8   battery_peripheral  percent, 0xFF unknown or not connected
 *  11  u8   modifiers       held or sticky, as in a HID report (bit 0 left Ctrl
 *                           ... bit 7 right GUI); 0 unless this host is being
 *                           typed on. Absent from the first firmware versions.
 *
 * The value differs per connection (host_profile), so each host is notified on
 * its own rather than with a broadcast. A host is being typed on when the
 * output is Bluetooth and active_profile == host_profile.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include <zmk/battery.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/keys.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/caps_word_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/layer_state_changed.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
#include <zmk/split/central.h>
#endif

#define STATUS_VERSION 1

#define STATUS_FLAG_OUTPUT_BLE BIT(0)           // clear: output is USB
#define STATUS_FLAG_PROFILE_CONNECTED BIT(1)    // the active profile's host is connected
#define STATUS_FLAG_PROFILE_OPEN BIT(2)         // the active profile has no host paired
#define STATUS_FLAG_PERIPHERAL_CONNECTED BIT(3) // the other half is connected
#define STATUS_FLAG_CAPS_WORD BIT(4)

#define STATUS_UNKNOWN 0xFF

#define STATUS_SERVICE_UUID                                                                        \
    BT_UUID_128_ENCODE(0xf5a3d6c0, 0x6b0e, 0x4d0c, 0x9a53, 0x2f1c8e7b4a10)
#define STATUS_CHAR_UUID                                                                           \
    BT_UUID_128_ENCODE(0xf5a3d6c1, 0x6b0e, 0x4d0c, 0x9a53, 0x2f1c8e7b4a10)

static struct bt_uuid_128 service_uuid = BT_UUID_INIT_128(STATUS_SERVICE_UUID);
static struct bt_uuid_128 char_uuid = BT_UUID_INIT_128(STATUS_CHAR_UUID);

struct status_report {
    uint8_t version;
    uint8_t flags;
    uint8_t layer;
    uint32_t layers;
    uint8_t active_profile;
    uint8_t host_profile;
    uint8_t battery;
    uint8_t battery_peripheral;
    uint8_t modifiers;
} __packed;

// The default ATT MTU leaves 20 bytes for a notification.
BUILD_ASSERT(sizeof(struct status_report) == 12, "status report layout changed");

static atomic_t caps_word_active;

static struct status_report build_report(struct bt_conn *conn) {
    int host_profile = zmk_ble_profile_index(bt_conn_get_dst(conn));

    struct status_report report = {
        .version = STATUS_VERSION,
        .layer = zmk_keymap_highest_layer_active(),
        .layers = sys_cpu_to_le32(zmk_keymap_layer_state()),
        .active_profile = zmk_ble_active_profile_index(),
        .host_profile = host_profile < 0 ? STATUS_UNKNOWN : host_profile,
        .battery = zmk_battery_state_of_charge(),
        .battery_peripheral = STATUS_UNKNOWN,
    };

    if (zmk_endpoints_selected().transport == ZMK_TRANSPORT_BLE) {
        report.flags |= STATUS_FLAG_OUTPUT_BLE;
        if (host_profile >= 0 && host_profile == zmk_ble_active_profile_index()) {
            report.modifiers = zmk_hid_get_explicit_mods();
        }
    }
    if (zmk_ble_active_profile_is_open()) {
        report.flags |= STATUS_FLAG_PROFILE_OPEN;
    } else if (zmk_ble_active_profile_is_connected()) {
        report.flags |= STATUS_FLAG_PROFILE_CONNECTED;
    }
    if (atomic_get(&caps_word_active)) {
        report.flags |= STATUS_FLAG_CAPS_WORD;
    }

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    uint8_t level;
    if (zmk_split_central_get_peripheral_battery_level(0, &level) == 0) {
        report.flags |= STATUS_FLAG_PERIPHERAL_CONNECTED;
        // 0 until the first reading arrives.
        report.battery_peripheral = level > 0 ? level : STATUS_UNKNOWN;
    }
#endif

    return report;
}

static ssize_t read_status(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                           uint16_t len, uint16_t offset) {
    struct status_report report = build_report(conn);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &report, sizeof(report));
}

static void status_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value) {
    LOG_DBG("Status report notifications %s", value == BT_GATT_CCC_NOTIFY ? "on" : "off");
}

BT_GATT_SERVICE_DEFINE(status_report_svc, BT_GATT_PRIMARY_SERVICE(&service_uuid),
                       BT_GATT_CHARACTERISTIC(&char_uuid.uuid,
                                              BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                                              BT_GATT_PERM_READ_ENCRYPT, read_status, NULL, NULL),
                       BT_GATT_CCC(status_ccc_changed,
                                   BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT));

// Index of the characteristic value attribute in status_report_svc.attrs.
#define STATUS_VALUE_ATTR 2

static void notify_host(struct bt_conn *conn, void *data) {
    const struct bt_gatt_attr *attr = &status_report_svc.attrs[STATUS_VALUE_ATTR];
    struct bt_conn_info info;

    // Hosts only: the link to the other half has the central role. Subscription
    // and encryption are checked here because the board configuration may turn
    // off CONFIG_BT_GATT_ENFORCE_SUBSCRIPTION.
    if (bt_conn_get_info(conn, &info) != 0 || info.role != BT_CONN_ROLE_PERIPHERAL ||
        info.state != BT_CONN_STATE_CONNECTED || bt_conn_get_security(conn) < BT_SECURITY_L2 ||
        !bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
        return;
    }

    struct status_report report = build_report(conn);
    int err = bt_gatt_notify(conn, attr, &report, sizeof(report));
    if (err) {
        LOG_DBG("Failed to notify status report: %d", err);
    }
}

// Sending can block while Bluetooth buffers are full, so it gets a thread of
// its own, below the priority of the one sending key presses.
K_THREAD_STACK_DEFINE(status_q_stack, CONFIG_ZMK_STATUS_REPORT_THREAD_STACK_SIZE);
static struct k_work_q status_work_q;

static void status_work_cb(struct k_work *work) {
    bt_conn_foreach(BT_CONN_TYPE_LE, notify_host, NULL);
}
static K_WORK_DELAYABLE_DEFINE(status_work, status_work_cb);

static int status_report_listener(const zmk_event_t *eh) {
    // Only modifiers are reported, so other keys must not trigger a report:
    // its timing would give away that a key was pressed.
    const struct zmk_keycode_state_changed *keycode = as_zmk_keycode_state_changed(eh);
    if (keycode && !is_mod(keycode->usage_page, keycode->keycode)) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_caps_word_state_changed *caps_word = as_zmk_caps_word_state_changed(eh);
    if (caps_word) {
        atomic_set(&caps_word_active, caps_word->active);
    }

    // Changes arrive in bursts (switching profile changes the endpoint too);
    // the short delay sends one report for them, holding the final state.
    k_work_schedule_for_queue(&status_work_q, &status_work,
                              K_MSEC(CONFIG_ZMK_STATUS_REPORT_DELAY_MS));
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(status_report, status_report_listener);
ZMK_SUBSCRIPTION(status_report, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(status_report, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(status_report, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(status_report, zmk_battery_state_changed);
ZMK_SUBSCRIPTION(status_report, zmk_caps_word_state_changed);
ZMK_SUBSCRIPTION(status_report, zmk_keycode_state_changed);
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
ZMK_SUBSCRIPTION(status_report, zmk_peripheral_battery_state_changed);
#endif

static int status_report_init(void) {
    static const struct k_work_queue_config queue_config = {.name = "Status Report"};
    k_work_queue_start(&status_work_q, status_q_stack, K_THREAD_STACK_SIZEOF(status_q_stack),
                       CONFIG_ZMK_STATUS_REPORT_THREAD_PRIORITY, &queue_config);
    return 0;
}

// Before the listeners can fire: a queue must be started before it is used.
SYS_INIT(status_report_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
