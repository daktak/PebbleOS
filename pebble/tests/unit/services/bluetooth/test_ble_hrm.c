/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "pbl/services/bluetooth/ble_hrm.h"

#include "pbl/services/activity/activity.h"

#include <pbl/bluetooth/hrm_service.h>
#include <pbl/util/size.h>

#include <host/ble_gap.h>

#include <clar.h>

////////////////////////////////////////////////////////////////////////////////////////////////////
// Stubs & Fakes

#include "fake_pebble_tasks.h"
#include "fake_pbl_malloc.h"
#include "fake_work.h"

#include "fake_workout_service.h"
#include "stubs_logging.h"

#include <pebble/services/activity/health_events.h>
#include <pebble/services/activity/workout_service.h>
#include <pbl/wire/wire.h>

PBL_WIRE_CHANNEL_DEFINE(health_event_chan);
PBL_WIRE_CHANNEL_DEFINE(workout_chan);

static struct health_event s_next_health_event;
static int s_health_events_get_rv;

int health_events_get(uint32_t id, struct health_event *event) {
  (void)id;
  if (s_health_events_get_rv != 0) {
    return s_health_events_get_rv;
  }
  *event = s_next_health_event;
  return 0;
}

static int s_sharing_state_event_count;
static uintptr_t s_last_sharing_state_count;

static void prv_on_sharing_state(void *data, void *context) {
  (void)context;
  s_sharing_state_event_count++;
  s_last_sharing_state_count = (uintptr_t)data;
}

static struct pbl_wire_subscriber s_test_sharing_sub;

// Exposed by ble_hrm.c for unit testing.
struct pbl_wallclock_work *ble_hrm_timer(void);

static int s_bt_advertising_set_hrm_sharing_call_count;
void bt_advertising_set_hrm_sharing(bool sharing) {
  ++s_bt_advertising_set_hrm_sharing_call_count;
}

static bool s_activity_prefs_ble_hrm_sharing_is_enabled;
bool activity_prefs_ble_hrm_sharing_is_enabled(void) {
  return s_activity_prefs_ble_hrm_sharing_is_enabled;
}

static bool s_pbl_bt_hrm_service_is_enabled;
static int s_pbl_bt_hrm_service_enable_call_count;
void pbl_bt_hrm_service_enable(bool enable) {
  s_pbl_bt_hrm_service_enable_call_count++;
  s_pbl_bt_hrm_service_is_enabled = enable;
}

static struct pbl_bt_hrm_service_measurement s_last_ble_hrm_measurement;
static int s_pbl_bt_hrm_service_handle_measurement_call_count;
static ble_addr_t s_last_permitted_devices[10];
static size_t s_last_num_permitted_devices;
void pbl_bt_hrm_service_handle_measurement(const struct pbl_bt_hrm_service_measurement *measurement,
                                           const ble_addr_t *permitted_devices,
                                           size_t num_permitted_devices) {
  ++s_pbl_bt_hrm_service_handle_measurement_call_count;
  s_last_ble_hrm_measurement = *measurement;
  s_last_num_permitted_devices = num_permitted_devices;
  memcpy(s_last_permitted_devices, permitted_devices,
         sizeof(*permitted_devices) * num_permitted_devices);
}

static BLEHRMSharingRequest *s_last_sharing_request;
static int s_ble_hrm_push_sharing_request_window_call_count;
void ble_hrm_push_sharing_request_window(BLEHRMSharingRequest *sharing_request) {
  ++s_ble_hrm_push_sharing_request_window_call_count;
  cl_assert_equal_p(s_last_sharing_request, NULL);
  s_last_sharing_request = sharing_request;
}

bool pbl_bt_is_hrm_service_supported(void) {
  return true;
}

static uint16_t s_last_disconnected_conn_handle;
int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason) {
  s_last_disconnected_conn_handle = conn_handle;
  return 0;
}

static void prv_assert_last_disconnected(uint16_t conn_handle) {
  cl_assert_equal_i(conn_handle, s_last_disconnected_conn_handle);
}

static int s_ble_hrm_push_reminder_popup_call_count;
void ble_hrm_push_reminder_popup(void) {
  s_ble_hrm_push_reminder_popup_call_count++;
}

void launcher_task_add_callback(CallbackEventCallback callback, void *data) {
  callback(data);
}

bool sys_hrm_manager_is_hrm_present(void) {
  return true;
}

// GAP event plumbing: ble_hrm registers a listener at init; the test drives it.
static ble_gap_event_fn *s_gap_event_fn;
static void *s_gap_event_arg;

int ble_gap_event_listener_register(struct ble_gap_event_listener *listener,
                                   ble_gap_event_fn *fn, void *arg) {
  s_gap_event_fn = fn;
  s_gap_event_arg = arg;
  return 0;
}

static ble_addr_t s_conn_addrs[4];

int ble_gap_conn_find(uint16_t conn_handle, struct ble_gap_conn_desc *out_desc) {
  if (conn_handle >= 1 && conn_handle <= 2) {
    *out_desc = (struct ble_gap_conn_desc){.peer_id_addr = s_conn_addrs[conn_handle]};
    return 0;
  }
  return -1;
}

static void prv_connect(uint16_t conn_handle, const ble_addr_t *addr) {
  s_conn_addrs[conn_handle] = *addr;
  struct ble_gap_event event = {
    .type = BLE_GAP_EVENT_CONNECT,
    .connect = {.status = 0, .conn_handle = conn_handle},
  };
  s_gap_event_fn(&event, s_gap_event_arg);
}

void ble_hrm_handle_disconnection(uint16_t conn_handle);

////////////////////////////////////////////////////////////////////////////////////////////////////
// Tests

static void prv_assert_health_event_subscribed(bool is_subscribed) {
  const int before = s_pbl_bt_hrm_service_handle_measurement_call_count;
  s_next_health_event = (struct health_event){
    .type = HealthEventHeartRateUpdate,
    .data.heart_rate_update = {
      .current_bpm = 77,
      .quality = HRMQuality_Excellent,
    },
  };
  s_health_events_get_rv = 0;
  pbl_wire_publish(&health_event_chan, (void *)(uintptr_t)1);
  const bool handled = (s_pbl_bt_hrm_service_handle_measurement_call_count == before + 1);
  cl_assert_equal_b(is_subscribed, handled);
}

void test_ble_hrm__cleanup(void) {
  ble_hrm_deinit();

  prv_assert_health_event_subscribed(false);

  pbl_wire_unsubscribe(&s_test_sharing_sub);

  fake_pbl_malloc_check_net_allocs();

  // Assert the reminder timer is no longer running:
  cl_assert_equal_b(false, pbl_wallclock_work_is_running(ble_hrm_timer()));
}

#define TEST_DEVICE_NAME "iPhone Martijn"

#define CONN_HANDLE_A 1
#define CONN_HANDLE_B 2

static const ble_addr_t s_addr_a = {.type = 0, .val = {1, 2, 3, 4, 5, 6}};
static const ble_addr_t s_addr_b = {.type = 0, .val = {6, 5, 4, 3, 2, 1}};

//! The peers the test's GAP event handler knows about.
static void prv_connect(uint16_t conn_handle, const ble_addr_t *addr);

void test_ble_hrm__initialize(void) {
  fake_pbl_malloc_clear_tracking();
  s_activity_prefs_ble_hrm_sharing_is_enabled = true;
  s_pbl_bt_hrm_service_is_enabled = true;
  s_last_num_permitted_devices = 0;
  memset(s_last_permitted_devices, 0, sizeof(s_last_permitted_devices));
  s_pbl_bt_hrm_service_enable_call_count = 0;
  s_pbl_bt_hrm_service_handle_measurement_call_count = 0;
  s_ble_hrm_push_sharing_request_window_call_count = 0;
  s_ble_hrm_push_reminder_popup_call_count = 0;
  s_bt_advertising_set_hrm_sharing_call_count = 0;
  workout_service_stop_workout();
  s_last_disconnected_conn_handle = BLE_HS_CONN_HANDLE_NONE;
  s_last_sharing_request = NULL;
  s_last_ble_hrm_measurement = (struct pbl_bt_hrm_service_measurement){};
  s_health_events_get_rv = 0;
  s_next_health_event = (struct health_event){0};
  s_sharing_state_event_count = 0;
  s_last_sharing_state_count = 0;

  s_test_sharing_sub = (struct pbl_wire_subscriber){
    .chan = &ble_hrm_sharing_chan,
    .fn = prv_on_sharing_state,
  };
  pbl_wire_subscribe(&s_test_sharing_sub);

  ble_hrm_init();

  // Set up fake devices/connections:
  prv_connect(CONN_HANDLE_A, &s_addr_a);
  prv_connect(CONN_HANDLE_B, &s_addr_b);
}

void test_ble_hrm__init_deinit_no_subscriptions(void) {
  // let cleanup & initialize do the work :)
}

static void prv_assert_permissions_ui_and_respond(bool is_granted) {
  cl_assert(s_last_sharing_request);
  ble_hrm_handle_sharing_request_response(is_granted, s_last_sharing_request);
  s_last_sharing_request = NULL;
}

void test_ble_hrm__sub_unsub(void) {
  prv_assert_health_event_subscribed(false);

  // Device A subscribes:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  // Expect health event subscription NOT to be active yet, need to grant permission first:
  prv_assert_health_event_subscribed(false);
  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_a));

  // Expect permissions UI to be presented:
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  // Expect health event subscription to be active:
  prv_assert_health_event_subscribed(true);
  cl_assert_equal_b(true, ble_hrm_is_sharing_to_connection(&s_addr_a));

  // Device A subscribes again, should be a no-op, no new permissions prompt:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  prv_assert_health_event_subscribed(true);

  // Device B subscribes, shouldn't resubscribe, but should present a new
  // permission prompt, because it's a different device:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_b, true);
  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_b));
  prv_assert_permissions_ui_and_respond(true /* is_granted */);
  cl_assert_equal_b(true, ble_hrm_is_sharing_to_connection(&s_addr_b));
  prv_assert_health_event_subscribed(true);

  // Device A disconnects, shouldn't unsubscribe because B is still subscribed:
  ble_hrm_handle_disconnection(CONN_HANDLE_A);
  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_a));
  prv_assert_health_event_subscribed(true);

  // Device B unsubscribes, expect to unsubscribe because there are no more
  // devices subscribed to the BLE HRM service:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_b, false);
  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_a));
  prv_assert_health_event_subscribed(false);

  // Device B unsubscribes again, should be no-op
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_b, false);
  prv_assert_health_event_subscribed(false);
}

void test_ble_hrm__sub_unsub_resub(void) {
  // Device A subscribes:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  // Expect permissions UI to be presented:
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  // Device A unsubscribes:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, false);

  prv_assert_health_event_subscribed(false);

  // Device A re-subscribes, permission should still be valid:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  prv_assert_health_event_subscribed(true);
}

void test_ble_hrm__revoke(void) {
  // Device A subscribes:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  // Expect permissions UI to be presented:
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  cl_assert_equal_b(true, ble_hrm_is_sharing_to_connection(&s_addr_a));
  cl_assert_equal_b(true, ble_hrm_is_sharing());
  prv_assert_health_event_subscribed(true);

  // Revoke:
  ble_hrm_revoke_sharing_permission_for_connection(&s_addr_a);

  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_a));
  cl_assert_equal_b(false, ble_hrm_is_sharing());
  prv_assert_health_event_subscribed(false);
  prv_assert_last_disconnected(CONN_HANDLE_A);
}

void test_ble_hrm__revoke_all(void) {
  // Device A subscribes:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  // Expect permissions UI to be presented:
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  // Device B subscribes:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_b, true);

  // Expect permissions UI to be presented:
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  ble_hrm_revoke_all();

  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_a));
  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_b));
  cl_assert_equal_b(false, ble_hrm_is_sharing());
  prv_assert_health_event_subscribed(false);
}

void test_ble_hrm__revoke_after_disconnection(void) {
  ble_hrm_revoke_sharing_permission_for_connection(&s_addr_b);
  ble_hrm_revoke_sharing_permission_for_connection(&s_addr_a);

  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_a));

  // Shouldn't crash or anything
}

void test_ble_hrm__grant_after_disconnection(void) {
  // Device A subscribes:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  // Fake disconnection:
  ble_hrm_handle_disconnection(CONN_HANDLE_A);

  // Grant permission after disconnection.
  // Request object should be freed and thing shouldn't crash.
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_a));
}

void test_ble_hrm__decline_permission_dont_ask_again_even_after_reconnecting(void) {
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  // Decline:
  prv_assert_permissions_ui_and_respond(false /* is_granted */);

  // Unsub, resub:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, false);
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  // No sharing request UI:
  cl_assert_equal_p(NULL, s_last_sharing_request);

  // Fake disconnection:
  ble_hrm_handle_disconnection(CONN_HANDLE_A);

  // Fake reconn & subscribe:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);

  // No sharing request UI:
  cl_assert_equal_p(NULL, s_last_sharing_request);

  // Still declined:
  cl_assert_equal_b(false, ble_hrm_is_sharing_to_connection(&s_addr_a));
}

void test_ble_hrm__unsub_upon_deinit(void) {
  // Device A subscribes:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  // __cleanup() will do the deinit and also assert that the event service is unsubscribed.
}

// Test that we handle a races where a subscription/disconnection callback happens in after
// deiniting the stack:
void test_ble_hrm__sub_after_deinit(void) {
  ble_hrm_deinit();

  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  prv_assert_health_event_subscribed(false);

  ble_hrm_handle_disconnection(CONN_HANDLE_A);
  prv_assert_health_event_subscribed(false);

  ble_hrm_init(); // reinit, __cleanup() will deinit again
}

static void prv_put_and_assert_health_event(HealthEventType type, uint8_t bpm, HRMQuality quality,
                                            bool expect_pbl_bt_cb, bool expected_is_on_wrist) {
  const int call_count_before = s_pbl_bt_hrm_service_handle_measurement_call_count;

  s_next_health_event = (struct health_event){
    .type = type,
    .data.heart_rate_update = {
      .current_bpm = bpm,
      .quality = quality,
    },
  };
  s_health_events_get_rv = 0;
  pbl_wire_publish(&health_event_chan, (void *)(uintptr_t)1);

  if (expect_pbl_bt_cb) {
    cl_assert_equal_i(call_count_before + 1, s_pbl_bt_hrm_service_handle_measurement_call_count);
    cl_assert_equal_i(bpm, s_last_ble_hrm_measurement.bpm);
    cl_assert_equal_b(expected_is_on_wrist, s_last_ble_hrm_measurement.is_on_wrist);
  } else {
    cl_assert_equal_i(call_count_before, s_pbl_bt_hrm_service_handle_measurement_call_count);
  }
}

static void prv_put_workout_event(WorkoutEventType type) {
  pbl_wire_publish(&workout_chan, (void *)(uintptr_t)type);
}

void test_ble_hrm__handle_health_event(void) {
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  cl_assert_equal_i(0, s_pbl_bt_hrm_service_handle_measurement_call_count);
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  // Don't grant permission to device B:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_b, true);
  prv_assert_permissions_ui_and_respond(false /* is_granted */);

  prv_put_and_assert_health_event(HealthEventHeartRateUpdate, 80, HRMQuality_Excellent,
                                  true /* expect bt driver cb */, true /* expected_is_on_wrist */);

  // Assert only device A is listed as "permitted device" and B is not:
  cl_assert_equal_i(1, s_last_num_permitted_devices);
  cl_assert_equal_m(&s_last_permitted_devices[0], &s_addr_a, sizeof(s_addr_a));

  prv_put_and_assert_health_event(HealthEventHeartRateUpdate, 80, HRMQuality_OffWrist,
                                  true /* expect bt driver cb */, false /* expected_is_on_wrist */);

  // Ignore non-heart-rate health event:
  prv_put_and_assert_health_event(HealthEventMovementUpdate, 0, HRMQuality_OffWrist,
                                  false /* expect bt driver cb */, false /* expected_is_on_wrist */);
}

void test_ble_hrm__handle_ble_hrm_sharing_enabled_changes(void) {
  cl_assert_equal_b(true, s_pbl_bt_hrm_service_is_enabled);
  cl_assert_equal_i(0, s_pbl_bt_hrm_service_enable_call_count);
  ble_hrm_handle_ble_hrm_sharing_enabled(false);
  cl_assert_equal_i(1, s_pbl_bt_hrm_service_enable_call_count);
  cl_assert_equal_b(false, s_pbl_bt_hrm_service_is_enabled);

  // Disabled, again -- would lead to another call to pbl_bt_hrm_service_enable(),
  // the BT driver lib keeps track of whether it's enabled and is expected to ignore the call.
  ble_hrm_handle_ble_hrm_sharing_enabled(false);
  cl_assert_equal_i(2, s_pbl_bt_hrm_service_enable_call_count);
  cl_assert_equal_b(false, s_pbl_bt_hrm_service_is_enabled);

  // Enable
  ble_hrm_handle_ble_hrm_sharing_enabled(true);
  cl_assert_equal_i(3, s_pbl_bt_hrm_service_enable_call_count);
  cl_assert_equal_b(true, s_pbl_bt_hrm_service_is_enabled);
}

void test_ble_hrm__popup_after_long_continuous_use(void) {
  struct pbl_wallclock_work *timer = ble_hrm_timer();

  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  cl_assert_equal_b(true, pbl_wallclock_work_is_running(timer));

  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, false);
  cl_assert_equal_b(false, pbl_wallclock_work_is_running(timer));

  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  cl_assert_equal_b(true, pbl_wallclock_work_is_running(timer));

  cl_assert_equal_i(0, s_ble_hrm_push_reminder_popup_call_count);
  fake_wallclock_work_fire(timer);
  cl_assert_equal_i(1, s_ble_hrm_push_reminder_popup_call_count);

  // Expect timer to be rescheduled again:
  cl_assert_equal_b(true, pbl_wallclock_work_is_running(timer));

  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, false);
  cl_assert_equal_b(false, pbl_wallclock_work_is_running(timer));
}

void test_ble_hrm__workout_start_restarts_advert(void) {
  cl_assert_equal_i(0, s_bt_advertising_set_hrm_sharing_call_count);
  prv_put_workout_event(WorkoutEvent_Started);
  cl_assert_equal_i(1, s_bt_advertising_set_hrm_sharing_call_count);
}

void test_ble_hrm__workout_start_skipped_when_sharing_disabled(void) {
  s_activity_prefs_ble_hrm_sharing_is_enabled = false;
  prv_put_workout_event(WorkoutEvent_Started);
  cl_assert_equal_i(0, s_bt_advertising_set_hrm_sharing_call_count);
}

void test_ble_hrm__workout_stop_stops_advert_and_disconnects_subscribers(void) {
  // Device A subscribes and is granted permission:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  prv_put_workout_event(WorkoutEvent_Stopped);

  cl_assert_equal_i(1, s_bt_advertising_set_hrm_sharing_call_count);
  prv_assert_last_disconnected(CONN_HANDLE_A);
}

void test_ble_hrm__workout_stop_skips_non_sharers(void) {
  // Device A subscribes and is granted; device B subscribes but is declined:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  prv_assert_permissions_ui_and_respond(true /* is_granted */);
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_b, true);
  prv_assert_permissions_ui_and_respond(false /* is_granted */);

  prv_put_workout_event(WorkoutEvent_Stopped);

  cl_assert_equal_i(1, s_bt_advertising_set_hrm_sharing_call_count);
  // Only device A was sharing, so it's the one that got disconnected:
  prv_assert_last_disconnected(CONN_HANDLE_A);
}

void test_ble_hrm__toggle_off_emits_sharing_state_event(void) {
  // Device A subscribes and is granted (subscription count = 1):
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  prv_assert_permissions_ui_and_respond(true /* is_granted */);

  s_sharing_state_event_count = 0;
  s_last_sharing_state_count = 99;
  ble_hrm_handle_ble_hrm_sharing_enabled(false);

  cl_assert(s_sharing_state_event_count >= 1);
  cl_assert_equal_i(0, (int)s_last_sharing_state_count);
  cl_assert_equal_i(1, s_bt_advertising_set_hrm_sharing_call_count);
}

void test_ble_hrm__toggle_off_no_event_when_no_subs(void) {
  s_sharing_state_event_count = 0;
  ble_hrm_handle_ble_hrm_sharing_enabled(false);

  // No active subscriptions, so no sharing-state event should be emitted:
  cl_assert_equal_i(0, s_sharing_state_event_count);
}

void test_ble_hrm__init_with_ongoing_workout_restarts_advert(void) {
  ble_hrm_deinit();
  workout_service_start_workout(ActivitySessionType_Run);
  s_bt_advertising_set_hrm_sharing_call_count = 0;
  ble_hrm_init();

  cl_assert_equal_i(1, s_bt_advertising_set_hrm_sharing_call_count);
  // Prove workout subscription is active:
  prv_put_workout_event(WorkoutEvent_Stopped);
  cl_assert_equal_i(2, s_bt_advertising_set_hrm_sharing_call_count);
}

void test_ble_hrm__toggle_off_then_disconnect_no_count_corruption(void) {
  // Device A subscribes and is granted:
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  prv_assert_permissions_ui_and_respond(true /* is_granted */);
  cl_assert_equal_b(true, ble_hrm_is_sharing());

  // User toggles sharing off:
  ble_hrm_handle_ble_hrm_sharing_enabled(false);
  cl_assert_equal_b(false, ble_hrm_is_sharing());

  // Device A disconnects -- must not corrupt the subscription count:
  ble_hrm_handle_disconnection(CONN_HANDLE_A);
  cl_assert_equal_b(false, ble_hrm_is_sharing());

  // Re-subscribe should work correctly (count 0 -> 1):
  pbl_bt_cb_hrm_service_update_subscription(&s_addr_a, true);
  // Permission was not cleared by toggle-off, so no new prompt:
  cl_assert_equal_p(NULL, s_last_sharing_request);
  cl_assert_equal_b(true, ble_hrm_is_sharing_to_connection(&s_addr_a));
  cl_assert_equal_b(true, ble_hrm_is_sharing());
}
