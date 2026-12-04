// Built without libusb: the native usbfs backend (client/usb_linux.cpp) is always used.
#include <stdlib.h>

#include "usb.h"

namespace libusb {
void usb_init() {}
void usb_cleanup() {}
int usb_write(usb_handle*, const void*, int) { abort(); }
int usb_read(usb_handle*, void*, int) { abort(); }
int usb_close(usb_handle*) { abort(); }
void usb_kick(usb_handle*) { abort(); }
size_t usb_get_max_packet_size(usb_handle*) { abort(); }
}  // namespace libusb
