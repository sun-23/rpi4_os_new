#include "audio.h"
#include "pwm_audio.h"
#include "usb_audio.h"

bool audio_ready(void)
{
    return usb_audio_ready() || pwm_audio_ready();
}

isize audio_write_bytes(const void *buf, usize len)
{
    if (usb_audio_ready())
        return usb_audio_write_bytes(buf, len);
    if (pwm_audio_ready())
        return pwm_audio_write_bytes(buf, len);
    return -1;
}
