// More threads than MAXIMUM_SEMAPHORES use one link, so the dispatcher must reuse the semaphores of
// other threads. It must not reuse the semaphore of a thread that did not get its result yet (event
// still in the queue, or post not taken yet): else that call fails although it was done or is still
// in progress, and the dispatcher can later write to the stack of the returned call.
//
// Server (device role): one echo thread for each stream.
// Client (host role): for each stream a writer and a reader thread, new threads in each round.
// The reader checks that each echo has the stream index and the next sequence number.
// A failed write, read or release is not a fail (all semaphores can be in use): it is retried.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "XLink/XLink.h"
#include "XLink/XLinkLog.h"
#include "XLink/XLinkPublicDefines.h"

namespace {

int envOr(const char* name, int value) {
    const char* v = std::getenv(name);
    return v ? std::atoi(v) : value;
}

constexpr int MAX_STREAMS = 30;  // below XLINK_MAX_STREAMS (32) on both sides
constexpr int STREAM_SIZE = 1024;
const int NUM_STREAMS = std::min(envOr("XLINK_TEST_STREAMS", 20), MAX_STREAMS);  // writer + reader for each: 40 client threads > 32 semaphores
const int NUM_ROUNDS = envOr("XLINK_TEST_ROUNDS", 30);                          // new threads in each round
const int MESSAGES_PER_ROUND = envOr("XLINK_TEST_MESSAGES", 50);

struct Message {
    uint32_t stream;
    uint32_t seq;
};

std::string streamName(int i) {
    return "reuse_" + std::to_string(i);
}

XLinkGlobalHandler_t globalHandler = {};

// Diagnostics: per-stream counters, printed when there is no progress for 5 s
std::atomic<int> countA[MAX_STREAMS];  // client: written, server: read
std::atomic<int> countB[MAX_STREAMS];  // client: read, server: written
std::atomic<long> progress{0};

void startWatchdog(const char* who) {
    std::thread([who]() {
        long last = -1;
        int still = 0;
        while(true) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            long now = progress.load();
            still = (now == last) ? still + 1 : 0;
            last = now;
            if(still >= 5) {
                printf("%s: no progress for 5 s\n", who);
                for(int i = 0; i < NUM_STREAMS; i++) printf("%s: stream %d: %d %d\n", who, i, countA[i].load(), countB[i].load());
                fflush(stdout);
                std::_Exit(2);
            }
        }
    }).detach();
}

int runServer() {
    XLinkHandler_t handler = {};
    std::string address = "0.0.0.0";
    handler.devicePath = &address[0];
    handler.protocol = X_LINK_TCP_IP;
    if(XLinkServerOnly(&handler) != X_LINK_SUCCESS) {
        printf("server: XLinkServerOnly failed\n");
        return 1;
    }
    startWatchdog("server");

    std::vector<std::thread> threads;
    for(int i = 0; i < NUM_STREAMS; i++) {
        threads.emplace_back([i]() {
            streamId_t s = XLinkOpenStream(0, streamName(i).c_str(), STREAM_SIZE);
            if(s == INVALID_STREAM_ID) {
                printf("server: cannot open stream %d\n", i);
                std::exit(1);
            }
            for(int n = 0; n < NUM_ROUNDS * MESSAGES_PER_ROUND; n++) {
                streamPacketDesc_t* packet = nullptr;
                if(XLinkReadData(s, &packet) != X_LINK_SUCCESS) {
                    printf("server: read failed on stream %d\n", i);
                    std::exit(1);
                }
                Message m = {};
                std::memcpy(&m, packet->data, sizeof(m));
                if(XLinkReleaseData(s) != X_LINK_SUCCESS) {
                    printf("server: release failed on stream %d\n", i);
                    std::exit(1);
                }
                countA[i]++;
                progress++;
                if(XLinkWriteData(s, reinterpret_cast<const uint8_t*>(&m), sizeof(m)) != X_LINK_SUCCESS) {
                    printf("server: write failed on stream %d\n", i);
                    std::exit(1);
                }
                countB[i]++;
                progress++;
            }
        });
    }
    for(auto& t : threads) t.join();
    printf("server: done\n");
    return 0;
}

int runClient() {
    XLinkHandler_t handler = {};
    std::string address = "127.0.0.1";
    handler.devicePath = &address[0];
    handler.protocol = X_LINK_TCP_IP;
    XLinkError_t status = X_LINK_ERROR;
    for(int i = 0; i < 50 && status != X_LINK_SUCCESS; i++) {
        status = XLinkConnect(&handler);
        if(status != X_LINK_SUCCESS) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if(status != X_LINK_SUCCESS) {
        printf("client: XLinkConnect failed\n");
        return 1;
    }
    startWatchdog("client");

    std::vector<streamId_t> streams;
    for(int i = 0; i < NUM_STREAMS; i++) {
        streamId_t s = XLinkOpenStream(handler.linkId, streamName(i).c_str(), STREAM_SIZE);
        if(s == INVALID_STREAM_ID) {
            printf("client: cannot open stream %d\n", i);
            return 1;
        }
        streams.push_back(s);
    }

    std::atomic<int> failures{0};
    std::atomic<long> retries{0};
    for(int round = 0; round < NUM_ROUNDS; round++) {
        std::vector<std::thread> threads;
        for(int i = 0; i < NUM_STREAMS; i++) {
            const streamId_t s = streams[i];
            threads.emplace_back([&, i, s, round]() {
                for(int k = 0; k < MESSAGES_PER_ROUND; k++) {
                    Message m = {static_cast<uint32_t>(i), static_cast<uint32_t>(round * MESSAGES_PER_ROUND + k)};
                    while(XLinkWriteData(s, reinterpret_cast<const uint8_t*>(&m), sizeof(m)) != X_LINK_SUCCESS) {
                        retries++;
                        std::this_thread::yield();
                    }
                    countA[i]++;
                    progress++;
                }
            });
            threads.emplace_back([&, i, s, round]() {
                for(int k = 0; k < MESSAGES_PER_ROUND; k++) {
                    streamPacketDesc_t* packet = nullptr;
                    while(XLinkReadData(s, &packet) != X_LINK_SUCCESS) {
                        retries++;
                        std::this_thread::yield();
                    }
                    Message m = {};
                    std::memcpy(&m, packet->data, sizeof(m));
                    while(XLinkReleaseData(s) != X_LINK_SUCCESS) {
                        retries++;
                        std::this_thread::yield();
                    }
                    countB[i]++;
                    progress++;
                    const uint32_t expected = round * MESSAGES_PER_ROUND + k;
                    if(m.stream != static_cast<uint32_t>(i) || m.seq != expected) {
                        printf("client: stream %d expected seq %u, got stream %u seq %u\n", i, expected, m.stream, m.seq);
                        failures++;
                        return;
                    }
                }
            });
        }
        for(auto& t : threads) t.join();
        if(failures) break;
    }

    printf("client: %s (%ld retries)\n", failures ? "FAILED" : "passed", retries.load());
    return failures ? 1 : 0;
}

}  // namespace

int main() {
    mvLogDefaultLevelSet(MVLOG_FATAL);
    globalHandler.protocol = X_LINK_TCP_IP;
    if(XLinkInitialize(&globalHandler) != X_LINK_SUCCESS) {
        printf("XLinkInitialize failed\n");
        return 1;
    }
#if defined(XLINK_TEST_SERVER)
    const int rc = runServer();
#else
    const int rc = runClient();
#endif
    // Exit now: the XLink teardown with an open link is not part of this test
    fflush(stdout);
    std::_Exit(rc);
}
