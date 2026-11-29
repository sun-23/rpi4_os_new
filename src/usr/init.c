/*บูตเข้า Wayland Compositor อัตโนมัติ
ปรับลูปหลักให้ fork() + exec("compositor.elf")เป็นอันดับแรก 
ถ้าไม่พบ COMPOSITOR.ELF ใน SD card ก็จะ fallback ไปรัน sh.elf*/
#include "ulib.h"

void _start(void)
{
    printf("init: starting Wayland Desktop Environment...\n");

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

            // Fallback: ถ้ายังไม่ได้คอมไพล์ compositor.elf ให้รัน sh.elf บน serial console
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

        printf("init: compositor exited (status=%d), dropping to recovery shell...\n", status);

        // เปิด shell บน serial console หลังออกจาก GUI (พิมพ์ exit เพื่อกลับเข้า GUI ใหม่)
        int sh_pid = fork();
        if (sh_pid == 0)
        {
            const char *sh_argv[] = {"sh.elf", 0};
            exec("sh.elf", sh_argv);
            exit(1);
        }
        while (wait(&status) != sh_pid)
        {
        }
    }
}