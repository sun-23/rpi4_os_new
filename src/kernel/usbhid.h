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

void usbhid_init(void);
void usbhid_handle_report(UsbHidDevice *dev, const u8 *data, u32 len);
int console_try_getc(void);
int console_getc_blocking(bool nonblock);
bool mouse_read_event(MouseEvent *out, bool nonblock);

void console_push_char(char c);