// BCM2711 PWM audio driver for the Raspberry Pi 4 3.5 mm headphone jack.
//
// The first implementation feeds the PWM FIFO from a kernel thread and a
// 64 KB PCM ring buffer. It deliberately avoids DMA: the thread busy-waits
// for FIFO space and therefore consumes one core while audio is playing.
// The user-visible device is /dev/audio with a fixed format:
//   44100 Hz, signed 16-bit little-endian, stereo interleaved.

#include "aarch64.h"
#include "define.h"
#include "printf.h"
#include "proc.h"
#include "pwm_audio.h"
#include "spinlock.h"
#include "uart.h"

#define PWM_BASE (PERIPH_BASE + 0x20C800)

#define PWM_CTL (PWM_BASE + 0x00)
#define PWM_STA (PWM_BASE + 0x04)
#define PWM_DMAC (PWM_BASE + 0x08)
#define PWM_RNG1 (PWM_BASE + 0x10)
#define PWM_DAT1 (PWM_BASE + 0x14)
#define PWM_FIF1 (PWM_BASE + 0x18)
#define PWM_RNG2 (PWM_BASE + 0x20)
#define PWM_DAT2 (PWM_BASE + 0x24)

#define GPFSEL4 (PERIPH_BASE + 0x200010)
#define GPIO_PUP_PDN2 (PERIPH_BASE + 0x2000EC)

#define PWM_CTL_PWEN1 (1U << 0)
#define PWM_CTL_USEF1 (1U << 5)
#define PWM_CTL_CLRF1 (1U << 6)
#define PWM_CTL_PWEN2 (1U << 8)
#define PWM_CTL_USEF2 (1U << 13)

#define PWM_STA_FULL1 (1U << 0)

// BCM2711 audio jack uses PWM1 at 0xFE20C800. The reference driver runs
// the PWM clock at 125 MHz (PLLD 750 MHz / 6) and picks the largest range
// that gives 44100 samples/second.
#define PWM_CLOCK_HZ 125000000U
#define PWM_RANGE ((PWM_CLOCK_HZ + PWM_AUDIO_RATE / 2U) / PWM_AUDIO_RATE)

// Clock manager, PWM clock generator (GP0CTL/GP0DIV + clock index 6).
#define CM_PWMCTL (PERIPH_BASE + 0x1010A0)
#define CM_PWMDIV (PERIPH_BASE + 0x1010A4)

#define CM_PASSWD 0x5A000000U
#define CM_CTL_MASH(x) ((u32)(x) << 9)
#define CM_CTL_BUSY (1U << 7)
#define CM_CTL_KILL (1U << 5)
#define CM_CTL_ENAB (1U << 4)
#define CM_CTL_SRC(x) ((u32)(x) << 0)
#define CM_DIV_DIVI(x) ((u32)(x) << 12)
#define CM_DIV_DIVF(x) ((u32)(x) << 0)

#define CM_SRC_PLLD 6U
#define CM_PLLD_DIV 6U

// Free-running byte counters. The ring capacity is a power of two so the
// index can be masked.
#define AUDIO_RING_SIZE 65536U
#define AUDIO_RING_MASK (AUDIO_RING_SIZE - 1U)

static Spinlock audio_lock;
static u8 audio_ring[AUDIO_RING_SIZE] __attribute__((aligned(16)));
static u32 audio_r;
static u32 audio_w;
static int audio_cond;
static bool audio_ready;
static volatile bool probe_active;
static volatile bool probe_faulted;

// Optional hardware probe. QEMU's raspi4b machine does not implement the
// BCM2711 PWM block, so a raw read would otherwise panic. The synchronous
// exception handler calls pwm_audio_probe_fault() for a fault inside the
// PWM page and resumes after the single ldr instruction.
static bool pwm_block_present(void)
{
    u32 value;
    probe_faulted = false;
    probe_active = true;
    asm volatile("ldr %w0, [%1]" : "=r"(value) : "r"((u64)PWM_CTL) : "memory");
    probe_active = false;
    (void)value;
    return !probe_faulted;
}

bool pwm_audio_probe_fault(u64 far)
{
    if (!probe_active || far < PWM_BASE || far >= PWM_BASE + 0x1000U)
        return false;
    probe_active = false;
    probe_faulted = true;
    return true;
}

static void pwm_delay_us(u32 us)
{
    u64 freq = get_clock_frequency();
    u64 ticks = (freq / 1000000ULL) * (u64)us;
    u64 start = get_timestamp();
    while ((get_timestamp() - start) < ticks)
        asm volatile("nop");
}

static void pwm_fifo_put(u32 word)
{
    // Wait until the shared PWM FIFO has room. This is a busy-wait on the
    // audio thread; on a 4-core Pi one core is dedicated to audio while
    // samples are playing. The bound prevents a dead/misconfigured PWM
    // clock from wedging the audio thread (and its ring-buffer writers).
    for (u32 spin = 0; spin < 2000000U; spin++)
    {
        if (!(device_get_u32(PWM_STA) & PWM_STA_FULL1))
        {
            device_put_u32(PWM_FIF1, word);
            return;
        }
        arch_yield();
    }
}

static void pwm_feed(const u8 *buf, u32 len)
{
    for (u32 i = 0; i + 3 < len; i += 4)
    {
        i16 left = (i16)((u16)buf[i] | ((u16)buf[i + 1] << 8));
        i16 right = (i16)((u16)buf[i + 2] | ((u16)buf[i + 3] << 8));

        u32 l = (u32)(((i32)left + 32768) * (i32)PWM_RANGE) >> 16;
        u32 r = (u32)(((i32)right + 32768) * (i32)PWM_RANGE) >> 16;
        if (l >= PWM_RANGE)
            l = PWM_RANGE - 1;
        if (r >= PWM_RANGE)
            r = PWM_RANGE - 1;

        // The BCM2711 PWM1 block consumes one 32-bit FIFO word per channel
        // sample; the reference driver pushes left then right.
        pwm_fifo_put(l);
        pwm_fifo_put(r);
    }
}

static void audio_thread(void)
{
    static u8 chunk[4096] __attribute__((aligned(16)));

    for (;;)
    {
        acquire(&audio_lock);
        while (audio_r == audio_w)
            sleep(&audio_cond, &audio_lock);

        u32 count = audio_w - audio_r;
        if (count > sizeof(chunk))
            count = sizeof(chunk);
        count &= ~3U;

        for (u32 i = 0; i < count; i++)
            chunk[i] = audio_ring[(audio_r + i) & AUDIO_RING_MASK];
        audio_r += count;
        wakeup(&audio_cond);
        release(&audio_lock);

        pwm_feed(chunk, count);
    }
}

bool pwm_audio_ready(void)
{
    return audio_ready;
}

bool pwm_audio_init(void)
{
    if (audio_ready)
        return true;

    initlock(&audio_lock, "pwm_audio");

    if (!pwm_block_present())
    {
        kprintf("pwm_audio: PWM block is not present (QEMU?); audio disabled\n");
        return false;
    }

    // Start the PWM clock at 125 MHz: PLLD (750 MHz) / 6.
    device_put_u32(CM_PWMCTL, CM_PASSWD | CM_CTL_KILL);
    for (u32 spin = 0; spin < 100000; spin++)
    {
        if (!(device_get_u32(CM_PWMCTL) & CM_CTL_BUSY))
            break;
        arch_yield();
    }
    pwm_delay_us(10);

    device_put_u32(CM_PWMDIV,
                   CM_PASSWD | CM_DIV_DIVI(CM_PLLD_DIV) | CM_DIV_DIVF(0));
    pwm_delay_us(10);
    device_put_u32(CM_PWMCTL,
                   CM_PASSWD | CM_CTL_MASH(0) | CM_CTL_SRC(CM_SRC_PLLD));
    pwm_delay_us(10);
    device_put_u32(CM_PWMCTL,
                   device_get_u32(CM_PWMCTL) | CM_PASSWD | CM_CTL_ENAB);
    pwm_delay_us(2000);

    // GPIO40 -> PWM0, GPIO41 -> PWM1, ALT0.
    u32 sel = device_get_u32(GPFSEL4);
    sel &= ~((7U << 0) | (7U << 3));
    sel |= ((4U << 0) | (4U << 3));
    device_put_u32(GPFSEL4, sel);

    // Disable pull-up/down on GPIO40/41 (GPIO_PUP_PDN_CNTRL_REG2).
    u32 pup = device_get_u32(GPIO_PUP_PDN2);
    pup &= ~((3U << 16) | (3U << 18));
    device_put_u32(GPIO_PUP_PDN2, pup);
    arch_dsb_sy();

    // Disable PWM while programming it.
    device_put_u32(PWM_CTL, 0);
    device_put_u32(PWM_DMAC, 0);
    device_put_u32(PWM_RNG1, PWM_RANGE);
    device_put_u32(PWM_RNG2, PWM_RANGE);
    device_put_u32(PWM_DAT1, PWM_RANGE / 2);
    device_put_u32(PWM_DAT2, PWM_RANGE / 2);

    // Clear the FIFO, then enable both PWM channels and their FIFOs.
    device_put_u32(PWM_CTL, PWM_CTL_CLRF1);
    arch_dsb_sy();

    device_put_u32(PWM_CTL,
                   PWM_CTL_PWEN1 | PWM_CTL_USEF1 |
                       PWM_CTL_PWEN2 | PWM_CTL_USEF2 |
                       PWM_CTL_CLRF1);
    arch_dsb_sy();
    pwm_delay_us(2000);

    audio_r = 0;
    audio_w = 0;
    audio_ready = true;

    if (!kthread_create("audio", audio_thread))
    {
        audio_ready = false;
        kprintf("pwm_audio: failed to create audio thread\n");
        return false;
    }

    kprintf("pwm_audio: ready rate=%u Hz clock=%u Hz range=%u\n",
            PWM_AUDIO_RATE, PWM_CLOCK_HZ, PWM_RANGE);
    return true;
}

isize pwm_audio_write_bytes(const void *buf, usize len)
{
    if (!audio_ready)
        return -1;

    // The device format is fixed 16-bit stereo, so only complete sample
    // frames are accepted.
    len &= ~(usize)3;
    if (len == 0)
        return 0;

    const u8 *p = (const u8 *)buf;
    usize total = 0;

    acquire(&audio_lock);
    while (total < len)
    {
        while ((audio_w - audio_r) == AUDIO_RING_SIZE)
            sleep(&audio_cond, &audio_lock);

        u32 space = AUDIO_RING_SIZE - (audio_w - audio_r);
        usize chunk = MIN((usize)space, len - total);
        chunk &= ~(usize)3;
        if (chunk == 0)
            continue;

        for (usize i = 0; i < chunk; i++)
            audio_ring[(audio_w + (u32)i) & AUDIO_RING_MASK] = p[total + i];

        audio_w += (u32)chunk;
        total += chunk;
        wakeup(&audio_cond);
    }
    release(&audio_lock);

    return (isize)total;
}
