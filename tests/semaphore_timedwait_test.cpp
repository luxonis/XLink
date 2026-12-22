#undef NDEBUG
#include <cassert>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <initializer_list>

#include "XLink/XLinkSemaphore.h"

static timespec deadlineIn(std::chrono::milliseconds offset) {
    using namespace std::chrono;
    const auto deadline = duration_cast<nanoseconds>((system_clock::now() + offset).time_since_epoch()).count();
    timespec ts{};
    ts.tv_sec = static_cast<decltype(ts.tv_sec)>(deadline / 1000000000);
    ts.tv_nsec = static_cast<decltype(ts.tv_nsec)>(deadline % 1000000000);
    return ts;
}

int main() {
    using namespace std::chrono;

    XLink_sem_t sem;
    assert(XLink_sem_init(&sem, 0, 0) == 0);

    for(const auto offset : {milliseconds(-1), milliseconds(-2), milliseconds(-1500), milliseconds(0), milliseconds(50)}) {
        const auto deadline = deadlineIn(offset);
        const auto start = steady_clock::now();
        assert(XLink_sem_timedwait(&sem, &deadline) != 0);
        assert(errno == ETIMEDOUT);
        assert(steady_clock::now() - start < seconds(5));
    }

    assert(XLink_sem_post(&sem) == 0);
    const auto past = deadlineIn(milliseconds(-2));
    assert(XLink_sem_timedwait(&sem, &past) == 0);

    assert(XLink_sem_destroy(&sem) == 0);
    return 0;
}
