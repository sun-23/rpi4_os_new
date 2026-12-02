// src/kernel/usbhid.c
#include "spinlock.h"
#include "usbhid.h"
#include "proc.h"

#define KBD_BUF_SIZE 128
#define MOUSE_BUF_SIZE 64
#define KEY_BUF_SIZE 128

static struct
{
    Spinlock lock;
    char buf[KBD_BUF_SIZE];
    u32 r;
    u32 w;
    u8 prev_keys[6];
} kbd_rx;

static struct
{
    Spinlock lock;
    KeyEvent buf[KEY_BUF_SIZE];
    u32 r;
    u32 w;
    u8 prev_mods;
} key_rx;

static struct
{
    Spinlock lock;
    MouseEvent buf[MOUSE_BUF_SIZE];
    u32 r;
    u32 w;
} mouse_rx;

// USB HID Usage ID (0x04..0x38) -> Unshifted / Shifted ASCII
static const char hid_unshifted[64] = {
    0, 0, 0, 0,
    'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm',
    'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
    '1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
    '\n', 0x1B, '\b', '\t', ' ', '-', '=', '[', ']', '\\',
    '#', ';', '\'', '`', ',', '.', '/'};

static const char hid_shifted[64] = {
    0, 0, 0, 0,
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
    'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
    '!', '@', '#', '$', '%', '^', '&', '*', '(', ')',
    '\n', 0x1B, '\b', '\t', ' ', '_', '+', '{', '}', '|',
    '~', ':', '"', '~', '<', '>', '?'};

void usbhid_init(void)
{
    initlock(&kbd_rx.lock, "kbd_rx");
    initlock(&mouse_rx.lock, "mouse_rx");
    initlock(&key_rx.lock, "key_rx");
}

int console_try_getc(void){
    return console_getc_blocking(true);
}

int console_getc_blocking(bool nonblock)
{
    int ch = -1;
    acquire(&kbd_rx.lock);
    while (kbd_rx.r == kbd_rx.w)
    {
        if (nonblock || myproc()->killed)
        {
            release(&kbd_rx.lock);
            return -1;
        }
        sleep(&kbd_rx, &kbd_rx.lock);
    }
    ch = (u8)kbd_rx.buf[kbd_rx.r % KBD_BUF_SIZE];
    kbd_rx.r++;
    release(&kbd_rx.lock);
    return ch;
}

// Internal helper: caller must already hold kbd_rx.lock
static void kbd_push_locked(char c)
{
    if ((kbd_rx.w - kbd_rx.r) < KBD_BUF_SIZE)
    {
        kbd_rx.buf[kbd_rx.w % KBD_BUF_SIZE] = c;
        kbd_rx.w++;
        wakeup(&kbd_rx);
    }
}

// Public helper for PL011 UART0 RX IRQ (acquires kbd_rx.lock)
void console_push_char(char c)
{
    acquire(&kbd_rx.lock);
    kbd_push_locked(c);
    release(&kbd_rx.lock);
}

bool mouse_read_event(MouseEvent *out, bool nonblock)
{
    acquire(&mouse_rx.lock);
    while (mouse_rx.r == mouse_rx.w)
    {
        if (nonblock || myproc()->killed)
        {
            release(&mouse_rx.lock);
            return false;
        }
        sleep(&mouse_rx, &mouse_rx.lock);
    }
    *out = mouse_rx.buf[mouse_rx.r % MOUSE_BUF_SIZE];
    mouse_rx.r++;
    release(&mouse_rx.lock);
    return true;
}

// Caller must hold key_rx.lock.
static void key_push_locked(u8 usage, u8 pressed, u8 modifiers)
{
    if ((key_rx.w - key_rx.r) < KEY_BUF_SIZE)
    {
        KeyEvent *ev = &key_rx.buf[key_rx.w % KEY_BUF_SIZE];
        ev->usage = usage;
        ev->pressed = pressed;
        ev->modifiers = modifiers;
        key_rx.w++;
        wakeup(&key_rx);
    }
}

bool key_read_event(KeyEvent *out, bool nonblock)
{
    acquire(&key_rx.lock);
    while (key_rx.r == key_rx.w)
    {
        if (nonblock || myproc()->killed)
        {
            release(&key_rx.lock);
            return false;
        }
        sleep(&key_rx, &key_rx.lock);
    }
    *out = key_rx.buf[key_rx.r % KEY_BUF_SIZE];
    key_rx.r++;
    release(&key_rx.lock);
    return true;
}

/*Avoids Recursive Spinlock Panic: Calling console_push_char(ch) directly inside usbhid_handle_report() 
while kbd_rx.lock is already held would deadlock/panic on acquire(&kbd_rx.lock). 
Splitting kbd_push_locked(char c) keeps prev_keys and the ring buffer atomic under 
a single lock acquisition.

Unified Wakeup Channel: Both USB HID keyboard IRQs (usbhid_handle_report) and serial UART0 RX IRQs 
(uart_handle_irq → console_push_char) feed kbd_rx and call wakeup(&kbd_rx), waking any process sleeping in console_getc_blocking().*/
void usbhid_handle_report(UsbHidDevice *dev, const u8 *data, u32 len)
{
    if (dev->protocol == 1 && len >= 8) // HID Boot Keyboard
    {
        u8 mod = data[0];
        bool shift = (mod & ((1U << 1) | (1U << 5))) != 0;
        bool ctrl = (mod & ((1U << 0) | (1U << 4))) != 0;

        // Boot keyboard modifier bits map to HID usages 0xE0..0xE7.
        static const u8 mod_usage[8] = {
            0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7};

        acquire(&kbd_rx.lock);
        acquire(&key_rx.lock);

        u8 prev[6];
        for (int j = 0; j < 6; j++)
            prev[j] = kbd_rx.prev_keys[j];

        // Modifier press/release edges.
        u8 changed = (u8)(mod ^ key_rx.prev_mods);
        for (int b = 0; b < 8; b++)
        {
            if (changed & (1U << b))
                key_push_locked(mod_usage[b], (u8)((mod >> b) & 1U), mod);
        }
        key_rx.prev_mods = mod;

        // Key-up events for keys no longer present in the report.
        for (int j = 0; j < 6; j++)
        {
            u8 old = prev[j];
            if (old == 0 || old == 1)
                continue;

            bool still = false;
            for (int i = 2; i < 8; i++)
            {
                if (data[i] == old)
                {
                    still = true;
                    break;
                }
            }
            if (!still)
                key_push_locked(old, 0, mod);
        }

        // Key-down edges: emit raw events for every usage, and ASCII for the
        // existing console path.
        for (int i = 2; i < 8; i++)
        {
            u8 key = data[i];
            if (key == 0 || key == 1)
                continue;

            bool was_pressed = false;
            for (int j = 0; j < 6; j++)
            {
                if (prev[j] == key)
                {
                    was_pressed = true;
                    break;
                }
            }
            if (was_pressed)
                continue;

            key_push_locked(key, 1, mod);

            // Caps Lock is a toggle key (usage 0x39), not a modifier bit.
            if (key == 0x39)
                dev->caps_lock = !dev->caps_lock;

            if (key < 64)
            {
                bool upper = shift;
                // Caps Lock affects letters only; Shift still controls
                // punctuation and digits.
                if (key >= 0x04 && key <= 0x1D)
                    upper = shift ^ dev->caps_lock;

                char ch = upper ? hid_shifted[key] : hid_unshifted[key];
                if (ctrl && ch >= 'a' && ch <= 'z')
                    ch = (char)(ch - 'a' + 1);
                if (ch)
                    kbd_push_locked(ch);
            }
        }

        for (int j = 0; j < 6; j++)
            kbd_rx.prev_keys[j] = data[2 + j];
        release(&key_rx.lock);
        release(&kbd_rx.lock);
    }
    else if (dev->protocol == 2 && len >= 3) // HID Boot Mouse
    {
        acquire(&mouse_rx.lock);
        if ((mouse_rx.w - mouse_rx.r) < MOUSE_BUF_SIZE)
        {
            MouseEvent *ev = &mouse_rx.buf[mouse_rx.w % MOUSE_BUF_SIZE];
            ev->buttons = data[0];
            ev->dx = (i8)data[1];
            ev->dy = (i8)data[2];
            ev->pad = 0;
            mouse_rx.w++;
            wakeup(&mouse_rx);
        }
        release(&mouse_rx.lock);
    }
}