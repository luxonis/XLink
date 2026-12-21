#include "usb_host.h"
#include "usb_receive_fixture.hpp"
#ifdef XLINK_LIBUSB_LOCAL
#include <libusb.h>
#else
#include <libusb-1.0/libusb.h>
#endif

#include <chrono>
#include <thread>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <map>
#include <deque>
#include <vector>
#include <algorithm>

namespace {
auto* device = reinterpret_cast<libusb_device*>(0x1000);
uintptr_t nextHandle = 0x2000;
std::map<int, libusb_device_handle*> owners;
int resets = 0, resetError = 0, transferError = 0, claimError = 0, claimErrors = 0, claimAttempts = 0;
libusb_device* devices[] = {device, nullptr};
libusb_endpoint_descriptor endpoints[3][2]{};
libusb_interface_descriptor descriptors[3]{};
libusb_interface interfaces[3]{};
libusb_config_descriptor config{};
const char* names[] = {"Unrelated debug function", "Luxonis DepthAI Gate", "Luxonis DepthAI Device"};
int references = 0, handles = 0, configurations = 0;
int claimed = -1, released = -1;
unsigned char transferredEndpoint = 0;
bool readableNames = true, shortTransfer = false, failOpen = false;
enum class DiscoveryReply { None, Valid, ShortRequest, ShortHeader, ShortPayload, Error, ApplicationError, Empty, Truncated, Oversized };
DiscoveryReply discoveryReply = DiscoveryReply::None;
unsigned discoveryStep = 0;
enum class SyncReply { None, Echo, LateReply, SplitEcho, MissingEcho, Timeout, Retry, Flood, TrailingData, ShortWrite, ShortHeader };
SyncReply syncReply = SyncReply::None;
std::deque<std::vector<unsigned char>> syncReads;
std::vector<std::vector<unsigned char>> syncRequests;
unsigned syncReadCount = 0, userWrites = 0;
bool syncPending = false;
std::vector<unsigned char> syncHeader;
std::deque<int> staleReads;  // sizes of the replies that an earlier session left in the Device IN endpoint
int staleError = 0, deviceResets = 0;
int refusedTransfers = 0;  // transfers to refuse for the lack of usbfs memory, -1: every one
bool recordTransfers = false;
std::vector<int> transferSizes;
std::vector<unsigned char> transferredData;

void require(bool condition, const char* message) {
    if(!condition) throw std::runtime_error(message);
}

void checkReleased() {
    require(references == 0 && handles == 0 && configurations == 0 && owners.empty(), "USB resources or interface claim leaked");
}

void layout(bool legacy = false, SyncReply sync = SyncReply::None) {
    checkReleased();
    resets = resetError = transferError = claimError = claimErrors = claimAttempts = 0;
    staleReads.clear();
    staleError = deviceResets = refusedTransfers = 0;
    recordTransfers = false;
    transferSizes.clear();
    transferredData.clear();
    config = {};
    config.bNumInterfaces = 3;
    config.interface = interfaces;
    for(int i = 0; i < 3; ++i) {
        descriptors[i] = {};
        descriptors[i].bInterfaceNumber = i == 0 ? 6 : i - 1 + (legacy ? 2 : 0);
        descriptors[i].bInterfaceClass = LIBUSB_CLASS_VENDOR_SPEC;
        descriptors[i].bNumEndpoints = 2;
        descriptors[i].iInterface = i + 1;
        descriptors[i].endpoint = endpoints[i];
        interfaces[i].altsetting = &descriptors[i];
        interfaces[i].num_altsetting = 1;
        for(int ep = 0; ep < 2; ++ep) {
            endpoints[i][ep] = {};
            endpoints[i][ep].bmAttributes = LIBUSB_TRANSFER_TYPE_BULK;
            endpoints[i][ep].bEndpointAddress = (ep == 0 ? 0x80 : 0) | (descriptors[i].bInterfaceNumber + 1);
        }
    }
    claimed = released = -1;
    readableNames = true;
    shortTransfer = failOpen = false;
    discoveryReply = DiscoveryReply::None;
    discoveryStep = 0;
    syncReply = sync;
    descriptors[1].bInterfaceProtocol = sync == SyncReply::None ? 0 : 1;
    syncReads.clear();
    syncRequests.clear();
    syncReadCount = userWrites = 0;
    syncPending = false;
    syncHeader.clear();
    names[1] = "Luxonis DepthAI Gate";
}

void transfers() {
    unsigned char data[16]{};
    require(usbPlatformGateRead("1.10", data, sizeof(data), 10) == 0, "Gate read failed");
    require(claimed == descriptors[1].bInterfaceNumber && transferredEndpoint == endpoints[1][0].bEndpointAddress,
            "Gate read selected the wrong interface or endpoint");
    checkReleased();
    require(usbPlatformGateWrite("1.10", data, sizeof(data), 10) == 0, "Gate write failed");
    require(claimed == descriptors[1].bInterfaceNumber && transferredEndpoint == endpoints[1][1].bEndpointAddress,
            "Gate write selected the wrong interface or endpoint");
    checkReleased();
    void* key = nullptr;
    require(usbPlatformConnect(X_LINK_USB_EP, "1.10", "1.10", &key) == 0, "Device connect failed");
    require(claimed == descriptors[2].bInterfaceNumber, "Device selected the wrong interface");
    require(usbPlatformRead(X_LINK_USB_EP, key, data, sizeof(data)) == 0, "Device read failed");
    require(transferredEndpoint == endpoints[2][0].bEndpointAddress, "Device read selected the wrong endpoint");
    require(usbPlatformWrite(X_LINK_USB_EP, key, data, sizeof(data)) == 0, "Device write failed");
    require(transferredEndpoint == endpoints[2][1].bEndpointAddress, "Device write selected the wrong endpoint");
    require(resets == 0, "Successful legacy chunks reset Gate endpoints");
    usbPlatformClose(X_LINK_USB_EP, key);
    require(released == descriptors[2].bInterfaceNumber, "Device close released the wrong interface");
    checkReleased();
}

// Connect to a Device whose IN endpoint holds the replies of an earlier session
void staleInput(std::deque<int> replies, int error) {
    layout();
    staleReads = replies;
    staleError = error;
    void* key = nullptr;
    unsigned char data[16]{};
    require(usbPlatformConnect(X_LINK_USB_EP, "1.10", "1.10", &key) == 0, "Device connect failed on stale input");
    require(staleReads.empty(), "Connect left stale input for the new session");
    require(deviceResets == (error ? 1 : 0), "Wrong recovery of the Device endpoint");
    require(usbPlatformRead(X_LINK_USB_EP, key, data, sizeof(data)) == 0 && data[0] == 0x5a, "The new session lost its first reply");
    usbPlatformClose(X_LINK_USB_EP, key);
    checkReleased();
}

// A firmware package is larger than one transfer can be when other processes use the usbfs memory
void largeGateTransfer() {
    constexpr int MIB = 1024 * 1024;
    std::vector<unsigned char> package(2 * MIB + 12345);
    for(size_t i = 0; i < package.size(); ++i) package[i] = static_cast<unsigned char>(i * 7 + i / 4096);
    XLinkGateTransaction* transaction = nullptr;
    for(int refused : {0, 3}) {
        layout();
        require(usbPlatformGateBegin("1.10", &transaction) == 0, "Failed to open a large exchange");
        recordTransfers = true;
        refusedTransfers = refused;
        require(usbPlatformGateTransactionWrite(transaction, package.data(), static_cast<int>(package.size()), 1000) == 0, "Large write failed");
        require(transferSizes == std::vector<int>{MIB, MIB, 12345}, "Large write did not use 1 MiB pieces");
        require(transferredData == package, "Large write changed the data");
        require(usbPlatformGateEnd(transaction, XLINK_GATE_COMPLETE) == 0 && resets == 0, "Large exchange did not close");
    }
    layout();
    require(usbPlatformGateBegin("1.10", &transaction) == 0, "Failed to open a refused exchange");
    refusedTransfers = -1;
    const auto since = std::chrono::steady_clock::now();
    require(usbPlatformGateTransactionWrite(transaction, package.data(), static_cast<int>(package.size()), 100) == LIBUSB_ERROR_NO_MEM, "Refused write changed its error");
    require(std::chrono::steady_clock::now() - since < std::chrono::seconds(1), "Refused write ignored its timeout");
    refusedTransfers = 0;
    usbPlatformGateEnd(transaction, XLINK_GATE_ABORTED);
    checkReleased();
}

unsigned discovered() {
    deviceDesc_t requirements{};
    requirements.platform = X_LINK_ANY_PLATFORM;
    requirements.state = X_LINK_ANY_STATE;
    requirements.protocol = X_LINK_USB_EP;
    deviceDesc_t found{};
    unsigned count = 0;
    require(getUSBDevices(requirements, &found, 1, &count) == X_LINK_PLATFORM_SUCCESS, "USB discovery failed");
    if(count) {
        require(std::strcmp(found.mxid, "USB-DISCOVERY") == 0, "Discovery lost the serial");
        require(found.platform == X_LINK_RVC2NG && found.state == X_LINK_GATE, "Discovery decoded the wrong identity");
    }
    return count;
}
}  // namespace

libusb_device_handle* usb_test::openHandle() {
    ++handles;
    return reinterpret_cast<libusb_device_handle*>(++nextHandle);
}

extern "C" {
int __wrap_libusb_init(libusb_context** context) { *context = reinterpret_cast<libusb_context*>(0x3000); return 0; }
ssize_t __wrap_libusb_get_device_list(libusb_context*, libusb_device*** list) { ++references; *list = devices; return 1; }
void __wrap_libusb_free_device_list(libusb_device**, int unref) { require(unref == 1, "List references not released"); --references; }
uint8_t __wrap_libusb_get_bus_number(libusb_device*) { return 1; }
int __wrap_libusb_get_port_numbers(libusb_device*, uint8_t* ports, int) { ports[0] = 10; return 1; }
libusb_device* __wrap_libusb_ref_device(libusb_device* value) { ++references; return value; }
void __wrap_libusb_unref_device(libusb_device*) { --references; }
int __wrap_libusb_open(libusb_device*, libusb_device_handle** result) {
    if(failOpen) return LIBUSB_ERROR_ACCESS;
    *result = usb_test::openHandle();
    return 0;
}
void __wrap_libusb_close(libusb_device_handle* handle) {
    usb_test::checkClose(handle);
    for(auto it = owners.begin(); it != owners.end();) {
        if(it->second == handle) it = owners.erase(it);
        else ++it;
    }
    --handles;
}
libusb_device* __wrap_libusb_get_device(libusb_device_handle*) { return device; }
int __wrap_libusb_get_device_descriptor(libusb_device*, libusb_device_descriptor* descriptor) {
    *descriptor = {};
    descriptor->idVendor = 0x05c6;
    descriptor->idProduct = 0x901d;
    return 0;
}
int __wrap_libusb_get_config_descriptor(libusb_device*, uint8_t, libusb_config_descriptor** result) {
    ++configurations; *result = &config; return 0;
}
void __wrap_libusb_free_config_descriptor(libusb_config_descriptor*) { --configurations; }
int __wrap_libusb_get_string_descriptor_ascii(libusb_device_handle*, uint8_t index, unsigned char* result, int length) {
    if(!readableNames) return LIBUSB_ERROR_NOT_SUPPORTED;
    require(index >= 1 && index <= 3, "Unexpected string descriptor");
    auto size = std::strlen(names[index - 1]);
    require(size < static_cast<unsigned>(length), "String descriptor buffer too small");
    std::memcpy(result, names[index - 1], size);
    return size;
}
int __wrap_libusb_set_auto_detach_kernel_driver(libusb_device_handle*, int) { return 0; }
int __wrap_libusb_get_configuration(libusb_device_handle*, int* value) { *value = 1; return 0; }
int __wrap_libusb_claim_interface(libusb_device_handle* handle, int number) {
    ++claimAttempts;
    if(claimError && claimErrors-- != 0) return claimError;
    if(owners.count(number)) return LIBUSB_ERROR_BUSY;
    claimed = number;
    owners[number] = handle;
    return 0;
}
int __wrap_libusb_release_interface(libusb_device_handle* handle, int number) {
    require(owners.at(number) == handle, "Releasing another client's interface");
    owners.erase(number);
    released = number;
    return 0;
}
int __wrap_libusb_set_interface_alt_setting(libusb_device_handle* handle, int number, int alt) {
    if(number == descriptors[2].bInterfaceNumber) {
        require(owners.at(number) == handle && alt == 0, "Reset did not own the Device interface");
        ++deviceResets;
        return 0;
    }
    require(owners.at(number) == handle && number == descriptors[1].bInterfaceNumber && alt == 0, "Reset did not own the Gate interface");
    ++resets;
    return resetError;
}
int __wrap_libusb_bulk_transfer(libusb_device_handle*, unsigned char endpoint, unsigned char* data, int length, int* actual, unsigned) {
    if(!usb_test::transferFits(data, length)) {
        *actual = 0;
        return LIBUSB_ERROR_NO_MEM;
    }
    if(refusedTransfers != 0) {
        if(refusedTransfers > 0) --refusedTransfers;
        *actual = 0;
        return LIBUSB_ERROR_NO_MEM;
    }
    transferredEndpoint = endpoint;
    if(endpoint == endpoints[2][0].bEndpointAddress && length == 64 * 1024) {
        *actual = 0;
        if(staleReads.empty()) return staleError ? staleError : LIBUSB_ERROR_TIMEOUT;
        *actual = staleReads.front();
        staleReads.pop_front();
        return 0;
    }
    if(recordTransfers) {
        transferSizes.push_back(length);
        if(!(endpoint & LIBUSB_ENDPOINT_IN)) transferredData.insert(transferredData.end(), data, data + length);
    }
    if(syncReply != SyncReply::None && !(endpoint & LIBUSB_ENDPOINT_IN)) {
        if(length >= 8 && data[0] == 13 && data[4] == 16) {
            require(descriptors[1].bInterfaceProtocol == 1 && length == 8, "SYNC header must be a separate eight-byte transfer");
            require(syncHeader.empty(), "SYNC sent another header before its nonce");
            syncHeader.assign(data, data + length);
            *actual = length - (syncReply == SyncReply::ShortHeader ? 1 : 0);
            return 0;
        }
        if(!syncHeader.empty()) {
            require(length == 16, "SYNC nonce must be a separate sixteen-byte transfer");
            auto request = syncHeader;
            request.insert(request.end(), data, data + length);
            syncHeader.clear();
            require(std::find(syncRequests.begin(), syncRequests.end(), request) == syncRequests.end(), "SYNC reused a nonce");
            syncRequests.push_back(request);
            syncReads.clear();
            syncPending = true;
            request[0] = 0;
            if(syncReply == SyncReply::LateReply) syncReads.push_back(std::vector<unsigned char>(44, 0x5a));
            if(syncReply == SyncReply::SplitEcho) {
                syncReads.push_back({request.begin(), request.begin() + 11});
                syncReads.push_back({request.begin() + 11, request.begin() + 19});
                syncReads.push_back({request.begin() + 19, request.end()});
            } else if(syncReply == SyncReply::MissingEcho || (syncReply == SyncReply::Retry && syncRequests.size() == 1)) {
                syncReads.push_back({request.begin(), request.begin() + 20});
            } else if(syncReply != SyncReply::Timeout && syncReply != SyncReply::Flood) {
                if(syncReply == SyncReply::TrailingData) request.push_back(0xff);
                if(syncReply == SyncReply::Retry) {
                    auto stale = syncRequests.front();
                    stale[0] = 0;
                    syncReads.push_back(stale);
                }
                syncReads.push_back(request);
            }
            *actual = length - (syncReply == SyncReply::ShortWrite ? 1 : 0);
            return 0;
        }
        ++userWrites;
    }
    if(syncPending && (endpoint & LIBUSB_ENDPOINT_IN)) {
        require(length == 64 * 1024, "SYNC read is not packet-aligned");
        ++syncReadCount;
        if(syncReply == SyncReply::Flood) {
            std::memset(data, 0x5a, length);
            *actual = length;
            return 0;
        }
        if(syncReads.empty()) {
            *actual = 0;
            return LIBUSB_ERROR_TIMEOUT;
        }
        const auto response = syncReads.front();
        syncReads.pop_front();
        std::memcpy(data, response.data(), response.size());
        *actual = response.size();
        if(syncReads.empty() && syncReply != SyncReply::MissingEcho && !(syncReply == SyncReply::Retry && syncRequests.size() == 1)) syncPending = false;
        return 0;
    }
    if(transferError) return transferError;
    if(discoveryReply != DiscoveryReply::None) {
        *actual = length;
        switch(discoveryStep++) {
            case 0:
                require(length == 8 && !(endpoint & LIBUSB_ENDPOINT_IN), "Unexpected discovery request");
                if(discoveryReply == DiscoveryReply::ShortRequest) --*actual;
                break;
            case 1: {
                require(length == 8, "Unexpected discovery header size");
                uint32_t header[] = {discoveryReply == DiscoveryReply::Error ? 1u : 0u, 44};
                if(discoveryReply == DiscoveryReply::ApplicationError) { header[0] = 1; header[1] = 0; }
                if(discoveryReply == DiscoveryReply::Empty) header[1] = 0;
                if(discoveryReply == DiscoveryReply::Truncated) header[1] = 11;
                if(discoveryReply == DiscoveryReply::Oversized) header[1] = UINT32_MAX;
                std::memcpy(data, header, sizeof(header));
                if(discoveryReply == DiscoveryReply::ShortHeader) --*actual;
                break;
            }
            case 2: {
                require(length == 44, "Discovery allocated an invalid payload size");
                std::memset(data, 0, length);
                std::memcpy(data, "USB-DISCOVERY", 13);
                uint32_t identity[] = {5, 7, 5};
                std::memcpy(data + 32, identity, sizeof(identity));
                if(discoveryReply == DiscoveryReply::ShortPayload) --*actual;
                break;
            }
            default: throw std::runtime_error("Unexpected discovery transfer");
        }
        return 0;
    }
    if(endpoint & LIBUSB_ENDPOINT_IN) std::memset(data, 0x5a, length);
    *actual = length - (shortTransfer ? 1 : 0);
    return 0;
}
}

int main(int argc, char** argv) {
    try {
        require(usbInitialize(nullptr) == 0, "USB initialization failed");
        if(argc == 2 && std::strcmp(argv[1], "memory") == 0) {
            layout();
            usb_test::checkReceiveMemory();
            checkReleased();
            return 0;
        }
        for(bool legacy : {false, true}) {
            layout(legacy);
            transfers();
        }
        layout(true);
        readableNames = false;
        transfers();
        layout(true);
        for(auto& descriptor : descriptors) descriptor.iInterface = 0;
        transfers();

        staleInput({}, 0);
        staleInput({16, 64 * 1024, 100}, 0);
        staleInput({16}, LIBUSB_ERROR_PIPE);
        staleInput({}, LIBUSB_ERROR_IO);
        largeGateTransfer();

        unsigned char data[16]{};
        layout(true);
        names[1] = "Unrelated debug function";
        require(usbPlatformGateRead("1.10", data, sizeof(data), 10) != 0, "Legacy numbering overrode a different interface name");
        layout();
        endpoints[1][1].bmAttributes = LIBUSB_TRANSFER_TYPE_INTERRUPT;
        require(usbPlatformGateRead("1.10", data, sizeof(data), 10) != 0, "Gate accepted an interface without bulk OUT");
        layout();
        shortTransfer = true;
        require(usbPlatformGateRead("1.10", data, sizeof(data), 10) == LIBUSB_ERROR_IO, "Short Gate read reported success");
        require(usbPlatformGateWrite("1.10", data, sizeof(data), 10) == LIBUSB_ERROR_IO, "Short Gate write reported success");
        layout();
        failOpen = true;
        require(usbPlatformGateRead("1.10", data, sizeof(data), 10) != 0, "Failed open reported success");
        for(auto reply : {DiscoveryReply::Valid, DiscoveryReply::ShortRequest, DiscoveryReply::ShortHeader,
                          DiscoveryReply::ShortPayload, DiscoveryReply::Error, DiscoveryReply::ApplicationError, DiscoveryReply::Empty,
                          DiscoveryReply::Truncated, DiscoveryReply::Oversized}) {
            layout();
            discoveryReply = reply;
            require(discovered() == (reply == DiscoveryReply::Valid ? 1u : 0u), "Discovery accepted an incomplete or invalid response");
            require(resets == (reply == DiscoveryReply::Valid || reply == DiscoveryReply::ApplicationError ? 0 : 1), "Wrong discovery recovery");
        }
        for(bool legacy : {false, true}) {
            layout(legacy);
            XLinkGateTransaction* transaction = nullptr;
            require(usbPlatformGateBegin("1.10", &transaction) == 0, "Transaction open failed");
            require(usbPlatformGateTransactionWrite(transaction, data, sizeof(data), 10) == 0, "Transaction write failed");
            XLinkGateTransaction* second = nullptr;
            const auto secondSince = std::chrono::steady_clock::now();
            require(usbPlatformGateBegin("1.10", &second) == LIBUSB_ERROR_BUSY && second == nullptr, "Another client interleaved an exchange");
            require(std::chrono::steady_clock::now() - secondSince < std::chrono::seconds(1), "A transaction waited for this process's own");
            require(discovered() == 0, "Discovery entered an active transaction");
            require(resets == 0, "Failed claim reset another client's transaction");
            require(usbPlatformGateTransactionRead(transaction, data, sizeof(data), 10) == 0 && data[0] == 0x5a, "Transaction lost its response");
            require(usbPlatformGateEnd(transaction, XLINK_GATE_COMPLETE) == 0 && resets == 0, "Complete exchange reset endpoints");
            require(usbPlatformGateBegin("1.10", &second) == 0, "Completed transaction retained claim");
            require(usbPlatformGateEnd(second, XLINK_GATE_ABORTED) == 0 && resets == 0, "Unused transaction reset endpoints");
        }
        layout();
        XLinkGateTransaction* transaction = nullptr;
        require(usbPlatformGateBegin("1.10", &transaction) == 0, "Failed to open aborted exchange");
        require(usbPlatformGateTransactionWrite(transaction, data, sizeof(data), 10) == 0, "Failed to send abandoned request");
        require(usbPlatformGateEnd(transaction, XLINK_GATE_ABORTED) == 0 && resets == 1, "Abandoned exchange did not recover");
        layout();
        require(usbPlatformGateBegin("1.10", &transaction) == 0, "Failed to open transfer failure exchange");
        transferError = LIBUSB_ERROR_TIMEOUT;
        resetError = LIBUSB_ERROR_NOT_SUPPORTED;
        require(usbPlatformGateTransactionRead(transaction, data, sizeof(data), 10) == LIBUSB_ERROR_TIMEOUT, "Transfer error changed");
        require(usbPlatformGateEnd(transaction, XLINK_GATE_ABORTED) == LIBUSB_ERROR_TIMEOUT && resets == 1, "Reset failure hid the transfer error");
        layout();
        require(usbPlatformGateBegin("1.10", &transaction) == 0, "Failed to open the first thread's exchange");
        XLinkGateTransaction* waited = nullptr;
        int waitedResult = LIBUSB_ERROR_OTHER;
        std::thread waiter([&] { waitedResult = usbPlatformGateBegin("1.10", &waited); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        require(usbPlatformGateEnd(transaction, XLINK_GATE_COMPLETE) == 0, "The first thread's exchange did not close");
        waiter.join();
        require(waitedResult == 0 && claimAttempts > 2, "A thread did not wait for another thread's exchange");
        require(usbPlatformGateEnd(waited, XLINK_GATE_COMPLETE) == 0, "The waited exchange did not close");
        layout();
        claimError = LIBUSB_ERROR_BUSY;
        claimErrors = 3;  // another process holds the Gate interface for a moment
        require(usbPlatformGateBegin("1.10", &transaction) == 0 && claimAttempts == 4 && resets == 0, "Claim did not wait for another process");
        require(usbPlatformGateEnd(transaction, XLINK_GATE_COMPLETE) == 0, "Waited claim did not close");
        layout();
        claimError = LIBUSB_ERROR_BUSY;
        claimErrors = -1;  // and keeps it
        const auto busySince = std::chrono::steady_clock::now();
        require(usbPlatformGateBegin("1.10", &transaction) == LIBUSB_ERROR_BUSY && transaction == nullptr && resets == 0, "Failed claim leaked or reset");
        require(std::chrono::steady_clock::now() - busySince < std::chrono::seconds(7), "Claim wait was not bounded");
        layout();
        failOpen = true;
        require(usbPlatformGateBegin("1.10", &transaction) != 0 && transaction == nullptr && resets == 0, "Failed open leaked or reset");
        for(auto reply : {SyncReply::Echo, SyncReply::LateReply, SyncReply::SplitEcho, SyncReply::Retry}) {
            layout(false, reply);
            require(usbPlatformGateBegin("1.10", &transaction) == 0, "SYNC failed to reach the serial barrier");
            require(userWrites == 0, "SYNC replayed a user request");
            require(syncRequests.size() == (reply == SyncReply::Retry ? 2u : 1u), "SYNC used an unexpected attempt count");
            require(resets == (reply == SyncReply::Retry ? 1 : 0), "SYNC reset after a successful short read");
            require(usbPlatformGateTransactionWrite(transaction, data, sizeof(data), 10) == 0 && userWrites == 1, "Synchronized transaction did not send its request");
            require(usbPlatformGateEnd(transaction, XLINK_GATE_COMPLETE) == 0, "Synchronized transaction did not close");
        }
        for(auto reply : {SyncReply::MissingEcho, SyncReply::Timeout, SyncReply::Flood, SyncReply::TrailingData, SyncReply::ShortWrite, SyncReply::ShortHeader}) {
            layout(false, reply);
            require(usbPlatformGateBegin("1.10", &transaction) != 0 && transaction == nullptr, "Incomplete SYNC permitted a user RPC");
            require(userWrites == 0, "Failed SYNC sent a user request");
            const bool timedOut = reply == SyncReply::MissingEcho || reply == SyncReply::Timeout;
            require(syncRequests.size() == (timedOut ? 4u : reply == SyncReply::ShortHeader ? 0u : 1u), "SYNC retry bound failed");
            require(resets == (timedOut ? 4 : 0), "SYNC reset without an input error");
            if(reply == SyncReply::Flood) require(syncReadCount == 256, "SYNC discard bound failed");
        }
        layout(false, SyncReply::Timeout);
        resetError = LIBUSB_ERROR_NOT_SUPPORTED;
        require(usbPlatformGateBegin("1.10", &transaction) == LIBUSB_ERROR_TIMEOUT && transaction == nullptr, "SYNC reset failure hid the input error");
        require(syncRequests.size() == 1 && resets == 1 && userWrites == 0, "SYNC continued after failed recovery");
        layout();
        syncReply = SyncReply::Echo;
        require(usbPlatformGateBegin("1.10", &transaction) == 0, "Legacy transaction failed");
        require(usbPlatformGateTransactionWrite(transaction, data, sizeof(data), 10) == 0 && userWrites == 1 && syncRequests.empty(), "Protocol zero acquired a SYNC requirement");
        require(usbPlatformGateEnd(transaction, XLINK_GATE_COMPLETE) == 0, "Legacy transaction close failed");
        layout(false, SyncReply::Echo);
        discoveryReply = DiscoveryReply::Valid;
        require(discovered() == 1 && syncRequests.size() == 1 && userWrites == 1, "Discovery crossed the wrong barrier");
        layout(false, SyncReply::Timeout);
        require(discovered() == 0, "Discovery ignored a missing SYNC");
        require(userWrites == 0 && syncRequests.size() == 4, "Discovery sent a request before synchronization");
        layout();
        descriptors[1].bInterfaceProtocol = 1;
        require(usbPlatformGateWrite("1.10", data, sizeof(data), 10) == 0, "Legacy chunk write failed on a capable interface");
        require(usbPlatformGateRead("1.10", data, sizeof(data), 10) == 0 && data[0] == 0x5a && syncRequests.empty(), "Legacy chunks synchronized between header and body");
        layout();
        descriptors[1].bInterfaceProtocol = 2;
        require(usbPlatformGateBegin("1.10", &transaction) == LIBUSB_ERROR_NOT_SUPPORTED && transaction == nullptr && resets == 0, "Unknown Gate protocol was accepted");
        checkReleased();
        std::cout << "USB named interfaces, legacy layouts, endpoint selection and error cleanup passed\n";
        return 0;
    } catch(const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
