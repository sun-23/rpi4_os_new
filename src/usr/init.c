/*บูตเข้า Wayland Compositor อัตโนมัติ พร้อมเปิด shell บน serial console
อย่างถาวร (ทำงานคู่ขนานกับ GUI) ถ้าออก shell จะถูกเปิดใหม่ให้อัตโนมัติ*/
#include "os_lib.h"

static void serial_shell_loop(void)
{
    for (;;)
    {
        int pid = fork();
        if (pid < 0)
        {
            printf("init: serial shell fork failed\n");
            exit(1);
        }

        if (pid == 0)
        {
            const char *sh_argv[] = {"sh.elf", 0};
            exec("sh.elf", sh_argv);
            printf("init: cannot exec sh.elf on serial console\n");
            exit(1);
        }

        int status = 0;
        while (wait(&status) != pid)
        {
        }
        printf("init: serial shell exited (status=%d), restarting...\n", status);
    }
}

void _start(void)
{
    printf("init: starting Wayland Desktop Environment...\n");

    // Keep a shell on the serial console available independently of the GUI.
    // but it bug when typing on serial console, so I comment it out for now.
    // int shell_pid = fork();
    // if (shell_pid == 0)
    // {
    //     serial_shell_loop();
    //     exit(1);
    // }

    while (1)
    {
        int pid = fork();
        if (pid < 0)
        {
            printf("init: fork failed\n");
            exit(1);
        }

        if (pid == 0)
        {
            // ลองรัน Wayland Compositor ก่อน
            const char *wl_argv[] = {"compositor.elf", 0};
            exec("compositor.elf", wl_argv);

            // Fallback: ถ้ายังไม่ได้คอมไพล์ compositor.elf ให้รัน sh.elf
            printf("init: compositor.elf not found, falling back to sh.elf\n");
            const char *sh_argv[] = {"sh.elf", 0};
            exec("sh.elf", sh_argv);
            exit(1);
        }

        // รอให้ compositor.elf ทำงาน (หรือรอจนกว่าผู้ใช้จะกดออก)
        int status = 0;
        while (wait(&status) != pid)
        {
            // เก็บกวาด zombie processes ที่อาจถูก reparent มายัง init
        }

        printf("init: compositor exited (status=%d), restarting...\n", status);
    }
}
