#include "tcpip_host.h"
#include "local_memshd.h"
#include "tcpip_memshd.h"

#define MVLOG_UNIT_NAME tcpip_memshd
#include "XLinkLog.h"

#include <signal.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <cstdio>

#if defined(__unix__)

int tcpipOrLocalShdmemPlatformServer(XLinkProtocol_t *protocol, const char *devPathRead, const char *devPathWrite, void **fd)
{
    std::mutex connectionMutex;
    std::condition_variable cv;

    bool isShdmemThreadFinished = false;
    bool isTcpIpThreadFinished = false;

    int retTcpIp = -1, retShdmem = -1;
    void *fdTcpIp = nullptr, *fdShdmem = nullptr;
    long tcpIpSockFd = -1, shdmemSockFd = -1;

    auto threadShdmem = std::thread([&connectionMutex,
		                     &cv,
				     &isShdmemThreadFinished,
				     &retShdmem,
				     &fdShdmem,
				     &shdmemSockFd](){
        auto ret = shdmemPlatformServer(SHDMEM_DEFAULT_SOCKET, SHDMEM_DEFAULT_SOCKET, &fdShdmem, &shdmemSockFd);
        {
            std::unique_lock<std::mutex> l(connectionMutex);
            retShdmem = ret;
            isShdmemThreadFinished = true;
        }
        cv.notify_one();
    });

    auto threadTcpip = std::thread([&connectionMutex,
		                    &cv,
				    &isTcpIpThreadFinished,
				    &retTcpIp,
				    &devPathRead,
				    &devPathWrite,
				    &fdTcpIp,
				    &tcpIpSockFd]() {
        auto ret = tcpipPlatformServer(devPathRead, devPathWrite, &fdTcpIp, &tcpIpSockFd);
        {
            std::unique_lock<std::mutex> l(connectionMutex);
            retTcpIp = ret;
            isTcpIpThreadFinished = true;
        }
        cv.notify_one();
    });

    {
        std::unique_lock<std::mutex> lock(connectionMutex);
        cv.wait(lock, [&isShdmemThreadFinished, &isTcpIpThreadFinished]{ return isShdmemThreadFinished || isTcpIpThreadFinished; });

        // As soon as either one finishes, end the accept() of the other one: "close" cannot unblock it, a shutdown of its socket can.
        // On a busy CPU its thread may not even have created the socket yet, so repeat it until the thread is done, or the join below
        // never returns. The thread closes its socket itself.
        const auto stopServer = [&lock, &cv](const bool& isFinished, const long& sockFd) {
            do {
                if(!isFinished && sockFd >= 0) shutdown(static_cast<int>(sockFd), SHUT_RDWR);
            } while(!cv.wait_for(lock, std::chrono::milliseconds(10), [&isFinished]{ return isFinished; }));
        };
        if(!isTcpIpThreadFinished) {
            mvLog(MVLOG_DEBUG, "Connected over SHDMEM, stopping the TCP/IP server\n");
            stopServer(isTcpIpThreadFinished, tcpIpSockFd);
        }
        if(!isShdmemThreadFinished) {
            mvLog(MVLOG_DEBUG, "Connected over TCP/IP, stopping the SHDMEM server\n");
            stopServer(isShdmemThreadFinished, shdmemSockFd);
        }
    }

    // Wait for both threads to wrap up
    if(threadTcpip.joinable()) threadTcpip.join();
    if(threadShdmem.joinable()) threadShdmem.join();

    // Asign the final protocol (once both threads finalize)
    if(retTcpIp == 0) {
        *fd = fdTcpIp;
	*protocol = X_LINK_TCP_IP;
    }

    if(retShdmem == X_LINK_SUCCESS) {
        *fd = fdShdmem;
	shdmemSetProtocol(protocol, devPathRead, devPathWrite);
    }

    // if both connected, close TCP_IP
    if(retTcpIp == 0 && retShdmem == X_LINK_SUCCESS) {
        tcpipPlatformClose(fdTcpIp);
    }

    return X_LINK_SUCCESS;
}

int tcpipOrLocalShdmemPlatformConnect(XLinkProtocol_t *protocol, const char *devPathRead, const char *devPathWrite, void **fd) {
    if(shdmemPlatformConnect(SHDMEM_DEFAULT_SOCKET, SHDMEM_DEFAULT_SOCKET, fd) == X_LINK_SUCCESS) {
	return shdmemSetProtocol(protocol, devPathRead, devPathWrite);
    }

    if (tcpipPlatformConnect(devPathRead, devPathWrite, fd) == X_LINK_SUCCESS) {
	*protocol = X_LINK_TCP_IP;
	return X_LINK_SUCCESS;
    }

    return X_LINK_ERROR;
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
