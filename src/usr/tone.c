// /dev/audio smoke test: 440 Hz square wave for two seconds.
#include "os_lib.h"
#include <unistd.h>

#define RATE 48000
#define FREQ 440
#define AMPLITUDE 8000
#define CHUNK_FRAMES 1024
#define SECONDS 2

void _start(void)
{
    int fd = open("/dev/audio", O_WRONLY);
    if (fd < 0)
    {
        printf("tone: /dev/audio is not available\n");
        exit(1);
    }

    static i16 buf[CHUNK_FRAMES * 2];
    int phase = 0;
    int total = RATE * SECONDS;
    int written = 0;

    while (written < total)
    {
        int frames = total - written;
        if (frames > CHUNK_FRAMES)
            frames = CHUNK_FRAMES;

        for (int i = 0; i < frames; i++)
        {
            i16 sample = (phase < RATE / 2) ? AMPLITUDE : -AMPLITUDE;
            phase += FREQ;
            if (phase >= RATE)
                phase -= RATE;

            buf[i * 2] = sample;
            buf[i * 2 + 1] = sample;
        }

        isize n = write(fd, buf, (usize)frames * 4);
        if (n <= 0)
        {
            usleep(10000);
            continue;
        }

        int done = (int)(n / 4);
        written += done;
        // /dev/audio is non-blocking now; pace the producer to real time.
        usleep((unsigned int)((done * 1000000) / RATE));
    }

    close(fd);
    printf("tone: done (%d frames)\n", written);
    exit(0);
}
