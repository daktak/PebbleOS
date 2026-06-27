/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/bluetooth/hrm_service.h>
#include <host/ble_gap.h>
#include <pbl/kernel/assert.h>
#include <pbl/kernel/malloc.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>
#include <pbl/services/activity/activity.h>
#include <pbl/services/bluetooth/ble_hrm.h>
#include <pbl/util/list.h>
#include <pbl/util/size.h>

#include <applib/event_service_client.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <kernel/event_loop.h>
#include <kernel/events.h>
#include <pebble/services/activity/workout_service.h>
#include <pebble/services/bluetooth/advertising.h>

PBL_LOG_MODULE_DECLARE(service_bluetooth, CONFIG_SERVICE_BLUETOOTH_LOG_LEVEL);

#define BLE_HRM_UPDATE_INTERVAL_SEC (1)

//! One peer connected to the Heart Rate Service.
typedef struct {
  bool used;
  uint16_t conn_handle;
  ble_addr_t addr;
  //! Whether the peer subscribed to the Heart Rate Measurement characteristic.
  bool is_subscribed;
} HrmPeer;

typedef struct BLEHRMSharingRequest {
  ble_addr_t addr;
} BLEHRMSharingRequest;

static bool s_ble_hrm_is_inited;
static int s_ble_hrm_subscription_count;
static struct pbl_wallclock_work s_ble_hrm_timer;
static EventServiceInfo s_ble_hrm_event_info;

static PBL_MUTEX_DEFINE(s_lock);
static HrmPeer s_peers[2];

typedef enum {
  HrmSharingPermission_Unknown,
  HrmSharingPermission_Granted,
  HrmSharingPermission_Declined,
} HrmSharingPermission;

typedef struct BLEHRMSharingPermission {
  ListNode node;
  ble_addr_t addr;

  //! Whether the user has confirmed that sharing HRM data to this device is permitted.
  HrmSharingPermission permission;
} BLEHRMSharingPermission;

static BLEHRMSharingPermission *s_permissions_head;

bool ble_hrm_is_supported_and_enabled(void) {
  return (sys_hrm_manager_is_hrm_present() && activity_prefs_ble_hrm_sharing_is_enabled());
}

static void prv_reset_subscriptions(void);
static void prv_update_subscription(HrmPeer *peer, bool is_subscribed);

static HrmPeer *prv_peer_find(uint16_t conn_handle) {
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
    if (s_peers[i].used && s_peers[i].conn_handle == conn_handle) {
      return &s_peers[i];
    }
  }
  return nullptr;
}

static HrmPeer *prv_peer_get(uint16_t conn_handle) {
  HrmPeer *peer = prv_peer_find(conn_handle);
  if (peer) {
    return peer;
  }
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
    if (!s_peers[i].used) {
      s_peers[i] = (HrmPeer){.used = true, .conn_handle = conn_handle};
      return &s_peers[i];
    }
  }
  PBL_ASSERTN(false);
  return nullptr;
}

static void prv_peer_remove(uint16_t conn_handle) {
  HrmPeer *peer = prv_peer_find(conn_handle);
  if (peer) {
    *peer = (HrmPeer){};
  }
}

static bool prv_free_permission_for_each_cb(ListNode *node, void *unused) {
  pbl_free(node);
  return true; // continue iteration
}

static void prv_free_all_permissions(void) {
  list_foreach((ListNode *)s_permissions_head, prv_free_permission_for_each_cb, nullptr);
  s_permissions_head = nullptr;
}

static bool prv_find_permission_by_device_filter_cb(ListNode *found_node, void *data) {
  const ble_addr_t *device = data;
  BLEHRMSharingPermission *permission = (BLEHRMSharingPermission *)found_node;
  return ble_addr_cmp(device, &permission->addr) == 0;
}

static BLEHRMSharingPermission *prv_find_permission_by_device(
    const ble_addr_t *device) {
  return (BLEHRMSharingPermission *)list_find(
      (ListNode *)s_permissions_head, prv_find_permission_by_device_filter_cb, (void *)device);
}

static void prv_upsert_permission(const ble_addr_t *device,
                                  HrmSharingPermission permission) {
  BLEHRMSharingPermission *p = prv_find_permission_by_device(device);
  if (!p) {
    p = pbl_zalloc_check(sizeof(*p));
    p->addr = *device;
    s_permissions_head =
        (BLEHRMSharingPermission *)list_prepend((ListNode *)s_permissions_head, (ListNode *)p);
  }
  p->permission = permission;
}

static HrmSharingPermission prv_get_permission_by_device(
    const ble_addr_t *device) {
  BLEHRMSharingPermission *p = prv_find_permission_by_device(device);
  if (!p) {
    return HrmSharingPermission_Unknown;
  }
  return p->permission;
}

void ble_hrm_handle_ble_hrm_sharing_enabled(bool is_enabled) {
  if (!sys_hrm_manager_is_hrm_present()) {
    return;
  }
  PBL_LOG_INFO("BLE HRM sharing prefs updated: is_enabled=%u", is_enabled);

  if (is_enabled && workout_service_is_workout_ongoing()) {
    bt_advertising_set_hrm_sharing(true);
  } else {
    prv_reset_subscriptions();
    bt_advertising_set_hrm_sharing(false);
  }
  pbl_bt_hrm_service_enable(is_enabled);
}

static bool prv_is_sharing(const HrmPeer *peer) {
  return (peer->is_subscribed &&
          (prv_get_permission_by_device(&peer->addr) == HrmSharingPermission_Granted));
}

bool ble_hrm_is_sharing_to_connection(const ble_addr_t *device) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  bool sharing = false;
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
    if (s_peers[i].used && ble_addr_cmp(device, &s_peers[i].addr) == 0) {
      sharing = prv_is_sharing(&s_peers[i]);
      break;
    }
  }
  pbl_mutex_unlock(&s_lock);
  return sharing;
}

bool ble_hrm_is_sharing(void) {
  return (s_ble_hrm_subscription_count > 0);
}

static size_t prv_copy_sharing_devices(ble_addr_t *devices_out,
                                       size_t max_devices) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  size_t count = 0;
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers) && count < max_devices; i++) {
    if (s_peers[i].used && prv_is_sharing(&s_peers[i])) {
      devices_out[count++] = s_peers[i].addr;
    }
  }
  pbl_mutex_unlock(&s_lock);
  return count;
}

static void prv_handle_health_event(PebbleEvent *e, void *context) {
  if (!s_ble_hrm_is_inited) {
    return;
  }
  if (s_ble_hrm_subscription_count == 0) {
    return;
  }
  PBL_ASSERTN(e->type == PEBBLE_HEALTH_SERVICE_EVENT);
  const PebbleHealthEvent *const health_event = &e->health_event;
  if (health_event->type != HealthEventHeartRateUpdate) {
    return;
  }
  const struct pbl_bt_hrm_service_measurement measurement = {
    .bpm = health_event->data.heart_rate_update.current_bpm,
    .is_on_wrist = (health_event->data.heart_rate_update.quality >= HRMQuality_Worst),
  };

  ble_addr_t sharing_to_devices[4];
  const size_t num_devices =
      prv_copy_sharing_devices(sharing_to_devices, PBL_ARRAY_SIZE(sharing_to_devices));
  pbl_bt_hrm_service_handle_measurement(&measurement, sharing_to_devices, num_devices);
}

static void prv_start_hrm_kernel_main(void *unused) {
  PBL_LOG_INFO("BLE HRM sharing started");
  s_ble_hrm_event_info = (EventServiceInfo){
    .type = PEBBLE_HEALTH_SERVICE_EVENT,
    .handler = prv_handle_health_event,
  };
  event_service_client_subscribe(&s_ble_hrm_event_info);
}

static void prv_stop_hrm_kernel_main(void *unused) {
  PBL_LOG_INFO("BLE HRM sharing stopped");
  event_service_client_unsubscribe(&s_ble_hrm_event_info);
}

static void prv_execute_on_kernel_main(CallbackEventCallback cb) {
  if (pebble_task_get_current() != PebbleTask_KernelMain) {
    launcher_task_add_callback(cb, nullptr);
  } else {
    cb(nullptr);
  }
}

static void prv_push_sharing_request_window_kernel_main_cb(void *ctx) {
  ble_hrm_push_sharing_request_window((BLEHRMSharingRequest *)ctx);
}

static void prv_request_sharing_permission(const ble_addr_t *device) {
  PBL_LOG_INFO("Requesting BLE HRM sharing permission");
  BLEHRMSharingRequest *const sharing_request = pbl_zalloc_check(sizeof(*sharing_request));
  sharing_request->addr = *device;
  launcher_task_add_callback(prv_push_sharing_request_window_kernel_main_cb, sharing_request);
}

static void prv_put_sharing_state_updated_event(int subscription_count) {
  // 2 purposes of this event:
  // - refresh the Settings/Bluetooth UI whenever a device (un)subscribes.
  // - present a "Sharing HRM" icon in the Settings app glance.
  PebbleEvent e = {
    .type = PEBBLE_BLE_HRM_SHARING_STATE_UPDATED_EVENT,
    .bluetooth = {
      .le = {
        .hrm_sharing_state = {
          .subscription_count = subscription_count,
        },
      },
    },
  };
  event_put(&e);
}

static void prv_reschedule_popup_timer(void);

static void prv_push_reminder_popup_kernel_main_cb(void *unused) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_ble_hrm_subscription_count > 0) {
    // Reschedule to show again after BLE_HRM_REMINDER_POPUP_DELAY_MINS
    prv_reschedule_popup_timer();
  }
  pbl_mutex_unlock(&s_lock);

  ble_hrm_push_reminder_popup();

  PBL_LOG_INFO("BLE HRM sharing timeout fired!");
}

static void prv_reminder_popup_timer_fn(struct pbl_work *work) {
  prv_execute_on_kernel_main(prv_push_reminder_popup_kernel_main_cb);
}

static void prv_stop_popup_timer(void) {
  if (pbl_wallclock_work_is_running(&s_ble_hrm_timer)) {
    pbl_wallclock_work_stop(&s_ble_hrm_timer);
  }
}

static void prv_reschedule_popup_timer(void) {
  prv_stop_popup_timer();
  pbl_wallclock_work_start(&pbl_sys_workq_high, &s_ble_hrm_timer, 60,
                           BLE_HRM_REMINDER_POPUP_DELAY_MINS);
}

static void prv_update_is_sharing(HrmPeer *peer, bool prev_is_sharing) {
  const bool is_sharing = prv_is_sharing(peer);
  if (is_sharing == prev_is_sharing) {
    return;
  }

  if (is_sharing) {
    if (s_ble_hrm_subscription_count == 0) {
      prv_reschedule_popup_timer();
      prv_execute_on_kernel_main(prv_start_hrm_kernel_main);
    }
    ++s_ble_hrm_subscription_count;
  } else {
    --s_ble_hrm_subscription_count;
    if (s_ble_hrm_subscription_count == 0) {
      prv_stop_popup_timer();
      prv_execute_on_kernel_main(prv_stop_hrm_kernel_main);
    }
  }

  // Emit for every subscription, so Settings/Bluetooth menu can update accordingly.
  prv_put_sharing_state_updated_event(s_ble_hrm_subscription_count);
}

static void prv_update_permission(HrmPeer *peer, HrmSharingPermission permission) {
  if (prv_get_permission_by_device(&peer->addr) == permission) {
    return;
  }
  const bool prev_is_sharing = prv_is_sharing(peer);
  prv_upsert_permission(&peer->addr, permission);
  prv_update_is_sharing(peer, prev_is_sharing);
}

static void prv_disconnect_to_kill_subscription(const HrmPeer *peer) {
  // Unfortunately, GATT does not offer a way to remove a subscription from the server side.
  // Only clients (subscribers) themselves can change the subscription state (write the CCCD).
  // When stopping sharing, we're disconnecting the LE link just to reset the remote subscription
  // state. Yes, a pretty big hammer... :( If we don't do this, the other end will stay subscribed.
  // Then when an app on the phone uses the HRM service "again", there won't be a new CCCD write
  // because the phone was already subscribed...
  // For declining to share up-front, we'll just leave the client subscribed and don't disconnect
  // to prevent reconnection-loops.
  (void)ble_gap_terminate(peer->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
}

void ble_hrm_revoke_sharing_permission_for_connection(const ble_addr_t *device) {
  PBL_LOG_INFO("BLE HRM sharing: revoked for device");
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
    HrmPeer *peer = &s_peers[i];
    if (peer->used && ble_addr_cmp(device, &peer->addr) == 0) {
      prv_update_permission(peer, HrmSharingPermission_Declined);
      prv_disconnect_to_kill_subscription(peer);
      break;
    }
  }
  pbl_mutex_unlock(&s_lock);
}

void ble_hrm_revoke_all(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
    HrmPeer *peer = &s_peers[i];
    if (peer->used) {
      prv_update_permission(peer, HrmSharingPermission_Declined);
      prv_disconnect_to_kill_subscription(peer);
    }
  }
  pbl_mutex_unlock(&s_lock);

  // Counting as one -- it's one user action.
  PBL_LOG_INFO("BLE HRM sharing: all revoked");
}

static void prv_update_subscription(HrmPeer *peer, bool is_subscribed) {
  if (peer->is_subscribed == is_subscribed) {
    return;
  }
  PBL_LOG_INFO("BLE HRM sharing: conn %u is_subscribed=%u", peer->conn_handle, is_subscribed);

  const bool prev_is_sharing = prv_is_sharing(peer);
  peer->is_subscribed = is_subscribed;
  prv_update_is_sharing(peer, prev_is_sharing);

  if (is_subscribed) {
    const HrmSharingPermission current_permission = prv_get_permission_by_device(&peer->addr);
    switch (current_permission) {
      case HrmSharingPermission_Unknown:
        prv_request_sharing_permission(&peer->addr);
        break;
      case HrmSharingPermission_Granted:
        // Stop advertising with the HR service in the adv payload.
        // Note: we're assuming this is the only device we were advertising for.
        bt_advertising_set_hrm_sharing(false);
        break;
      default:
        break;
    }
  }
}

static void prv_reset_subscriptions(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_ble_hrm_subscription_count) {
    for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
      s_peers[i].is_subscribed = false;
    }
    s_ble_hrm_subscription_count = 0;
    prv_stop_popup_timer();
    prv_put_sharing_state_updated_event(0);
    pbl_mutex_unlock(&s_lock);

    prv_execute_on_kernel_main(prv_stop_hrm_kernel_main);
  } else {
    pbl_mutex_unlock(&s_lock);
  }
}

void ble_hrm_handle_sharing_request_response(bool is_granted,
                                             BLEHRMSharingRequest *sharing_request) {
  PBL_LOG_INFO("BLE HRM sharing permission is_granted=%u", is_granted);

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
    HrmPeer *peer = &s_peers[i];
    if (peer->used && ble_addr_cmp(&sharing_request->addr, &peer->addr) == 0) {
      const HrmSharingPermission permission =
          (is_granted ? HrmSharingPermission_Granted : HrmSharingPermission_Declined);
      prv_update_permission(peer, permission);
      break;
    }
  }
  pbl_mutex_unlock(&s_lock);

  pbl_free(sharing_request);
}

void pbl_bt_cb_hrm_service_update_subscription(const ble_addr_t *device,
                                               bool is_subscribed) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (!s_ble_hrm_is_inited) {
    goto unlock;
  }
  {
    HrmPeer *peer = nullptr;
    for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
      if (s_peers[i].used && ble_addr_cmp(device, &s_peers[i].addr) == 0) {
        peer = &s_peers[i];
        break;
      }
    }
    if (!peer) {
      PBL_LOG_ERR("Subscription update but no connection?");
      goto unlock;
    }
    prv_update_subscription(peer, is_subscribed);
  }
unlock:
  pbl_mutex_unlock(&s_lock);
}

void ble_hrm_handle_disconnection(uint16_t conn_handle) {
  if (!s_ble_hrm_is_inited) {
    return;
  }

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  HrmPeer *peer = prv_peer_find(conn_handle);
  if (peer && prv_is_sharing(peer)) {
    // Certain phone apps require the HR device to advertise with the HR service in the adv payload
    // in order to make reconnection work, regardless of whether the Pebble mobile app already takes
    // care of reconnecting... Therefore, advertise with the HR service for up to 60 seconds:
    bt_advertising_set_hrm_sharing(true);
  }
  if (peer) {
    prv_update_subscription(peer, false /* is_subscribed */);
  }
  prv_peer_remove(conn_handle);
  pbl_mutex_unlock(&s_lock);

  // Just leave the permission until we reboot, toggle airplane mode or the user manually revokes.
}

static EventServiceInfo s_ble_hrm_workout_event_info;

static void prv_handle_workout_event(PebbleEvent *e, void *context) {
  if (!s_ble_hrm_is_inited) {
    return;
  }
  const PebbleWorkoutEvent *workout_event = &e->workout;
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  {
    if (workout_event->type == PebbleWorkoutEvent_Started) {
      if (ble_hrm_is_supported_and_enabled()) {
        bt_advertising_set_hrm_sharing(true);
      }
    } else if (workout_event->type == PebbleWorkoutEvent_Stopped) {
      bt_advertising_set_hrm_sharing(false);
      for (size_t i = 0; i < PBL_ARRAY_SIZE(s_peers); i++) {
        HrmPeer *peer = &s_peers[i];
        if (peer->used && prv_is_sharing(peer)) {
          prv_update_subscription(peer, false);
          prv_disconnect_to_kill_subscription(peer);
        }
      }
    }
  }
  pbl_mutex_unlock(&s_lock);
}

static void prv_subscribe_workout_events(void *unused) {
  event_service_client_subscribe(&s_ble_hrm_workout_event_info);
  if (ble_hrm_is_supported_and_enabled() && workout_service_is_workout_ongoing()) {
    pbl_mutex_lock(&s_lock, PBL_FOREVER);
    bt_advertising_set_hrm_sharing(true);
    pbl_mutex_unlock(&s_lock);
  }
}

static void prv_unsubscribe_workout_events(void *unused) {
  event_service_client_unsubscribe(&s_ble_hrm_workout_event_info);
}

static void prv_handle_connect_event(struct ble_gap_event *event) {
  if (event->connect.status != 0) {
    return;
  }
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  HrmPeer *peer = prv_peer_get(event->connect.conn_handle);
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
    peer->addr = desc.peer_id_addr;
  }
  pbl_mutex_unlock(&s_lock);
}

static void prv_handle_disconnect_event(struct ble_gap_event *event) {
  ble_hrm_handle_disconnection(event->disconnect.conn.conn_handle);
}

static int prv_handle_gap_event(struct ble_gap_event *event, void *arg) {
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
      prv_handle_connect_event(event);
      break;
    case BLE_GAP_EVENT_DISCONNECT:
      prv_handle_disconnect_event(event);
      break;
    default:
      break;
  }
  return 0;
}

static struct ble_gap_event_listener s_gap_event_listener;

void ble_hrm_init(void) {
  s_ble_hrm_is_inited = true;
  pbl_wallclock_work_init(&s_ble_hrm_timer, prv_reminder_popup_timer_fn);

  s_ble_hrm_workout_event_info = (EventServiceInfo){
    .type = PEBBLE_WORKOUT_EVENT,
    .handler = prv_handle_workout_event,
  };
  prv_execute_on_kernel_main(prv_subscribe_workout_events);

  (void)ble_gap_event_listener_register(&s_gap_event_listener, prv_handle_gap_event, nullptr);
}

void ble_hrm_deinit(void) {
  s_ble_hrm_is_inited = false;
  bt_advertising_set_hrm_sharing(false);
  prv_reset_subscriptions();
  prv_free_all_permissions();
  prv_execute_on_kernel_main(prv_unsubscribe_workout_events);
}

// For unit testing
struct pbl_wallclock_work *ble_hrm_timer(void) {
  return &s_ble_hrm_timer;
}
