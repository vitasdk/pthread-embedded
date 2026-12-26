/*
 * psp_osal.c
 *
 * Description:
 *
 * --------------------------------------------------------------------------
 *
 *      Pthreads-embedded (PTE) - POSIX Threads Library for embedded systems
 *      Copyright(C) 2008 Jason Schmidlapp
 *
 *      Contact Email: jschmidlapp@users.sourceforge.net
 *
 *      This library is free software; you can redistribute it and/or
 *      modify it under the terms of the GNU Lesser General Public
 *      License as published by the Free Software Foundation; either
 *      version 2 of the License, or (at your option) any later version.
 *
 *      This library is distributed in the hope that it will be useful,
 *      but WITHOUT ANY WARRANTY; without even the implied warranty of
 *      MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *      Lesser General Public License for more details.
 *
 *      You should have received a copy of the GNU Lesser General Public
 *      License along with this library in the file COPYING.LIB;
 *      if not, write to the Free Software Foundation, Inc.,
 *      59 Temple Place - Suite 330, Boston, MA 02111-1307, USA
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "pte_osal.h"
#include "pthread.h"

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/rng.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/error.h>
#include <psp2/kernel/processmgr.h>

#include <vitasdk/utils.h>

#if defined(__has_include)
# if __has_include(<sys/vita_thread.h>)
#  include <sys/vita_thread.h>
# endif
#endif
#ifndef __VITA_NEWLIB_OWNS_THREAD_SLOT__
#define __VITA_NEWLIB_OWNS_THREAD_SLOT__ 1
#endif

/* For ftime */
#include <sys/time.h>
#include <sys/types.h>
#include <sys/timeb.h>

// debug
#include <stdarg.h>

#define DEFAULT_STACK_SIZE_BYTES 0x1000

#define PTHREAD_EVID_CANCEL 0x1

/* No Vita wait can also end on a thread's cancel flag, so the cancellable waits below block in
 * slices and check the flag between them. A post or a thread's end still ends a slice at once;
 * the slice length only bounds how late a pthread_cancel is noticed. It starts short and doubles
 * up to MAX_POLLING_DELAY_IN_us, so a long wait wakes about 10 times a second rather than
 * thousands. */
#define MAX_POLLING_DELAY_IN_us (100 * 1000)

static inline SceUInt next_polling_delay(SceUInt delay)
{
	return delay < MAX_POLLING_DELAY_IN_us / 2 ? delay * 2 : MAX_POLLING_DELAY_IN_us;
}

#if 1
#include <psp2/kernel/clib.h>
#define DEBUG_PRINT(...) sceClibPrintf(__VA_ARGS__)
#else
#define DEBUG_PRINT(...)
#endif

typedef struct tlsKeyEntry
{
	struct tlsKeyEntry *next;
	unsigned int key;
	void *value;
} tlsKeyEntry;

/*
 * Data stored on a per-thread basis - allocated in pte_osThreadCreate
 * and freed in pte_osThreadDelete.
 */
typedef struct pspThreadData
  {
    /* Entry point and parameters to thread's main function */
    pte_osThreadEntryPoint entryPoint;
    void * argv;

    /* Semaphore used for cancellation.  Posted to by pte_osThreadCancel, 
       polled in pte_osSemaphoreCancellablePend */
	SceUID evid;

	/* Head of this thread's key/value list. Unused while newlib owns the
	   kernel TLS slot and keeps this list in a second slot of its own. */
	tlsKeyEntry *tls;

  } pspThreadData;

/* One kernel TLS slot per thread holds the pointer above, reachable from any
   other thread through its thid -- which pte_osThreadCancel and friends need
   and a TPIDRURO-relative block could never give them. */
#define PTE_TLS_KEY 0x89

#if __VITA_NEWLIB_OWNS_THREAD_SLOT__
static inline pspThreadData **pte_thread_slot(SceUID thid)
{
	return (pspThreadData **)vitasdk_get_pthread_data(thid);
}

static inline tlsKeyEntry **pte_tls_head(SceUID thid, pspThreadData *data)
{
	(void)data;
	return (tlsKeyEntry **)vitasdk_get_tls_data(thid);
}

static inline void pte_thread_slot_release(SceUID thid)
{
	vitasdk_delete_thread_reent(thid);
}
#else
static inline pspThreadData **pte_thread_slot(SceUID thid)
{
	return thid ? (pspThreadData **)sceKernelGetThreadTLSAddr(thid, PTE_TLS_KEY)
	            : (pspThreadData **)sceKernelGetTLSAddr(PTE_TLS_KEY);
}

static inline tlsKeyEntry **pte_tls_head(SceUID thid, pspThreadData *data)
{
	(void)thid;
	return data ? &data->tls : NULL;
}

static inline void pte_thread_slot_release(SceUID thid)
{
	*pte_thread_slot(thid) = NULL;
}
#endif

static inline int invert_priority(int priority)
{
	return (pte_osThreadGetMinPriority() - priority) + pte_osThreadGetMaxPriority();
}

/* A new thread's stub entry point.  It retrieves the real entry point from the per thread control
 * data as well as any parameters to this function, and then calls the entry point.
 */
int pspStubThreadEntry (unsigned int argc, void *argv)
{
	SceUID thid = sceKernelGetThreadId();
	pspThreadData *pThreadData = *pte_thread_slot(thid);
	return (*(pThreadData->entryPoint))(pThreadData->argv);
}

/****************************************************************************
 *
 * Initialization
 *
 ***************************************************************************/

pte_osResult pte_osInit(void)
{
	/* Allocate some memory for our per-thread control data.  We use this for:
	 * 1. Entry point and parameters for the user thread's main function.
	 * 2. Semaphore used for thread cancellation.
	 */
	pspThreadData *pThreadData = (pspThreadData *)calloc(1, sizeof(pspThreadData));

	if (pThreadData == NULL)
	{
		DEBUG_PRINT("malloc(pspThreadData): PTE_OS_NO_RESOURCES\n");
		return PTE_OS_NO_RESOURCES;
	}

	pspThreadData **addr = pte_thread_slot(0);

	pThreadData->evid = sceKernelCreateEventFlag("", 0, 0, NULL);

	*addr = pThreadData;
	return PTE_OS_OK;
}

/****************************************************************************
 *
 * Threads
 *
 ***************************************************************************/

pte_osResult pte_osThreadCreate(pte_osThreadEntryPoint entryPoint,
                                int stackSize,
                                int initialPriority,
                                void *argv,
                                pte_osThreadHandle* ppte_osThreadHandle)
{
	/* pthread_create was called by non-pthread thread */
	if (*pte_thread_slot(0) == NULL) {
		if (pte_osInit() != PTE_OS_OK) {
			return PTE_OS_NO_RESOURCES;
		}
	}

	SceUID thid;

	if (stackSize < DEFAULT_STACK_SIZE_BYTES)
		stackSize = DEFAULT_STACK_SIZE_BYTES;

	/* Allocate some memory for our per-thread control data.  We use this for:
	 * 1. Entry point and parameters for the user thread's main function.
	 * 2. Semaphore used for thread cancellation.
	 */
	pspThreadData *pThreadData = (pspThreadData *)calloc(1, sizeof(pspThreadData));

	if (pThreadData == NULL)
	{
		DEBUG_PRINT("malloc(pspThreadData): PTE_OS_NO_RESOURCES\n");
		return PTE_OS_NO_RESOURCES;
	}

	thid = sceKernelCreateThread("pthread",
								 pspStubThreadEntry,
								 invert_priority(initialPriority),
								 stackSize,
								 0,
								 0,
								 NULL);

	if (thid < 0)
	{
		// TODO: expand this further
		if (thid == SCE_KERNEL_ERROR_NO_MEMORY)
		{
			DEBUG_PRINT("sceKernelCreateThread: PTE_OS_NO_RESOURCES\n");
			return PTE_OS_NO_RESOURCES;
		}
		else
		{
			DEBUG_PRINT("sceKernelCreateThread: PTE_OS_GENERAL_FAILURE: %x\n", thid);
			return PTE_OS_GENERAL_FAILURE;
		}
	}

	pspThreadData **addr = pte_thread_slot(thid);

	*ppte_osThreadHandle = thid;
	pThreadData->entryPoint = entryPoint;
	pThreadData->argv = argv;
	pThreadData->evid = sceKernelCreateEventFlag("", 0, 0, NULL);

	*addr = pThreadData;
	return PTE_OS_OK;
}

pte_osResult pte_osThreadStart(pte_osThreadHandle osThreadHandle)
{
	sceKernelStartThread(osThreadHandle, 0, NULL);
	return PTE_OS_OK;
}

pte_osResult pte_osThreadDelete(pte_osThreadHandle handle)
{
	pspThreadData *pThreadData = *pte_thread_slot(handle);
	tlsKeyEntry **head = pte_tls_head(handle, pThreadData);
	tlsKeyEntry *entry = head ? *head : NULL;

	while (entry)
	{
		tlsKeyEntry *ent2 = entry;
		entry = entry->next;
		free(ent2);
	}

	if (head)
		*head = NULL;

	if (pThreadData)
	{
		sceKernelDeleteEventFlag(pThreadData->evid);
		free(pThreadData);
	}

	pte_thread_slot_release(handle);
	sceKernelDeleteThread(handle);
	return PTE_OS_OK;
}

// newlib, no public header: a thread must reclaim its own TLS-resident
// buffers before exiting, nothing can reach them from outside afterwards.
extern int vita_exit_thread(int exit_status);
extern int vita_exit_delete_thread(int exit_status);

pte_osResult pte_osThreadExitAndDelete(pte_osThreadHandle handle)
{
	pte_osThreadDelete(handle);
	vita_exit_delete_thread(0);
	return PTE_OS_OK;
}

void pte_osThreadExit()
{
	vita_exit_thread(0);
}

/*
 * This has to be cancellable, so we can't just call sceKernelWaitThreadEnd.
 * Instead, poll on this in a loop, like we do for a cancellable semaphore.
 */
pte_osResult pte_osThreadWaitForEnd(pte_osThreadHandle threadHandle)
{
	int status = 0;
	pspThreadData *pThreadData = *pte_thread_slot(0);
	SceUID evid = pThreadData->evid;
	SceUInt delay = POLLING_DELAY_IN_us;
	while (1)
	{
		unsigned int bits = 0;
		sceKernelPollEventFlag(evid, PTHREAD_EVID_CANCEL, SCE_EVENT_WAITAND, &bits);

		if (bits & PTHREAD_EVID_CANCEL)
		{
			return PTE_OS_INTERRUPTED;
		}

		SceUInt timeout = delay;
		delay = next_polling_delay(delay);
		int res = sceKernelWaitThreadEndCB(threadHandle, &status, &timeout);

		if (res < 0)
		{
			// TODO: associate error codes better
			if (res == SCE_KERNEL_ERROR_WAIT_TIMEOUT)
			{
				continue;
			}
			else
			{
				return PTE_OS_GENERAL_FAILURE;
			}
		}

		break;
	}

	return PTE_OS_OK;
}

pte_osThreadHandle pte_osThreadGetHandle(void)
{
	return sceKernelGetThreadId();
}

int pte_osThreadGetPriority(pte_osThreadHandle threadHandle)
{
	SceKernelThreadInfo thinfo;
	thinfo.size = sizeof(SceKernelThreadInfo);
	sceKernelGetThreadInfo(threadHandle, &thinfo);
	return invert_priority(thinfo.currentPriority);
}

pte_osResult pte_osThreadSetPriority(pte_osThreadHandle threadHandle, int newPriority)
{
	sceKernelChangeThreadPriority(threadHandle, invert_priority(newPriority));
	return PTE_OS_OK;
}

pte_osResult pte_osThreadCancel(pte_osThreadHandle threadHandle)
{
	pspThreadData *pThreadData = *pte_thread_slot(threadHandle);

	int res = sceKernelSetEventFlag(pThreadData->evid, PTHREAD_EVID_CANCEL);

	if (res < 0)
		return PTE_OS_GENERAL_FAILURE;

	return PTE_OS_OK;
}


pte_osResult pte_osThreadCheckCancel(pte_osThreadHandle threadHandle)
{
	pspThreadData *pThreadData = *pte_thread_slot(threadHandle);

	unsigned int bits = 0;
	sceKernelPollEventFlag(pThreadData->evid, PTHREAD_EVID_CANCEL, SCE_EVENT_WAITAND, &bits);

	if (bits & PTHREAD_EVID_CANCEL)
		return PTE_OS_INTERRUPTED;

	return PTE_OS_OK;
}

void pte_osThreadSleep(unsigned int msecs)
{
	sceKernelDelayThread(msecs*1000);
}

int pte_osThreadGetMinPriority()
{
	return pte_osThreadGetDefaultPriority()-32;
}

int pte_osThreadGetMaxPriority()
{
	return pte_osThreadGetDefaultPriority()+31;
}

int pte_osThreadGetDefaultPriority()
{
	return 160;
}

int pte_osThreadGetAffinity(pte_osThreadHandle threadHandle)
{
	int affinity = sceKernelGetThreadCpuAffinityMask(threadHandle);
	if (affinity < 0)
	{
		return affinity;
	}
	// set to default
	if (affinity == 0) affinity = SCE_KERNEL_CPU_MASK_USER_ALL;
	affinity = affinity >> 16;
	return affinity;
}

pte_osResult pte_osThreadSetAffinity(pte_osThreadHandle threadHandle, int affinity)
{
	affinity = affinity << 16;
	if (sceKernelChangeThreadCpuAffinityMask(threadHandle, affinity) == 0)
		return PTE_OS_OK;
	return PTE_OS_INVALID_PARAM;
}

/****************************************************************************
 *
 * Mutexes
 *
 ****************************************************************************/

pte_osResult pte_osMutexCreate(pte_osMutexHandle *pHandle)
{
	SceUID muid = sceKernelCreateMutex("", 0, 0, NULL);

	if (muid < 0)
		return PTE_OS_GENERAL_FAILURE;

	*pHandle = muid;
	return PTE_OS_OK;
}

pte_osResult pte_osMutexDelete(pte_osMutexHandle handle)
{
	sceKernelDeleteMutex(handle);
	return PTE_OS_OK;
}


pte_osResult pte_osMutexLock(pte_osMutexHandle handle)
{
	sceKernelLockMutex(handle, 1, NULL);
	return PTE_OS_OK;
}

pte_osResult pte_osMutexTimedLock(pte_osMutexHandle handle, unsigned int timeoutMsecs)
{
	unsigned int timeoutUsecs = timeoutMsecs*1000;
	int status = sceKernelLockMutex(handle, 1, &timeoutUsecs);

	if (status < 0)
	{
		if (status == SCE_KERNEL_ERROR_WAIT_TIMEOUT)
			return PTE_OS_TIMEOUT;

		return PTE_OS_GENERAL_FAILURE;
	}

	return PTE_OS_OK;
}


pte_osResult pte_osMutexUnlock(pte_osMutexHandle handle)
{
	sceKernelUnlockMutex(handle, 1);
	return PTE_OS_OK;
}

/****************************************************************************
 *
 * Semaphores
 *
 ***************************************************************************/

pte_osResult pte_osSemaphoreCreate(int initialValue, pte_osSemaphoreHandle *pHandle)
{
	SceUID handle = sceKernelCreateSema("",
									   0,              /* attributes (default) */
									   initialValue,   /* initial value        */
									   SEM_VALUE_MAX,  /* maximum value        */
									   0);             /* options (default)    */

	if (handle < 0)
		return PTE_OS_GENERAL_FAILURE;

	*pHandle = handle;
	return PTE_OS_OK;
}

pte_osResult pte_osSemaphoreDelete(pte_osSemaphoreHandle handle)
{
	sceKernelDeleteSema(handle);
	return PTE_OS_OK;
}

pte_osResult pte_osSemaphorePost(pte_osSemaphoreHandle handle, int count)
{
	sceKernelSignalSema(handle, count);
	return PTE_OS_OK;
}

pte_osResult pte_osSemaphorePend(pte_osSemaphoreHandle handle, unsigned int *pTimeoutMsecs)
{
	SceUInt timeoutus = 0;
	SceUInt *timeout = NULL;

	if (pTimeoutMsecs)
	{
		timeoutus = *pTimeoutMsecs * 1000;
		timeout = &timeoutus;
	}

	int result = sceKernelWaitSema(handle, 1, timeout);

	if (result < 0)
	{
		if (result == SCE_KERNEL_ERROR_WAIT_TIMEOUT)
			return PTE_OS_TIMEOUT;

		return PTE_OS_GENERAL_FAILURE;
	}

	return PTE_OS_OK;
}

/*
 * Pend on a semaphore- and allow the pend to be cancelled.
 *
 * PSP OS provides no functionality to asynchronously interrupt a blocked call.  We simulte
 * this by polling on the main semaphore and the cancellation semaphore and sleeping in a loop.
 */
pte_osResult pte_osSemaphoreCancellablePend(pte_osSemaphoreHandle semHandle, unsigned int *pTimeout)
{
	pspThreadData *pThreadData = *pte_thread_slot(0);
	SceUInt32 start = sceKernelGetProcessTimeLow();
	SceUID evid = pThreadData->evid;
	SceUInt delay = 5*POLLING_DELAY_IN_us;
	while (1)
	{
		unsigned int bits = 0;
		sceKernelPollEventFlag(evid, PTHREAD_EVID_CANCEL, SCE_EVENT_WAITAND, &bits);

		if (bits & PTHREAD_EVID_CANCEL)
			return PTE_OS_INTERRUPTED;


		// only poll the semaphore
		SceUInt semTimeout = delay;
		delay = next_polling_delay(delay);
		if (pTimeout)
		{
			// keep a timed wait from overshooting its timeout by more than the first slice
			SceUInt32 elapsed = sceKernelGetProcessTimeLow() - start;
			SceUInt32 limit = (*pTimeout) * 1000;
			SceUInt32 left = elapsed < limit ? limit - elapsed : 0;
			if (left < semTimeout)
				semTimeout = left > 5*POLLING_DELAY_IN_us ? left : 5*POLLING_DELAY_IN_us;
		}
		int res = sceKernelWaitSema(semHandle, 1, &semTimeout);

		if (res < 0)
		{
			// TODO: associate error codes better
			if (res != SCE_KERNEL_ERROR_WAIT_TIMEOUT)
			{
				return PTE_OS_GENERAL_FAILURE;
			}
		}
		else
		{
			break;
		}

		if (pTimeout)
		{
			if (sceKernelGetProcessTimeLow() - start > (*pTimeout) * 1000)
			{
				return PTE_OS_TIMEOUT;
			}
		}
	}

	return PTE_OS_OK;
}


/****************************************************************************
 *
 * Atomic Operations
 *
 ***************************************************************************/

int pte_osAtomicExchange(int *ptarg, int val)
{
	return atomic_exchange(ptarg, val);
}

int pte_osAtomicCompareExchange(int *pdest, int exchange, int comp)
{
	return __extension__ ({
		(void)(memory_order_seq_cst); (void)(memory_order_seq_cst);
		(__sync_val_compare_and_swap(pdest,
			comp, exchange));
	});
}

int pte_osAtomicExchangeAdd(int volatile* pAddend, int value)
{
	return atomic_fetch_add(pAddend, value);
}

int pte_osAtomicDecrement(int *pdest)
{
	return __sync_sub_and_fetch(pdest, 1);
}

int pte_osAtomicIncrement(int *pdest)
{
	return __sync_add_and_fetch(pdest, 1);
}

/****************************************************************************
 *
 * Thread Local Storage
 *
 ***************************************************************************/

pte_osResult pte_osTlsSetValue(unsigned int key, void * value)
{
	tlsKeyEntry **head = pte_tls_head(0, *pte_thread_slot(0));

	if (!head)
	{
		if (pte_osInit() != PTE_OS_OK)
			return PTE_OS_NO_RESOURCES;

		head = pte_tls_head(0, *pte_thread_slot(0));
		if (!head)
			return PTE_OS_NO_RESOURCES;
	}

	tlsKeyEntry *entry = *head;
	tlsKeyEntry *prev = NULL;

	while (entry)
	{
		if (entry->key == key)
			break;

		prev = entry;
		entry = entry->next;
	}

	// no matching entry...
	if (!entry)
	{
		entry = (tlsKeyEntry *)malloc(sizeof(tlsKeyEntry));
		entry->key = key;
		entry->next = NULL;

		if (prev)
			prev->next = entry;
		else
			*head = entry;
	}

	entry->value = value;
	return PTE_OS_OK;
}

void * pte_osTlsGetValue(unsigned int index)
{
	tlsKeyEntry **head = pte_tls_head(0, *pte_thread_slot(0));
	tlsKeyEntry *entry = head ? *head : NULL;

	while (entry)
	{
		if (entry->key == index)
			break;

		entry = entry->next;
	}

	// no matching entry...
	if (!entry)
		return NULL;

	return entry->value;
}

pte_osResult pte_osTlsAlloc(unsigned int *pKey)
{
	unsigned int key = 0;

	// generate random key
	sceKernelGetRandomNumber(&key, 4);

	*pKey = key;
	return PTE_OS_OK;
}

pte_osResult pte_osTlsFree(unsigned int index)
{
	return PTE_OS_OK;
}

/****************************************************************************
 *
 * Miscellaneous
 *
 ***************************************************************************/

int ftime(struct timeb *tb)
{
  struct timespec tv;

  clock_gettime(CLOCK_REALTIME, &tv);

  tb->time = tv.tv_sec;
  tb->millitm = tv.tv_nsec / 1000000;

  return 0;
}

/****************************************************************************
 *
 * Enable pthread before main
 *
 ***************************************************************************/

void __sinit(struct _reent *);

__attribute__((constructor(101)))
void pthread_setup(void) 
{
    pthread_init();
    __sinit(_REENT);
}
