#include "bluetooth/bluetooth.h"

#include <algorithm>

#include "FreeRTOS.h"
#include "pico/cyw43_arch.h"
#include "priorities.h"
#include "rust_api.h"
#include "task.h"
#include "uni.h"

namespace {
constexpr size_t kStackSize = 16 * 1024;

/// Threshold for reporting triggers as L2/R2 presses
constexpr int32_t kTriggerThreshold = 32;
}

struct GamepadInfo {
    uint32_t id;
};
_Static_assert(sizeof(GamepadInfo) <= HID_DEVICE_MAX_PLATFORM_DATA, "GamepadInfo too big");

GamepadInfo* GetGamepadInfo(uni_hid_device_t* d) {
    return (GamepadInfo*)d->platform_data;
}

static void platform_init(int argc, const char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    logi("bluetooth: init()\n");
}

static void platform_on_init_complete(void) {
    logi("bluetooth: on_init_complete()\n");

    // Set BLE connection interval (minimum and maximum) to the minimum 7.5ms,
    // and the connection latency to 0. Other values left at btstack default.
    gap_set_connection_parameters(
        /* conn_scan_interval */ 0x0060,
        /* conn_scan_window */ 0x0030,
        /* conn_interval_min */ 0x06,
        /* conn_interval_max */ 0x06,
        /* conn_latency */ 0,
        /* supervision_timeout */ 0x0048,
        /* min_ce_length */ 2,
        /* max_ce_length */ 0x0030);

    uni_bt_list_keys_unsafe();

    // TODO: don't allow new connections by default
    uni_bt_start_scanning_and_autoconnect_safe();

    uni_property_dump_all();
}

static uni_error_t platform_on_device_discovered(bd_addr_t addr, const char* name, uint16_t device_class,
                                                 uint8_t rssi) {
    (void)addr;
    (void)name;
    (void)device_class;
    (void)rssi;

    // Only accept gamepads.
    if (((device_class & UNI_BT_COD_MINOR_MASK) & UNI_BT_COD_MINOR_GAMEPAD) != UNI_BT_COD_MINOR_GAMEPAD) {
        logi("Ignoring non-gamepad\n");
        return UNI_ERROR_IGNORE_DEVICE;
    }

    // Can ignore connection by returning an error.
    return UNI_ERROR_SUCCESS;
}

static void platform_on_device_connected(uni_hid_device_t* d) {
    logi("bluetooth: device connected: %p vendor=%x product=%x\n", d, d->vendor_id, d->product_id);
}

static void platform_on_device_disconnected(uni_hid_device_t* d) {
    logi("bluetooth: device disconnected: %p\n", d);

    rust_event_gamepad_disconnected(GetGamepadInfo(d)->id);
}

static bool has_analog_sticks(uni_hid_device_t* d) {
    // TODO figure out if we need to hardcode these
    if (d->controller_type == k_eControllerType_iCadeController ||
        d->controller_type == k_eControllerType_SmartTVRemoteController ||
        d->controller_type == k_eControllerType_AtariJoystick) {
        return false;
    }
    // Nintendo Online SNES and Genesis
    if (d->vendor_id == 0x057e && (d->product_id == 0x2017 || d->product_id == 0x201e)) {
        return false;
    }
    // 8BitDo digital controllers
    if (d->vendor_id == 0x2820 && d->product_id == 0x0009) {
        return false;
    }
    if (d->vendor_id == 0x2dc8 && (d->product_id == 0x0651 || d->product_id == 0x2830 ||
                                  d->product_id == 0x2840 || d->product_id == 0x3230)) {
        return false;
    }
    return true;
}

static uni_error_t platform_on_device_ready(uni_hid_device_t* d) {
    logi("my_platform: device ready: %p\n", d);

    uint32_t gamepad_id = rust_gamepad_allocate_id();
    GetGamepadInfo(d)->id = gamepad_id;

    uint8_t device_id[8];
    memset(device_id, 0, sizeof(device_id));
    memcpy(device_id, d->conn.btaddr, sizeof(bd_addr_t));

    rust_event_gamepad_connected(
        gamepad_id,
        (uint32_t)d->controller_type,
        device_id,
        /* wired= */ false,
        has_analog_sticks(d)
    );

    if (d->report_parser.set_player_leds != NULL) {
        d->report_parser.set_player_leds(d, 1);
    }

    // Can reject the connection by returning an error.
    return UNI_ERROR_SUCCESS;
}

static void platform_on_controller_data(uni_hid_device_t* d, uni_controller_t* ctl) {
    if (ctl->klass == UNI_CONTROLLER_CLASS_GAMEPAD) {
        uni_gamepad_t* gp = &ctl->gamepad;

        GamepadData data;
        data.buttons = ((gp->buttons & 0b1111) << 0) | ((gp->dpad & 0b1111) << 4) | ((gp->misc_buttons & 0b1111) << 8) |
                       (((gp->buttons & 0b1111110000) >> 4) << 12);
        data.buttons |= (gp->brake > kTriggerThreshold) ? (1 << 14) : 0;
        data.buttons |= (gp->throttle > kTriggerThreshold) ? (1 << 15) : 0;
        auto scale_stick = [](int32_t v) -> int16_t {
            return static_cast<int16_t>(std::clamp<int32_t>(v, -512, 511) * 64);
        };
        auto scale_trigger = [](int32_t v) -> int16_t {
            v = std::clamp<int32_t>(v, 0, 1023);
            return static_cast<int16_t>(v * INT16_MAX / 1023);
        };

        data.lx = scale_stick(gp->axis_x);
        data.ly = scale_stick(gp->axis_y);
        data.lz = scale_trigger(gp->brake);
        data.rx = scale_stick(gp->axis_rx);
        data.ry = scale_stick(gp->axis_ry);
        data.rz = scale_trigger(gp->throttle);
        rust_event_gamepad_data(
            GetGamepadInfo(d)->id,
            data
        );

        static size_t num_events = 0;
        static TickType_t events_since = 0;
        TickType_t elapsed = xTaskGetTickCount() - events_since;
        num_events++;
        if (elapsed >= 3000) {
            logi("events per second: %u\n", num_events * 1000 / elapsed);
            num_events = 0;
            events_since = xTaskGetTickCount();
        }
    }
}

static const uni_property_t* platform_get_property(uni_property_idx_t idx) {
    ARG_UNUSED(idx);
    return NULL;
}

static void platform_on_oob_event(uni_platform_oob_event_t event, void* data) {
    switch (event) {
        case UNI_PLATFORM_OOB_GAMEPAD_SYSTEM_BUTTON: {
            auto device = (uni_hid_device_t*)data;
            logi("platform: system button: %p\n", device);
            break;
        }

        case UNI_PLATFORM_OOB_BLUETOOTH_ENABLED: {
            // When the "bt scanning" is on / off. Could be triggered by different events
            // Useful to notify the user
            logi("my_platform_on_oob_event: Bluetooth enabled: %d\n", (bool)(data));
            break;
        }

        default: {
            logi("my_platform_on_oob_event: unsupported event: 0x%04x\n", event);
        }
    }
}

void bluetooth_task(void*) {
    if (cyw43_arch_init()) {
        printf("Failed to initialize CYW43\n");
        return;
    }

    static struct uni_platform platform{
        .name = "Game Bub Dock",
        .init = platform_init,
        .on_init_complete = platform_on_init_complete,
        .on_device_discovered = platform_on_device_discovered,
        .on_device_connected = platform_on_device_connected,
        .on_device_disconnected = platform_on_device_disconnected,
        .on_device_ready = platform_on_device_ready,
        .on_gamepad_data = nullptr,
        .on_controller_data = platform_on_controller_data,
        .get_property = platform_get_property,
        .on_oob_event = platform_on_oob_event,
        .device_dump = nullptr,
        .register_console_cmds = nullptr,
    };

    uni_platform_set_custom(&platform);
    uni_init(0, NULL);
    btstack_run_loop_execute();
}

void BluetoothEnablePairing(bool enable) {
    if (enable) {
        uni_bt_start_scanning_and_autoconnect_safe();
    } else {
        uni_bt_stop_scanning_safe();
    }
}

void InitBluetooth() {
    // Create USB task, pin it to core 0.
    TaskHandle_t task_handle;
    xTaskCreate(bluetooth_task, "bt", kStackSize, NULL, static_cast<UBaseType_t>(TaskPriority::kBluetooth),
                &task_handle);
    vTaskCoreAffinitySet(task_handle, 1 << 0);
}
