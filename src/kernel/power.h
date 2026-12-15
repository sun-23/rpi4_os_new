#pragma once

// Power management for the Raspberry Pi 4.
void power_off(void) __attribute__((noreturn));
void reboot(void) __attribute__((noreturn));
