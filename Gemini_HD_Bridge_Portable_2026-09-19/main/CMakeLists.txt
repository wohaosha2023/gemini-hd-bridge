file(TO_CMAKE_PATH "$ENV{IDF_PATH}" idf_path_normalized)
set(hid_gap_source "${idf_path_normalized}/examples/bluetooth/esp_hid_device/main/esp_hid_gap.c")
set(hid_gap_include "${idf_path_normalized}/examples/bluetooth/esp_hid_device/main")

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
