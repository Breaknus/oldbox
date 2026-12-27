#pragma once

#include "cpu_jit_host.hpp"
#include "cpu_jit_emit.hpp"
#include <cstddef>
#include <memory>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace oldbox::jit {

// One bounded executable area per CpuJit, owned by its CPU thread. Publish
// and recycle only when no generated frame is executing. The caller must
// invalidate its cached references before recycling/releasing the region
// (also after a failed publish, which may have changed page protection).
class ExecutableArena {
public:
    static constexpr size_t capacity = 32 * 1024 * 1024;

    ExecutableArena();
    ~ExecutableArena();
    ExecutableArena(const ExecutableArena&) = delete;
    ExecutableArena& operator=(const ExecutableArena&) = delete;

    bool available() const { return base_ != nullptr; }
    bool needs_recycle(size_t bytes, const UnwindInfo& unwind) const;
    bool rewind();
    void release();
    u8* publish(std::span<const u8> code, const UnwindInfo& unwind);

private:
    u8* base_ = nullptr;
    size_t used_ = 0;
    size_t page_size_ = 0;
    static constexpr size_t align4(size_t bytes) { return (bytes + 3) & ~size_t(3); }
    static size_t footprint(size_t bytes, const UnwindInfo& unwind);
    bool valid_page_size() const { return page_size_ && capacity % page_size_ == 0; }
#ifdef _WIN32
    // Bounded unwind metadata, independent of the evictable guest cache.
    // Windows 8+ supports growth in address order; one stable table avoids
    // registering/unregistering tens of thousands of individual functions.
    static constexpr DWORD max_functions = 65536;
    std::unique_ptr<RUNTIME_FUNCTION[]> functions_;
    PVOID table_ = nullptr;
    DWORD function_count_ = 0;

    using AddTable = DWORD (NTAPI*)(PVOID*, PRUNTIME_FUNCTION, DWORD, DWORD, ULONG_PTR, ULONG_PTR);
    using GrowTable = VOID (NTAPI*)(PVOID, DWORD);
    using DeleteTable = VOID (NTAPI*)(PVOID);
    AddTable add_table_ = nullptr;
    GrowTable grow_table_ = nullptr;
    DeleteTable delete_table_ = nullptr;

    bool load_table_api();
    bool register_table();
    void unregister_table();
#endif
};

} // namespace oldbox::jit
