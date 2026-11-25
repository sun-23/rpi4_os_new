#include "ulib.h"

void _start(void)
{
    printf("\n[init] xv6-rpi4 PID %d starting interactive shell...\n", getpid());

    while (1)
    {
        int pid = fork();
        if (pid < 0)
        {
            printf("[init] fork failed\n");
            exit(1);
        }
        if (pid == 0)
        {
            const char *argv[] = {"/SH.ELF", 0};
            exec("/SH.ELF", argv);
            printf("[init] exec /SH.ELF failed\n");
            exit(1);
        }
        int status = 0;
        int wpid;
        while ((wpid = wait(&status)) >= 0 && wpid != pid)
        {
        }
        printf("[init] shell exited (status=%d), restarting...\n", status);
    }
}