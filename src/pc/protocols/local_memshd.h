/**
 * @file    local_memshd.h
 * @brief   Shared memory helper public header
*/

#ifndef LOCAL_MEMSHD_H
#define LOCAL_MEMSHD_H

/* **************************************************************************/
/*      Include Files                                                       */
/* **************************************************************************/
#include "XLinkPlatform.h"
#include "XLinkPublicDefines.h"


#if defined(__unix__)

#define SHDMEM_DEFAULT_SOCKET "/tmp/xlink.sock"
#if defined(__linux__)
#define SHDMEM_GATE_SOCKET "@depthai-xlink-rvc4-v2"
#else
#define SHDMEM_GATE_SOCKET SHDMEM_DEFAULT_SOCKET
#endif

#ifdef __cplusplus
extern "C" {
#endif
/**
 * @brief Initializes Shared Memory protocol
*/
int shdmem_initialize();

int shdmemPlatformConnect(const char *devPathRead, const char *devPathWrite, void **desc);
int shdmemPlatformListen(const char *socketPath);
int shdmemPlatformServer(const char *devPathRead, const char *devPathWrite, void **desc, long *sockFd);
int shdmemPlatformClose(void **desc);

int shdmemPlatformRead(void *desc, void *data, int size, long *fd);
int shdmemPlatformWrite(void *desc, void *data, int size);
int shdmemPlatformWriteFd(void *desc, const long fd, void *data2, int size2);

int shdmemSetProtocol(XLinkProtocol_t *protocol, const char* devPathRead, const char* devPathWrite);

xLinkPlatformErrorCode_t shdmemGetDevices(const deviceDesc_t in_deviceRequirements, deviceDesc_t* out_foundDevices, int sizeFoundDevices, unsigned int *out_amountOfFoundDevices);
 
#ifdef __cplusplus
}
#endif

#endif /* !defined(__unix__) */

#endif /* LOCAL_MEMSHD_H */
