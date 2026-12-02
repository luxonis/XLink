/**
 * @file    tcpip_host.c
 * @brief   TCP/IP helper definitions
*/

#include "tcpip_host.h"
#include "../PlatformDeviceFd.h"
#include <climits>
#include <cstring>
#include <string>
#include <ctime>
#include <cstdio>
#include <functional>
#include <thread>
#include <mutex>
#include <cassert>
#include <chrono>
#include <atomic>
#include <cstddef>


#define MVLOG_UNIT_NAME tcpip_host
#include "XLinkLog.h"

// Windows specifics
#if (defined(_WIN32) || defined(_WIN64))
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601  /* Windows 7. */
#endif
#include <winsock2.h>
#include <Ws2tcpip.h>
#include <Iphlpapi.h>
#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#define tcpip_errno WSAGetLastError()
#define ERRNO_EAGAIN WSAETIMEDOUT

#else

// *Unix specifics
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <poll.h>
using TCPIP_SOCKET = int;
#define ERRNO_EAGAIN EAGAIN
#define tcpip_errno errno

#endif

/* Host-to-device command list */
typedef enum
{
    TCPIP_HOST_CMD_NO_COMMAND = 0,
    TCPIP_HOST_CMD_DEVICE_DISCOVER = 1,
    TCPIP_HOST_CMD_DEVICE_INFO = 2,
    TCPIP_HOST_CMD_RESET = 3,
    TCPIP_HOST_CMD_DEVICE_DISCOVERY_EX = 4,
} tcpipHostCommand_t;

/* Device state */
typedef enum
{
    TCPIP_HOST_STATE_INVALID = 0,
    TCPIP_HOST_STATE_BOOTED = 1,
    TCPIP_HOST_STATE_UNBOOTED = 2,
    TCPIP_HOST_STATE_BOOTLOADER = 3,
    TCPIP_HOST_STATE_FLASH_BOOTED = 4,
    TCPIP_HOST_STATE_BOOTED_NON_EXCLUSIVE = TCPIP_HOST_STATE_FLASH_BOOTED,
    TCPIP_HOST_STATE_GATE = 5,
    TCPIP_HOST_STATE_GATE_BOOTED = 6,
    TCPIP_HOST_STATE_GATE_SETUP = 7,
} tcpipHostDeviceState_t;

/* Device protocol */
typedef enum
{
    TCPIP_HOST_PROTOCOL_USB_VSC = 0,
    TCPIP_HOST_PROTOCOL_USB_CDC = 1,
    TCPIP_HOST_PROTOCOL_PCIE = 2,
    TCPIP_HOST_PROTOCOL_IPC = 3,
    TCPIP_HOST_PROTOCOL_TCP_IP = 4,
} tcpipHostDeviceProtocol_t;

/* Device platform */
typedef enum
{
  TCPIP_HOST_PLATFORM_INVALID = 0,
  TCPIP_HOST_PLATFORM_MYRIAD_X = 2,
  TCPIP_HOST_PLATFORM_RVC3 = 3,
  TCPIP_HOST_PLATFORM_RVC4 = 4,
} tcpipHostDevicePlatform_t;
/* Device response payload */
typedef struct
{
    tcpipHostCommand_t command;
    char mxid[32];
    uint32_t state;
} tcpipHostDeviceDiscoveryResp_t;

typedef struct
{
    tcpipHostCommand_t command;
    char mxid[32];
    int32_t linkSpeed;
    int32_t linkFullDuplex;
    int32_t gpioBootMode;
} tcpipHostDeviceInformationResp_t;

typedef struct
{
    tcpipHostCommand_t command;
    char id[32];
    uint32_t state;
    uint32_t protocol;
    uint32_t platform;
    uint16_t portHttp;
    uint16_t portHttps;
} tcpipHostDeviceDiscoveryExResp_t;

typedef struct
{
    tcpipHostCommand_t command;
} tcpipHostDeviceDiscoveryReq_t;


/* **************************************************************************/
/*      Private Macro Definitions                                            */
/* **************************************************************************/

// Debug, uncomment first line for some printing
// #define HAS_DEBUG
#undef HAS_DEBUG

static constexpr const auto DEFAULT_DEVICE_DISCOVERY_PORT = 11491;
static constexpr const auto DEFAULT_DEVICE_DISCOVERY_POOL_TIMEOUT = std::chrono::milliseconds{500};

constexpr int MSEC_TO_USEC(int x) { return x * 1000; }
static constexpr auto DEVICE_DISCOVERY_SOCKET_TIMEOUT = std::chrono::milliseconds{20};

#ifdef HAS_DEBUG
#define DEBUG(...) do { printf(__VA_ARGS__); } while(0)
#else
#define DEBUG(fmt, ...) do {} while(0)
#endif


static tcpipHostDeviceState_t tcpip_convert_device_state(XLinkDeviceState_t state) {
    switch (state) {
        case XLinkDeviceState_t::X_LINK_BOOTED: return TCPIP_HOST_STATE_BOOTED;
        case XLinkDeviceState_t::X_LINK_UNBOOTED: return TCPIP_HOST_STATE_UNBOOTED;
        case XLinkDeviceState_t::X_LINK_BOOTLOADER: return TCPIP_HOST_STATE_BOOTLOADER;
        case XLinkDeviceState_t::X_LINK_BOOTED_NON_EXCLUSIVE: return TCPIP_HOST_STATE_BOOTED_NON_EXCLUSIVE;
        case XLinkDeviceState_t::X_LINK_GATE: return TCPIP_HOST_STATE_GATE;
        case XLinkDeviceState_t::X_LINK_GATE_BOOTED: return TCPIP_HOST_STATE_GATE_BOOTED;
        case XLinkDeviceState_t::X_LINK_ANY_STATE: return TCPIP_HOST_STATE_INVALID;
    }
    return TCPIP_HOST_STATE_INVALID;
}

static XLinkDeviceState_t tcpip_convert_device_state(uint32_t state)
{
    if(state == TCPIP_HOST_STATE_BOOTED)
    {
        return X_LINK_BOOTED;
    }
    else if(state == TCPIP_HOST_STATE_UNBOOTED)
    {
        return X_LINK_UNBOOTED;
    }
    else if(state == TCPIP_HOST_STATE_BOOTLOADER)
    {
        return X_LINK_BOOTLOADER;
    }
    else if(state == TCPIP_HOST_STATE_BOOTED_NON_EXCLUSIVE)
    {
        return X_LINK_BOOTED_NON_EXCLUSIVE;
    }
    else if(state == TCPIP_HOST_STATE_GATE)
    {
        return X_LINK_GATE;
    }
    else if(state == TCPIP_HOST_STATE_GATE_BOOTED)
    {
        return X_LINK_GATE_BOOTED;
    }
    else if(state == TCPIP_HOST_STATE_GATE_SETUP)
    {
        return X_LINK_GATE_SETUP;
    }
    else
    {
        return X_LINK_ANY_STATE;
    }
}

static XLinkProtocol_t tcpip_convert_device_protocol(uint32_t protocol)
{
    switch (protocol)
    {
    case TCPIP_HOST_PROTOCOL_USB_VSC: return X_LINK_USB_VSC;
    case TCPIP_HOST_PROTOCOL_USB_CDC: return X_LINK_USB_CDC;
    case TCPIP_HOST_PROTOCOL_PCIE: return X_LINK_PCIE;
    case TCPIP_HOST_PROTOCOL_IPC: return X_LINK_IPC;
    case TCPIP_HOST_PROTOCOL_TCP_IP: return X_LINK_TCP_IP;
    default:
        return X_LINK_ANY_PROTOCOL;
        break;
    }
}

static XLinkPlatform_t tcpip_convert_device_platform(uint32_t platform)
{
    switch (platform)
    {
    case TCPIP_HOST_PLATFORM_MYRIAD_X: return X_LINK_MYRIAD_X;
    case TCPIP_HOST_PLATFORM_RVC3: return X_LINK_RVC3;
    case TCPIP_HOST_PLATFORM_RVC4: return X_LINK_RVC4;
    default:
        return X_LINK_ANY_PLATFORM;
        break;
    }
}

static tcpipHostDevicePlatform_t tcpip_convert_device_platform(XLinkPlatform_t platform) {
    switch (platform) {
        case X_LINK_MYRIAD_X: return TCPIP_HOST_PLATFORM_MYRIAD_X;
        case X_LINK_RVC3: return TCPIP_HOST_PLATFORM_RVC3;
        case X_LINK_RVC4: return TCPIP_HOST_PLATFORM_RVC4;
        case X_LINK_ANY_PLATFORM: return TCPIP_HOST_PLATFORM_INVALID;
        case X_LINK_MYRIAD_2: return TCPIP_HOST_PLATFORM_INVALID;
    }
    return TCPIP_HOST_PLATFORM_INVALID;
}

// SOCKET is unsigned on Windows, so a "< 0" check never catches INVALID_SOCKET there
static bool tcpip_is_valid_socket(TCPIP_SOCKET sock) {
#if (defined(_WIN32) || defined(_WIN64) )
    return sock != INVALID_SOCKET;
#else
    return sock >= 0;
#endif
}

static int tcpip_setsockopt(TCPIP_SOCKET __fd, int __level, int __optname, const void *__optval, socklen_t __optlen) {
#if (defined(_WIN32) || defined(_WIN64) )
    return setsockopt(__fd, __level, __optname, (const char*) __optval, __optlen);
#else
    return setsockopt(__fd, __level, __optname, __optval, __optlen);
#endif
}

// macOS bind_to_if helper
static int tcpip_bind_to_if(TCPIP_SOCKET sock, const char* ifname) {
#if defined(__APPLE__)
    // macOS: bind to interface by index
    unsigned int ifindex = if_nametoindex(ifname);
    if (ifindex == 0) return -1;
    if (setsockopt(sock, IPPROTO_IP, IP_BOUND_IF, &ifindex, sizeof(ifindex)) < 0) {
        return -1;
    }
    return 0;
#else
    return -1;
#endif
}

// macOS unbind_to_if helper
static void tcpip_unbind_if(TCPIP_SOCKET sock) {
#if defined(__APPLE__)
    // Clear binding: index 0 means "any"
    unsigned int ifindex = 0;
    setsockopt(sock, IPPROTO_IP, IP_BOUND_IF, &ifindex, sizeof(ifindex));
#endif
}

static tcpipHostError_t tcpip_create_socket(TCPIP_SOCKET* out_sock, bool broadcast, int timeout_ms)
{
    TCPIP_SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
 #if (defined(_WIN32) || defined(_WIN64) )
    if(sock == INVALID_SOCKET)
    {
        return TCPIP_HOST_ERROR;
    }
 #else
    if(sock < 0)
    {
        return TCPIP_HOST_ERROR;
    }
#endif

    // add socket option for broadcast
    int rc = 1;
    if(broadcast)
    {
        if(setsockopt(sock, SOL_SOCKET, SO_BROADCAST, (char *) &rc, sizeof(rc)) < 0)
        {
            return TCPIP_HOST_ERROR;
        }
    }

#if (defined(_WIN32) || defined(_WIN64) )
#else
    int reuse_addr = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(int)) < 0)
    {
        return TCPIP_HOST_ERROR;
    }
#endif

    // Specify timeout
    if(timeout_ms != 0) {
#if (defined(_WIN32) || defined(_WIN64) )
        int read_timeout = timeout_ms;
#else
        struct timeval read_timeout;
        read_timeout.tv_sec = 0;
        read_timeout.tv_usec = MSEC_TO_USEC(timeout_ms);
#endif
        if(setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char *) &read_timeout, sizeof(read_timeout)) < 0)
        {
            return TCPIP_HOST_ERROR;
        }
    }

    *out_sock = sock;
    return TCPIP_HOST_SUCCESS;
}

static tcpipHostError_t tcpip_create_socket_broadcast(TCPIP_SOCKET* out_sock, std::chrono::milliseconds timeout = std::chrono::milliseconds(0))
{
    return tcpip_create_socket(out_sock, true, static_cast<int>(timeout.count()));
}



static tcpipHostError_t tcpip_send_broadcast(TCPIP_SOCKET sock){

#if (defined(_WIN32) || defined(_WIN64) )

    DWORD rv, size = 0;
    PMIB_IPADDRTABLE ipaddrtable;

    rv = GetIpAddrTable(NULL, &size, 0);
    if (rv != ERROR_INSUFFICIENT_BUFFER) {
        return TCPIP_HOST_ERROR;
    }
    ipaddrtable = (PMIB_IPADDRTABLE) malloc(size);
    if (!ipaddrtable)
        return TCPIP_HOST_ERROR;

    rv = GetIpAddrTable(ipaddrtable, &size, 0);
    if (rv != NO_ERROR) {
        free(ipaddrtable);
        return TCPIP_HOST_ERROR;
    }

    tcpipHostCommand_t send_buffer = TCPIP_HOST_CMD_DEVICE_DISCOVER;
    struct sockaddr_in broadcast = { 0 };
    broadcast.sin_addr.s_addr = INADDR_BROADCAST;
    broadcast.sin_family = AF_INET;
    broadcast.sin_port = htons(DEFAULT_DEVICE_DISCOVERY_PORT);
    for (DWORD i = 0; i < ipaddrtable->dwNumEntries; ++i) {

        // Get broadcast IP
        MIB_IPADDRROW addr = ipaddrtable->table[i];
        broadcast.sin_addr.s_addr = (addr.dwAddr & addr.dwMask)
            | (addr.dwMask ^ (DWORD)0xffffffff);
        sendto(sock, reinterpret_cast<const char*>(&send_buffer), sizeof(send_buffer), 0, (struct sockaddr*) & broadcast, sizeof(broadcast));

#ifdef HAS_DEBUG
        char ip_broadcast_str[INET_ADDRSTRLEN] = { 0 };
        inet_ntop(AF_INET, &((struct sockaddr_in*) & broadcast)->sin_addr, ip_broadcast_str, sizeof(ip_broadcast_str));
        DEBUG("Interface up and running. Broadcast IP: %s\n", ip_broadcast_str);
#endif

    }

    free(ipaddrtable);

    {
        // Additionally send to broadcast IP as well
        struct sockaddr_in broadcast_addr = { 0 };
        broadcast_addr.sin_addr.s_addr = INADDR_BROADCAST;
        broadcast_addr.sin_family = AF_INET;
        broadcast_addr.sin_port = htons(DEFAULT_DEVICE_DISCOVERY_PORT);

        tcpipHostCommand_t send_buffer = TCPIP_HOST_CMD_DEVICE_DISCOVER;
        sendto(sock, reinterpret_cast<const char*>(&send_buffer), sizeof(send_buffer), 0, (struct sockaddr *) &broadcast_addr, sizeof(broadcast_addr));
    }

    return TCPIP_HOST_SUCCESS;

#else

    struct ifaddrs *ifaddr = NULL;
    if(getifaddrs(&ifaddr) < 0)
    {
        return TCPIP_HOST_ERROR;
    }

    // iterate linked list of interface information
    int socket_count = 0;
    for(struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next)
    {
        // check for ipv4 family, and assign only AFTER ifa_addr != NULL
        sa_family_t family;
        if(ifa->ifa_addr != NULL && ((family = ifa->ifa_addr->sa_family) == AF_INET))
        {
            // Check if interface is up and running
            struct ifreq if_req;
            strncpy(if_req.ifr_name, ifa->ifa_name, sizeof(if_req.ifr_name));
            ioctl(sock, SIOCGIFFLAGS, &if_req);

            DEBUG("interface name %s, (flags: %hu). ", ifa->ifa_name, if_req.ifr_flags);

            if((if_req.ifr_flags & IFF_UP) && (if_req.ifr_flags & IFF_RUNNING)){
                // Interface is up and running
                // Calculate broadcast address (IPv4, OR negated mask)
                struct sockaddr_in ip_broadcast = *((struct sockaddr_in*) ifa->ifa_addr);
                struct sockaddr_in ip_netmask = *((struct sockaddr_in*) ifa->ifa_netmask);
                ip_broadcast.sin_addr.s_addr |= ~ip_netmask.sin_addr.s_addr;

                #ifdef HAS_DEBUG
                    char ip_broadcast_str[INET_ADDRSTRLEN] = {0};
                    inet_ntop(family, &((struct sockaddr_in *)&ip_broadcast)->sin_addr, ip_broadcast_str, sizeof(ip_broadcast_str));
                    DEBUG("Up and running. Broadcast IP: %s", ip_broadcast_str);
                #endif

                // send broadcast message
                struct sockaddr_in broadcast_addr;
                memset(&broadcast_addr, 0, sizeof(broadcast_addr));
                broadcast_addr.sin_family = family;
                broadcast_addr.sin_addr.s_addr = ip_broadcast.sin_addr.s_addr;
                broadcast_addr.sin_port = htons(DEFAULT_DEVICE_DISCOVERY_PORT);
                // macOS - bind this socket to the specific interface
                bool bound = (tcpip_bind_to_if(sock, ifa->ifa_name) == 0);

                tcpipHostCommand_t send_buffer = TCPIP_HOST_CMD_DEVICE_DISCOVER;
                if(sendto(sock, reinterpret_cast<const char*>(&send_buffer), sizeof(send_buffer), 0, (struct sockaddr *) &broadcast_addr, sizeof(broadcast_addr)) < 0)
                {
                    // Ignore if not successful. The devices on that interface won't be found
                }
                if (bound) {
                    tcpip_unbind_if(sock); // remove binding so we can send on the next interface
                }
            } else {
                DEBUG("Not up and running.");
            }

            DEBUG("\n");

        }
    }
    // Release interface addresses
    freeifaddrs(ifaddr);

    {
        // Additionally send to broadcast IP as well
        struct sockaddr_in broadcast_addr = { 0 };
        broadcast_addr.sin_addr.s_addr = INADDR_BROADCAST;
        broadcast_addr.sin_family = AF_INET;
        broadcast_addr.sin_port = htons(DEFAULT_DEVICE_DISCOVERY_PORT);

        tcpipHostCommand_t send_buffer = TCPIP_HOST_CMD_DEVICE_DISCOVER;
        sendto(sock, reinterpret_cast<const char*>(&send_buffer), sizeof(send_buffer), 0, (struct sockaddr *) &broadcast_addr, sizeof(broadcast_addr));
    }

    return TCPIP_HOST_SUCCESS;
#endif
}


/* **************************************************************************/
/*      Public Function Definitions                                         */
/* **************************************************************************/

tcpipHostError_t tcpip_initialize() {
#if (defined(_WIN32) || defined(_WIN64))
    WSADATA wsa_data;
    int ret = WSAStartup(MAKEWORD(2,2), &wsa_data);
    if(ret != 0) {
        mvLog(MVLOG_FATAL, "Couldn't initialize Winsock DLL using WSAStartup function. (Return value: %d)", ret);
        return TCPIP_HOST_ERROR;
    }
#endif

    return TCPIP_HOST_SUCCESS;
}

tcpipHostError_t tcpip_close_socket(TCPIP_SOCKET sock)
{
#if (defined(_WIN32) || defined(_WIN64) )
    if(sock != INVALID_SOCKET)
    {
        closesocket(sock);
        return TCPIP_HOST_SUCCESS;
    }
#else
    if(sock != -1)
    {
        close(sock);
        return TCPIP_HOST_SUCCESS;
    }
#endif
    return TCPIP_HOST_ERROR;
}

struct SearchContex
{
    deviceDesc_t device_requirements;
    TCPIP_SOCKET sock;
};

xLinkPlatformErrorCode_t tcpip_create_search_context(void** pctx, const deviceDesc_t in_deviceRequirements)
{
    if(!pctx) return X_LINK_PLATFORM_INVALID_PARAMETERS;
    *pctx = new SearchContex;
    SearchContex* search_ctx = (SearchContex*) *pctx;
    search_ctx->device_requirements = in_deviceRequirements;

    // Create socket first (also capable of doing broadcasts)
    if(tcpip_create_socket_broadcast(&search_ctx->sock) != TCPIP_HOST_SUCCESS){
        delete search_ctx;
        return X_LINK_PLATFORM_ERROR;
    }

    return X_LINK_PLATFORM_SUCCESS;
}

xLinkPlatformErrorCode_t tcpip_perform_search(void* ctx, deviceDesc_t* devices, size_t devices_size, unsigned int* device_count)
{
    if(ctx == nullptr) return X_LINK_PLATFORM_INVALID_PARAMETERS;
    SearchContex* search = (SearchContex*) ctx;

    // Name signifies ip in TCP_IP protocol case
    const char* target_ip = search->device_requirements.name;
    XLinkDeviceState_t target_state = search->device_requirements.state;
    const char* target_mxid = search->device_requirements.mxid;

    bool check_target_ip = false;
    bool has_target_ip = false;
    if(target_ip != NULL && strlen(target_ip) > 0){
        has_target_ip = true;
        if(!search->device_requirements.nameHintOnly){
            check_target_ip = true;
        }
    }

    bool check_target_mxid = false;
    if(target_mxid != NULL && strlen(target_mxid) > 0){
        check_target_mxid = true;
    }

    // If IP is specified, do UNICAST
    if(has_target_ip) {
        // TODO(themarpe) - Add IPv6 capabilities
        // send unicast device discovery
        struct sockaddr_in device_address;
        memset(&device_address, 0, sizeof(device_address));
        device_address.sin_family = AF_INET;
        device_address.sin_port = htons(DEFAULT_DEVICE_DISCOVERY_PORT);

        // Convert address to binary
        #if (defined(_WIN32) || defined(__USE_W32_SOCKETS)) && (_WIN32_WINNT <= 0x0501)
            device_address.sin_addr.s_addr = inet_addr(target_ip);  // for XP
        #else
            inet_pton(AF_INET, target_ip, &device_address.sin_addr.s_addr);
        #endif

        tcpipHostCommand_t send_buffer = TCPIP_HOST_CMD_DEVICE_DISCOVER;

        if(sendto(search->sock, reinterpret_cast<const char*>(&send_buffer), sizeof(send_buffer), 0, (struct sockaddr *) &device_address, sizeof(device_address)) < 0)
        {
            tcpip_close_socket(search->sock);
            search->sock = 0;
            return X_LINK_PLATFORM_ERROR;
        }
    }

    // If IP isn't enforced, do a broadcast
    if(!check_target_ip) {
        if (tcpip_send_broadcast(search->sock) != TCPIP_HOST_SUCCESS) {
            tcpip_close_socket(search->sock);
            search->sock = 0;
            return X_LINK_PLATFORM_ERROR;
        }
    }

    // loop to receive message response from devices
    int num_devices_match = 0;
    // Loop through all sockets and received messages that arrived
    auto t1 = std::chrono::steady_clock::now();
    do {
        if(num_devices_match >= (long) devices_size){
            // Enough devices matched, exit the loop
            break;
        }

        char ip_addr[INET_ADDRSTRLEN] = {0};
        tcpipHostDeviceDiscoveryResp_t recv_buffer = {};
        struct sockaddr_in dev_addr;
        #if (defined(_WIN32) || defined(_WIN64) )
            int len = sizeof(dev_addr);
        #else
            socklen_t len = sizeof(dev_addr);
        #endif

        int ret = recvfrom(search->sock, (char *) &recv_buffer, sizeof(recv_buffer), 0, (struct sockaddr*) & dev_addr, &len);
        if(ret > 0)
        {
            DEBUG("Received UDP response, length: %d\n", ret);
            XLinkDeviceState_t foundState = tcpip_convert_device_state(recv_buffer.state);
            if(recv_buffer.command == TCPIP_HOST_CMD_DEVICE_DISCOVER && (target_state == X_LINK_ANY_STATE || target_state == foundState))
            {
                // Correct device found, increase matched num and save details

                // convert IP address in binary into string
                inet_ntop(AF_INET, &dev_addr.sin_addr, ip_addr, sizeof(ip_addr));
                // if(state == X_LINK_BOOTED){
                //     strncat(ip_addr, ":11492", 16);
                // }

                // Check IP if needed
                if(check_target_ip && strcmp(target_ip, ip_addr) != 0){
                    // IP doesn't match, skip this device
                    continue;
                }
                // Check MXID if needed
                if(check_target_mxid && strcmp(target_mxid, recv_buffer.mxid)){
                    // MXID doesn't match, skip this device
                    continue;
                }

                // copy device information
                // Status
                devices[num_devices_match].status = X_LINK_SUCCESS;
                // IP
                memset(devices[num_devices_match].name, 0, sizeof(devices[num_devices_match].name));
                strncpy(devices[num_devices_match].name, ip_addr, sizeof(devices[num_devices_match].name));
                // MXID
                memset(devices[num_devices_match].mxid, 0, sizeof(devices[num_devices_match].mxid));
                strncpy(devices[num_devices_match].mxid, recv_buffer.mxid, sizeof(devices[num_devices_match].mxid));
                // Platform
                devices[num_devices_match].platform = X_LINK_MYRIAD_X;
                // Protocol
                devices[num_devices_match].protocol = X_LINK_TCP_IP;
                // State
                devices[num_devices_match].state = foundState;

                num_devices_match++;
            }
        }
    } while(std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(XLINK_DEVICE_DEFAULT_SEARCH_TIMEOUT_MS));

    // if at least one device matched, return OK otherwise return not found
    if(num_devices_match <= 0)
    {
        return X_LINK_PLATFORM_DEVICE_NOT_FOUND;
    }
    // return total device found
    *device_count = num_devices_match;

    // Return success if search was successful (if atleast on device was found)
    return X_LINK_PLATFORM_SUCCESS;
}


xLinkPlatformErrorCode_t tcpip_close_search_context(void* ctx)
{
    if(ctx == nullptr) return X_LINK_PLATFORM_INVALID_PARAMETERS;
    SearchContex* search = (SearchContex*) ctx;
    tcpip_close_socket(search->sock);
    delete search;
    return X_LINK_PLATFORM_SUCCESS;
}


// TODO(themarpe) - duplicate until further tested
xLinkPlatformErrorCode_t tcpip_get_devices(const deviceDesc_t in_deviceRequirements, deviceDesc_t* devices, size_t devices_size, unsigned int* device_count, int timeout_ms)
{
    // Name signifies ip in TCP_IP protocol case
    const char* target_ip = in_deviceRequirements.name;
    XLinkDeviceState_t target_state = in_deviceRequirements.state;
    XLinkPlatform_t target_platform = in_deviceRequirements.platform;
    const char* target_mxid = in_deviceRequirements.mxid;

    // Socket
    TCPIP_SOCKET sock;

    bool check_target_ip = false;
    bool has_target_ip = false;
    if(target_ip != NULL && strlen(target_ip) > 0){
        has_target_ip = true;
        if(!in_deviceRequirements.nameHintOnly){
            check_target_ip = true;
        }
    }

    bool check_target_mxid = false;
    if(target_mxid != NULL && strlen(target_mxid) > 0){
        check_target_mxid = true;
    }
    DEBUG("check target mxid = %d\n", check_target_mxid);

    // Create socket first (also capable of doing broadcasts)
    if(tcpip_create_socket_broadcast(&sock, DEVICE_DISCOVERY_SOCKET_TIMEOUT) != TCPIP_HOST_SUCCESS){
        return X_LINK_PLATFORM_ERROR;
    }

    // If IP is specified, do UNICAST
    if(has_target_ip) {
        // TODO(themarpe) - Add IPv6 capabilities
        // send unicast device discovery
        struct sockaddr_in device_address;
        memset(&device_address, 0, sizeof(device_address));
        device_address.sin_family = AF_INET;
        device_address.sin_port = htons(DEFAULT_DEVICE_DISCOVERY_PORT);

        // Convert address to binary
        #if (defined(_WIN32) || defined(__USE_W32_SOCKETS)) && (_WIN32_WINNT <= 0x0501)
            device_address.sin_addr.s_addr = inet_addr(target_ip);  // for XP
        #else
            inet_pton(AF_INET, target_ip, &device_address.sin_addr.s_addr);
        #endif

        tcpipHostCommand_t send_buffer = TCPIP_HOST_CMD_DEVICE_DISCOVER;

        if(sendto(sock, reinterpret_cast<const char*>(&send_buffer), sizeof(send_buffer), 0, (struct sockaddr *) &device_address, sizeof(device_address)) < 0)
        {
            tcpip_close_socket(sock);
            return X_LINK_PLATFORM_ERROR;
        }
    }

    // If IP isn't enforced, do a broadcast
    if(!check_target_ip) {
        if (tcpip_send_broadcast(sock) != TCPIP_HOST_SUCCESS) {
            tcpip_close_socket(sock);
            return X_LINK_PLATFORM_ERROR;
        }
    }

    // loop to receive message response from devices
    int num_devices_match = 0;
    // Loop through all sockets and received messages that arrived
    auto t1 = std::chrono::steady_clock::now();
    do {
        if(num_devices_match >= (long) devices_size){
            // Enough devices matched, exit the loop
            break;
        }

        char ip_addr[INET_ADDRSTRLEN] = {0};
        // tcpipHostDeviceDiscoveryResp_t recv_buffer = {};
        uint8_t recv_buffer[1500] = {};
        struct sockaddr_in dev_addr;
        #if (defined(_WIN32) || defined(_WIN64) )
            int len = sizeof(dev_addr);
        #else
            socklen_t len = sizeof(dev_addr);
        #endif

        int ret = recvfrom(sock, (char *) &recv_buffer, sizeof(recv_buffer), 0, (struct sockaddr*) & dev_addr, &len);
        if(ret > 0)
        {
            DEBUG("Received UDP response, length: %d\n", ret);
            tcpipHostCommand_t command = *reinterpret_cast<tcpipHostCommand_t*>(recv_buffer);
            XLinkDeviceState_t foundState = X_LINK_ANY_STATE;
            XLinkError_t status = X_LINK_SUCCESS;
            XLinkPlatform_t platform = X_LINK_MYRIAD_X;
            XLinkProtocol_t protocol = X_LINK_TCP_IP;
            char bufferId[64] = {};
            uint16_t port = TCPIP_LINK_SOCKET_PORT;
            DEBUG("Command %d\n", command);
            if(command == TCPIP_HOST_CMD_DEVICE_DISCOVER) {
                tcpipHostDeviceDiscoveryResp_t* discovery = reinterpret_cast<tcpipHostDeviceDiscoveryResp_t*>(recv_buffer);
                foundState = tcpip_convert_device_state(discovery->state);
                strncpy(bufferId, discovery->mxid, sizeof(bufferId));
            } else if(command == TCPIP_HOST_CMD_DEVICE_DISCOVERY_EX) {
                tcpipHostDeviceDiscoveryExResp_t* discoveryEx = reinterpret_cast<tcpipHostDeviceDiscoveryExResp_t*>(recv_buffer);
                foundState = tcpip_convert_device_state(discoveryEx->state);
                strncpy(bufferId, discoveryEx->id, sizeof(bufferId));
                protocol = tcpip_convert_device_protocol(discoveryEx->protocol);
                platform = tcpip_convert_device_platform(discoveryEx->platform);
                // TODO(status)
                platform = tcpip_convert_device_platform(discoveryEx->platform);
                port = discoveryEx->portHttp;
            } else {
                continue;
            }
            // Check that state matches
            DEBUG("target_state: %d, foundState: %d\n", target_state, foundState);
            if(target_state != X_LINK_ANY_STATE && foundState != target_state) continue;
            // Check that platform matches
            DEBUG("target_platform: %d, platform: %d\n", target_platform, platform);
            if(target_platform != X_LINK_ANY_PLATFORM && platform != target_platform) continue;

            DEBUG("target id: %s, found id: %s\n", target_mxid, bufferId);
            // Correct device found, increase matched num and save details
            // Convert IP address in binary into string
            inet_ntop(AF_INET, &dev_addr.sin_addr, ip_addr, sizeof(ip_addr));

            // Check IP if needed
            if(check_target_ip && (strcmp(target_ip, ip_addr) != 0)){
                // IP doesn't match, skip this device
                continue;
            }
            // Check MXID if needed
            if(check_target_mxid && (strcmp(target_mxid, bufferId) != 0)){
                // MXID doesn't match, skip this device
                continue;
            }

            // copy device information
            // Status
            devices[num_devices_match].status = status;
            // IP
            memset(devices[num_devices_match].name, 0, sizeof(devices[num_devices_match].name));
            strncpy(devices[num_devices_match].name, ip_addr, sizeof(devices[num_devices_match].name));
            // MXID
            memset(devices[num_devices_match].mxid, 0, sizeof(devices[num_devices_match].mxid));
            strncpy(devices[num_devices_match].mxid, bufferId, sizeof(devices[num_devices_match].mxid));
            // Platform
            devices[num_devices_match].platform = platform;
            // Protocol
            devices[num_devices_match].protocol = protocol;
            // State
            devices[num_devices_match].state = foundState;

            num_devices_match++;
        }
    } while(std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(timeout_ms));

    tcpip_close_socket(sock);

    // Filter out duplicates - routing table will decide through which interface the packets will traverse
    // TODO(themarpe) - properly separate interfaces.
    // Either bind to interface addr, or SO_BINDTODEVICE Linux, IP_BOUND_IF macOS, and prefix interface name
    int write_index = 0;
    for(int i = 0; i < num_devices_match; i++){
        bool duplicate = false;
        for(int j = i - 1; j >= 0; j--){
            // Check if duplicate
            if(strcmp(devices[i].name, devices[j].name) == 0 && strcmp(devices[i].mxid, devices[j].mxid) == 0){
                duplicate = true;
                break;
            }
        }
        if(!duplicate){
            devices[write_index] = devices[i];
            write_index++;
        }
    }

    // if at least one device matched, return OK otherwise return not found
    if(num_devices_match <= 0)
    {
        return X_LINK_PLATFORM_DEVICE_NOT_FOUND;
    }
    // return total device found
    *device_count = write_index;

    // Return success if search was successful (if atleast on device was found)
    return X_LINK_PLATFORM_SUCCESS;
}


xLinkPlatformErrorCode_t tcpip_boot_bootloader(const char* name){
    if(name == NULL || name[0] == 0){
        return X_LINK_PLATFORM_DEVICE_NOT_FOUND;
    }

    // Create socket for UDP unicast
    TCPIP_SOCKET sock;
    if(tcpip_create_socket(&sock, false, 100) != TCPIP_HOST_SUCCESS){
        return X_LINK_PLATFORM_ERROR;
    }

    // TODO(themarpe) - Add IPv6 capabilities
    // send unicast reboot to bootloader
    struct sockaddr_in device_address;
    memset(&device_address, 0, sizeof(device_address));
    device_address.sin_family = AF_INET;
    device_address.sin_port = htons(DEFAULT_DEVICE_DISCOVERY_PORT);

    // Convert address to binary
    #if (defined(_WIN32) || defined(__USE_W32_SOCKETS)) && (_WIN32_WINNT <= 0x0501)
        device_address.sin_addr.s_addr = inet_addr(name);  // for XP
    #else
        inet_pton(AF_INET, name, &device_address.sin_addr.s_addr);
    #endif

    tcpipHostCommand_t send_buffer = TCPIP_HOST_CMD_RESET;
    if (sendto(sock, reinterpret_cast<const char*>(&send_buffer), sizeof(send_buffer), 0, (struct sockaddr *)&device_address, sizeof(device_address)) < 0)
    {
        return X_LINK_PLATFORM_ERROR;
    }

    tcpip_close_socket(sock);

    return X_LINK_PLATFORM_SUCCESS;
}


int tcpipPlatformRead(void *fdKey, void *data, int size)
{
    int nread = 0;

    void* tmpsockfd = NULL;
    if(getPlatformDeviceFdFromKey(fdKey, &tmpsockfd)){
        mvLog(MVLOG_FATAL, "Cannot find file descriptor by key: %" PRIxPTR, (uintptr_t) fdKey);
        return -1;
    }
    TCPIP_SOCKET sock = (TCPIP_SOCKET) (uintptr_t) tmpsockfd;

    while(nread < size)
    {
        int rc = recv(sock, &((char*)data)[nread], size - nread, 0);
        if(rc <= 0)
        {
            return -1;
        }
        else
        {
            nread += rc;
#if defined(TCP_QUICKACK)
            const int enable = 1;
            if(tcpip_setsockopt(sock, IPPROTO_TCP, TCP_QUICKACK, &enable, sizeof(enable)) < 0)
            {
                // Do not error out, as not portable
                // Warning is not needed, as its issued once at the beginnning
                // mvLog(MVLOG_WARN, "TCP_QUICKACK could not be enabled");
            }
#endif
        }
    }
    return 0;
}

int tcpipPlatformWrite(void *fdKey, void *data, int size)
{
    int byteCount = 0;

    void* tmpsockfd = NULL;
    if(getPlatformDeviceFdFromKey(fdKey, &tmpsockfd)){
        mvLog(MVLOG_FATAL, "Cannot find file descriptor by key: %" PRIxPTR, (uintptr_t) fdKey);
        return -1;
    }
    TCPIP_SOCKET sock = (TCPIP_SOCKET) (uintptr_t) tmpsockfd;

    while(byteCount < size)
    {
        // Use send instead of write and ignore SIGPIPE
        //rc = write((intptr_t)fd, &((char*)data)[byteCount], size - byteCount);

        int flags = 0;
        #if defined(MSG_NOSIGNAL)
            // Use flag NOSIGNAL on send call
            flags = MSG_NOSIGNAL;
        #endif

        int rc = send(sock, &((char*)data)[byteCount], size - byteCount, flags);
        if(rc <= 0)
        {
            return -1;
        }
        else
        {
            byteCount += rc;
        }
    }

    return 0;
}

// TODO add IPv6 to tcpipPlatformConnect()
int tcpipPlatformServer(const char *devPathRead, const char *devPathWrite, void **fd, long *sockFd)
{
    TCPIP_SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if(!tcpip_is_valid_socket(sock))
    {
        mvLog(MVLOG_FATAL, "Couldn't open socket for server");
        return X_LINK_PLATFORM_ERROR;
    }

    if (sockFd != nullptr) *sockFd = sock;
    // Unpublish before closing, so that the caller never sees a closed (and maybe reused) fd
    auto closeListenSocket = [&]() {
        if (sockFd != nullptr) *sockFd = -1;
        tcpip_close_socket(sock);
    };

    int reuse_addr = 1;
    int sc;
    sc = tcpip_setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(int));
    if(sc < 0)
    {
        mvLog(MVLOG_FATAL, "Couldn't set server socket options");
        closeListenSocket();
        return X_LINK_PLATFORM_ERROR;
    }

    // Disable sigpipe reception on send
    #if defined(SO_NOSIGPIPE)
        const int set = 1;
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &set, sizeof(set));
    #endif

    // parse IP + :port
    char ip[INET_ADDRSTRLEN + 16];
    strncpy(ip, "0.0.0.0", sizeof(ip) - 1); // ANY by default
    int port = TCPIP_LINK_SOCKET_PORT;
    sscanf(devPathWrite, "%16[^:]:%15d", ip, &port);

    struct sockaddr_in serv_addr = {0}, client = {0};
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    // Convert address to binary
    #if (defined(_WIN32) || defined(__USE_W32_SOCKETS)) && (_WIN32_WINNT <= 0x0501)
        serv_addr.sin_addr.s_addr = inet_addr(ip);  // for XP
    #else
        inet_pton(AF_INET, ip, &serv_addr.sin_addr.s_addr);
    #endif
    serv_addr.sin_port = htons(port);
    if(bind(sock, (struct sockaddr*) &serv_addr, sizeof(serv_addr)) < 0)
    {
        mvLog(MVLOG_FATAL, "Couldn't bind to server socket");
        perror("bind");
        closeListenSocket();
        return X_LINK_PLATFORM_ERROR;
    }

    if(listen(sock, 1) < 0)
    {
        mvLog(MVLOG_FATAL, "Couldn't listen to server socket");
        closeListenSocket();
        return X_LINK_PLATFORM_ERROR;
    }

#if (defined(_WIN32) || defined(_WIN64) )
    using socklen_portable = int;
#else
    using socklen_portable = socklen_t;
#endif

    socklen_portable len = (socklen_portable) sizeof(client);
    TCPIP_SOCKET connfd = accept(sock, (struct sockaddr*)&client, &len);
    // Regardless of return, close the listening socket
    closeListenSocket();
    // Then check if connection was accepted succesfully
    if(!tcpip_is_valid_socket(connfd))
    {
        mvLog(MVLOG_FATAL, "Couldn't accept a connection to server socket");
        return X_LINK_PLATFORM_ERROR;
    }

    // Disable Nagle to reduce latency on the accepted connection
    int on = 1;
    if(tcpip_setsockopt(connfd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) < 0)
    {
        perror("setsockopt TCP_NODELAY (server)");
        tcpip_close_socket(connfd);
        return X_LINK_PLATFORM_ERROR;
    }

    // Store the socket and create a "unique" key instead
    // (as file descriptors are reused and can cause a clash with lookups between scheduler and link)
    *fd = createPlatformDeviceFdKey((void*) (uintptr_t) connfd);

    return 0;
}

// Connects sock to addr. A negative timeoutMs waits as long as connect() does (minutes for an address that does not
// answer), otherwise at most timeoutMs: X_LINK_PLATFORM_TIMEOUT then. The socket stays blocking.
static int tcpip_connect(TCPIP_SOCKET sock, const struct sockaddr_in* addr, int timeoutMs)
{
    if(timeoutMs < 0) {
        return connect(sock, (const struct sockaddr *) addr, sizeof(*addr)) < 0 ? -1 : 0;
    }

#if (defined(_WIN32) || defined(_WIN64))
    u_long nonBlocking = 1;
    if(ioctlsocket(sock, FIONBIO, &nonBlocking) != 0) {
        return -1;
    }
#else
    const int flags = fcntl(sock, F_GETFL, 0);
    if(flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }
#endif

    int result = 0;
    if(connect(sock, (const struct sockaddr *) addr, sizeof(*addr)) < 0) {
#if (defined(_WIN32) || defined(_WIN64))
        const bool inProgress = WSAGetLastError() == WSAEWOULDBLOCK;
#else
        const bool inProgress = errno == EINPROGRESS;
#endif
        if(!inProgress) {
            result = -1;
        } else {
#if (defined(_WIN32) || defined(_WIN64))
            WSAPOLLFD pfd = {};
            pfd.fd = sock;
            pfd.events = POLLWRNORM;
            const int ready = WSAPoll(&pfd, 1, timeoutMs);
#else
            struct pollfd pfd = {};
            pfd.fd = sock;
            pfd.events = POLLOUT;
            int ready;
            // A signal restarts the wait with the whole timeout; signals are rare enough for that
            while((ready = poll(&pfd, 1, timeoutMs)) < 0 && errno == EINTR) {
            }
#endif
            if(ready == 0) {
                result = X_LINK_PLATFORM_TIMEOUT;
            } else if(ready < 0) {
                result = -1;
            } else {
                // Writable: connected, or the connection failed (refused, unreachable)
                int error = 0;
                socklen_t errorLen = sizeof(error);
                if(getsockopt(sock, SOL_SOCKET, SO_ERROR, (char*) &error, &errorLen) < 0 || error != 0) {
                    result = -1;
                }
            }
        }
    }

    // The rest of XLink reads and writes blocking
#if (defined(_WIN32) || defined(_WIN64))
    nonBlocking = 0;
    if(ioctlsocket(sock, FIONBIO, &nonBlocking) != 0 && result == 0) {
        result = -1;
    }
#else
    if(fcntl(sock, F_SETFL, flags) < 0 && result == 0) {
        result = -1;
    }
#endif
    return result;
}

static int tcpip_platform_connect(const char *devPathWrite, void **fd, int timeoutMs);

// TODO add IPv6 to tcpipPlatformConnect()
int tcpipPlatformConnect(const char *devPathRead, const char *devPathWrite, void **fd)
{
    (void) devPathRead;
    return tcpip_platform_connect(devPathWrite, fd, -1);
}

int tcpipPlatformConnectWithTimeout(const char *devPathRead, const char *devPathWrite, void **fd, unsigned int timeoutMs)
{
    (void) devPathRead;
    const int timeout = timeoutMs > (unsigned int) INT_MAX ? INT_MAX : (int) timeoutMs;
    return tcpip_platform_connect(devPathWrite, fd, timeout);
}

xLinkPlatformErrorCode_t tcpipPlatformSetKeepAlive(void *fdKey, unsigned int timeoutMs)
{
    void* tmpsockfd = NULL;
    if(getPlatformDeviceFdFromKey(fdKey, &tmpsockfd)) {
        mvLog(MVLOG_ERROR, "Cannot find file descriptor by key");
        return X_LINK_PLATFORM_ERROR;
    }
    TCPIP_SOCKET sock = (TCPIP_SOCKET) (uintptr_t) tmpsockfd;

    int on = 1;
    if(tcpip_setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) < 0) {
        mvLog(MVLOG_ERROR, "TCP keepalive could not be enabled");
        return X_LINK_PLATFORM_ERROR;
    }

    // An idle connection sends a probe after a third of the timeout, and two more a third apart; without an answer
    // to them the connection fails after about timeoutMs. The options take whole seconds.
    int intervalSeconds = (int) (timeoutMs / 3000);
    if(intervalSeconds < 1) {
        intervalSeconds = 1;
    }
    int probeCount = 2;
#if defined(TCP_KEEPIDLE)
    if(tcpip_setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &intervalSeconds, sizeof(intervalSeconds)) < 0) {
        mvLog(MVLOG_WARN, "TCP_KEEPIDLE could not be set");
    }
#elif defined(TCP_KEEPALIVE)
    // macOS
    if(tcpip_setsockopt(sock, IPPROTO_TCP, TCP_KEEPALIVE, &intervalSeconds, sizeof(intervalSeconds)) < 0) {
        mvLog(MVLOG_WARN, "TCP_KEEPALIVE could not be set");
    }
#endif
#if defined(TCP_KEEPINTVL)
    if(tcpip_setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &intervalSeconds, sizeof(intervalSeconds)) < 0) {
        mvLog(MVLOG_WARN, "TCP_KEEPINTVL could not be set");
    }
#endif
#if defined(TCP_KEEPCNT)
    if(tcpip_setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &probeCount, sizeof(probeCount)) < 0) {
        mvLog(MVLOG_WARN, "TCP_KEEPCNT could not be set");
    }
#else
    (void) probeCount;
#endif
#if defined(TCP_USER_TIMEOUT)
    // Keepalive probes only go out on an idle connection: sent data that stays unacknowledged this long fails it too
    unsigned int userTimeoutMs = timeoutMs;
    if(tcpip_setsockopt(sock, IPPROTO_TCP, TCP_USER_TIMEOUT, &userTimeoutMs, sizeof(userTimeoutMs)) < 0) {
        mvLog(MVLOG_WARN, "TCP_USER_TIMEOUT could not be set");
    }
#endif
    return X_LINK_PLATFORM_SUCCESS;
}

static int tcpip_platform_connect(const char *devPathWrite, void **fd, int timeoutMs)
{
    if (!devPathWrite || !fd) {
        return X_LINK_PLATFORM_INVALID_PARAMETERS;
    }

    TCPIP_SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if(!tcpip_is_valid_socket(sock))
    {
        return X_LINK_PLATFORM_ERROR;
    }

    // Disable sigpipe reception on send
    #if defined(SO_NOSIGPIPE)
        const int set = 1;
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &set, sizeof(set));
    #endif

    struct sockaddr_in serv_addr = { 0 };

    const size_t maxlen = 255;
    size_t len = strnlen(devPathWrite, maxlen + 1);
    if (len == 0 || len >= maxlen + 1) {
        tcpip_close_socket(sock);
        return X_LINK_PLATFORM_INVALID_PARAMETERS;
    }
    char *const serv_ip = (char *)malloc(len + 1);
    if (!serv_ip) {
        tcpip_close_socket(sock);
        return X_LINK_PLATFORM_ERROR;
    }
    serv_ip[0] = 0;
    // Parse port if specified, or use default
    int port = TCPIP_LINK_SOCKET_PORT;
    sscanf(devPathWrite, "%[^:]:%d", serv_ip, &port);

    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(port);

    int ret = inet_pton(AF_INET, serv_ip, &serv_addr.sin_addr);
    free(serv_ip);

    if(ret <= 0)
    {
        tcpip_close_socket(sock);
        return -1;
    }

    int on = 1;
    if(tcpip_setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) < 0)
    {
        perror("setsockopt TCP_NODELAY");
        tcpip_close_socket(sock);
        return -1;
    }

#if defined(TCP_QUICKACK)
    if(tcpip_setsockopt(sock, IPPROTO_TCP, TCP_QUICKACK, &on, sizeof(on)) < 0)
    {
        // Do not error out, as its not portable
        mvLog(MVLOG_WARN, "TCP_QUICKACK could not be enabled");
    }
#endif

    const int connectStatus = tcpip_connect(sock, &serv_addr, timeoutMs);
    if(connectStatus != 0)
    {
        tcpip_close_socket(sock);
        return connectStatus;
    }

    // Store the socket and create a "unique" key instead
    // (as file descriptors are reused and can cause a clash with lookups between scheduler and link)
    *fd = createPlatformDeviceFdKey((void*) (uintptr_t) sock);

    return 0;
}


xLinkPlatformErrorCode_t tcpipPlatformBootBootloader(const char *name)
{
    return tcpip_boot_bootloader(name);
}


int tcpipPlatformClose(void *fdKey)
{
    int status = 0;

    void* tmpsockfd = NULL;
    if(getPlatformDeviceFdFromKey(fdKey, &tmpsockfd)){
        mvLog(MVLOG_FATAL, "Cannot find file descriptor by key");
        return -1;
    }
    TCPIP_SOCKET sock = (TCPIP_SOCKET) (uintptr_t) tmpsockfd;

    if(tcpip_is_valid_socket(sock))
    {
#ifdef _WIN32
        if(shutdown(sock, SD_BOTH)) {
            mvLog(MVLOG_DEBUG, "Error shutting down socket: %d", tcpip_errno);
        }
        status = closesocket(sock);
#else
        if(shutdown(sock, SHUT_RDWR)) {
            mvLog(MVLOG_DEBUG, "Error shutting down socket: %d", tcpip_errno);
        }
        status = close(sock);
#endif
    }

    if(destroyPlatformDeviceFdKey(fdKey)){
        mvLog(MVLOG_FATAL, "Cannot destroy file descriptor key");
        return -1;
    }

    return status;
}


int tcpipPlatformBootFirmware(const deviceDesc_t* deviceDesc, const char* firmware, size_t length){
    // TCPIP doesn't support a boot mechanism
    return -1;
}

// Discovery Service
static std::thread serviceThread;
static std::mutex serviceMutex;
static std::atomic<bool> serviceRunning{false};
static std::function<void()> serviceCallback = nullptr;

void tcpip_set_discovery_service_reset_callback(void (*cb)()) {
    std::unique_lock<std::mutex> lock(serviceMutex);
    serviceCallback = cb;
}

xLinkPlatformErrorCode_t tcpip_start_discovery_service(const char* id, XLinkDeviceState_t state, XLinkPlatform_t platform) {
    // Parse arguments first
    auto deviceState = tcpip_convert_device_state(state);
    auto devicePlatform = tcpip_convert_device_platform(platform);
    if(deviceState == TCPIP_HOST_STATE_INVALID || devicePlatform == TCPIP_HOST_PLATFORM_INVALID) {
        return X_LINK_PLATFORM_INVALID_PARAMETERS;
    }
    if(id == nullptr) {
        return X_LINK_PLATFORM_INVALID_PARAMETERS;
    }
    std::string deviceId{id};
    auto resetCb = serviceCallback;

    // Lock and proceed to start the thread
    std::unique_lock<std::mutex> lock(serviceMutex);

    // The service must be stopped first
    if(serviceRunning) {
        return X_LINK_PLATFORM_ERROR;
    }
    if(serviceThread.joinable()) {
        serviceThread.join();
    }

    // Start service
    serviceRunning = true;
    serviceThread = std::thread([deviceId, deviceState, devicePlatform, resetCb](){
        // Historical artifact
        int gpioBootMode = 0x3;

        TCPIP_SOCKET sockfd;
        if(tcpip_create_socket_broadcast(&sockfd, DEFAULT_DEVICE_DISCOVERY_POOL_TIMEOUT) < 0)
        {
            mvLog(MVLOG_FATAL, "Failure creating socket. Couldn't start device discovery service");
            return;
        }

        struct sockaddr_in recv_addr;
        recv_addr.sin_family = AF_INET;
        recv_addr.sin_port = htons(DEFAULT_DEVICE_DISCOVERY_PORT);
        recv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if(bind(sockfd, (struct sockaddr*) &recv_addr, sizeof(recv_addr)) < 0)
        {
            mvLog(MVLOG_FATAL, "Failure binding. Couldn't start device discovery service");
            tcpip_close_socket(sockfd);
            return;
        }

        while(serviceRunning) {

            // receive broadcast message from client
            tcpipHostDeviceDiscoveryReq_t request;
            struct sockaddr_in send_addr;
            socklen_t socklen = sizeof(send_addr);

            #if (defined(_WIN32) || defined(_WIN64) )
                using PACKET_LEN = int;
            #else
                using PACKET_LEN = ssize_t;
            #endif

            PACKET_LEN packetlen = 0;
            if(( packetlen = recvfrom(sockfd, reinterpret_cast<char*>(&request), sizeof(request), 0, (struct sockaddr*) &send_addr, &socklen)) < 0){
                if(tcpip_errno != ERRNO_EAGAIN) {
                    mvLog(MVLOG_ERROR, "Device discovery service - Error recvform - %d\n", tcpip_errno);
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                continue;
            }

            // Debug
            #ifdef HAS_DEBUG
                DEBUG("Received packet, length: %zd data: ", packetlen);
                for(ssize_t i = 0; i < packetlen; i++){
                    DEBUG("%02X ", ((uint8_t*)&request)[i]);
                }
                DEBUG("\n");
            #endif

            // Parse Request
            switch (request.command) {
                case TCPIP_HOST_CMD_DEVICE_DISCOVER: {
                    mvLog(MVLOG_DEBUG, "Received device discovery request, sending back - mxid: %s, state: %u\n", deviceId.c_str(), (uint32_t) deviceState);

                    if(devicePlatform == TCPIP_HOST_PLATFORM_MYRIAD_X) {

                        // send back device discovery response
                        tcpipHostDeviceDiscoveryResp_t resp = {};
                        resp.command = TCPIP_HOST_CMD_DEVICE_DISCOVER;
                        strncpy(resp.mxid, deviceId.c_str(), sizeof(resp.mxid));
                        resp.state = deviceState;

                        if(sendto(sockfd, reinterpret_cast<char*>(&resp), sizeof(resp), 0, (struct sockaddr*) &send_addr, sizeof(send_addr)) < 0) {
                            mvLog(MVLOG_ERROR, "Device discovery service - Error sendto...\n");
                            std::this_thread::sleep_for(std::chrono::milliseconds(100));
                            continue;
                        }

                    } else {
                        // send back device discovery EX response
                        tcpipHostDeviceDiscoveryExResp_t resp = {};
                        resp.command = TCPIP_HOST_CMD_DEVICE_DISCOVERY_EX;
                        resp.platform = devicePlatform;
                        resp.state = deviceState;
                        resp.protocol = TCPIP_HOST_PROTOCOL_TCP_IP;
                        strncpy(resp.id, deviceId.c_str(), sizeof(resp.id));

                        if(sendto(sockfd, reinterpret_cast<char*>(&resp), sizeof(resp), 0, (struct sockaddr*) &send_addr, sizeof(send_addr)) < 0) {
                            mvLog(MVLOG_ERROR, "Device discovery service - Error sendto...\n");
                            std::this_thread::sleep_for(std::chrono::milliseconds(100));
                            continue;
                        }
                    }

                } break;

                case TCPIP_HOST_CMD_DEVICE_INFO: {

                    mvLog(MVLOG_DEBUG, "Received device information request, sending back - mxid: %s, speed %d?, full duplex: %d?, boot mode: 0x%02X\n", deviceId.c_str(), 0,0, gpioBootMode);

                    // send back device information response
                    tcpipHostDeviceInformationResp_t resp = {};
                    resp.command = TCPIP_HOST_CMD_DEVICE_INFO;
                    strncpy(resp.mxid, deviceId.c_str(), sizeof(resp.mxid));
                    // TODO(themarpe) - reimplement or drop this command
                    resp.linkSpeed = 0;
                    resp.linkFullDuplex = 0;
                    resp.gpioBootMode = gpioBootMode;
                    if(sendto(sockfd, reinterpret_cast<char*>(&resp), sizeof(resp), 0, (struct sockaddr*) &send_addr, sizeof(send_addr)) < 0) {
                        mvLog(MVLOG_ERROR, "Device discovery service - Error sendto...\n");
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        continue;
                    }

                } break;

                case TCPIP_HOST_CMD_RESET: {
                    if(resetCb) resetCb();
                } break;

                default: {

                    mvLog(MVLOG_DEBUG, "Received invalid request, sending back no_command");

                    // send back device information response
                    tcpipHostCommand_t resp = TCPIP_HOST_CMD_NO_COMMAND;
                    if(sendto(sockfd, reinterpret_cast<char*>(&resp), sizeof(resp), 0, (struct sockaddr*) &send_addr, sizeof(send_addr)) < 0) {
                        mvLog(MVLOG_ERROR, "Device discovery service - Error sendto...\n");
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        continue;
                    }

                } break;

            }
        }
    });

    return X_LINK_PLATFORM_SUCCESS;
}

void tcpip_stop_discovery_service() {
    std::unique_lock<std::mutex> lock(serviceMutex);
    serviceRunning = false;
    serviceThread.join();
}

void tcpip_detach_discovery_service() {
    std::unique_lock<std::mutex> lock(serviceMutex);
    serviceThread.detach();
}

bool tcpip_is_running_discovery_service() {
    return serviceRunning;
}
