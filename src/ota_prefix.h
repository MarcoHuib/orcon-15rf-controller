#pragma once
#include <stddef.h>
#include <stdint.h>
#include <cstring>
#include <memory>
#include <new>

// An ESP image has to start with its header. Keep the first flash sector
// erased while streaming and checking the signed manifest's image digest.
// The caller erases the entire destination range before the first write.
namespace otap {
class StagedPrefix {
public:
    static constexpr size_t size = 4096;

    bool begin() {
        bytes.reset(new (std::nothrow) uint8_t[size]);
        return bytes != nullptr;
    }
    void discard() { bytes.reset(); }

    template<class Write>
    bool feed(size_t offset, const uint8_t* input, size_t count, Write&& write) {
        if (!bytes) return false;
        if (offset < size) {
            const size_t room = size - offset;
            const size_t held = count < room ? count : room;
            memcpy(bytes.get() + offset, input, held);
            offset += held;
            input += held;
            count -= held;
        }
        return count == 0 || write(offset, input, count);
    }

    // Only after the owner authorization, size, hash and image policy checks.
    template<class Write>
    bool publish(size_t imageSize, Write&& write) {
        const size_t count = imageSize < size ? imageSize : size;
        return bytes && count && write(0, bytes.get(), count);
    }
private:
    std::unique_ptr<uint8_t[]> bytes;
};
}
