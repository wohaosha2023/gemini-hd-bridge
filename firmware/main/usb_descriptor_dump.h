#pragma once


typedef struct {
    bool input_interface_found;
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t interface_class;
    uint8_t interface_subclass;
    uint8_t interface_protocol;
    uint8_t interrupt_in_endpoint;
    uint16_t interrupt_in_max_packet;
    uint8_t interrupt_out_endpoint;
    uint16_t interrupt_out_max_packet;
    uint16_t hid_report_length;
    uint8_t hid_report_interface;
} usb_receiver_profile_t;
