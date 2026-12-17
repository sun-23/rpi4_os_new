// Doom sound module for the xv6-rpi4 audio device (/dev/audio).
//
// The kernel device has a fixed format: 48000 Hz, S16_LE, stereo. Doom's
// DMX sound effects are 8-bit unsigned mono, usually at 11025 Hz, so this
// module mixes a small fixed number of channels and resamples with integer
// fixed-point arithmetic.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "doomtype.h"
#include "i_sound.h"
#include "w_wad.h"
#include "z_zone.h"
#include "m_misc.h"
#include "deh_str.h"
#include "doomgeneric.h"

#include "os_lib.h"

#define NUM_CHANNELS 16
#define AUDIO_RATE 48000U

typedef struct
{
    uint8_t *samples;
    uint32_t len;
    uint64_t pos; // 16.16 fixed-point source position
    uint32_t step;
    int vol;
    int sep;
    bool active;
} DoomChannel;

static DoomChannel channels[NUM_CHANNELS];
static int audio_fd = -1;
static bool sound_initialized;
static bool use_sfx_prefix;
static uint32_t last_ms;

static void free_channel(int i)
{
    if (channels[i].samples)
        free(channels[i].samples);
    channels[i].samples = NULL;
    channels[i].active = false;
    channels[i].pos = 0;
    channels[i].len = 0;
}

static void get_sfx_lump_name(sfxinfo_t *sfx, char *buf, size_t buf_len)
{
    if (sfx->link != NULL)
        sfx = sfx->link;

    if (use_sfx_prefix)
        M_snprintf(buf, buf_len, "ds%s", DEH_String(sfx->name));
    else
        M_StringCopy(buf, DEH_String(sfx->name), buf_len);
}

static boolean RPI4_Init(boolean use_prefix)
{
    use_sfx_prefix = use_prefix;

    audio_fd = open("/dev/audio", O_WRONLY);
    if (audio_fd < 0)
    {
        fprintf(stderr, "rpi4sound: /dev/audio is not available\n");
        return false;
    }

    memset(channels, 0, sizeof(channels));
    last_ms = DG_GetTicksMs();
    sound_initialized = true;
    fprintf(stderr, "rpi4sound: /dev/audio initialized (%u Hz S16 stereo)\n",
            AUDIO_RATE);
    return true;
}

static void RPI4_Shutdown(void)
{
    for (int i = 0; i < NUM_CHANNELS; i++)
        free_channel(i);
    if (audio_fd >= 0)
        close(audio_fd);
    audio_fd = -1;
    sound_initialized = false;
}

static int RPI4_GetSfxLumpNum(sfxinfo_t *sfx)
{
    char namebuf[9];
    get_sfx_lump_name(sfx, namebuf, sizeof(namebuf));
    return W_GetNumForName(namebuf);
}

static void RPI4_UpdateSoundParams(int channel, int vol, int sep)
{
    if (channel < 0 || channel >= NUM_CHANNELS)
        return;
    channels[channel].vol = vol;
    channels[channel].sep = sep;
}

static int RPI4_StartSound(sfxinfo_t *sfxinfo, int channel, int vol, int sep)
{
    if (!sound_initialized || channel < 0 || channel >= NUM_CHANNELS)
        return -1;

    DoomChannel *c = &channels[channel];
    free_channel(channel);

    int lump = sfxinfo->lumpnum;
    if (lump < 0)
        return -1;

    int lumplen = W_LumpLength((unsigned int)lump);
    uint8_t *data = (uint8_t *)W_CacheLumpNum(lump, PU_STATIC);
    if (data == NULL || lumplen < 8 || data[0] != 0x03 || data[1] != 0x00)
    {
        W_ReleaseLumpNum(lump);
        return -1;
    }

    int samplerate = data[2] | (data[3] << 8);
    uint32_t length = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
                      ((uint32_t)data[6] << 16) |
                      ((uint32_t)data[7] << 24);

    if (length > (uint32_t)lumplen - 8U || length <= 48U)
    {
        W_ReleaseLumpNum(lump);
        return -1;
    }

    // DMX skips the first 16 and last 16 bytes; the actual unsigned 8-bit
    // PCM starts at offset 24 of the lump.
    uint32_t sample_len = length - 32U;
    uint8_t *copy = (uint8_t *)malloc(sample_len);
    if (copy == NULL)
    {
        W_ReleaseLumpNum(lump);
        return -1;
    }

    memcpy(copy, data + 24, sample_len);
    W_ReleaseLumpNum(lump);

    c->samples = copy;
    c->len = sample_len;
    c->pos = 0;
    c->step = (uint32_t)(((uint64_t)samplerate << 16) / AUDIO_RATE);
    c->vol = vol;
    c->sep = sep;
    c->active = true;
    return channel;
}

static void RPI4_StopSound(int channel)
{
    if (channel >= 0 && channel < NUM_CHANNELS)
        free_channel(channel);
}

static boolean RPI4_SoundIsPlaying(int channel)
{
    if (channel < 0 || channel >= NUM_CHANNELS)
        return false;
    DoomChannel *c = &channels[channel];
    return c->active && (c->pos >> 16) < c->len;
}

static void RPI4_UpdateSound(void)
{
    if (!sound_initialized)
        return;

    uint32_t now = DG_GetTicksMs();
    uint32_t elapsed = now - last_ms;
    last_ms = now;

    if (elapsed > 100)
        elapsed = 100;
    if (elapsed == 0)
        return;

    bool any = false;
    for (int i = 0; i < NUM_CHANNELS; i++)
        if (channels[i].active)
            any = true;
    if (!any)
        return;

    uint32_t frames = (elapsed * AUDIO_RATE) / 1000U;
    if (frames == 0)
        return;
    if (frames > 4410)
        frames = 4410;

    static int16_t mix[4410 * 2];

    // Compute the per-channel gains once per update instead of once per
    // output frame. The old inner-loop division by 127 was a measurable CPU
    // cost while Doom was rendering.
    int32_t lgain[NUM_CHANNELS];
    int32_t rgain[NUM_CHANNELS];
    for (int i = 0; i < NUM_CHANNELS; i++)
    {
        DoomChannel *c = &channels[i];
        int32_t l = ((254 - c->sep) * c->vol) / 127;
        int32_t r = (c->sep * c->vol) / 127;
        if (l < 0)
            l = 0;
        else if (l > 255)
            l = 255;
        if (r < 0)
            r = 0;
        else if (r > 255)
            r = 255;
        lgain[i] = l;
        rgain[i] = r;
    }

    for (uint32_t f = 0; f < frames; f++)
    {
        int32_t l = 0;
        int32_t r = 0;

        for (int i = 0; i < NUM_CHANNELS; i++)
        {
            DoomChannel *c = &channels[i];
            if (!c->active || (c->pos >> 16) >= c->len)
                continue;

            int32_t s = (int32_t)c->samples[c->pos >> 16] - 128;
            l += (s * lgain[i]) >> 2;
            r += (s * rgain[i]) >> 2;
            c->pos += c->step;
        }

        if (l < -32768)
            l = -32768;
        else if (l > 32767)
            l = 32767;
        if (r < -32768)
            r = -32768;
        else if (r > 32767)
            r = 32767;

        mix[f * 2] = (int16_t)l;
        mix[f * 2 + 1] = (int16_t)r;
    }

    for (int i = 0; i < NUM_CHANNELS; i++)
    {
        DoomChannel *c = &channels[i];
        if (c->active && (c->pos >> 16) >= c->len)
            free_channel(i);
    }

    i64 n = write(audio_fd, mix, (usize)frames * 4U);
    if (n < 0)
    {
        fprintf(stderr, "rpi4sound: write failed\n");
        close(audio_fd);
        audio_fd = -1;
        sound_initialized = false;
    }
}

static void RPI4_PrecacheSounds(sfxinfo_t *sounds, int num_sounds)
{
    (void)sounds;
    (void)num_sounds;
}

static snddevice_t sound_devices[] = {
    SNDDEVICE_SB,
    SNDDEVICE_PAS,
    SNDDEVICE_GUS,
    SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS,
    SNDDEVICE_AWE32,
};

sound_module_t DG_sound_module = {
    sound_devices,
    (int)(sizeof(sound_devices) / sizeof(sound_devices[0])),
    RPI4_Init,
    RPI4_Shutdown,
    RPI4_GetSfxLumpNum,
    RPI4_UpdateSound,
    RPI4_UpdateSoundParams,
    RPI4_StartSound,
    RPI4_StopSound,
    RPI4_SoundIsPlaying,
    RPI4_PrecacheSounds,
};

// Music is not implemented yet. Doom calls the module when music is enabled
// in the config, so provide a harmless stub that reports failure to init.

static boolean MUSIC_Init(void) { return false; }
static void MUSIC_Shutdown(void) {}
static void MUSIC_SetVolume(int volume) { (void)volume; }
static void MUSIC_Pause(void) {}
static void MUSIC_Resume(void) {}
static void *MUSIC_Register(void *data, int len) { (void)data; (void)len; return NULL; }
static void MUSIC_Unregister(void *handle) { (void)handle; }
static void MUSIC_Play(void *handle, boolean looping) { (void)handle; (void)looping; }
static void MUSIC_Stop(void) {}
static boolean MUSIC_IsPlaying(void) { return false; }
static void MUSIC_Poll(void) {}

static snddevice_t music_devices[] = {
    SNDDEVICE_SB,
};

music_module_t DG_music_module = {
    music_devices,
    (int)(sizeof(music_devices) / sizeof(music_devices[0])),
    MUSIC_Init,
    MUSIC_Shutdown,
    MUSIC_SetVolume,
    MUSIC_Pause,
    MUSIC_Resume,
    MUSIC_Register,
    MUSIC_Unregister,
    MUSIC_Play,
    MUSIC_Stop,
    MUSIC_IsPlaying,
    MUSIC_Poll,
};
