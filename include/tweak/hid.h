#pragma once

#include "tweak/types.h"

/* USB HID boot-protocol keyboards and mice (M12), independent of the host
 * controller: configuration descriptor parsing and report decoding. The
 * xHCI driver moves the bytes; this turns them into input events. Every
 * length and offset in a descriptor is checked, since devices are external
 * input. */

#define HID_PROTO_KEYBOARD 1u
#define HID_PROTO_MOUSE 2u
#define HID_MAX_IFACES 4

typedef struct {
    u8 config;      /* bConfigurationValue to select */
    u8 iface;       /* bInterfaceNumber */
    u8 protocol;    /* HID_PROTO_* */
    u8 ep;          /* interrupt IN endpoint address (bit 7 set) */
    u16 max_packet; /* wMaxPacketSize, 11 bits */
    u8 interval;    /* bInterval as the device reports it */
} HidIface;

/* Finds boot keyboards and mice (class 3, subclass 1, protocol 1 or 2) with
 * an interrupt IN endpoint in a configuration descriptor. Returns how many
 * were stored, or -1 when the descriptor is malformed. */
int hid_parse_config(const u8 *d, u32 len, HidIface *out, int max);

/* xHCI Endpoint Context interval (2^n * 125 us) for an interrupt endpoint.
 * speed: xHCI port speed id (1 full, 2 low, 3 high, 4+ super). */
u8 hid_xhci_interval(u32 speed, u8 binterval);

/* One keyboard device: the last report, to turn reports into presses and
 * releases. */
typedef struct {
    u8 last[8];
} HidKeyboard;

/* Decodes a boot keyboard report (modifiers, reserved, six key usages) and
 * calls input_key for every change. Error-rollover reports are ignored. */
void hid_keyboard_report(HidKeyboard *k, const u8 *r, u32 len);
/* Decodes a boot mouse report (buttons, dx, dy, optional wheel) into
 * input_pointer. */
void hid_mouse_report(const u8 *r, u32 len);
