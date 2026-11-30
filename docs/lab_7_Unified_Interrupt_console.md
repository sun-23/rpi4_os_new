## Unified Interrupt-Driven Console Input (`FD_CONSOLE`)

Previously, `file_read()` for `FD_CONSOLE` ran a busy-wait `while (1)` loop that polled `xhci_poll()`, `console_try_getc()`, and `UART0_FR` with `yield()` on every iteration—preventing idle cores from entering `arch_wfi()` while waiting for shell input.

By routing both **PL011 UART0 RX interrupts** (`GIC-400 SPI 121 / INTID 153`) and **USB HID keyboard reports** (`GIC-400 SPI 143 / INTID 175` or `SPI 148 / INTID 180`) into a single `kbd_rx` ring buffer backed by `sleep(&kbd_rx, &kbd_rx.lock)` / `wakeup(&kbd_rx)`, console reads drop to `0%` idle CPU usage while accepting input seamlessly from either source.

```text
+-----------------------------------------------------------------------+
| EL0 Readers (sh.elf blocking read / testmouse.elf O_NONBLOCK read)    |
+-----------------------------------------------------------------------+
                                   ^
                                   | console_getc_blocking(f->nonblock)
+-----------------------------------------------------------------------+
| Shared Keyboard Ring Buffer (usbhid.c: kbd_rx + kbd_rx.lock)          |
|   sleep(&kbd_rx, &kbd_rx.lock)  <── wakes on ── wakeup(&kbd_rx)       |
+-----------------------------------------------------------------------+
                 ^                                     ^
                 | kbd_push_locked(ch)                 | console_push_char(c)
+---------------------------------+   +---------------------------------+
| USB HID Keyboard (usbhid.c)     |   | PL011 UART0 RX IRQ (uart.c)     |
| GIC INTID 175 (QEMU) / 180 (Pi) |   | GIC SPI 121 (INTID 153)         |
+---------------------------------+   +---------------------------------+

```

---

### 1. Shared Ring-Buffer Push Helpers (`src/kernel/usbhid.h` & `usbhid.c`)

Split the ring enqueue logic into a lockless internal helper (`kbd_push_locked`) and a public lock-acquiring wrapper (`console_push_char`) so `usbhid_handle_report()` (which already holds `kbd_rx.lock` across `prev_keys` edge-detection) never recursively acquires the spinlock.

**`src/kernel/usbhid.h`:**

```c
void console_push_char(char c);
int console_try_getc(void);
int console_getc_blocking(bool nonblock);

```

**`src/kernel/usbhid.c`:**

```c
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

// Public entry point for PL011 UART0 RX IRQ handler
void console_push_char(char c)
{
    acquire(&kbd_rx.lock);
    kbd_push_locked(c);
    release(&kbd_rx.lock);
}

```

Inside `usbhid_handle_report()` (`dev->protocol == 1`), replace the inline ring write with `if (ch) kbd_push_locked(ch);` while keeping `acquire(&kbd_rx.lock)` / `release(&kbd_rx.lock)` around the whole key-scan loop.

---

### 2. PL011 UART0 RX & Receive-Timeout Interrupts (`src/kernel/uart.h` & `uart.c`)

On BCM2711 (`UART0_BASE = P2V(0xFE201000ULL)`), unmasking both **`RXIM`** (bit 4, FIFO threshold) and **`RTIM`** (bit 6, Receive Timeout after 32 bit-periods) ensures single keystrokes trigger an IRQ immediately rather than waiting for the 16-byte hardware FIFO to half-fill.

**`src/kernel/uart.h`:**

```c
void uart_enable_rx_irq(void);
void uart_handle_irq(void);

```

**`src/kernel/uart.c`:**

```c
#define UART0_BASE     P2V(0xFE201000ULL)
#define UART0_DR       (UART0_BASE + 0x00UL)
#define UART0_FR       (UART0_BASE + 0x18UL)
#define UART0_IMSC     (UART0_BASE + 0x38UL)
#define UART0_ICR      (UART0_BASE + 0x44UL)

#define UART_FR_RXFE   (1U << 4)
#define UART_IMSC_RXIM (1U << 4)
#define UART_IMSC_RTIM (1U << 6)

void uart_enable_rx_irq(void)
{
    device_put_u32(UART0_ICR, 0x7FFU);
    u32 imsc = device_get_u32(UART0_IMSC);
    device_put_u32(UART0_IMSC, imsc | UART_IMSC_RXIM | UART_IMSC_RTIM);
}

void uart_handle_irq(void)
{
    while (!(device_get_u32(UART0_FR) & UART_FR_RXFE))
    {
        char c = (char)(device_get_u32(UART0_DR) & 0xFFU);
        console_push_char(c);
    }
    device_put_u32(UART0_ICR, UART_IMSC_RXIM | UART_IMSC_RTIM);
}

```

---

### 3. GIC-400 SPI 121 (`INTID 153`) Dispatch (`src/kernel/gic.h` & `gic.c`)

1. **Define `IRQ_UART0` in `src/kernel/gic.h`:**
```c
#define IRQ_UART0     153U // SPI 121 (32 + 121): BCM2711 PL011 UART0
#define IRQ_PCIE_INTA 175U // SPI 143: active PCIe legacy INTA path (QEMU and Pi 4B)
#define IRQ_PCIE_MSI  180U // SPI 148: compatibility only; endpoint MSI is disabled

```


2. **Enable & Handle `IRQ_UART0` in `src/kernel/gic.c`:**
```c
// Inside gic_init_distributor():
for (u32 i = 0; i < (lines + 15) / 16; i++)
    device_put_u32(GICD_ICFGR + i * 4, 0); // level-sensitive (PCIe/UART)
arch_dsb_sy();

gic_enable_irq(IRQ_UART0, 0x01);     // Route PL011 UART0 RX/RT IRQ to Core 0
gic_enable_irq(IRQ_PCIE_INTA, 0x01); // Active: PCIe legacy INTA
gic_enable_irq(IRQ_PCIE_MSI, 0x01);  // Compatibility only; MSI disabled in pcie.c

// Inside handle_irq_c():
if (irq == IRQ_UART0)
{
    uart_handle_irq();
}
else if (irq == IRQ_PCIE_MSI || irq == IRQ_PCIE_INTA)
{
    if (irq == IRQ_PCIE_MSI)
        pcie_msi_ack();
    xhci_poll();
}

```


*(Call `uart_enable_rx_irq();` in `main.c` only after `usbhid_init()` and `gic_init_distributor()` have initialized `kbd_rx.lock` and GIC routing.)*

---

### 4. Event-Driven `file_read()` (`src/kernel/file.c`)

Replace the `while (1)` `yield()` loop in `FD_CONSOLE` with a single `console_getc_blocking(f->nonblock)` call:

```c
    if (f->type == FD_CONSOLE)
    {
        if (len == 0)
            return 0;
        u64 pa = walkaddr_write(p->pagetable, uva);
        if (!pa)
            return -1;

        int ch = console_getc_blocking(f->nonblock);
        if (ch < 0)
            return 0;

        *(u8 *)P2V(pa) = (u8)ch;
        return 1;
    }

```

### Verification

1. **Blocking Serial & USB Input (`sh.elf`):** Boot with `make clean && make && make run`, leave `sh` idle (confirming `0%` CPU busy-wait), then type commands in both `-serial stdio` and the QEMU Cocoa GUI window (`usb-kbd`)—both wake `sh` immediately via `wakeup(&kbd_rx)`.
2. **Non-Blocking Console (`testmouse.elf`):** Run `testmouse` (which opens `/dev/console` with `O_RDONLY | O_NONBLOCK`), verify mouse motion remains smooth while `read(kfd, &c, 1)` returns `0` immediately, and press `'q'` from either keyboard source to exit cleanly.