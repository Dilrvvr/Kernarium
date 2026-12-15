// SPDX-License-Identifier: GPL-2.0-or-later
// Test stand-in for the fields the relay compiles against. No kernel ABI claim.
#pragma once
#include <cstdint>
#define HID_MAX_DESCRIPTOR_SIZE 4096
#define UHID_DATA_MAX 4096
enum { UHID_DESTROY, UHID_START, UHID_STOP, UHID_OPEN, UHID_CLOSE, UHID_OUTPUT,
       UHID_GET_REPORT, UHID_GET_REPORT_REPLY, UHID_CREATE2, UHID_INPUT2,
       UHID_SET_REPORT, UHID_SET_REPORT_REPLY };
struct __attribute__((packed)) uhid_create2_req {
    uint8_t name[128], phys[64], uniq[64];
    uint16_t rd_size, bus;
    uint32_t vendor, product, version, country;
    uint8_t rd_data[HID_MAX_DESCRIPTOR_SIZE];
};
struct __attribute__((packed)) uhid_input2_req { uint16_t size; uint8_t data[UHID_DATA_MAX]; };
struct __attribute__((packed)) uhid_output_req { uint8_t data[UHID_DATA_MAX]; uint16_t size; uint8_t rtype; };
struct __attribute__((packed)) uhid_get_report_req { uint32_t id; uint8_t rnum, rtype; };
struct __attribute__((packed)) uhid_get_report_reply_req { uint32_t id; uint16_t err, size; uint8_t data[UHID_DATA_MAX]; };
struct __attribute__((packed)) uhid_set_report_req {
    uint32_t id; uint8_t rnum, rtype; uint16_t size; uint8_t data[UHID_DATA_MAX];
};
struct __attribute__((packed)) uhid_set_report_reply_req { uint32_t id; uint16_t err; };
struct __attribute__((packed)) uhid_event {
    uint32_t type;
    union {
        uhid_create2_req create2;
        uhid_input2_req input2;
        uhid_output_req output;
        uhid_get_report_req get_report;
        uhid_get_report_reply_req get_report_reply;
        uhid_set_report_req set_report;
        uhid_set_report_reply_req set_report_reply;
    } u;
};
