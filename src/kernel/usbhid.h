#pragma once

#include "define.h"
#include "xhci.h"

typedef struct
{
    i8 dx;
    i8 dy;
    u8 buttons;
    u8 pad;
} MouseEvent;

// Raw HID boot-keyboard event. `usage` is the HID Usage ID (0x04..0xE7),
// `pressed` is 1 on key-down and 0 on key-up, and `modifiers` is the boot
// keyboard modifier byte at the time of the event.
typedef struct
{
    u8 usage;
    u8 pressed;
    u8 modifiers;
} KeyEvent;

void usbhid_init(void);
void usbhid_handle_report(UsbHidDevice *dev, const u8 *data, u32 len);
int console_try_getc(void);
int console_getc_blocking(bool nonblock);
bool mouse_read_event(MouseEvent *out, bool nonblock);
bool key_read_event(KeyEvent *out, bool nonblock);

void console_push_char(char c);