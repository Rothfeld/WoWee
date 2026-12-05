#pragma once

#include "network/net_platform.hpp"
#include <chrono>
#include <cstdint>
#include <thread>

namespace wowee::test {

inline bool sendAllBlocking(socket_t fd, const uint8_t* data, size_t len) {
    size_t sentTotal = 0;
    while (sentTotal < len) {
        ssize_t n = wowee::net::portableSend(fd, data + sentTotal, len - sentTotal);
        if (n <= 0) {
            int err = wowee::net::lastError();
            if (n < 0 && wowee::net::isWouldBlock(err)) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                continue;
            }
            return false;
        }
        sentTotal += static_cast<size_t>(n);
    }
    return true;
}

inline bool recvExactBlocking(socket_t fd, uint8_t* out, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = wowee::net::portableRecv(fd, out + got, len - got);
        if (n <= 0) {
            int err = wowee::net::lastError();
            if (n < 0 && wowee::net::isWouldBlock(err)) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                continue;
            }
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

} // namespace wowee::test
