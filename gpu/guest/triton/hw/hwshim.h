/* Forced into every file of the driver by build.sh. wdm.h only declares KeQueryInterruptTime for ARM64
 * as a macro under conditions this build does not meet; the interrupt time is a field of the shared
 * user data page. */
#pragma once
#ifndef KeQueryInterruptTime
#define KeQueryInterruptTime() (*(volatile unsigned __int64 *)0xFFFFF78000000008ULL)
#endif
