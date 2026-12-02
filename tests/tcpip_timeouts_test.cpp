// XLinkServerOnlyWithTimeout, XLinkConnectWithTimeout and XLinkSetKeepAlive over TCP/IP on the loopback interface,
// with the server and the client in this process. POSIX only (raw sockets play a silent client and a silent server).

#include <XLink/XLink.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <string>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;

int failures = 0;

void check(bool condition, const char* what) {
    std::printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
    if(!condition) failures++;
}

long elapsedMs(Clock::time_point start) {
    return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

// A free port on the loopback interface (bound and released; the test binds it again right away)
int freePort() {
    const int sock = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &len);
    close(sock);
    return ntohs(addr.sin_port);
}

// Connects a plain TCP socket that never speaks XLink
int connectSilently(int port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    for(int attempt = 0; attempt < 200; attempt++) {
        const int sock = socket(AF_INET, SOCK_STREAM, 0);
        if(connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) return sock;
        close(sock);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return -1;
}

XLinkError_t connectXLink(const std::string& path, unsigned int timeoutMs, linkId_t& linkId) {
    XLinkHandler_t handler{};
    std::string devicePath = path;
    handler.devicePath = &devicePath[0];
    handler.protocol = X_LINK_TCP_IP;
    const auto status = XLinkConnectWithTimeout(&handler, timeoutMs);
    linkId = static_cast<linkId_t>(handler.linkId);
    return status;
}

std::future<std::pair<XLinkError_t, linkId_t>> serveOnce(int port, unsigned int pingTimeoutMs) {
    return std::async(std::launch::async, [port, pingTimeoutMs]() {
        std::string devicePath = "127.0.0.1:" + std::to_string(port);
        XLinkHandler_t handler{};
        handler.devicePath = &devicePath[0];
        handler.protocol = X_LINK_TCP_IP;
        const auto status = XLinkServerOnlyWithTimeout(&handler, pingTimeoutMs);
        return std::make_pair(status, static_cast<linkId_t>(handler.linkId));
    });
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    XLinkGlobalHandler_t globalHandler{};
    globalHandler.protocol = X_LINK_TCP_IP;
    if(XLinkInitialize(&globalHandler) != X_LINK_SUCCESS) {
        std::printf("FAIL: XLinkInitialize\n");
        return 1;
    }

    // 1. A client that connects and never pings: the server gives up on it after the ping timeout
    {
        const int port = freePort();
        auto server = serveOnce(port, 300);
        const int silent = connectSilently(port);
        const auto start = Clock::now();
        const bool done = server.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        check(silent >= 0 && done && server.get().first == X_LINK_TIMEOUT, "server gives up on a client that does not ping");
        check(elapsedMs(start) < 2000, "server gives up within about the ping timeout");
        if(silent >= 0) close(silent);

        // The next client is served normally, and data flows both ways
        auto nextServer = serveOnce(port, 300);
        linkId_t clientLink = INVALID_LINK_ID;
        XLinkError_t clientStatus = X_LINK_ERROR;
        for(int attempt = 0; attempt < 100 && clientStatus != X_LINK_SUCCESS; attempt++) {
            clientStatus = connectXLink("127.0.0.1:" + std::to_string(port), 1000, clientLink);
            if(clientStatus != X_LINK_SUCCESS) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const auto served = nextServer.get();
        check(clientStatus == X_LINK_SUCCESS && served.first == X_LINK_SUCCESS, "server accepts the next client after a timeout");
        if(clientStatus == X_LINK_SUCCESS && served.first == X_LINK_SUCCESS) {
            check(XLinkSetKeepAlive(clientLink, 3000) == X_LINK_SUCCESS, "keepalive on the client link");
            check(XLinkSetKeepAlive(served.second, 3000) == X_LINK_SUCCESS, "keepalive on the server link");
            auto serverOpen = std::async(std::launch::async, [&]() { return XLinkOpenStream(served.second, "data", 1024); });
            const streamId_t clientStream = XLinkOpenStream(clientLink, "data", 1024);
            const streamId_t serverStream = serverOpen.get();
            const char message[] = "hello";
            check(XLinkWriteData(clientStream, reinterpret_cast<const uint8_t*>(message), sizeof(message)) == X_LINK_SUCCESS, "client writes");
            streamPacketDesc_t* packet = nullptr;
            const bool received = XLinkReadData(serverStream, &packet) == X_LINK_SUCCESS && packet != nullptr && packet->length == sizeof(message)
                                  && std::memcmp(packet->data, message, sizeof(message)) == 0;
            check(received, "server reads what the client wrote");
            if(packet != nullptr) XLinkReleaseData(serverStream);
            XLinkResetRemoteTimeout(clientLink, 1000);
        }

        // 1b. The server closes a link: the reset completes, and a read of the client fails
        auto thirdServer = serveOnce(port, 1000);
        linkId_t thirdClient = INVALID_LINK_ID;
        XLinkError_t thirdStatus = X_LINK_ERROR;
        for(int attempt = 0; attempt < 100 && thirdStatus != X_LINK_SUCCESS; attempt++) {
            thirdStatus = connectXLink("127.0.0.1:" + std::to_string(port), 1000, thirdClient);
            if(thirdStatus != X_LINK_SUCCESS) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const auto thirdServed = thirdServer.get();
        if(thirdStatus == X_LINK_SUCCESS && thirdServed.first == X_LINK_SUCCESS) {
            auto serverOpen = std::async(std::launch::async, [&]() { return XLinkOpenStream(thirdServed.second, "data", 1024); });
            const streamId_t clientStream = XLinkOpenStream(thirdClient, "data", 1024);
            serverOpen.get();
            auto clientRead = std::async(std::launch::async, [&]() {
                streamPacketDesc_t* packet = nullptr;
                return XLinkReadData(clientStream, &packet);
            });
            const auto start = Clock::now();
            XLinkResetRemoteTimeout(thirdServed.second, 1000);
            check(elapsedMs(start) < 3000, "server closes a link without hanging");
            check(clientRead.wait_for(std::chrono::seconds(3)) == std::future_status::ready && clientRead.get() != X_LINK_SUCCESS,
                  "the client's read fails when the server closes the link");
        } else {
            check(false, "third client connects");
        }
    }

    // 2. A server that accepts and never answers the ping: the client gives up after its timeout
    {
        const int listener = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        listen(listener, 1);
        socklen_t len = sizeof(addr);
        getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len);
        const auto start = Clock::now();
        linkId_t link = INVALID_LINK_ID;
        const auto status = connectXLink("127.0.0.1:" + std::to_string(ntohs(addr.sin_port)), 300, link);
        const long ms = elapsedMs(start);
        check(status == X_LINK_TIMEOUT, "client gives up on a server that does not answer the ping");
        check(ms >= 250 && ms < 2000, "client gives up after about its timeout");
        close(listener);
    }

    // 3. An address that does not answer at all (TEST-NET-1, not routed): the client gives up after its timeout
    // instead of the minutes of a blocking connect(). Some networks reject it at once, which is fine too.
    {
        const auto start = Clock::now();
        linkId_t link = INVALID_LINK_ID;
        const auto status = connectXLink("192.0.2.1:11490", 300, link);
        check(status != X_LINK_SUCCESS && elapsedMs(start) < 2000, "client gives up on an address that does not answer");
    }

    // 4. Two servers on two ports at the same time, each gets its own client
    {
        const int portA = freePort();
        const int portB = freePort();
        auto serverA = serveOnce(portA, 1000);
        auto serverB = serveOnce(portB, 1000);
        auto connectRetrying = [](int port, linkId_t& link) {
            XLinkError_t status = X_LINK_ERROR;
            for(int attempt = 0; attempt < 100 && status != X_LINK_SUCCESS; attempt++) {
                status = connectXLink("127.0.0.1:" + std::to_string(port), 1000, link);
                if(status != X_LINK_SUCCESS) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return status;
        };
        linkId_t linkA = INVALID_LINK_ID;
        linkId_t linkB = INVALID_LINK_ID;
        auto clientA = std::async(std::launch::async, [&]() { return connectRetrying(portA, linkA); });
        auto clientB = std::async(std::launch::async, [&]() { return connectRetrying(portB, linkB); });
        const bool clientsOk = clientA.get() == X_LINK_SUCCESS && clientB.get() == X_LINK_SUCCESS;
        const auto servedA = serverA.get();
        const auto servedB = serverB.get();
        check(clientsOk && servedA.first == X_LINK_SUCCESS && servedB.first == X_LINK_SUCCESS && servedA.second != servedB.second,
              "two servers at the same time each accept their client");
        if(clientsOk) {
            XLinkResetRemoteTimeout(linkA, 1000);
            XLinkResetRemoteTimeout(linkB, 1000);
        }
    }

    std::printf("%s\n", failures == 0 ? "ALL PASSED" : "FAILED");
    return failures == 0 ? 0 : 1;
}
