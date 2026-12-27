// Copyright (C) 2018-2021 Intel Corporation
// SPDX-License-Identifier: Apache-2.0
//

///
/// @file
///
/// @brief     Application configuration Leon header
///
#ifndef _GNU_SOURCE
#define _GNU_SOURCE // fix for warning: implicit declaration of function 'pthread_setname_np'
#include "XLinkTime.h"
#endif

#include <errno.h>
#include "stdio.h"
#include "stdint.h"
#include "stdlib.h"
#include "string.h"
#include "errno.h"
#include <assert.h>
#include <stdlib.h>

#if (defined(_WIN32) || defined(_WIN64))
# include "win_pthread.h"
# include "win_semaphore.h"
#else
# include <pthread.h>
# include <unistd.h>
# ifndef __APPLE__
#  include <semaphore.h>
# endif
#endif

#include "XLinkDispatcher.h"
#include "XLinkMacros.h"
#include "XLinkPrivateDefines.h"
#include "XLinkPrivateFields.h"
#include "XLink.h"
#include "XLinkErrorUtils.h"

#define MVLOG_UNIT_NAME xLink
#include "XLinkLog.h"

// ------------------------------------
// Data structures declaration. Begin.
// ------------------------------------

typedef enum {
    EVENT_ALLOCATED,
    EVENT_PENDING,
    EVENT_BLOCKED,
    EVENT_READY,
    EVENT_SERVED,
} xLinkEventState_t;

typedef struct xLinkEventPriv_t {
    xLinkEvent_t packet;
    xLinkEvent_t *retEv;
    xLinkEventState_t isServed;
    xLinkEventOrigin_t origin;
    XLinkTimespec* sendTime;
    XLink_sem_t* sem;
    void* data;
} xLinkEventPriv_t;

typedef struct {
    XLink_sem_t sem;
    pthread_t threadId;
} localSem_t;

typedef struct{
    xLinkEventPriv_t* end;
    xLinkEventPriv_t* base;

    xLinkEventPriv_t* curProc;
    xLinkEventPriv_t* cur;
    XLINK_ALIGN_TO_BOUNDARY(64) xLinkEventPriv_t q[MAX_EVENTS];

}eventQueueHandler_t;
/**
 * @brief Scheduler for each device
 */
typedef struct {
    xLinkDeviceHandle_t deviceHandle; //will be device handler
    int schedulerId;

    int queueProcPriority;

    pthread_mutex_t queueMutex;

    XLink_sem_t addEventSem;
    XLink_sem_t notifyDispatcherSem;
    volatile uint32_t resetXLink;
    uint32_t addEventThreads;
    uint32_t semaphores;

    eventQueueHandler_t lQueue; //local queue
    eventQueueHandler_t rQueue; //remote queue
    localSem_t eventSemaphores[MAXIMUM_SEMAPHORES];

    uint32_t dispatcherLinkDown;
    uint32_t dispatcherDeviceFdDown;
    uint32_t server;
} xLinkSchedulerState_t;


// ------------------------------------
// Data structures declaration. Begin.
// ------------------------------------



// ------------------------------------
// Global fields declaration. Begin.
// ------------------------------------

//These will be common for all, Initialized only once
DispatcherControlFunctions* glControlFunc;
xLinkSchedulerState_t schedulerState[MAX_SCHEDULERS];
// The thread of a scheduler is a user, and each API call is a user while it works with the scheduler. The next link can
// take a scheduler without users. schedulerId == -1 is not enough for this: the cleanup sets it before its last access.
static int schedulerUsers[MAX_SCHEDULERS];
sem_t addSchedulerSem;

static pthread_mutex_t unique_id_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t clean_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t reset_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t num_schedulers_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t add_event_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t add_event_cond = PTHREAD_COND_INITIALIZER;
// ------------------------------------
// Global fields declaration. End.
// ------------------------------------



// ------------------------------------
// Helpers declaration. Begin.
// ------------------------------------

//below workaround for "C2088 '==': illegal for struct" error
static int pthread_t_compare(pthread_t a, pthread_t b);

static XLink_sem_t* createSem(xLinkSchedulerState_t* curr);
static XLink_sem_t* getSem(pthread_t threadId, xLinkSchedulerState_t *curr);

static int addEventEnter(xLinkSchedulerState_t* curr);
static int addEventLeave(xLinkSchedulerState_t* curr);

#if (defined(_WIN32) || defined(_WIN64))
static void* __cdecl eventReader(void* ctx);
static void* __cdecl eventSchedulerRun(void* ctx);
#else
static void* eventReader(void* ctx);
static void* eventSchedulerRun(void* ctx);
#endif

static int isEventTypeRequest(xLinkEventPriv_t* event);
static void postAndMarkEventServed(xLinkEventPriv_t *event);
static int createUniqueID();
static int takeScheduler();
static xLinkSchedulerState_t* holdScheduler(void* xLinkFD);
static void releaseScheduler(xLinkSchedulerState_t* curr);
static xLinkEvent_t* dispatcherAddEvent(xLinkSchedulerState_t* curr, xLinkEventOrigin_t origin, xLinkEvent_t *event, XLinkTimespec* outTime);
static int dispatcherWaitEventComplete(xLinkSchedulerState_t* curr, xLinkDeviceHandle_t *deviceHandle, unsigned int timeoutMs);
static int dispatcherWaitEventCompleteTimeout(xLinkSchedulerState_t* curr, xLinkDeviceHandle_t *deviceHandle, struct timespec abstime);
static int dispatcherCancelEvent(xLinkSchedulerState_t* curr, xLinkEvent_t *event);

static int dispatcherRequestServe(xLinkEventPriv_t * event, xLinkSchedulerState_t* curr);
static int dispatcherResponseServe(xLinkEventPriv_t * event, xLinkSchedulerState_t* curr);

static inline xLinkEventPriv_t* getNextElementWithState(xLinkEventPriv_t* base, xLinkEventPriv_t* end,
                                                        xLinkEventPriv_t* start, xLinkEventState_t state);

static xLinkEventPriv_t* searchForReadyEvent(xLinkSchedulerState_t* curr);

static xLinkEventPriv_t* getNextQueueElemToProc(eventQueueHandler_t *q );
static xLinkEvent_t* addNextQueueElemToProc(xLinkSchedulerState_t* curr,
                                            eventQueueHandler_t *q, xLinkEvent_t* event,
                                            XLink_sem_t* sem, xLinkEventOrigin_t o);
static xLinkEvent_t* addNextQueueElemToProc_(xLinkSchedulerState_t* curr,
                                            eventQueueHandler_t *q, xLinkEvent_t* event,
                                            XLink_sem_t* sem, xLinkEventOrigin_t o,
                                            XLinkTimespec* outTime);


static xLinkEventPriv_t* dispatcherGetNextEvent(xLinkSchedulerState_t* curr);

static int dispatcherClean(xLinkSchedulerState_t* curr);
static int dispatcherReset(xLinkSchedulerState_t* curr);
static int dispatcherResetLocked(xLinkSchedulerState_t* curr);
static int dispatcherDeviceFdDown(xLinkSchedulerState_t* curr);

static void dispatcherFreeEvents(eventQueueHandler_t *queue, xLinkEventState_t state);

static XLinkError_t sendEvents(xLinkSchedulerState_t* curr);

// ------------------------------------
// Helpers declaration. End.
// ------------------------------------



// ------------------------------------
// XLinkDispatcher.h implementation. Begin.
// ------------------------------------

XLinkError_t DispatcherInitialize(DispatcherControlFunctions *controlFunc) {
    ASSERT_XLINK(controlFunc != NULL);

    if (!controlFunc->eventReceive ||
        !controlFunc->eventSend ||
        !controlFunc->localGetResponse ||
        !controlFunc->remoteGetResponse) {
        return X_LINK_ERROR;
    }

    glControlFunc = controlFunc;

    if (sem_init(&addSchedulerSem, 0, 1)) {
        mvLog(MVLOG_ERROR, "Can't create semaphore\n");
        return X_LINK_ERROR;
    }

    for (int i = 0; i < MAX_SCHEDULERS; i++){
        schedulerState[i].schedulerId = -1;
        schedulerUsers[i] = 0;
    }

    return X_LINK_SUCCESS;
}

XLinkError_t DispatcherStart(xLinkDesc_t *link) {
    return DispatcherStartImpl(link, false);
}
XLinkError_t DispatcherStartServer(xLinkDesc_t *link) {
    return DispatcherStartImpl(link, true);
}

typedef struct {
    int schedulerId;
    linkId_t linkId;
} eventSchedulerContext;

XLinkError_t DispatcherStartImpl(xLinkDesc_t *link, bool server)
{
    ASSERT_XLINK(link);
    ASSERT_XLINK(link->deviceHandle.xLinkFD != NULL);

    pthread_attr_t attr;
    int eventIdx;
    int idx = takeScheduler();
    if (idx == -1) {
        mvLog(MVLOG_ERROR,"Max number Schedulers reached!\n");
        return -1;
    }

    memset(&schedulerState[idx], 0, sizeof(xLinkSchedulerState_t));

    schedulerState[idx].semaphores = 0;
    schedulerState[idx].queueProcPriority = 0;

    schedulerState[idx].resetXLink = 0;
    schedulerState[idx].dispatcherLinkDown = 0;
    schedulerState[idx].dispatcherDeviceFdDown = 0;
    schedulerState[idx].server = server;

    schedulerState[idx].deviceHandle = link->deviceHandle;
    schedulerState[idx].schedulerId = idx;

    schedulerState[idx].lQueue.cur = schedulerState[idx].lQueue.q;
    schedulerState[idx].lQueue.curProc = schedulerState[idx].lQueue.q;
    schedulerState[idx].lQueue.base = schedulerState[idx].lQueue.q;
    schedulerState[idx].lQueue.end = &schedulerState[idx].lQueue.q[MAX_EVENTS];

    schedulerState[idx].rQueue.cur = schedulerState[idx].rQueue.q;
    schedulerState[idx].rQueue.curProc = schedulerState[idx].rQueue.q;
    schedulerState[idx].rQueue.base = schedulerState[idx].rQueue.q;
    schedulerState[idx].rQueue.end = &schedulerState[idx].rQueue.q[MAX_EVENTS];

    for (eventIdx = 0 ; eventIdx < MAX_EVENTS; eventIdx++)
    {
        schedulerState[idx].rQueue.q[eventIdx].isServed = EVENT_SERVED;
        schedulerState[idx].lQueue.q[eventIdx].isServed = EVENT_SERVED;
    }

    if (XLink_sem_init(&schedulerState[idx].addEventSem, 0, 1)) {
        perror("Can't create semaphore\n");
        return -1;
    }
    if (pthread_mutex_init(&(schedulerState[idx].queueMutex), NULL) != 0) {
        perror("pthread_mutex_init error");
        return -1;
    }
    if (XLink_sem_init(&schedulerState[idx].notifyDispatcherSem, 0, 0)) {
        perror("Can't create semaphore\n");
    }
    localSem_t* temp = schedulerState[idx].eventSemaphores;
    while (temp < schedulerState[idx].eventSemaphores + MAXIMUM_SEMAPHORES) {
        XLink_sem_set_refs(&temp->sem, -1);
        temp++;
    }
    if (pthread_attr_init(&attr) != 0) {
        mvLog(MVLOG_ERROR,"pthread_attr_init error");
        return X_LINK_ERROR;
    }

    while(((sem_wait(&addSchedulerSem) == -1) && errno == EINTR))
        continue;
    mvLog(MVLOG_DEBUG,"%s() starting a new thread - schedulerId %d \n", __func__, idx);

    eventSchedulerContext* ctx = malloc(sizeof(eventSchedulerContext));
    ASSERT_XLINK(ctx);
    ctx->schedulerId = idx;
    ctx->linkId = link->id;
    pthread_t schedulerThread;
    int sc = pthread_create(&schedulerThread,
                            &attr,
                            eventSchedulerRun,
                            (void*)ctx);
    if (sc) {
        mvLog(MVLOG_ERROR,"Thread creation failed with error: %d", sc);
        if (pthread_attr_destroy(&attr) != 0) {
            perror("Thread attr destroy failed\n");
        }
        free(ctx);
        return X_LINK_ERROR;
    }

#ifndef __APPLE__
    char schedulerThreadName[MVLOG_MAXIMUM_THREAD_NAME_SIZE];
    snprintf(schedulerThreadName, sizeof(schedulerThreadName), "Scheduler%.2dThr", idx);
    sc = pthread_setname_np(schedulerThread, schedulerThreadName);
    if (sc != 0) {
        perror("Setting name for indexed scheduler thread failed");
    }
#endif

    pthread_detach(schedulerThread);

    if (pthread_attr_destroy(&attr) != 0) {
        mvLog(MVLOG_ERROR,"pthread_attr_destroy error");
    }

    sem_post(&addSchedulerSem);

    return 0;
}

int DispatcherClean(xLinkDeviceHandle_t *deviceHandle) {
    XLINK_RET_IF(deviceHandle == NULL);

    xLinkSchedulerState_t* curr = holdScheduler(deviceHandle->xLinkFD);
    XLINK_RET_IF(curr == NULL);

    int rc = dispatcherClean(curr);
    releaseScheduler(curr);
    return rc;
}

int DispatcherDeviceFdDown(xLinkDeviceHandle_t *deviceHandle){
    XLINK_RET_IF(deviceHandle == NULL);

    xLinkSchedulerState_t* curr = holdScheduler(deviceHandle->xLinkFD);
    XLINK_RET_IF(curr == NULL);

    int rc = dispatcherDeviceFdDown(curr);
    releaseScheduler(curr);
    return rc;
}

int DispatcherWaitResetComplete(void) {
    XLINK_RET_ERR_IF(pthread_mutex_lock(&reset_mutex) != 0, 1);
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&reset_mutex) != 0, 1);

    return 0;
}

xLinkEvent_t* DispatcherAddEvent_(xLinkEventOrigin_t origin, xLinkEvent_t *event, XLinkTimespec* outTime)
{
    xLinkSchedulerState_t* curr = holdScheduler(event->deviceHandle.xLinkFD);
    XLINK_RET_ERR_IF(curr == NULL, NULL);

    xLinkEvent_t* ev = dispatcherAddEvent(curr, origin, event, outTime);
    releaseScheduler(curr);
    return ev;
}

static xLinkEvent_t* dispatcherAddEvent(xLinkSchedulerState_t* curr, xLinkEventOrigin_t origin, xLinkEvent_t *event, XLinkTimespec* outTime)
{
    if (addEventEnter(curr)) {
        return NULL;
    }

    mvLog(MVLOG_DEBUG, "Receiving event %s %d\n", TypeToStr(event->header.type), origin);
    int rc;
    while(((rc = XLink_sem_wait(&curr->addEventSem)) == -1) && errno == EINTR)
        continue;
    if (rc) {
        mvLog(MVLOG_ERROR,"can't wait semaphore\n");
        addEventLeave(curr);
        return NULL;
    }

    XLink_sem_t *sem = NULL;
    xLinkEvent_t* ev;
    if (origin == EVENT_LOCAL) {
        event->header.id = createUniqueID();
        sem = getSem(pthread_self(), curr);
        if (!sem) {
            sem = createSem(curr);
        }
        if (!sem) {
            mvLog(MVLOG_WARN,"No more semaphores. Increase XLink or OS resources\n");
            if (XLink_sem_post(&curr->addEventSem)) {
                mvLog(MVLOG_ERROR,"can't post semaphore\n");
            }

            addEventLeave(curr);
            return NULL;
        }
        const uint32_t tmpMoveSem = event->header.flags.bitField.moveSemantic;
        event->header.flags.raw = 0;
        event->header.flags.bitField.moveSemantic = tmpMoveSem;
        ev = addNextQueueElemToProc_(curr, &curr->lQueue, event, sem, origin, outTime);
    } else {
        ev = addNextQueueElemToProc_(curr, &curr->rQueue, event, NULL, origin, outTime);
    }
    if (XLink_sem_post(&curr->addEventSem)) {
        mvLog(MVLOG_ERROR,"can't post semaphore\n");
    }
    if (XLink_sem_post(&curr->notifyDispatcherSem)) {
        mvLog(MVLOG_ERROR, "can't post semaphore\n");
    }
    addEventLeave(curr);
    return ev;
}
xLinkEvent_t* DispatcherAddEvent(xLinkEventOrigin_t origin, xLinkEvent_t *event)
{
    return DispatcherAddEvent_(origin, event, NULL);
}

int DispatcherWaitEventComplete(xLinkDeviceHandle_t *deviceHandle, unsigned int timeoutMs)
{
    xLinkSchedulerState_t* curr = holdScheduler(deviceHandle->xLinkFD);
    ASSERT_XLINK(curr != NULL);

    int rc = dispatcherWaitEventComplete(curr, deviceHandle, timeoutMs);
    releaseScheduler(curr);
    return rc;
}

static int dispatcherWaitEventComplete(xLinkSchedulerState_t* curr, xLinkDeviceHandle_t *deviceHandle, unsigned int timeoutMs)
{
    XLink_sem_t* id = getSem(pthread_self(), curr);
    if (id == NULL) {
        return -1;
    }

    int rc = 0;
    if (timeoutMs != XLINK_NO_RW_TIMEOUT) {
        // This is a workaround for sem_timedwait being influenced by the system clock change.
        // This is a temporary solution. TODO: replace this with something more efficient.
        while (timeoutMs--) {
            rc = XLink_sem_trywait(id);
            if (!rc) {
                break;
            } else {
#if (defined(_WIN32) || defined(_WIN64) )
                Sleep(1);
#else
                usleep(1000);
#endif
            }
        }
    } else {
        while(((rc = XLink_sem_wait(id)) == -1) && errno == EINTR)
            continue;
    }

    if (!curr->server && rc) {
        xLinkEvent_t event = {0};
        event.header.type = XLINK_RESET_REQ;
        event.deviceHandle = *deviceHandle;
        mvLog(MVLOG_ERROR,"waiting is timeout, sending reset remote event");
        DispatcherAddEvent(EVENT_LOCAL, &event);
        id = getSem(pthread_self(), curr);
        int rc;
        while(((rc = XLink_sem_wait(id)) == -1) && errno == EINTR)
            continue;
        if (id == NULL || rc) {
        // Calling non-thread safe dispatcherReset from external thread
        // TODO - investigate further and resolve
            dispatcherReset(curr);
        }
    }

    return rc;
}

int DispatcherWaitEventCompleteTimeout(xLinkDeviceHandle_t *deviceHandle, struct timespec abstime)
{
    xLinkSchedulerState_t* curr = holdScheduler(deviceHandle->xLinkFD);
    ASSERT_XLINK(curr != NULL);

    int rc = dispatcherWaitEventCompleteTimeout(curr, deviceHandle, abstime);
    releaseScheduler(curr);
    return rc;
}

static int dispatcherWaitEventCompleteTimeout(xLinkSchedulerState_t* curr, xLinkDeviceHandle_t *deviceHandle, struct timespec abstime)
{
    XLink_sem_t* id = getSem(pthread_self(), curr);
    if (id == NULL) {
        return -1;
    }

    int rc = XLink_sem_timedwait(id, &abstime);
    int err = errno;

    if (curr->server && rc) {
        if(err == ETIMEDOUT){
            return X_LINK_TIMEOUT;
        } else {
            xLinkEvent_t event = {0};
            event.header.type = XLINK_RESET_REQ;
            event.deviceHandle = *deviceHandle;
            mvLog(MVLOG_ERROR,"waiting is timeout, sending reset remote event");
            DispatcherAddEvent(EVENT_LOCAL, &event);
            id = getSem(pthread_self(), curr);
            if (id == NULL || XLink_sem_wait(id)) {
                // Calling non-thread safe dispatcherReset from external thread
                // TODO - investigate further and resolve
                dispatcherReset(curr);
            }
        }
    }

    return rc;
}


char* TypeToStr(int type)
{
    switch(type)
    {
        case XLINK_WRITE_REQ:     return "XLINK_WRITE_REQ";
        case XLINK_READ_REQ:      return "XLINK_READ_REQ";
        case XLINK_READ_REL_REQ:  return "XLINK_READ_REL_REQ";
        case XLINK_CREATE_STREAM_REQ:return "XLINK_CREATE_STREAM_REQ";
        case XLINK_CLOSE_STREAM_REQ: return "XLINK_CLOSE_STREAM_REQ";
        case XLINK_PING_REQ:         return "XLINK_PING_REQ";
        case XLINK_RESET_REQ:        return "XLINK_RESET_REQ";
        case XLINK_STATIC_REQUEST_LAST:     return "XLINK_STATIC_REQUEST_LAST";
        case XLINK_READ_RESP:     return "XLINK_READ_RESP";
        case XLINK_WRITE_RESP:   return "XLINK_WRITE_RESP";
        case XLINK_READ_REL_RESP: return "XLINK_READ_REL_RESP";
        case XLINK_CREATE_STREAM_RESP: return "XLINK_CREATE_STREAM_RESP";
        case XLINK_CLOSE_STREAM_RESP:  return "XLINK_CLOSE_STREAM_RESP";
        case XLINK_PING_RESP:  return "XLINK_PING_RESP";
        case XLINK_RESET_RESP: return "XLINK_RESET_RESP";
        case XLINK_STATIC_RESP_LAST:  return "XLINK_STATIC_RESP_LAST";
        case XLINK_READ_REL_SPEC_REQ:  return "XLINK_READ_REL_SPEC_REQ";
        case XLINK_WRITE_FD_REQ:     return "XLINK_WRITE_FD_REQ";
        case XLINK_REQUEST_LAST:     return "XLINK_REQUEST_LAST";
        case XLINK_READ_REL_SPEC_RESP:  return "XLINK_READ_REL_SPEC_RESP";
        case XLINK_WRITE_FD_RESP:     return "XLINK_WRITE_FD_REQ";
        case XLINK_RESP_LAST:  return "XLINK_RESP_LAST";

        default:
            break;
    }
    return "";
}

int DispatcherUnblockEvent(eventId_t id, xLinkEventType_t type, streamId_t stream, void *xlinkFD)
{
    xLinkSchedulerState_t* curr = holdScheduler(xlinkFD);
    ASSERT_XLINK(curr != NULL);

    mvLog(MVLOG_DEBUG,"unblock\n");
    xLinkEventPriv_t* blockedEvent;
    int found = 0;

    XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, 1);
    for (blockedEvent = curr->lQueue.q;
         blockedEvent < curr->lQueue.q + MAX_EVENTS && !found;
         blockedEvent++)
    {
        if (blockedEvent->isServed == EVENT_BLOCKED &&
            ((blockedEvent->packet.header.id == id || id == -1)
             && blockedEvent->packet.header.type == type
             && blockedEvent->packet.header.streamId == stream))
        {
            mvLog(MVLOG_DEBUG,"unblocked**************** %d %s\n",
                  (int)blockedEvent->packet.header.id,
                  TypeToStr((int)blockedEvent->packet.header.type));
            blockedEvent->isServed = EVENT_READY;
            if (XLink_sem_post(&curr->notifyDispatcherSem)){
                mvLog(MVLOG_ERROR, "can't post semaphore\n");
            }
            found = 1;
        } else {
            mvLog(MVLOG_DEBUG,"%d %s\n",
                  (int)blockedEvent->packet.header.id,
                  TypeToStr((int)blockedEvent->packet.header.type));
        }
    }
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, 1);
    releaseScheduler(curr);
    return found;
}

int DispatcherServeEvent(eventId_t id, xLinkEventType_t type, streamId_t stream, void *xlinkFD)
{
    xLinkSchedulerState_t* curr = holdScheduler(xlinkFD);
    ASSERT_XLINK(curr != NULL);

    xLinkEventPriv_t* event;
    int found = 0;
    XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, 1);
    for (event = curr->lQueue.q;
         event < curr->lQueue.q + MAX_EVENTS && !found;
         event++)
    {
        if (((event->packet.header.id == id || id == -1)
             && event->packet.header.type == type
             && event->packet.header.streamId == stream))
        {
            mvLog(MVLOG_DEBUG,"served**************** %d %s\n",
                  (int)event->packet.header.id,
                  TypeToStr((int)event->packet.header.type));
            event->isServed = EVENT_SERVED;
            found = 1;
        }
    }
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, 1);
    releaseScheduler(curr);
    return found;
}

int DispatcherCancelEvent(xLinkDeviceHandle_t *deviceHandle, xLinkEvent_t *event)
{
    XLINK_RET_ERR_IF(deviceHandle == NULL, 1);
    XLINK_RET_ERR_IF(event == NULL, 1);

    xLinkSchedulerState_t* curr = holdScheduler(deviceHandle->xLinkFD);
    if (curr == NULL) {
        return 0;
    }

    int rc = dispatcherCancelEvent(curr, event);
    releaseScheduler(curr);
    return rc;
}

static int dispatcherCancelEvent(xLinkSchedulerState_t* curr, xLinkEvent_t *event)
{
    while (1) {
        if (curr->schedulerId == -1) {
            // Dispatcher is already cleaned, it served all events before
            return 0;
        }

        int found = 0;
        int inProgress = 0;
        xLinkEventPriv_t* queuedEvent;
        XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, 1);
        for (queuedEvent = curr->lQueue.q;
             queuedEvent < curr->lQueue.q + MAX_EVENTS;
             queuedEvent++)
        {
            if (queuedEvent->isServed == EVENT_SERVED || queuedEvent->retEv != event) {
                continue;
            }
            found = 1;
            if (queuedEvent->isServed == EVENT_ALLOCATED ||
                queuedEvent->isServed == EVENT_READY) {
                // The dispatcher did not process this event yet, processes it
                // now or data for it came. It does not wait for the remote to
                // do this. Wait for the result, else data can be lost.
                inProgress = 1;
                continue;
            }
            mvLog(MVLOG_DEBUG,"cancelled %d %s, status %d\n",
                  (int)queuedEvent->packet.header.id,
                  TypeToStr((int)queuedEvent->packet.header.type),
                  queuedEvent->isServed);
            // The caller does not wait any more and its event (on the caller
            // stack) becomes invalid. Do not copy the result to it and do not
            // post the semaphore of the caller thread.
            queuedEvent->retEv = NULL;
            queuedEvent->sem = NULL;
            if (queuedEvent->isServed == EVENT_BLOCKED) {
                // Event is not in progress, remove it from the queue
                queuedEvent->isServed = EVENT_SERVED;
            }
        }
        XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, 1);

        if (!found) {
            // The event was served after the wait stopped. postAndMarkEventServed()
            // copied the result to the caller and posted its semaphore.
            // Consume this post, else the next wait of this thread returns too early.
            XLink_sem_t* id = getSem(pthread_self(), curr);
            if (id != NULL) {
                XLink_sem_trywait(id);
            }
            return 0;
        }
        if (!inProgress) {
            return 1;
        }
#if (defined(_WIN32) || defined(_WIN64) )
        Sleep(1);
#else
        usleep(1000);
#endif
    }
}

// ------------------------------------
// XLinkDispatcher.h implementation. End.
// ------------------------------------



// ------------------------------------
// Helpers implementation. Begin.
// ------------------------------------

int pthread_t_compare(pthread_t a, pthread_t b)
{
#if (defined(_WIN32) || defined(_WIN64) )
#ifdef __GNUC__
    return  (a == b);
#else
    return ((a.tid == b.tid));
#endif
#else
    return  (a == b);
#endif
}

static int isSemInUse(xLinkSchedulerState_t* curr, XLink_sem_t* sem)
{
    int posts = 0;
    if (XLink_sem_get_posts(sem, &posts) || posts > 0) {
        return 1;
    }
    for (int i = 0; i < MAX_EVENTS; i++) {
        const xLinkEventPriv_t* event = &curr->lQueue.q[i];
        if (event->isServed != EVENT_SERVED && event->sem == sem) {
            return 1;
        }
    }
    return 0;
}

static int destroySem(xLinkSchedulerState_t* curr, localSem_t* slot)
{
    if (XLink_sem_destroy(&slot->sem)) {
        return -1;
    }
    curr->semaphores--;
#if (defined(_WIN32) || defined(_WIN64))
    memset(&slot->threadId, 0, sizeof(slot->threadId));
#else
    slot->threadId = 0;
#endif
    return 0;
}

static localSem_t* findFreeSemSlot(xLinkSchedulerState_t* curr)
{
    const int allCreated = curr->semaphores == MAXIMUM_SEMAPHORES;
    for (localSem_t* slot = curr->eventSemaphores; slot < curr->eventSemaphores + MAXIMUM_SEMAPHORES; slot++) {
        int refs = 0;
        if (XLink_sem_get_refs(&slot->sem, &refs)) {
            return NULL;
        }
        if (refs == -1) {
            return slot;
        }
        if (allCreated && refs == 0 && !isSemInUse(curr, &slot->sem)) {
            return destroySem(curr, slot) ? NULL : slot;
        }
    }
    return NULL;
}

static XLink_sem_t* createSem(xLinkSchedulerState_t* curr)
{
    XLINK_RET_ERR_IF(curr == NULL, NULL);

    if (getSem(pthread_self(), curr)) {// it already exists, error
        return NULL;
    }
    if (curr->semaphores > MAXIMUM_SEMAPHORES) {
        mvLog(MVLOG_ERROR, "Error: cached semaphores %d exceeds the MAXIMUM_SEMAPHORES %d", curr->semaphores, MAXIMUM_SEMAPHORES);
        return NULL;
    }

    XLink_sem_t* sem = NULL;
    XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, NULL);
    localSem_t* slot = findFreeSemSlot(curr);
    if (slot != NULL) {
        if (XLink_sem_init(&slot->sem, 0, 0)) {
            mvLog(MVLOG_ERROR, "Error: Can't create semaphore\n");
        } else {
            sem = &slot->sem;
            curr->semaphores++;
            slot->threadId = pthread_self();
        }
    }
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, NULL);
    return sem;
}

static XLink_sem_t* getSem(pthread_t threadId, xLinkSchedulerState_t *curr)
{
    XLINK_RET_ERR_IF(curr == NULL, NULL);

    localSem_t* temp = curr->eventSemaphores;
    while (temp < curr->eventSemaphores + MAXIMUM_SEMAPHORES) {
        int refs = 0;
        XLINK_RET_ERR_IF(XLink_sem_get_refs(&temp->sem, &refs), NULL);
        if (pthread_t_compare(temp->threadId, threadId) && refs >= 0) {
            return &temp->sem;
        }
        temp++;
    }
    return NULL;
}

static int addEventEnter(xLinkSchedulerState_t* curr)
{
    XLINK_RET_ERR_IF(pthread_mutex_lock(&add_event_mutex) != 0, -1);
    int rc = -1;
    if (!curr->resetXLink) {
        curr->addEventThreads++;
        rc = 0;
    }
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&add_event_mutex) != 0, -1);

    return rc;
}

static int addEventLeave(xLinkSchedulerState_t* curr)
{
    XLINK_RET_ERR_IF(pthread_mutex_lock(&add_event_mutex) != 0, -1);
    curr->addEventThreads--;
    int rc = pthread_cond_broadcast(&add_event_cond);
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&add_event_mutex) != 0, -1);

    return rc;
}

#if (defined(_WIN32) || defined(_WIN64))
static void* __cdecl eventReader(void* ctx)
#else
static void* eventReader(void* ctx)
#endif
{
    xLinkSchedulerState_t *curr = (xLinkSchedulerState_t*)ctx;
    XLINK_RET_ERR_IF(curr == NULL, NULL);

    xLinkEvent_t event = { 0 };// to fix error C4700 in win
    event.header.id = -1;
    event.deviceHandle = curr->deviceHandle;

    mvLog(MVLOG_INFO,"eventReader thread started");

    while (!curr->resetXLink) {
        int sc = glControlFunc->eventReceive(&event);

        mvLog(MVLOG_DEBUG,"Reading %s (scheduler %d, fd %p, event id %d, event stream_id %u, event size %u)\n",
              TypeToStr(event.header.type), curr->schedulerId, event.deviceHandle.xLinkFD, event.header.id, event.header.streamId, event.header.size);
        
        if (sc) {
            mvLog(MVLOG_DEBUG,"Failed to receive event (err %d)", sc);
            XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, NULL);
            dispatcherFreeEvents(&curr->lQueue, EVENT_PENDING);
            dispatcherFreeEvents(&curr->lQueue, EVENT_BLOCKED);
            XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, NULL);
            if (curr->dispatcherDeviceFdDown) {
                // The device fd is closed, so each next read fails at once (and logs). Without this stop the
                // loop spins until resetXLink is set, which never happens when the dispatcher thread already
                // stopped: that thread then waits for this one and the link reset never ends.
                mvLog(MVLOG_DEBUG, "Device fd is closed, stopping eventReader thread.");
                break;
            }
            continue;
        }

        DispatcherAddEvent(EVENT_REMOTE, &event);

        if (event.header.type == XLINK_RESET_REQ) {
            curr->resetXLink = 1;
            mvLog(MVLOG_DEBUG,"Read XLINK_RESET_REQ, stopping eventReader thread.");
        }
    }

    return 0;
}

#if (defined(_WIN32) || defined(_WIN64))
static void* __cdecl eventSchedulerRun(void* ctx)
#else
static void* eventSchedulerRun(void* ctx)
#endif
{
    eventSchedulerContext context = *((eventSchedulerContext*)ctx);
    free(ctx);

    int schedulerId = context.schedulerId;
    mvLog(MVLOG_DEBUG,"%s() schedulerId %d\n", __func__, schedulerId);
    XLINK_RET_ERR_IF(schedulerId >= MAX_SCHEDULERS, NULL);

    xLinkSchedulerState_t* curr = &schedulerState[schedulerId];
    pthread_t readerThreadId;        /* Create thread for reader.
                        This thread will notify the dispatcher of any incoming packets*/
    pthread_attr_t attr;
    int sc;
    if (pthread_attr_init(&attr) != 0) {
        mvLog(MVLOG_ERROR,"pthread_attr_init error");
        return NULL;
    }

    sc = pthread_create(&readerThreadId, &attr, eventReader, curr);
    if (sc) {
        mvLog(MVLOG_ERROR, "Thread creation failed");
        if (pthread_attr_destroy(&attr) != 0) {
            perror("Thread attr destroy failed\n");
        }
        return NULL;
    }
#ifndef __APPLE__
    char eventReaderThreadName[MVLOG_MAXIMUM_THREAD_NAME_SIZE + 8];
    snprintf(eventReaderThreadName, sizeof(eventReaderThreadName), "EventRead%.2dThr", schedulerId);
    sc = pthread_setname_np(readerThreadId, eventReaderThreadName);
    if (sc != 0) {
        perror("Setting name for event reader thread failed");
    }
#endif
    mvLog(MVLOG_INFO,"Scheduler thread started");

    XLinkError_t rc = sendEvents(curr);
    if(rc) {
        mvLog(MVLOG_ERROR, "sendEvents method finished with an error: %s", XLinkErrorToStr(rc));
    }

    sc = pthread_join(readerThreadId, NULL);
    if (sc) {
        mvLog(MVLOG_ERROR, "Waiting for thread failed");
    }

    // Notify that the link went down
    void XLinkPlatformLinkDownNotify(linkId_t linkId);
    XLinkPlatformLinkDownNotify(context.linkId);

    sc = pthread_attr_destroy(&attr);
    if (sc) {
        mvLog(MVLOG_WARN, "Thread attr destroy failed");
    }

    pthread_mutex_lock(&reset_mutex);
    if (dispatcherResetLocked(curr) != 0) {
        mvLog(MVLOG_WARN, "Failed to reset or was already reset");
    }

    if (curr->resetXLink != 1) {
        mvLog(MVLOG_ERROR,"Scheduler thread stopped");
    } else {
        mvLog(MVLOG_INFO,"Scheduler thread stopped");
    }

    releaseScheduler(curr); // Before the unlock: the thread that closes the link can open the next one after it
    pthread_mutex_unlock(&reset_mutex);
    return NULL;
}

static int isEventTypeRequest(xLinkEventPriv_t* event)
{
    return (event->packet.header.type < XLINK_STATIC_REQUEST_LAST ||
	   (event->packet.header.type >= XLINK_READ_REL_SPEC_REQ &&
	    event->packet.header.type < XLINK_REQUEST_LAST));
}

static void postAndMarkEventServed(xLinkEventPriv_t *event)
{
    if (event->retEv){
        // the xLinkEventPriv_t slot pointed by "event" will be
        // re-cycled as soon as we mark it as EVENT_SERVED,
        // so before that, we copy the result event into XLink API layer
        *(event->retEv) = event->packet;
    }
    if(event->sem){
        if (XLink_sem_post(event->sem)) {
            mvLog(MVLOG_ERROR,"can't post semaphore\n");
        }
    }

    event->isServed = EVENT_SERVED;
}

static int createUniqueID()
{
    static eventId_t id = 0xa;
    eventId_t idCopy = 0;
    XLINK_RET_ERR_IF(pthread_mutex_lock(&unique_id_mutex) != 0, -1);
    id++;
    if(id >= INT32_MAX){
        id = 0xa;
    }
    idCopy = id;
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&unique_id_mutex) != 0, -1);

    return idCopy;
}

static int takeScheduler()
{
    int idx = -1;
    XLINK_RET_ERR_IF(pthread_mutex_lock(&num_schedulers_mutex) != 0, -1);
    for (int i = 0; i < MAX_SCHEDULERS && idx == -1; i++) {
        if (schedulerUsers[i] == 0) {
            schedulerUsers[i] = 1;
            idx = i;
        }
    }
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&num_schedulers_mutex) != 0, -1);
    return idx;
}

static xLinkSchedulerState_t* holdScheduler(void* xLinkFD)
{
    if (xLinkFD == NULL) { // The link is closed
        return NULL;
    }

    xLinkSchedulerState_t* curr = NULL;
    XLINK_RET_ERR_IF(pthread_mutex_lock(&num_schedulers_mutex) != 0, NULL);
    for (int i = 0; i < MAX_SCHEDULERS && curr == NULL; i++) {
        if (schedulerState[i].schedulerId != -1 && schedulerState[i].deviceHandle.xLinkFD == xLinkFD) {
            schedulerUsers[i]++;
            curr = &schedulerState[i];
        }
    }
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&num_schedulers_mutex) != 0, NULL);
    return curr;
}

static void releaseScheduler(xLinkSchedulerState_t* curr)
{
    if (pthread_mutex_lock(&num_schedulers_mutex) != 0) {
        mvLog(MVLOG_ERROR, "Failed to lock num_schedulers_mutex");
        return;
    }
    if (--schedulerUsers[curr - schedulerState] == 0) {
        curr->deviceHandle.xLinkFD = NULL; // A late call for this link does not find the next one
        pthread_mutex_destroy(&curr->queueMutex);
    }
    if (pthread_mutex_unlock(&num_schedulers_mutex) != 0) {
        mvLog(MVLOG_ERROR, "Failed to unlock num_schedulers_mutex");
    }
}

static int dispatcherRequestServe(xLinkEventPriv_t * event, xLinkSchedulerState_t* curr){
    XLINK_RET_IF(curr == NULL);
    XLINK_RET_IF(!isEventTypeRequest(event));
    xLinkEventHeader_t *header = &event->packet.header;
    if (header->flags.bitField.block){ //block is requested
        event->isServed = EVENT_BLOCKED;
    } else if(header->flags.bitField.localServe == 1 ||
              (header->flags.bitField.ack == 0
               && header->flags.bitField.nack == 1)){ //this event is served locally, or it is failed
        postAndMarkEventServed(event);
    } else if (header->flags.bitField.ack == 1
              && header->flags.bitField.nack == 0){
        event->isServed = EVENT_PENDING;
        mvLog(MVLOG_DEBUG,"------------------------UNserved %s\n",
              TypeToStr(event->packet.header.type));
    }else{
        return 1;
    }
    return 0;
}

static int dispatcherResponseServe(xLinkEventPriv_t * event, xLinkSchedulerState_t* curr)
{
    XLINK_RET_ERR_IF(curr == NULL, 1);
    XLINK_RET_ERR_IF(isEventTypeRequest(event), 1);
    int i = 0;
    for (i = 0; i < MAX_EVENTS; i++)
    {
        xLinkEventHeader_t *header = &curr->lQueue.q[i].packet.header;
        xLinkEventHeader_t *evHeader = &event->packet.header;

        if (curr->lQueue.q[i].isServed == EVENT_PENDING &&
            header->id == evHeader->id &&
            ((header->type == evHeader->type - XLINK_STATIC_REQUEST_LAST - 1) ||
	     (header->type == evHeader->type - XLINK_REQUEST_LAST - 1 + XLINK_READ_REL_SPEC_REQ)))
        {
            mvLog(MVLOG_DEBUG,"----------------------ISserved %s\n",
                  TypeToStr(header->type));
            //propagate back flags
            header->flags = evHeader->flags;
            header->tsecLsb = evHeader->tsecLsb;
            header->tsecMsb = evHeader->tsecMsb;
            header->tnsec = evHeader->tnsec;
            postAndMarkEventServed(&curr->lQueue.q[i]);
            break;
        }
    }
    if (i == MAX_EVENTS) {
        mvLog(MVLOG_FATAL,"no request for this response: %s %d\n", TypeToStr(event->packet.header.type), event->origin);
        mvLog(MVLOG_DEBUG,"#### (i == MAX_EVENTS) %s %d %d\n", TypeToStr(event->packet.header.type), event->origin, (int)event->packet.header.id);
        for (i = 0; i < MAX_EVENTS; i++)
        {
            xLinkEventHeader_t *header = &curr->lQueue.q[i].packet.header;

            mvLog(MVLOG_DEBUG,"%d) header->id %i, header->type %s(%i), curr->lQueue.q[i].isServed %i, EVENT_PENDING %i\n", i, (int)header->id
            , TypeToStr(header->type), header->type, curr->lQueue.q[i].isServed, EVENT_PENDING);

        }
        return 1;
    }
    return 0;
}

static inline xLinkEventPriv_t* getNextElementWithState(xLinkEventPriv_t* base, xLinkEventPriv_t* end,
                                                        xLinkEventPriv_t* start, xLinkEventState_t state){
    xLinkEventPriv_t* tmp = start;
    while (start->isServed != state){
        CIRCULAR_INCREMENT_BASE(start, end, base);
        if(tmp == start){
            break;
        }
    }
    if(start->isServed == state){
        return start;
    }else{
        return NULL;
    }
}

static xLinkEventPriv_t* searchForReadyEvent(xLinkSchedulerState_t* curr)
{
    XLINK_RET_ERR_IF(curr == NULL, NULL);
    xLinkEventPriv_t* ev = NULL;

    ev = getNextElementWithState(curr->lQueue.base, curr->lQueue.end, curr->lQueue.base, EVENT_READY);
    if(ev){
        mvLog(MVLOG_DEBUG,"ready %s %d \n",
              TypeToStr((int)ev->packet.header.type),
              (int)ev->packet.header.id);
    }
    return ev;
}

static xLinkEventPriv_t* getNextQueueElemToProc(eventQueueHandler_t *q ){
    xLinkEventPriv_t* event = getNextElementWithState(q->base, q->end, q->curProc, EVENT_ALLOCATED);
    if (event != NULL) {
        q->curProc = event;
        CIRCULAR_INCREMENT_BASE(q->curProc, q->end, q->base);
    }
    return event;
}

/**
 * @brief Add event to Queue
 * @note It called from dispatcherAddEvent
 */
static xLinkEvent_t* addNextQueueElemToProc_(xLinkSchedulerState_t* curr,
                                            eventQueueHandler_t *q, xLinkEvent_t* event,
                                            XLink_sem_t* sem, xLinkEventOrigin_t o,
                                            XLinkTimespec* outTime) {
    xLinkEvent_t* ev;
    XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, NULL);
    xLinkEventPriv_t* eventP = getNextElementWithState(q->base, q->end, q->cur, EVENT_SERVED);
    if (eventP == NULL) {
        mvLog(MVLOG_ERROR, "getNextElementWithState returned NULL");
        XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, NULL);
        return NULL;
    }
    mvLog(MVLOG_DEBUG, "Received event %s %d", TypeToStr(event->header.type), o);
    ev = &eventP->packet;

    eventP->sem = sem;
    eventP->packet = *event;
    eventP->origin = o;
    if (o == EVENT_LOCAL) {
        // XLink API caller provided buffer for return the final result to
        eventP->retEv = event;
        eventP->sendTime = outTime;
    }else{
        eventP->retEv = NULL;
        eventP->sendTime = NULL;
    }
    q->cur = eventP;
    eventP->isServed = EVENT_ALLOCATED;
    CIRCULAR_INCREMENT_BASE(q->cur, q->end, q->base);
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, NULL);
    return ev;
}
static xLinkEvent_t* addNextQueueElemToProc(xLinkSchedulerState_t* curr,
                                            eventQueueHandler_t *q, xLinkEvent_t* event,
                                            XLink_sem_t* sem, xLinkEventOrigin_t o)
{
    return addNextQueueElemToProc_(curr, q, event, sem, o, NULL);
}

static xLinkEventPriv_t* dispatcherGetNextEvent(xLinkSchedulerState_t* curr)
{
    XLINK_RET_ERR_IF(curr == NULL, NULL);

    int rc;
    while(((rc = XLink_sem_wait(&curr->notifyDispatcherSem)) == -1) && errno == EINTR)
        continue;
    if (rc) {
        mvLog(MVLOG_ERROR,"can't post semaphore\n");
    }

    xLinkEventPriv_t* event = NULL;
    XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, NULL);
    event = searchForReadyEvent(curr);
    if (event) {
        XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, NULL);
        return event;
    }

    eventQueueHandler_t* hPriorityQueue = curr->queueProcPriority ? &curr->lQueue : &curr->rQueue;
    eventQueueHandler_t* lPriorityQueue = curr->queueProcPriority ? &curr->rQueue : &curr->lQueue;
    curr->queueProcPriority = curr->queueProcPriority ? 0 : 1;

    event = getNextQueueElemToProc(hPriorityQueue);
    if (event) {
        XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, NULL);
        return event;
    }
    event = getNextQueueElemToProc(lPriorityQueue);

    XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, NULL);
    return event;
}

static int dispatcherClean(xLinkSchedulerState_t* curr)
{
    XLINK_RET_ERR_IF(pthread_mutex_lock(&clean_mutex), 1);
    if (curr->schedulerId == -1) {
        mvLog(MVLOG_WARN,"Scheduler has already been reset or cleaned");
        if(pthread_mutex_unlock(&clean_mutex) != 0) {
            mvLog(MVLOG_ERROR, "Failed to unlock clean_mutex");
        }

        return 1;
    }

    mvLog(MVLOG_INFO, "Start Clean Dispatcher...");

    if (XLink_sem_post(&curr->notifyDispatcherSem)) {
        mvLog(MVLOG_ERROR,"can't post semaphore\n"); //to allow us to get a NULL event
    }
    xLinkEventPriv_t* event = dispatcherGetNextEvent(curr);
    while (event != NULL) {
        mvLog(MVLOG_INFO, "dropped event is %s, status %d\n",
              TypeToStr(event->packet.header.type), event->isServed);

        XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, 1);
        postAndMarkEventServed(event);
        XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, 1);
        event = dispatcherGetNextEvent(curr);
    }

    XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, 1);

    dispatcherFreeEvents(&curr->lQueue, EVENT_PENDING);
    dispatcherFreeEvents(&curr->lQueue, EVENT_BLOCKED);

    curr->schedulerId = -1;
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, 1);

    XLINK_RET_ERR_IF(pthread_mutex_lock(&add_event_mutex) != 0, 1);
    curr->resetXLink = 1;
    while (curr->addEventThreads > 0) {
        if (pthread_cond_wait(&add_event_cond, &add_event_mutex) != 0) {
            break;
        }
    }
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&add_event_mutex) != 0, 1);

    XLink_sem_destroy(&curr->addEventSem);
    XLink_sem_destroy(&curr->notifyDispatcherSem);
    localSem_t* temp = curr->eventSemaphores;
    while (temp < curr->eventSemaphores + MAXIMUM_SEMAPHORES) {
        // unblock potentially blocked event semaphores
        XLink_sem_post(&temp->sem);
        XLink_sem_destroy(&temp->sem);
        temp++;
    }

    mvLog(MVLOG_INFO, "Clean Dispatcher Successfully...");
    if(pthread_mutex_unlock(&clean_mutex) != 0) {
        mvLog(MVLOG_ERROR, "Failed to unlock clean_mutex after clearing dispatcher");
    }
    return 0;
}

static int dispatcherDeviceFdDown(xLinkSchedulerState_t* curr){
    ASSERT_XLINK(curr != NULL);
    XLINK_RET_ERR_IF(pthread_mutex_lock(&reset_mutex), 1);
    int ret = 0;

    if (curr->dispatcherDeviceFdDown == 0) {

        glControlFunc->closeDeviceFd(&curr->deviceHandle);
        // Specify device FD was already closed
        curr->dispatcherDeviceFdDown = 1;

    } else {
        ret = 1;
    }

    if(pthread_mutex_unlock(&reset_mutex) != 0) {
        mvLog(MVLOG_ERROR, "Failed to unlock reset_mutex");
        ret = 1;
    }

    return ret;
}

static int dispatcherReset(xLinkSchedulerState_t* curr)
{
    ASSERT_XLINK(curr != NULL);

    XLINK_RET_ERR_IF(pthread_mutex_lock(&reset_mutex), 1);
    int rc = dispatcherResetLocked(curr);
    XLINK_RET_ERR_IF(pthread_mutex_unlock(&reset_mutex), 1);
    return rc;
}

static int dispatcherResetLocked(xLinkSchedulerState_t* curr)
{
    if (curr->dispatcherLinkDown == 1) {
        mvLog(MVLOG_WARN,"Scheduler has already been reset");
        return 1;
    }

    if(!curr->dispatcherDeviceFdDown){
        glControlFunc->closeDeviceFd(&curr->deviceHandle);
        // Specify device FD was already closed
        curr->dispatcherDeviceFdDown = 1;
    }

    if(dispatcherClean(curr)) {
        mvLog(MVLOG_INFO, "Failed to clean dispatcher");
    }

    glControlFunc->closeLink(curr->deviceHandle.xLinkFD, 1);

    // Set dispatcher link state "down", to disallow resetting again
    curr->dispatcherLinkDown = 1;
    mvLog(MVLOG_DEBUG,"Reset Successfully\n");

    return 0;
}

static XLinkError_t sendEvents(xLinkSchedulerState_t* curr) {
    int res;
    xLinkEventPriv_t* event;
    xLinkEventPriv_t response;

    while (!curr->resetXLink) {
        event = dispatcherGetNextEvent(curr);
        if(event == NULL) {
            mvLog(MVLOG_ERROR,"Dispatcher received NULL event!");
            break; // Means that user reset XLink.
        }
        
        if(event->packet.deviceHandle.xLinkFD
           != curr->deviceHandle.xLinkFD) {
            mvLog(MVLOG_FATAL,"The file descriptor mismatch between the event and the scheduler.\n"
                              "    Event: id=%d, fd=%p"
                              "    Scheduler fd=%p",
                              event->packet.header.id, event->packet.deviceHandle.xLinkFD,
                              curr->deviceHandle.xLinkFD);
            event->packet.header.flags.bitField.nack = 1;
            event->packet.header.flags.bitField.ack = 0;

            XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, X_LINK_ERROR);
            if (event->origin == EVENT_LOCAL){
                dispatcherRequestServe(event, curr);
            } else {
                dispatcherResponseServe(event, curr);
            }
            XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, X_LINK_ERROR);

            continue;
        }

        getRespFunction getResp;
        xLinkEvent_t* toSend;
        if (event->origin == EVENT_LOCAL){
            getResp = glControlFunc->localGetResponse;
            toSend = &event->packet;
        }else{
            getResp = glControlFunc->remoteGetResponse;
            toSend = &response.packet;
        }

        res = getResp(&event->packet, &response.packet, curr->server);
        if (isEventTypeRequest(event)) {
            XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, X_LINK_ERROR);
            if (event->origin == EVENT_LOCAL) { //we need to do this for locals only
                if(dispatcherRequestServe(event, curr)) {
                    mvLog(MVLOG_ERROR, "Failed to serve local event. "
                                       "Event: id=%d, type=%s, streamId=%u, streamName=%s",
                                       event->packet.header.id,  TypeToStr(event->packet.header.type),
                                       event->packet.header.streamId, event->packet.header.streamName);
                }
            }

            if (res == 0 && event->packet.header.flags.bitField.localServe == 0) {
                if (!curr->server && toSend->header.type == XLINK_RESET_REQ) {
                    curr->resetXLink = 1;
                    mvLog(MVLOG_DEBUG,"Send XLINK_RESET_REQ, stopping sendEvents thread.");
                    if(toSend->deviceHandle.protocol == X_LINK_PCIE) {
                        toSend->header.type = XLINK_PING_REQ;
                        mvLog(MVLOG_DEBUG, "Request for reboot not sent, only ping event");
                    }
                }

                XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, X_LINK_ERROR);
                if (glControlFunc->eventSend(toSend, event->sendTime) != 0) {
                    // Error out
                    curr->resetXLink = 1;
                    XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, X_LINK_ERROR);
                    dispatcherFreeEvents(&curr->lQueue, EVENT_PENDING);
                    dispatcherFreeEvents(&curr->lQueue, EVENT_BLOCKED);
                    XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, X_LINK_ERROR);
                    mvLog(MVLOG_ERROR, "Event sending failed");
                }
            } else {
                XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, X_LINK_ERROR);
            }
        } else {
            XLINK_RET_ERR_IF(pthread_mutex_lock(&(curr->queueMutex)) != 0, X_LINK_ERROR);
            if (event->origin == EVENT_REMOTE){ // match remote response with the local request
                dispatcherResponseServe(event, curr);
            }
            XLINK_RET_ERR_IF(pthread_mutex_unlock(&(curr->queueMutex)) != 0, X_LINK_ERROR);
        }

        if (event->origin == EVENT_REMOTE){
            event->isServed = EVENT_SERVED;
        }
    }

    return X_LINK_SUCCESS;
}

static void dispatcherFreeEvents(eventQueueHandler_t *queue, xLinkEventState_t state) {
    if(queue == NULL) {
        return;
    }

    xLinkEventPriv_t* event = getNextElementWithState(queue->base, queue->end, queue->base, state);
    while (event != NULL) {
        mvLog(MVLOG_DEBUG, "Event is %s, size is %d, Mark it served\n", TypeToStr(event->packet.header.type), event->packet.header.size);
        postAndMarkEventServed(event);
        event = getNextElementWithState(queue->base, queue->end, queue->base, state);
    }
}


// ------------------------------------
// Helpers implementation. End.
// ------------------------------------
