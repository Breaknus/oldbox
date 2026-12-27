#include "cpu_jit_host.hpp"

#if defined(OLDBOX_NATIVE_JIT)
#include "cpu_jit_memory.hpp"
#include <cstring>
#include <new>

#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#if defined(OLDBOX_JIT_A64)
#include <pthread.h>
#endif
#endif
#endif

namespace oldbox::jit {

#if defined(__APPLE__) && defined(OLDBOX_JIT_A64)
namespace {
struct JitWrite {
    void* destination;
    const u8* source;
    size_t bytes;
};

int write_code(void* opaque) noexcept {
    const auto& write = *static_cast<const JitWrite*>(opaque);
    std::memcpy(write.destination, write.source, write.bytes);
    return 0;
}
PTHREAD_JIT_WRITE_ALLOW_CALLBACKS_NP(write_code);
} // namespace
#endif

ExecutableArena::ExecutableArena() {
#if defined(__APPLE__) && defined(OLDBOX_JIT_A64)
    if (__builtin_available(macOS 11.4, *)) {
        if (!pthread_jit_write_protect_supported_np()) return;
        void* region = mmap(nullptr, capacity, PROT_READ | PROT_WRITE | PROT_EXEC,
                            MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (region != MAP_FAILED) base_ = static_cast<u8*>(region);
    }
#elif defined(_WIN32)
    SYSTEM_INFO system_info{};
    GetSystemInfo(&system_info);
    page_size_ = system_info.dwPageSize;
    if (!valid_page_size()) return;
    base_ = static_cast<u8*>(VirtualAlloc(nullptr, capacity, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!base_) return;
    functions_.reset(new (std::nothrow) RUNTIME_FUNCTION[max_functions]);
    if (!functions_ || !load_table_api() || !register_table()) release();
#else
    const long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return;
    page_size_ = size_t(page_size);
    if (!valid_page_size()) return;
#if defined(__APPLE__)
    constexpr int flags = MAP_PRIVATE | MAP_ANON | MAP_JIT;
#else
    constexpr int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#endif
    void* region = mmap(nullptr, capacity, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (region != MAP_FAILED) base_ = static_cast<u8*>(region);
#endif
}

ExecutableArena::~ExecutableArena() { release(); }

bool ExecutableArena::needs_recycle(size_t bytes, const UnwindInfo& unwind) const {
    if (bytes > capacity || unwind.data.size() > capacity - bytes) return true;
#ifdef _WIN32
    if (function_count_ == max_functions) return true;
#endif
    return footprint(bytes, unwind) > capacity - used_;
}

bool ExecutableArena::rewind() {
    if (!base_) return false;
#ifdef _WIN32
    // The table records monotonically increasing code offsets. Remove
    // it before overwriting code or unwind records and register anew.
    unregister_table();
    if (!register_table()) {
        release();
        return false;
    }
#endif
    used_ = 0;
    return true;
}

void ExecutableArena::release() {
#ifdef _WIN32
    unregister_table();
    functions_.reset();
    if (base_) VirtualFree(base_, 0, MEM_RELEASE);
#else
    if (base_) munmap(base_, capacity);
#endif
    base_ = nullptr;
    used_ = 0;
}

u8* ExecutableArena::publish(std::span<const u8> code, const UnwindInfo& unwind) {
    if (!base_ || code.empty() || needs_recycle(code.size(), unwind)) return nullptr;
#ifdef _WIN32
#if defined(OLDBOX_JIT_X64)
    if (unwind.data.empty()) return nullptr;
#else
    if (!unwind.packed) return nullptr;
#endif
#endif
    const size_t bytes = footprint(code.size(), unwind);
    u8* destination = base_ + used_;
#if defined(__APPLE__) && defined(OLDBOX_JIT_A64)
    if (__builtin_available(macOS 11.4, *)) {
        JitWrite write{destination, code.data(), code.size()};
        if (pthread_jit_write_with_callback_np(write_code, &write) != 0) return nullptr;
        sys_icache_invalidate(destination, code.size());
    } else return nullptr;
#else
    // Adjacent blocks can share a page. While writing, the affected
    // pages are RW (never RWX); after sealing they're RX. No generated
    // frame can run until the entire range is RX and its I-cache clean.
    const size_t first = used_ / page_size_ * page_size_;
    const size_t last = (used_ + bytes + page_size_ - 1) / page_size_ * page_size_;
    u8* pages = base_ + first;
    const size_t page_bytes = last - first;
#ifdef _WIN32
    DWORD previous;
    if (!VirtualProtect(pages, page_bytes, PAGE_READWRITE, &previous)) return nullptr;
#else
    if (mprotect(pages, page_bytes, PROT_READ | PROT_WRITE) != 0) return nullptr;
#endif
    std::memcpy(destination, code.data(), code.size());
#ifdef _WIN32
    const size_t unwind_offset = align4(code.size());
    if (!unwind.data.empty())
        std::memcpy(destination + unwind_offset, unwind.data.data(), unwind.data.size());
    if (!VirtualProtect(pages, page_bytes, PAGE_EXECUTE_READ, &previous) ||
        !FlushInstructionCache(GetCurrentProcess(), destination, code.size())) return nullptr;
    auto& function = functions_[function_count_];
    function.BeginAddress = DWORD(used_);
#if defined(OLDBOX_JIT_X64)
    function.EndAddress = DWORD(used_ + code.size());
    function.UnwindData = DWORD(used_ + unwind_offset);
#else
    function.UnwindData = unwind.packed;
#endif
    grow_table_(table_, ++function_count_);
#else
    if (mprotect(pages, page_bytes, PROT_READ | PROT_EXEC) != 0) return nullptr;
#if defined(__APPLE__)
    sys_icache_invalidate(destination, code.size());
#else
    __builtin___clear_cache(reinterpret_cast<char*>(destination),
                            reinterpret_cast<char*>(destination + code.size()));
#endif
#endif
#endif
    used_ += bytes;
    return destination;
}

size_t ExecutableArena::footprint(size_t bytes, const UnwindInfo& unwind) {
#ifdef _WIN32
    return align4(bytes) + align4(unwind.data.size());
#else
    (void)unwind;
    return align4(bytes);
#endif
}

#ifdef _WIN32
bool ExecutableArena::load_table_api() {
    // Resolve the Windows 8+ APIs explicitly so unavailable APIs or
    // dynamic-code policy rejection can fall back to the interpreter.
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    add_table_ = reinterpret_cast<AddTable>(GetProcAddress(ntdll, "RtlAddGrowableFunctionTable"));
    grow_table_ = reinterpret_cast<GrowTable>(GetProcAddress(ntdll, "RtlGrowFunctionTable"));
    delete_table_ = reinterpret_cast<DeleteTable>(GetProcAddress(ntdll, "RtlDeleteGrowableFunctionTable"));
    return add_table_ && grow_table_ && delete_table_;
}
bool ExecutableArena::register_table() {
    const auto base = reinterpret_cast<ULONG_PTR>(base_);
    PVOID table = nullptr;
    if (add_table_(&table, functions_.get(), 0, max_functions, base, base + capacity) != 0 || !table) return false;
    table_ = table;
    return true;
}
void ExecutableArena::unregister_table() {
    if (table_) delete_table_(table_);
    table_ = nullptr;
    function_count_ = 0;
}
#endif

} // namespace oldbox::jit
#endif
