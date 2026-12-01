#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// USB host only: the Launchpad (or a powered hub with the Launchpad on it)
// plugs into the Computer's USB-C port.
#define CFG_TUSB_RHPORT0_MODE       OPT_MODE_HOST
#define CFG_TUSB_OS                 OPT_OS_PICO
#define CFG_TUSB_MEM_SECTION
#define CFG_TUSB_MEM_ALIGN          __attribute__ ((aligned(4)))

#ifndef CFG_TUSB_DEBUG
#define CFG_TUSB_DEBUG              0
#endif

#define CFG_TUH_ENUMERATION_BUFSIZE 512
#define CFG_TUH_HUB                 1
#define CFG_TUH_DEVICE_MAX          (CFG_TUH_HUB ? 4 : 1)
#define CFG_TUH_CDC                 0
#define CFG_TUH_HID                 0
#define CFG_TUH_MSC                 0
#define CFG_TUH_VENDOR              0

// TinyUSB 0.18 (Pico SDK 2.2.0) has no MIDI host class driver. This flag
// makes the descriptor parser group Audio-Control + MIDIStreaming for our
// own driver in launchpad.cpp (registered via usbh_app_driver_get_cb).
#define CFG_TUH_MIDI                1

#ifdef __cplusplus
}
#endif
