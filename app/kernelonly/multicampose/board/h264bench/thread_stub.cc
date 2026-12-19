/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* No-op thread layer for openh264's decoder on a baremetal core: it runs with 0 worker threads,
 * so these are only reached for bookkeeping (create / destroy of unused objects). */
#include "WelsThreadLib.h"
#include "wels_decoder_thread.h"

WELS_THREAD_ERROR_CODE WelsMutexInit(WELS_MUTEX *) { return 0; }
WELS_THREAD_ERROR_CODE WelsMutexLock(WELS_MUTEX *) { return 0; }
WELS_THREAD_ERROR_CODE WelsMutexUnlock(WELS_MUTEX *) { return 0; }
WELS_THREAD_ERROR_CODE WelsMutexDestroy(WELS_MUTEX *) { return 0; }
int32_t GetCPUCount() { return 1; }
int EventCreate(SWelsDecEvent *, int, int) { return 0; }
void EventPost(SWelsDecEvent *) {}
int EventWait(SWelsDecEvent *, int32_t) { return 0; }
void EventReset(SWelsDecEvent *) {}
void EventDestroy(SWelsDecEvent *) {}
int SemCreate(SWelsDecSemphore *, long, long) { return 0; }
int SemWait(SWelsDecSemphore *, int32_t) { return 0; }
void SemRelease(SWelsDecSemphore *, long *) {}
void SemDestroy(SWelsDecSemphore *) {}
int ThreadCreate(SWelsDecThread *, LPWELS_THREAD_ROUTINE, void *) { return -1; }
int ThreadWait(SWelsDecThread *) { return 0; }
