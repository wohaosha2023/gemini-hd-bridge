file(TO_CMAKE_PATH "$ENV{IDF_PATH}" idf_path_normalized)
set(hid_gap_source "${idf_path_normalized}/examples/bluetooth/esp_hid_device/main/esp_hid_gap.c")
set(hid_gap_include "${idf_path_normalized}/examples/bluetooth/esp_hid_device/main")

# Keep the SDK's GAP security handler. Adapt only its advertising payload
# in the build directory so other ESP-IDF projects are unaffected.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${hid_gap_source}")
file(READ "${hid_gap_source}" hid_gap_code)
set(adv_fields [=[.include_name = true,
        .include_txpower = true,
        .min_interval = 0x0006, //slave connection min interval, Time = min_interval * 1.25 msec
        .max_interval = 0x0010, //slave connection max interval, Time = max_interval * 1.25 msec]=])
string(FIND "${hid_gap_code}" "${adv_fields}" adv_fields_pos)
if(adv_fields_pos EQUAL -1)
    message(FATAL_ERROR "Unexpected ESP-IDF HID GAP advertising source")
endif()
string(REPLACE "${adv_fields}" ".include_name = false," hid_gap_code "${hid_gap_code}")
string(REPLACE "    if ((ret = esp_ble_gap_config_adv_data(&ble_adv_data))"
    [=[    const esp_ble_adv_data_t scan_response = {
        .set_scan_rsp = true,
        .include_name = true,
    };
    ret = esp_ble_gap_config_adv_data((esp_ble_adv_data_t *)&scan_response);
    if (ret != ESP_OK) return ret;
    if ((ret = esp_ble_gap_config_adv_data(&ble_adv_data))]=]
    hid_gap_code "${hid_gap_code}")
string(REPLACE "ESP_LOGV(TAG, \"BLE GAP ADV_START_COMPLETE\");"
    "ESP_LOGI(TAG, \"BLE advertising start status=%d\", param->adv_start_cmpl.status);"
    hid_gap_code "${hid_gap_code}")
set(hid_gap_source "${CMAKE_CURRENT_BINARY_DIR}/gemini_hid_gap.c")
file(CONFIGURE OUTPUT "${hid_gap_source}" CONTENT "${hid_gap_code}" @ONLY)

idf_component_register(
    SRCS
        "app_main.c"
        "usb_host_service.c"
        "gemini_receiver.c"
        "rumble_engine.c"
        "usb_out_owner.c"
        "usb_control_owner.c"
        "ble_gamepad.c"
        "ble_subscription_store.c"
        "bridge_health.c"
        "input_mapper.c"
        "${hid_gap_source}"
    INCLUDE_DIRS "." "${hid_gap_include}"
    REQUIRES esp_hid nvs_flash bt usb esp_driver_uart
)
