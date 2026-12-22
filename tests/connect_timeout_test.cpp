// XLinkConnect to a peer that accepts the connection but never answers the PING (a device whose firmware is gone
// or stuck before XLink starts) fails with X_LINK_TIMEOUT instead of waiting forever, and a later connect still works.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "XLink/XLink.h"

namespace {
void require(bool condition, const char* message) {
    if(condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::_Exit(1);
}

// Listens on a loopback port, accepts connections and reads nothing.
struct SilentPeer {
    int listener = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread acceptor;
    std::atomic<int> accepted{0};

    SilentPeer() {
        listener = socket(AF_INET, SOCK_STREAM, 0);
        require(listener >= 0, "Cannot create the listening socket");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0, "Cannot bind");
        socklen_t length = sizeof(address);
        require(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0, "Cannot read the port");
        port = ntohs(address.sin_port);
        require(listen(listener, 4) == 0, "Cannot listen");
        acceptor = std::thread([this] {
            while(!stop) {
                const int connection = accept(listener, nullptr, nullptr);
                if(connection < 0) break;
                accepted++;
                // Keep the connection open and silent; it closes with the process
            }
        });
    }
    ~SilentPeer() {
        stop = true;
        shutdown(listener, SHUT_RDWR);
        close(listener);
        acceptor.join();
    }
};
}  // namespace

int main() {
    XLinkGlobalHandler_t globalHandler = {};
    require(XLinkInitialize(&globalHandler) == X_LINK_SUCCESS, "XLinkInitialize failed");

    SilentPeer peer;
    const std::string path = "127.0.0.1:" + std::to_string(peer.port);
    for(int attempt = 0; attempt < 2; attempt++) {
        XLinkHandler_t handler = {};
        handler.devicePath = const_cast<char*>(path.c_str());
        handler.protocol = X_LINK_TCP_IP;
        const auto start = std::chrono::steady_clock::now();
        const XLinkError_t rc = XLinkConnect(&handler);
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::printf("attempt %d: %s after %.1f s\n", attempt, XLinkErrorToStr(rc), seconds);
        require(rc == X_LINK_TIMEOUT, "Connect to a silent peer did not time out");
        require(seconds > 15 && seconds < 30, "Connect timeout out of range");
    }
    require(peer.accepted == 2, "The peer did not see both connections");
    return 0;
}
