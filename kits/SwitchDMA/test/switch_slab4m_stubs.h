// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host stand-ins for kits/SwitchDMA/SwitchSlab4M.cpp, SwitchDMABuffer.cpp, and SwitchDMAPages.cpp.
#ifndef SWITCH_TEST_SWITCH_SLAB4M_STUBS_H
#define SWITCH_TEST_SWITCH_SLAB4M_STUBS_H

#include "dcache_recorder.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

using IOByteCount = uint64_t;
using IOOptionBits = uint32_t;
using IOReturn = int;
using addr64_t = uint64_t;
using mach_vm_size_t = uint64_t;
using mach_vm_address_t = uint64_t;
using vm_size_t = uint64_t;
using vm_offset_t = uint64_t;
using task_t = void *;

constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNoResources = 0x2be;
constexpr IOOptionBits kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 0x10, kIOMemoryMapperNone = 0x800,
                       kIOMemoryKernelUserShared = 0x2000, kIOMapCacheMask = 0x700, kIOMapInhibitCache = 0x100,
                       kIOMapWriteCombineCache = 0x400;
constexpr uint64_t PAGE_SIZE = 16384;
inline task_t kernel_task = nullptr;

inline void bzero(void *p, size_t n)
{
    std::memset(p, 0, n);
}

#define IONew(type, count)             static_cast<type *>(std::calloc((count), sizeof(type)))
#define IODelete(pointer, type, count) std::free(pointer)

struct SwitchSlabSegment {
    uint64_t pa, length;
};

struct SwitchSlabModel {
    bool failContiguous = false;
    bool failScattered = false;
    bool failPrepare = false;
    uint64_t nextContigPa = 0x80000000ULL;
    uint64_t contigStep = 4ULL << 20;
    uint64_t contiguousLength = ~0ULL;
    uint64_t extraCapacity = 0;
    std::vector<SwitchSlabSegment> scatteredSegments;
    IOOptionBits lastContigOptions = 0;
    uint64_t lastContigMask = 0;
    IOOptionBits lastScatteredOptions = 0;
    unsigned contigCalls = 0, scatteredCalls = 0;
    int live = 0, prepared = 0;
};

inline SwitchSlabModel gSlab;

class IOMemoryDescriptor {
public:
    virtual ~IOMemoryDescriptor() = default;

    virtual uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) = 0;
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits options, mach_vm_size_t capacity,
                                                            mach_vm_address_t mask)
    {
        ++gSlab.contigCalls;
        gSlab.lastContigOptions = options;
        gSlab.lastContigMask = mask;
        if (gSlab.failContiguous)
            return nullptr;
        const size_t total = static_cast<size_t>(capacity + gSlab.extraCapacity);
        auto *md = new IOBufferMemoryDescriptor;
        md->bytes_ = static_cast<uint8_t *>(std::malloc(total));
        std::memset(md->bytes_, 0xa5, total);
        md->capacity_ = total;
        md->requested_ = capacity;
        md->contiguous_ = true;
        md->pa_ = gSlab.nextContigPa;
        md->contigLen_ = gSlab.contiguousLength;
        gSlab.nextContigPa += gSlab.contigStep;
        ++gSlab.live;
        return md;
    }

    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits options, vm_size_t capacity,
                                                       vm_offset_t alignment)
    {
        ++gSlab.scatteredCalls;
        gSlab.lastScatteredOptions = options;
        if (gSlab.failScattered)
            return nullptr;
        const vm_size_t allocCapacity = alignment ? ((capacity + alignment - 1) & ~(alignment - 1)) : capacity;
        auto *md = new IOBufferMemoryDescriptor;
        md->bytes_ = static_cast<uint8_t *>(std::malloc(allocCapacity));
        std::memset(md->bytes_, 0xa5, allocCapacity);
        md->capacity_ = allocCapacity;
        md->requested_ = allocCapacity;
        md->contiguous_ = false;
        md->segments_ = gSlab.scatteredSegments.empty() ? std::vector<SwitchSlabSegment>{{0x91001000ULL, allocCapacity}}
                                                        : gSlab.scatteredSegments;
        ++gSlab.live;
        return md;
    }

    vm_size_t getCapacity() const
    {
        return capacity_;
    }

    IOReturn prepare()
    {
        if (gSlab.failPrepare)
            return kIOReturnNoResources;
        ++gSlab.prepared;
        return kIOReturnSuccess;
    }

    IOReturn complete()
    {
        --gSlab.prepared;
        return kIOReturnSuccess;
    }

    uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (contiguous_) {
            *length = contigLen_ < requested_ ? contigLen_ : requested_ - offset;
            return pa_ + offset;
        }
        uint64_t at = 0;
        for (const SwitchSlabSegment &s : segments_) {
            if (offset < at + s.length) {
                *length = s.length - (offset - at);
                return s.pa + (offset - at);
            }
            at += s.length;
        }
        *length = 0;
        return 0;
    }

    void *getBytesNoCopy()
    {
        return bytes_;
    }

    void release()
    {
        --gSlab.live;
        std::free(bytes_);
        delete this;
    }

private:
    uint8_t *bytes_ = nullptr;
    vm_size_t capacity_ = 0, requested_ = 0;
    bool contiguous_ = false;
    uint64_t pa_ = 0, contigLen_ = 0;
    std::vector<SwitchSlabSegment> segments_;
};

#endif
