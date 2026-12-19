#include "rng.h"

#include "aarch64.h"
#include "pcie.h"
#include "printf.h"
#include "spinlock.h"
#include "string.h"
#include "vm.h"

// BCM2711 RNG200 peripheral
#define RNG200_BASE       P2V(0xFE104000ULL)
#define RNG_CTRL          0x00
#define RNG_SOFT_RESET    0x04
#define RNG_RBG_SOFT_RST  0x08
#define RNG_TOTAL_BIT_CNT 0x0C
#define RNG_FIFO_DATA     0x20
#define RNG_FIFO_COUNT    0x24

#define RNG_CTRL_RBGEN    (1U << 0)
#define RNG_CTRL_DIV_SHIFT 13

static inline u32 rng_mmio_read(u32 off)
{
    return *(volatile u32 *)(RNG200_BASE + off);
}

static inline void rng_mmio_write(u32 off, u32 val)
{
    *(volatile u32 *)(RNG200_BASE + off) = val;
}

static Spinlock rng_lock = {0, "rng", 0};
static bool rng_hw_ok = false;
static u32 chacha_state[16];
static u64 chacha_counter = 0;

static inline u32 rotl32(u32 v, int n)
{
    return (v << n) | (v >> (32 - n));
}

static void chacha_qr(u32 x[16], int a, int b, int c, int d)
{
    x[a] += x[b]; x[d] = rotl32(x[d] ^ x[a], 16);
    x[c] += x[d]; x[b] = rotl32(x[b] ^ x[c], 12);
    x[a] += x[b]; x[d] = rotl32(x[d] ^ x[a], 8);
    x[c] += x[d]; x[b] = rotl32(x[b] ^ x[c], 7);
}

static void chacha20_block(u32 out[16], const u32 in[16])
{
    for (int i = 0; i < 16; i++)
        out[i] = in[i];
    for (int i = 0; i < 10; i++)
    {
        chacha_qr(out, 0, 4, 8, 12);
        chacha_qr(out, 1, 5, 9, 13);
        chacha_qr(out, 2, 6, 10, 14);
        chacha_qr(out, 3, 7, 11, 15);
        chacha_qr(out, 0, 5, 10, 15);
        chacha_qr(out, 1, 6, 11, 12);
        chacha_qr(out, 2, 7, 8, 13);
        chacha_qr(out, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; i++)
        out[i] += in[i];
}

static bool rng200_read_word(u32 *out)
{
    for (int i = 0; i < 10000; i++)
    {
        if ((rng_mmio_read(RNG_FIFO_COUNT) & 0xFFU) > 0)
        {
            *out = rng_mmio_read(RNG_FIFO_DATA);
            return true;
        }
    }
    return false;
}

static void rng_reseed_locked(void)
{
    // "expand 32-byte k"
    chacha_state[0] = 0x61707865U;
    chacha_state[1] = 0x3320646eU;
    chacha_state[2] = 0x79622d32U;
    chacha_state[3] = 0x6b206574U;

    for (int i = 4; i < 12; i++)
    {
        u32 hw = 0;
        u64 t1 = get_timestamp();
        if (rng_hw_ok && rng200_read_word(&hw))
        {
            chacha_state[i] ^= hw ^ (u32)t1;
        }
        else
        {
            // Software jitter fallback (QEMU / no RNG200)
            volatile u32 spin = 0;
            for (int j = 0; j < 17; j++)
                spin += (u32)(get_timestamp() ^ (u64)j);
            u64 t2 = get_timestamp();
            chacha_state[i] ^= (u32)(t1 ^ (t2 >> 3) ^ (t2 << 13) ^ spin ^ (u32)(i * 0x9E3779B9U));
        }
    }

    u64 now = get_timestamp();
    chacha_state[12] = (u32)chacha_counter;
    chacha_state[13] = (u32)(chacha_counter >> 32);
    chacha_state[14] = (u32)now;
    chacha_state[15] = (u32)(now >> 32);
}

void rng_init(void)
{
    acquire(&rng_lock);
    rng_hw_ok = false;

    if (!pcie_is_qemu())
    {
        rng_mmio_write(RNG_SOFT_RESET, 0x1U);
        rng_mmio_write(RNG_RBG_SOFT_RST, 0x1U);
        rng_mmio_write(RNG_RBG_SOFT_RST, 0x0U);
        rng_mmio_write(RNG_CTRL, RNG_CTRL_RBGEN | (3U << RNG_CTRL_DIV_SHIFT));

        // Warm-up: discard initial words
        u32 dummy = 0;
        if (rng200_read_word(&dummy))
        {
            rng_hw_ok = true;
            for (int i = 0; i < 4; i++)
                rng200_read_word(&dummy);
        }
    }

    rng_reseed_locked();
    release(&rng_lock);

    kprintf("rng: %s\n", rng_hw_ok ? "BCM2711 RNG200 hardware entropy active"
                                   : "QEMU/software ChaCha20 CSPRNG fallback");
}

bool rng_is_hw(void)
{
    return rng_hw_ok;
}

int rng_bytes(void *buf, usize len)
{
    if (!buf && len > 0)
        return -1;
    if (len == 0)
        return 0;

    u8 *dst = (u8 *)buf;
    usize off = 0;

    acquire(&rng_lock);
    while (off < len)
    {
        // Mix fresh hardware word or timestamp into state every block
        u32 hw = 0;
        if (rng_hw_ok && rng200_read_word(&hw))
            chacha_state[4] ^= hw;
        chacha_state[14] ^= (u32)get_timestamp();

        chacha_counter++;
        chacha_state[12] = (u32)chacha_counter;
        chacha_state[13] = (u32)(chacha_counter >> 32);

        u32 block[16];
        chacha20_block(block, chacha_state);

        // Forward secrecy: mix part of output back into key
        chacha_state[5] ^= block[12];
        chacha_state[6] ^= block[13];
        chacha_state[7] ^= block[14];
        chacha_state[8] ^= block[15];

        usize chunk = len - off;
        if (chunk > 48)
            chunk = 48;
        memcpy(dst + off, block, chunk);
        off += chunk;
    }
    release(&rng_lock);
    return 0;
}
