/**
 * @file    local_memshd.c
 * @brief   Shared memory helper definitions
*/

#include "local_memshd.h"
#include "../PlatformDeviceFd.h"

#define MVLOG_UNIT_NAME local_memshd
#include "XLinkLog.h"

#if defined(__unix__)
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>

int shdmem_initialize() {
    mvLog(MVLOG_DEBUG, "Shared memory initialized\n");
    return X_LINK_SUCCESS;
}

static int buildSockAddrUn(const char *socketPath, struct sockaddr_un *addr, socklen_t *addrLen, int *isAbstract) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (socketPath == NULL || socketPath[0] == '\0') {
        return X_LINK_ERROR;
    }
#if defined(__linux__)
    if (socketPath[0] == '@') {
        size_t nameLen = strnlen(socketPath + 1, sizeof(addr->sun_path) - 1);
        if (nameLen == 0 || nameLen >= sizeof(addr->sun_path) - 1) {
            return X_LINK_ERROR;
        }
        addr->sun_path[0] = '\0';
        memcpy(addr->sun_path + 1, socketPath + 1, nameLen);
        *addrLen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nameLen);
        if (isAbstract != NULL) *isAbstract = 1;
        return X_LINK_SUCCESS;
    }
#endif
    size_t pathLen = strnlen(socketPath, sizeof(addr->sun_path));
    if (pathLen >= sizeof(addr->sun_path)) {
        return X_LINK_ERROR;
    }
    memcpy(addr->sun_path, socketPath, pathLen + 1);
    *addrLen = (socklen_t)sizeof(*addr);
    if (isAbstract != NULL) *isAbstract = 0;
    return X_LINK_SUCCESS;
}

int shdmemPlatformConnect(const char *devPathRead, const char *devPathWrite, void **desc) {
    (void)devPathRead;
    const char *socketPath = (devPathWrite != NULL && devPathWrite[0] != '\0') ? devPathWrite : SHDMEM_DEFAULT_SOCKET;

    mvLog(MVLOG_DEBUG, "Shared memory connect invoked with socket path %s\n", socketPath);

    struct sockaddr_un sockAddr;
    socklen_t addrLen = 0;
    if (buildSockAddrUn(socketPath, &sockAddr, &addrLen, NULL) != X_LINK_SUCCESS) {
        mvLog(MVLOG_FATAL, "Invalid socket path: %s", socketPath ? socketPath : "(null)");
        return X_LINK_PLATFORM_ERROR;
    }

    int socketFd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (socketFd < 0) {
        mvLog(MVLOG_FATAL, "Socket creation failed");
        return X_LINK_PLATFORM_ERROR;
    }

    if (connect(socketFd, (struct sockaddr *)&sockAddr, addrLen) < 0) {
        mvLog(MVLOG_DEBUG, "Socket connection failed: %s", strerror(errno));
        close(socketFd);
        return X_LINK_PLATFORM_ERROR;
    }

    // Store the socket and create a "unique" key instead
    // (as file descriptors are reused and can cause a clash with lookups between scheduler and link)
    *desc = createPlatformDeviceFdKey((void*) (uintptr_t) socketFd);

    return X_LINK_SUCCESS;
}

int shdmemPlatformListen(const char *socketPath) {
    struct sockaddr_un addr;
    socklen_t length = 0;
    int isAbstract = 0;
    if (buildSockAddrUn(socketPath, &addr, &length, &isAbstract) != X_LINK_SUCCESS) return -1;
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (!isAbstract) unlink(socketPath);
    if (bind(fd, (struct sockaddr *)&addr, length) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 1) < 0) {
        close(fd);
        if (!isAbstract) unlink(socketPath);
        return -1;
    }
    return fd;
}

int shdmemPlatformServer(const char *devPathRead, const char *devPathWrite, void **desc, long *sockFd) {
    (void)devPathRead;
    const char *path = (devPathWrite != nullptr && devPathWrite[0] != '\0') ? devPathWrite : SHDMEM_DEFAULT_SOCKET;
    const int listener = shdmemPlatformListen(path);
    if (listener < 0) return X_LINK_PLATFORM_ERROR;
    if (sockFd != nullptr) *sockFd = listener;
    const int client = accept(listener, nullptr, nullptr);
    if (sockFd != nullptr) *sockFd = -1;
    close(listener);
    if (path[0] != '@') unlink(path);
    if (client < 0) return X_LINK_PLATFORM_ERROR;
    *desc = createPlatformDeviceFdKey(reinterpret_cast<void*>(static_cast<uintptr_t>(client)));
    return X_LINK_SUCCESS;
}

int shdmemPlatformClose(void **desc) {
    long socketFd = 0;
    if(getPlatformDeviceFdFromKey(desc, (void**)&socketFd)) {
    	mvLog(MVLOG_DEBUG, "Failed\n");
	return X_LINK_ERROR;
    }

    close(socketFd);

    return X_LINK_SUCCESS;
}

int shdmemPlatformRead(void *desc, void *data, int size, long *fd) {
    long socketFd = 0;
    if (fd != nullptr) *fd = -1;
    if (getPlatformDeviceFdFromKey(desc, (void**)&socketFd)) return -1;

    int received = 0;
    int receivedFd = -1;
    while (received < size) {
        struct iovec iov = {static_cast<uint8_t*>(data) + received, static_cast<size_t>(size - received)};
        alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
        struct msghdr msg = {};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
#if defined(MSG_CMSG_CLOEXEC)
        const auto count = recvmsg(socketFd, &msg, MSG_WAITALL | MSG_CMSG_CLOEXEC);
#else
        const auto count = recvmsg(socketFd, &msg, MSG_WAITALL);
#endif
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            if (receivedFd >= 0) close(receivedFd);
            return -1;
        }
        received += static_cast<int>(count);
        for (auto *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS || cmsg->cmsg_len < CMSG_LEN(sizeof(int))) continue;
            const size_t countFds = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (size_t i = 0; i < countFds; ++i) {
                int nextFd;
                memcpy(&nextFd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(nextFd));
                if (fd != nullptr && receivedFd < 0) {
                    receivedFd = nextFd;
                } else {
                    close(nextFd);
                }
            }
        }
    }
    if (fd != nullptr) *fd = receivedFd;
    return 0;
}

int shdmemPlatformWrite(void *desc, void *data, int size) {
    long socketFd = 0;
    if(getPlatformDeviceFdFromKey(desc, (void**)&socketFd)) {
        mvLog(MVLOG_ERROR, "Failed to get the socket FD\n");
        return -1;
    }

    int sentTotal = 0;
    uint8_t *ptr = (uint8_t *)data;
    while (sentTotal < size) {
        struct msghdr msg = {};
        struct iovec iov;
        iov.iov_base = ptr + sentTotal;
        iov.iov_len = (size_t)(size - sentTotal);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        ssize_t bytes = sendmsg(socketFd, &msg, MSG_NOSIGNAL);
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes <= 0) {
            mvLog(MVLOG_ERROR, "Failed to send message: %s\n", strerror(errno));
            return -1;
        }
        sentTotal += (int)bytes;
    }

    return 0;
}

int shdmemPlatformWriteFd(void *desc, const long fd, void *data2, int size2) {
    long socketFd = 0;
    if(getPlatformDeviceFdFromKey(desc, (void**)&socketFd)) {
    	mvLog(MVLOG_ERROR, "Failed to get the socket FD\n");
	return -1;
    }

    struct msghdr msg = {};
    struct iovec iov;
    long buf[1] = {0}; // Buffer for single byte of data to send
    if (data2 != NULL && size2 > 0) {
	iov.iov_base = data2;
        iov.iov_len = size2;
    } else if (fd >= 0) {
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);
    } else {
	return 0;
    }

    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    alignas(struct cmsghdr) char ancillaryElementBuffer[CMSG_SPACE(sizeof(int))] = {};
    if (fd >= 0) {
        int sendFd = (int)fd;
        msg.msg_control = ancillaryElementBuffer;
        msg.msg_controllen = sizeof(ancillaryElementBuffer);

        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));

        memcpy(CMSG_DATA(cmsg), &sendFd, sizeof(sendFd));
    }

    ssize_t bytes = sendmsg(socketFd, &msg, MSG_NOSIGNAL);
    if (bytes <= 0) {
        mvLog(MVLOG_ERROR, "Failed to send message: %s", strerror(errno));
        return -1;
    }
    int sentTotal = (int)bytes;
    int totalLen = (int)iov.iov_len;
    uint8_t *ptr = (uint8_t *)iov.iov_base;
    while (sentTotal < totalLen) {
        struct msghdr contMsg = {};
        struct iovec contIov;
        contIov.iov_base = ptr + sentTotal;
        contIov.iov_len = (size_t)(totalLen - sentTotal);
        contMsg.msg_iov = &contIov;
        contMsg.msg_iovlen = 1;
        bytes = sendmsg(socketFd, &contMsg, MSG_NOSIGNAL);
        if (bytes <= 0) {
            mvLog(MVLOG_ERROR, "Failed to send remainder: %s", strerror(errno));
            return -1;
        }
        sentTotal += (int)bytes;
    }

    return 0;
}

int shdmemSetProtocol(XLinkProtocol_t *protocol, const char* devPathRead, const char* devPathWrite) {
    devPathWrite = devPathRead = SHDMEM_DEFAULT_SOCKET;
    *protocol = X_LINK_LOCAL_SHDMEM;
    return X_LINK_SUCCESS;
}


xLinkPlatformErrorCode_t shdmemGetDevices(const deviceDesc_t in_deviceRequirements, deviceDesc_t* out_foundDevices, int sizeFoundDevices, unsigned int *out_amountOfFoundDevices) {
    if (sizeFoundDevices <= 0 || access(SHDMEM_DEFAULT_SOCKET, F_OK) != 0) {
        return X_LINK_PLATFORM_ERROR;
    }

    // Status
    out_foundDevices[0].status = X_LINK_SUCCESS;
    // IP
    memset(out_foundDevices[0].name, 0, sizeof(out_foundDevices[0].name));
    strncpy(out_foundDevices[0].name, SHDMEM_DEFAULT_SOCKET, sizeof(out_foundDevices[0].name));
    // MXID
    memset(out_foundDevices[0].mxid, 0, sizeof(out_foundDevices[0].mxid));
    strncpy(out_foundDevices[0].mxid, in_deviceRequirements.mxid, sizeof(out_foundDevices[0].mxid));
    // Platform
    out_foundDevices[0].platform = X_LINK_MYRIAD_X;
    // Protocol
    out_foundDevices[0].protocol = X_LINK_LOCAL_SHDMEM;
    // State
    out_foundDevices[0].state = X_LINK_BOOTED;

    *out_amountOfFoundDevices = 1;

    return X_LINK_PLATFORM_SUCCESS;
}

#endif /* !defined(__unix__) */
