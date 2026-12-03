// The whole of what the guest front end needs from a transport. channel.cpp implements it twice: over
// HyperWin's WDDM adapter in Windows, and over a stand-in (a shared file and a server process) elsewhere.
#pragma once
#include <stdint.h>

struct hwx_channel {
    void *chan = nullptr; // control page and rings, as hwgpu_ring.h lays them out
    uint32_t generation = 0;
    uint32_t slot = 0;
};

// Opens this process's channel; false when there is none.
bool hwx_open(hwx_channel *c);
// Maps the shared area the phone granted (offset and size from HELLO); null on failure.
uint8_t *hwx_map(hwx_channel *c, uint64_t offset, uint64_t size);
