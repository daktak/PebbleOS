/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>

#include <pbl/bluetooth/gatts.h>
#include <pbl/bluetooth/hrm_service.h>
#include <pbl/logging/logging.h>

#include <host/ble_gap.h>
#include <host/ble_gatt.h>
#include <host/ble_hs.h>
#include <os/os_mbuf.h>

#include "hrm_service.h"

PBL_LOG_MODULE_DECLARE(bt, CONFIG_BT_LOG_LEVEL);

// BLE Heart Rate Service UUIDs
#define BLE_SVC_HRS_UUID16                    0x180D
#define BLE_SVC_HRS_CHR_UUID16_MEASUREMENT     0x2A37
#define BLE_SVC_HRS_CHR_UUID16_BODY_SENSOR_LOC 0x2A38

// Heart Rate Measurement format flags (BLUETOOTH SPEC Vol 3, Part G, §3.106)
#define HRM_FLAG_FORMAT_UINT8       0x00
#define HRM_FLAG_FORMAT_UINT16      0x01
#define HRM_FLAG_SENSOR_CONTACT_DET 0x04
#define HRM_FLAG_SENSOR_CONTACT_SUP 0x02

// Body Sensor Location values
#define HRM_BODY_SENSOR_LOC_WRIST 0x02

// Saved value handle for the HRM Measurement characteristic (set at registration)
static uint16_t s_hrm_measurement_val_handle;

static const uint8_t s_body_sensor_loc = HRM_BODY_SENSOR_LOC_WRIST;

static int prv_hrs_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg) {
  int rc;

  if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
    uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);
    if (uuid16 == BLE_SVC_HRS_CHR_UUID16_BODY_SENSOR_LOC) {
      rc = os_mbuf_append(ctxt->om, &s_body_sensor_loc, sizeof(s_body_sensor_loc));
      return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
  }

  return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_hrs_svc[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(BLE_SVC_HRS_UUID16),
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {
                    // Heart Rate Measurement: notify only
                    .uuid = BLE_UUID16_DECLARE(BLE_SVC_HRS_CHR_UUID16_MEASUREMENT),
                    .access_cb = prv_hrs_access,
                    .val_handle = &s_hrm_measurement_val_handle,
                    .flags = BLE_GATT_CHR_F_NOTIFY,
                },
                {
                    // Body Sensor Location: read only
                    .uuid = BLE_UUID16_DECLARE(BLE_SVC_HRS_CHR_UUID16_BODY_SENSOR_LOC),
                    .access_cb = prv_hrs_access,
                    .flags = BLE_GATT_CHR_F_READ,
                },
                {0},
            },
    },
    {0},
};

uint16_t hrm_service_measurement_val_handle(void) {
  return s_hrm_measurement_val_handle;
}

static void prv_handle_subscribe_event(struct ble_gap_event *event) {
  if (event->subscribe.attr_handle != s_hrm_measurement_val_handle) {
    return;
  }

  // NimBLE reports CCCD writes using the characteristic value handle.
  const bool is_subscribed = (bool)event->subscribe.cur_notify;

  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(event->subscribe.conn_handle, &desc) != 0) {
    PBL_LOG_WRN("HRM subscribe: conn %u not found", event->subscribe.conn_handle);
    return;
  }

  ble_addr_t device = desc.peer_id_addr;
  pbl_bt_cb_hrm_service_update_subscription(&device, is_subscribed);
}

static int prv_handle_gap_event(struct ble_gap_event *event, void *arg) {
  switch (event->type) {
    case BLE_GAP_EVENT_SUBSCRIBE:
      prv_handle_subscribe_event(event);
      break;
    default:
      break;
  }
  return 0;
}

static struct ble_gap_event_listener s_gap_event_listener;

static int prv_add(void) {
  int rc;

  rc = pbl_bt_gatts_add(s_hrs_svc);
  if (rc != 0) {
    PBL_LOG_ERR("Failed to add Heart Rate Service: %d", rc);
    return rc;
  }

  // Called on every pbl_bt_start, but the listener list is only cleared on
  // nimble_port_init, so tolerate EALREADY.
  rc = ble_gap_event_listener_register(&s_gap_event_listener, prv_handle_gap_event, nullptr);
  if (rc != 0 && rc != BLE_HS_EALREADY) {
    PBL_LOG_ERR("Failed to register Heart Rate Service GAP listener: 0x%04x", (uint16_t)rc);
    return -EIO;
  }

  return 0;
}

PBL_BT_GATTS_SERVICE_DEFINE(hrm, 50, prv_add);

bool pbl_bt_is_hrm_service_supported(void) {
  return true;
}

void pbl_bt_hrm_service_enable(bool enable) {
  // Service is always registered; enable/disable handled via advertising + CCCD.
}

//! The handle of the connection to @p addr, or BLE_HS_CONN_HANDLE_NONE.
static uint16_t prv_conn_handle_for_addr(const ble_addr_t *addr) {
  for (uint16_t handle = 0; handle < MYNEWT_VAL(BLE_MAX_CONNECTIONS); handle++) {
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(handle, &desc) == 0 && ble_addr_cmp(&desc.peer_id_addr, addr) == 0) {
      return handle;
    }
  }
  return BLE_HS_CONN_HANDLE_NONE;
}

void pbl_bt_hrm_service_handle_measurement(
    const struct pbl_bt_hrm_service_measurement *measurement,
    const ble_addr_t *permitted_devices, size_t num_permitted_devices) {
  if (num_permitted_devices == 0) {
    return;
  }

  // Pack Heart Rate Measurement value per BLUETOOTH SPEC Vol 3, Part G, §3.106:
  //   Flags (1 octet) + Heart Rate Measurement Value (1 or 2 octets)
  uint8_t hrm_data[3];
  size_t len = 0;
  uint8_t flags = HRM_FLAG_FORMAT_UINT8;
  if (measurement->is_on_wrist) {
    flags |= HRM_FLAG_SENSOR_CONTACT_SUP | HRM_FLAG_SENSOR_CONTACT_DET;
  } else {
    flags |= HRM_FLAG_SENSOR_CONTACT_SUP;
  }
  hrm_data[len++] = flags;
  if (measurement->bpm > UINT8_MAX) {
    hrm_data[0] = flags | HRM_FLAG_FORMAT_UINT16;
    hrm_data[len++] = measurement->bpm & 0xff;
    hrm_data[len++] = measurement->bpm >> 8;
  } else {
    hrm_data[len++] = (uint8_t)measurement->bpm;
  }

  for (size_t i = 0; i < num_permitted_devices; i++) {
    uint16_t conn_handle = prv_conn_handle_for_addr(&permitted_devices[i]);
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE) {
      PBL_LOG_DBG("HRM notify: device not connected, skipping");
      continue;
    }

    int rc = pbl_bt_gatts_notify(conn_handle, s_hrm_measurement_val_handle, hrm_data, len);
    if (rc != 0) {
      PBL_LOG_DBG("HRM notify: failed for conn_handle=%u rc=%d", conn_handle, rc);
    }
  }
}
