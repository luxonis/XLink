#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>

#ifdef XLINK_TEST_DELAY_RESET_READER
#include <pthread.h>
#endif

extern "C" {
#include "XLink/XLink.h"
#include "XLink/XLinkDispatcherImpl.h"
#include "XLink/XLinkPrivateFields.h"
}

namespace {
void require(bool condition, const char* message) {
    if(condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::_Exit(1);
}

struct Peer {
    std::mutex mutex;
    std::condition_variable changed;
    xLinkEvent_t response{};
    bool acknowledge = true;
    bool responseReady = false;
    bool closed = false;
    unsigned receives = 0;
    bool server = true;
    bool acknowledged = false;
    unsigned resets = 0;
    unsigned closes = 0;
    bool incoming = false;
    bool interleaved = false;
    bool reconnect = false;
    bool fastReply = false;
    bool readerPaused = false;
    std::promise<void> readerDone;
} peer;

#ifdef XLINK_TEST_DELAY_RESET_READER
// Preempt the reader immediately after it wakes the sender. The sender must finish
// the reset and join the reader without waiting for another event from it.
thread_local unsigned postsBeforePause = 0;
thread_local bool sentResetReply = false;
std::promise<void> joiningReader;
auto senderStopped = joiningReader.get_future();

extern "C" int __real_XLink_sem_post(XLink_sem_t*);
extern "C" int __real_pthread_join(pthread_t, void**);

extern "C" int __wrap_XLink_sem_post(XLink_sem_t* sem) {
    const int result = __real_XLink_sem_post(sem);
    if(postsBeforePause && --postsBeforePause == 0) {
        require(senderStopped.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
                "Sender did not stop after replying to the reset");
        std::lock_guard<std::mutex> lock(peer.mutex);
        peer.readerPaused = true;
    }
    return result;
}

extern "C" int __wrap_pthread_join(pthread_t thread, void** result) {
    if(sentResetReply) {
        sentResetReply = false;
        joiningReader.set_value();
    }
    return __real_pthread_join(thread, result);
}
#endif

int sendReset(xLinkEvent_t* event, XLinkTimespec*) {
    std::unique_lock<std::mutex> lock(peer.mutex);
    if(peer.reconnect && event->header.type == XLINK_PING_REQ) {
        peer.response = *event;
        peer.response.header.type = XLINK_PING_RESP;
        peer.responseReady = true;
        peer.changed.notify_all();
        return 0;
    }
    if(peer.incoming) {
        if(event->header.type == XLINK_PING_RESP) {
            // Keep the sender busy until the reader has queued the reset and exited.
            peer.response.header.type = XLINK_RESET_REQ;
            peer.responseReady = true;
            peer.changed.notify_all();
            lock.unlock();
            require(peer.readerDone.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready, "Reset reader did not exit");
        } else {
            require(!peer.closed, "Reset acknowledgment sent after closing the connection");
            require(event->header.type == XLINK_RESET_RESP && event->header.flags.bitField.ack, "Expected reset acknowledgment");
            ++peer.resets;
#ifdef XLINK_TEST_DELAY_RESET_READER
            sentResetReply = peer.fastReply;
#endif
        }
        return 0;
    }
    require(event->header.type == XLINK_RESET_REQ, "Unexpected request reached the reset peer");
    ++peer.resets;
    if(peer.acknowledge) {
        peer.response = *event;
        peer.response.header.type = XLINK_RESET_RESP;
        peer.response.header.flags.raw = 0;
        peer.response.header.flags.bitField.ack = 1;
        peer.responseReady = true;
        peer.changed.notify_all();
        if(peer.server)
            require(peer.changed.wait_for(lock, std::chrono::seconds(2), [] { return peer.receives >= 2; }),
                    "Reader did not queue the acknowledgment while the sender was busy");
    }
    return 0;
}

int receiveResponse(xLinkEvent_t* event) {
    std::unique_lock<std::mutex> lock(peer.mutex);
    ++peer.receives;
    peer.changed.notify_all();
    peer.changed.wait(lock, [] { return peer.responseReady || peer.closed; });
    if(!peer.responseReady) return -1;
    *event = peer.response;
    if(peer.reconnect && peer.receives == 1) {
        // Simulate an older client leaving its last reply on the endpoint.
        event->header.type = XLINK_RESET_RESP;
        event->header.id = 333;
        return 0;
    }
    if(peer.interleaved) {
        // A read already in flight can complete with another packet when the
        // host sends reset. Only the matching reply ends this USB session.
        if(peer.receives == 1) {
            event->header.type = XLINK_READ_REL_RESP;
            return 0;
        }
        if(peer.receives == 2) {
            --event->header.id;
            return 0;
        }
    }
    if(peer.incoming && event->header.type == XLINK_RESET_REQ) {
#ifdef XLINK_TEST_DELAY_RESET_READER
        // DispatcherAddEvent releases addEventSem, then posts notifyDispatcherSem.
        if(peer.fastReply) postsBeforePause = 2;
#endif
        // libc++'s set_value_at_thread_exit requires a std::thread. XLink starts a pthread.
        struct NotifyOnExit {
            ~NotifyOnExit() { peer.readerDone.set_value(); }
        };
        thread_local NotifyOnExit notify;
    }
    peer.responseReady = false;
    return 0;
}

int handleResponse(xLinkEvent_t* event, xLinkEvent_t* response, bool server) {
    const int result = dispatcherRemoteEventGetResponse(event, response, server);
    if(event->header.type == XLINK_RESET_RESP) {
        std::lock_guard<std::mutex> lock(peer.mutex);
        peer.acknowledged = true;
    }
    return result;
}

void closePeer(xLinkDeviceHandle_t*) {
    std::lock_guard<std::mutex> lock(peer.mutex);
    peer.closed = true;
    ++peer.closes;
    peer.changed.notify_all();
}
}

int main(int argc, char** argv) {
    require(argc == 1 || argc == 4, "Expected a role, reset mode and peer behavior");
    const bool server = argc == 1 || std::strcmp(argv[1], "server") == 0;
    const bool usb = argc == 4 && std::strcmp(argv[1], "usb") == 0;
    const bool timed = argc == 1 || std::strcmp(argv[2], "timed") == 0;
    peer.fastReply = argc == 4 && std::strcmp(argv[3], "fast-reply") == 0;
    peer.incoming = peer.fastReply || (argc == 4 && std::strcmp(argv[3], "incoming") == 0);
    peer.server = server;
    peer.interleaved = argc == 4 && std::strcmp(argv[3], "interleaved") == 0;
    peer.reconnect = argc == 4 && std::strcmp(argv[3], "reconnect") == 0;
    peer.acknowledge = peer.interleaved || peer.reconnect || argc == 1 || std::strcmp(argv[3], "ack") == 0;
    require(timed || peer.acknowledge, "An untimed silent-peer test cannot finish");

    XLinkGlobalHandler_t global{};
    global.loglevel = 2;
    require(XLinkInitialize(&global) == X_LINK_SUCCESS, "Cannot initialize XLink");
    controlFunctionTbl.eventSend = sendReset;
    controlFunctionTbl.eventReceive = receiveResponse;
    controlFunctionTbl.closeDeviceFd = closePeer;
    controlFunctionTbl.remoteGetResponse = handleResponse;
    controlFunctionTbl.closeLink = [](void*, int) {};

    int identity = 0;
    auto& link = availableXLinks[0];
    link.id = 0;
    link.peerState = XLINK_UP;
    link.deviceHandle.xLinkFD = &identity;
    link.deviceHandle.protocol = usb ? X_LINK_USB_EP : X_LINK_TCP_IP;
    require(XLink_sem_init(&link.dispatcherClosedSem, 0, 0) == 0, "Cannot initialize link completion");
    const auto started = server ? DispatcherStartServer(&link) : DispatcherStart(&link);
    require(started == X_LINK_SUCCESS, "Cannot start dispatcher");
    {
        std::unique_lock<std::mutex> lock(peer.mutex);
        require(peer.changed.wait_for(lock, std::chrono::seconds(2), [] { return peer.receives != 0; }),
                "Dispatcher reader did not start");
    }

    if(peer.incoming) {
        std::unique_lock<std::mutex> lock(peer.mutex);
        peer.response.deviceHandle = link.deviceHandle;
        peer.response.header.type = peer.fastReply ? XLINK_RESET_REQ : XLINK_PING_REQ;
        peer.responseReady = true;
        peer.changed.notify_all();
        lock.unlock();
        require(XLink_sem_wait(&link.dispatcherClosedSem) == 0, "Failed waiting for dispatcher shutdown");
        lock.lock();
        require(!peer.fastReply || peer.readerPaused, "Reader did not pause after queueing the reset");
        require(peer.resets == 1 && peer.closes == 1, "Remote reset must be acknowledged once before closing");
        return 0;
    }

    if(peer.reconnect) {
        xLinkEvent_t ping{};
        ping.deviceHandle = link.deviceHandle;
        ping.header.type = XLINK_PING_REQ;
        require(DispatcherAddEvent(EVENT_LOCAL, &ping), "Cannot queue initial ping");
        require(DispatcherWaitEventComplete(&link.deviceHandle, XLINK_NO_RW_TIMEOUT) == 0, "Connection ping failed");
        std::lock_guard<std::mutex> lock(peer.mutex);
        require(!peer.acknowledged, "Previous session's reset reply reached the new dispatcher");
    }

    const auto actual = timed ? XLinkResetRemoteTimeout(0, 100) : XLinkResetRemote(0);
    const int expected = peer.acknowledge ? X_LINK_SUCCESS : server ? X_LINK_TIMEOUT : -1;
    if(actual != expected) std::fprintf(stderr, "Expected reset status %d, got %d\n", expected, actual);
    require(actual == expected, "Reset returned the wrong response status");
    std::lock_guard<std::mutex> lock(peer.mutex);
    require(!server || !peer.acknowledge || peer.acknowledged, "Server reset skipped its queued acknowledgment");
    if(usb && peer.acknowledge) {
        require(!peer.responseReady, "USB reset left its acknowledgment for the next connection");
        require(peer.receives == (peer.interleaved || peer.reconnect ? 3u : 1u), "USB reader issued another read after reset");
    }
    require(peer.resets == 1 && peer.closes == 1 && peer.closed,
            "Reset did not send one request and close the connection exactly once");
    std::puts("Reset completed and closed the local connection");
    return 0;
}
