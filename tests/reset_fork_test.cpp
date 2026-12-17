#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "XLink/XLink.h"

namespace {

constexpr int NUM_FORKS = 50;
constexpr int CONNECT_ATTEMPTS = 500;
constexpr unsigned int CHILD_TIMEOUT_S = 10;
constexpr unsigned int SERVER_TIMEOUT_S = 30;

char address[] = "127.0.0.1";

XLinkHandler_t makeHandler() {
    XLinkHandler_t handler = {};
    handler.devicePath = address;
    handler.protocol = X_LINK_TCP_IP;
    return handler;
}

int runServer() {
    alarm(SERVER_TIMEOUT_S);
    XLinkGlobalHandler_t globalHandler = {};
    XLinkInitialize(&globalHandler);
    auto handler = makeHandler();
    XLinkServer(&handler, "reset_fork_test", X_LINK_BOOTED, X_LINK_MYRIAD_X);
    pause();
    return 0;
}

pid_t startServer(const char* self) {
    const pid_t server = fork();
    if(server == 0) {
        execl(self, self, "server", static_cast<char*>(nullptr));
        _exit(1);
    }
    return server;
}

bool connectAndReset(const char* self, pid_t& server) {
    server = startServer(self);
    auto handler = makeHandler();
    for(int i = 0; i < CONNECT_ATTEMPTS; i++) {
        usleep(10000);
        if(XLinkConnect(&handler) == X_LINK_SUCCESS) {
            XLinkResetRemoteTimeout(handler.linkId, 2000);
            return true;
        }
    }
    return false;
}

void stopServer(pid_t server) {
    kill(server, SIGKILL);
    waitpid(server, nullptr, 0);
}

}

int main(int argc, char** argv) {
    if(argc > 1 && strcmp(argv[1], "server") == 0) return runServer();

    XLinkGlobalHandler_t globalHandler = {};
    XLinkInitialize(&globalHandler);

    for(int i = 0; i < NUM_FORKS; i++) {
        pid_t server = -1;
        const bool reset = connectAndReset(argv[0], server);
        const pid_t child = fork();
        if(child == 0) {
            kill(server, SIGKILL);
            alarm(CHILD_TIMEOUT_S);
            pid_t childServer = -1;
            const bool childReset = connectAndReset(argv[0], childServer);
            stopServer(childServer);
            _exit(childReset ? 0 : 1);
        }
        int status = 0;
        waitpid(child, &status, 0);
        stopServer(server);
        if(!reset || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("fork %d: parent reset %d, child status 0x%x\n", i, reset, status);
            return 1;
        }
    }
    return 0;
}
