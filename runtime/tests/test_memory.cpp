#include "check.h"
#include "guest_memory.h"
#include <alloc_tracker.h>
#include <runtime.h>

constexpr uint32_t kMemCommit = 0x1000, kMemReserve = 0x2000, kMemDecommit = 0x4000, kMemRelease = 0x8000;

// NtAllocateVirtualMemory(u32* Base, u32* Size, Type, Protect); in/out cells at 0x40300000.
static uint32_t Allocate(uint32_t base, uint32_t size, uint32_t type, uint32_t* status)
{
    GuestStore32(0x40300000, base);
    GuestStore32(0x40300004, size);
    PPCContext ctx{};
    ctx.r3.u64 = 0x40300000;
    ctx.r4.u64 = 0x40300004;
    ctx.r5.u64 = type;
    ctx.r6.u64 = 4;
    __imp__NtAllocateVirtualMemory(ctx, g_base);
    *status = ctx.r3.u32;
    return GuestLoad32(0x40300000);
}

static uint32_t Free(uint32_t base, uint32_t size, uint32_t type)
{
    GuestStore32(0x40300008, base);
    GuestStore32(0x4030000C, size);
    PPCContext ctx{};
    ctx.r3.u64 = 0x40300008;
    ctx.r4.u64 = 0x4030000C;
    ctx.r5.u64 = type;
    __imp__NtFreeVirtualMemory(ctx, g_base);
    return ctx.r3.u32;
}

TEST(decommitted_pages_come_back_zeroed)
{
    TestGuestBase();
    uint32_t st;
    uint32_t a = Allocate(0, 0x20000, kMemReserve, &st);
    CHECK_EQ(st, 0u);
    CHECK(a != 0);
    CHECK_EQ(Allocate(a + 0x1000, 0x1000, kMemCommit, &st), a + 0x1000);
    CHECK_EQ(st, 0u);
    GuestStore32(a + 0x1010, 0xDEADBEEF);
    CHECK_EQ(Free(a + 0x1000, 0x1000, kMemDecommit), 0u);
    Allocate(a + 0x1000, 0x1000, kMemCommit, &st);
    CHECK_EQ(GuestLoad32(a + 0x1010), 0u);
}

TEST(commit_outside_any_allocation_is_refused)
{
    TestGuestBase();
    uint32_t st;
    Allocate(0x7E000000, 0x1000, kMemCommit, &st);
    CHECK_EQ(st, 0xC0000018u); // STATUS_CONFLICTING_ADDRESSES
}

TEST(release_with_zero_size_frees_whole_allocation)
{
    TestGuestBase();
    uint32_t st;
    uint32_t a = Allocate(0, 0x10000, kMemReserve | kMemCommit, &st);
    GuestStore32(a + 0x8000, 7);
    CHECK_EQ(Free(a, 0, kMemRelease), 0u);
    CHECK_EQ(GuestAllocations().SizeOf(a), 0u);
    CHECK_EQ(GuestLoad32(a + 0x8000), 0u);
}

// MEM_LARGE_PAGES (0x20000000) uses 64 KB pages: sizes round up to 64 KB (Xenia semantics).
TEST(large_page_commit_rounds_to_64k)
{
    TestGuestBase();
    uint32_t st;
    uint32_t a = Allocate(0, 0x100000, 0x60002000, &st);
    CHECK_EQ(Allocate(a, 0x87000, 0x60001000, &st), a);
    CHECK_EQ(GuestLoad32(0x40300004), 0x90000u);
    Allocate(0, 0x3001, kMemCommit, &st);
    CHECK_EQ(GuestLoad32(0x40300004), 0x4000u); // 4 KB pages otherwise
}

// Review: MEM_RELEASE must start at the allocation base; an interior address fails, zeroes nothing.
TEST(release_at_interior_address_fails_without_zeroing)
{
    TestGuestBase();
    uint32_t st;
    uint32_t a = Allocate(0, 0x20000, kMemReserve | kMemCommit, &st);
    GuestStore32(a + 0x18000, 5);
    CHECK_EQ(Free(a + 0x10000, 0, kMemRelease), 0xC000009Fu); // STATUS_FREE_VM_NOT_AT_BASE
    CHECK_EQ(GuestLoad32(a + 0x18000), 5u);
    CHECK(GuestAllocations().SizeOf(a) != 0u);
}

// Review: decommit is clamped to its allocation, honors the page offset, and size 0 = rest of it.
TEST(decommit_is_clamped_and_size_zero_means_rest)
{
    TestGuestBase();
    uint32_t st;
    uint32_t a = Allocate(0, 0x10000, kMemReserve | kMemCommit, &st);
    uint32_t b = Allocate(0, 0x10000, kMemReserve | kMemCommit, &st);
    GuestStore32(a + 0x2FF0, 1);
    GuestStore32(a + 0x3000, 2);
    GuestStore32(a + 0xF000, 3);
    GuestStore32(b, 4);
    Free(a + 0x2800, 0x1000, kMemDecommit); // pages 0x2000..0x3FFF
    CHECK_EQ(GuestLoad32(a + 0x2FF0), 0u);
    CHECK_EQ(GuestLoad32(a + 0x3000), 0u);
    Free(a + 0x8000, 0, kMemDecommit);      // rest of a
    CHECK_EQ(GuestLoad32(a + 0xF000), 0u);
    Free(a + 0xF000, 0x20000, kMemDecommit); // runs past a: clamped
    CHECK_EQ(GuestLoad32(b), 4u);
}

// MmQueryStatistics(MM_STATISTICS*): Length must be 104; title use counts against 512 MB.
TEST(query_statistics_reports_pages)
{
    const uint32_t s = 0x40300100;
    PPCContext ctx{};
    GuestStore32(s, 32);
    ctx.r3.u64 = s;
    __imp__MmQueryStatistics(ctx, g_base);
    CHECK_EQ(ctx.r3.u32, 0xC000000Du);
    GuestStore32(s, 104);
    ctx.r3.u64 = s;
    __imp__MmQueryStatistics(ctx, g_base);
    CHECK_EQ(ctx.r3.u32, 0u);
    CHECK_EQ(GuestLoad32(s + 4), 0x20000u);
    CHECK_EQ(GuestLoad32(s + 12), 0x20000u - 0x2000u - 0x1300u - 0x100u); // test allocator: 1 MB
    CHECK_EQ(GuestLoad32(s + 20), 0x100000u);
}

// Gear (dlmalloc) munmap releases a large block only when this query reports base == allocation base == the
// block, committed, region size <= the block size; the old failing stub leaked every freed large block.
TEST(query_virtual_memory_reports_allocation_regions)
{
    TestGuestBase();
    uint32_t st;
    const uint32_t a = Allocate(0, 0x90000, kMemReserve | kMemCommit | 0x20000000, &st); // MEM_LARGE_PAGES
    CHECK_EQ(st, 0u);
    auto query = [](uint32_t addr, uint32_t* out)
    {
        PPCContext ctx{};
        ctx.r3.u64 = addr;
        ctx.r4.u64 = 0x40300100;
        __imp__NtQueryVirtualMemory(ctx, g_base);
        for (int i = 0; i < 7; i++)
            out[i] = GuestLoad32(0x40300100 + i * 4);
        return ctx.r3.u32;
    };
    uint32_t m[7];
    CHECK_EQ(query(a, m), 0u);
    CHECK_EQ(m[0], a);          // BaseAddress
    CHECK_EQ(m[1], a);          // AllocationBase
    CHECK_EQ(m[3], 0x90000u);   // RegionSize
    CHECK_EQ(m[4], 0x1000u);    // MEM_COMMIT
    CHECK_EQ(query(a + 0x12345, m), 0u);
    CHECK_EQ(m[0], a + 0x12000);
    CHECK_EQ(m[1], a);
    CHECK_EQ(m[3], 0x90000u - 0x12000);
    CHECK_EQ(Free(a, 0, kMemRelease), 0u);
    CHECK_EQ(query(a, m), 0u);
    CHECK_EQ(m[4], 0x10000u);   // MEM_FREE
}
