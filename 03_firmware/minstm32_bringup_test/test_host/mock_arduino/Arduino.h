#pragma once
#include <stddef.h>
#include <stdint.h>

// Minimal host-test stub for Arduino pin constants & Stream interface
#ifndef PC11
#define PC11 43u
#endif
#ifndef PC12
#define PC12 44u
#endif

class Stream {
public:
    virtual ~Stream() = default;
    virtual size_t write(const uint8_t* buf, size_t len) = 0;
    virtual int available() { return 0; }
    virtual int read() { return -1; }
};
