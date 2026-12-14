"""Compile production C against minimal driver mocks, then execute on Windows.

Usage: python tests/run_host_tests.py --cc C:/path/to/zig.exe
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--cc', required=True)
args = parser.parse_args()
root = Path(__file__).resolve().parent
headers = {
    'esp_err.h': '''#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 1
#define ESP_ERR_INVALID_ARG 2
#define ESP_ERR_NOT_FOUND 3
#define ESP_ERR_NOT_FINISHED 4
#define ESP_ERR_TIMEOUT 5
const char *esp_err_to_name(esp_err_t);
''',
    'esp_timer.h': '#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n',
    'esp_log.h': '''#pragma once
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
''',
    'usb/usb_host.h': '''#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef void *usb_host_client_handle_t;
typedef void *usb_device_handle_t;
enum {USB_TRANSFER_STATUS_COMPLETED, USB_TRANSFER_STATUS_ERROR,
 USB_TRANSFER_STATUS_STALL, USB_TRANSFER_STATUS_CANCELED, USB_TRANSFER_STATUS_NO_DEVICE};
typedef struct usb_transfer usb_transfer_t;
struct usb_transfer {void *device_handle; uint8_t bEndpointAddress;
 uint8_t *data_buffer; int num_bytes, actual_num_bytes, status;
 void (*callback)(usb_transfer_t *);};
esp_err_t usb_host_interface_claim(void *,void *,uint8_t,uint8_t);
esp_err_t usb_host_interface_release(void *,void *,uint8_t);
esp_err_t usb_host_transfer_alloc(size_t,int,usb_transfer_t **);
esp_err_t usb_host_transfer_free(usb_transfer_t *);
esp_err_t usb_host_transfer_submit(usb_transfer_t *);
esp_err_t usb_host_endpoint_halt(void *,uint8_t);
esp_err_t usb_host_endpoint_flush(void *,uint8_t);
esp_err_t usb_host_endpoint_clear(void *,uint8_t);
esp_err_t usb_host_transfer_submit_control(void *,usb_transfer_t *);
''',
    'freertos/FreeRTOS.h': '''#pragma once
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define taskENTER_CRITICAL(x) ((void)(x))
#define taskEXIT_CRITICAL(x) ((void)(x))
''',
    'freertos/task.h': '#include "FreeRTOS.h"\n',
    'usb/usb_types_ch9.h': '''#pragma once
#include <stdint.h>
typedef struct { uint8_t bmRequestType,bRequest; uint16_t wValue,wIndex,wLength; } usb_setup_packet_t;
#define USB_DEVICE_DESC_SIZE 18
#define USB_B_DESCRIPTOR_TYPE_DEVICE 1
#define USB_BM_REQUEST_TYPE_DIR_IN 0x80
#define USB_BM_REQUEST_TYPE_DIR_OUT 0
#define USB_BM_REQUEST_TYPE_TYPE_STANDARD 0
#define USB_BM_REQUEST_TYPE_RECIP_DEVICE 0
#define USB_BM_REQUEST_TYPE_RECIP_INTERFACE 1
#define USB_BM_REQUEST_TYPE_RECIP_ENDPOINT 2
#define USB_B_REQUEST_GET_DESCRIPTOR 6
#define USB_B_REQUEST_CLEAR_FEATURE 1
''',
}
with tempfile.TemporaryDirectory(prefix='gemini-tests-') as temp:
    temp = Path(temp)
    for name, content in headers.items():
        dest = temp / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(content, encoding='utf-8')
    for name in ['receiver_recovery_test', 'control_recovery_test']:
        binary = temp / (name + '.exe')
        subprocess.run([args.cc, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-I', str(temp), str(root / (name + '.c')),
                        '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
