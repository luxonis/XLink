#include "tcpip_host.h"
#include "local_memshd.h"
#include "tcpip_memshd.h"

#define MVLOG_UNIT_NAME tcpip_memshd
#include "XLinkLog.h"

#if defined(__unix__)

#include "../PlatformDeviceFd.h"
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

int tcpipOrLocalShdmemPlatformServer(XLinkProtocol_t *protocol, const char *devPathRead, const char *devPathWrite, void **fd)
{
    (void)devPathRead;
    const int gateListener = shdmemPlatformListen(SHDMEM_GATE_SOCKET);
#if defined(__linux__)
    const int legacyListener = shdmemPlatformListen(SHDMEM_DEFAULT_SOCKET);
#endif
    struct pollfd listeners[] = {
        {gateListener, POLLIN, 0},
#if defined(__linux__)
        {legacyListener, POLLIN, 0},
#endif
        {static_cast<int>(tcpipPlatformListen(devPathWrite)), POLLIN, 0},
    };
    constexpr auto count = sizeof(listeners) / sizeof(*listeners);
    int available = 0;
    for (const auto& listener : listeners) available += listener.fd >= 0;

    int status = X_LINK_PLATFORM_ERROR;
    while (available > 0 && status != X_LINK_SUCCESS) {
        const int ready = poll(listeners, count, -1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) break;
        for (size_t i = 0; i < count; ++i) {
            auto& listener = listeners[i];
            if (!listener.revents) continue;
            if (listener.revents & POLLIN) {
                if (i == count - 1) {
                    status = tcpipPlatformAccept(listener.fd, fd);
                    if (status == X_LINK_SUCCESS) *protocol = X_LINK_TCP_IP;
                } else {
                    int client;
                    do {
                        client = accept(listener.fd, nullptr, nullptr);
                    } while (client < 0 && errno == EINTR);
                    if (client >= 0) {
                        *fd = createPlatformDeviceFdKey(reinterpret_cast<void*>(static_cast<uintptr_t>(client)));
                        *protocol = X_LINK_LOCAL_SHDMEM;
                        status = X_LINK_SUCCESS;
                    }
                }
            }
            if (status == X_LINK_SUCCESS) break;
            close(listener.fd);
            listener.fd = -1;
            --available;
        }
    }
    for (const auto& listener : listeners) {
        if (listener.fd >= 0) close(listener.fd);
    }
#if defined(__linux__)
    if (legacyListener >= 0) unlink(SHDMEM_DEFAULT_SOCKET);
#else
    if (gateListener >= 0) unlink(SHDMEM_GATE_SOCKET);
#endif
    return status;
}

int tcpipOrLocalShdmemPlatformConnect(XLinkProtocol_t *protocol, const char *devPathRead, const char *devPathWrite, void **fd) {
    if(shdmemPlatformConnect(SHDMEM_GATE_SOCKET, SHDMEM_GATE_SOCKET, fd) == X_LINK_SUCCESS) {
	return shdmemSetProtocol(protocol, devPathRead, devPathWrite);
    }

    if (tcpipPlatformConnect(devPathRead, devPathWrite, fd) == X_LINK_SUCCESS) {
	*protocol = X_LINK_TCP_IP;
	return X_LINK_SUCCESS;
    }

    return X_LINK_PLATFORM_ERROR;
}

#else 

int tcpipOrLocalShdmemPlatformServer(XLinkProtocol_t *protocol, const char *devPathRead, const char *devPathWrite, void **fd)
{
    *protocol = X_LINK_TCP_IP;
    return tcpipPlatformServer(devPathRead, devPathWrite, fd, nullptr);
}

int tcpipOrLocalShdmemPlatformConnect(XLinkProtocol_t *protocol, const char *devPathRead, const char *devPathWrite, void **fd)
{
    *protocol = X_LINK_TCP_IP;
    return tcpipPlatformConnect(devPathRead, devPathWrite, fd);
}

#endif
