#pragma once

#include <sys/types.h>

#ifndef WNOHANG
#define WNOHANG 1
#endif

pid_t wait(int *status);
