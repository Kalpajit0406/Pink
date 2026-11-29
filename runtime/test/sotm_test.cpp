#include <cassert>
#include <cstdio>
#include <cwchar>  // std::wcscmp (item 5 provenance path check)
#include <iostream>
#include "../src/sotm_accounting.h"
#include "../src/sotm_budget.h"
#include "../src/sotm_page_table.h"

int main() {
    std::printf("[test] Running SOTM unit tests...\n");

    // 1. Test Accounting
    auto& acc = leonida::sotm::Accounting::instance();
    acc.track_alloc(leonida::sotm::Category::TextureVram, 1024 * 1024 * 64); // 64 MB
    acc.track_alloc(leonida::sotm::Category::GuestHeapCommitted, 1024 * 1024 * 128); // 128 MB

    assert(acc.get_bytes(leonida::sotm::Category::TextureVram) == 1024 * 1024 * 64);
    assert(acc.get_bytes(leonida::sotm::Category::GuestHeapCommitted) == 1024 * 1024 * 128);

    acc.track_free(leonida::sotm::Category::TextureVram, 1024 * 1024 * 32);
    assert(acc.get_bytes(leonida::sotm::Category::TextureVram) == 1024 * 1024 * 32);

    leonida::VramBudget budget;
    budget.available = true;
    budget.local_usage = 1024 * 1024 * 1000;
    budget.local_budget = 1024 * 1024 * 6000;
    budget.shared_usage = 0;

    std::string json = acc.to_json(1.0, budget);
    assert(json.find("\"texture_vram\":32") != std::string::npos);
    assert(json.find("\"guest_heap_committed\":128") != std::string::npos);

    // 1b. Test symmetric VkDeviceMemory tracking across ShadowBuffers / HostImports
    acc.track_vk_alloc(0x1001, leonida::sotm::Category::ShadowBuffers, 1024 * 1024 * 48);
    acc.track_vk_alloc(0x1002, leonida::sotm::Category::HostImports, 1024 * 1024 * 12);
    acc.track_evict(1024 * 1024 * 4);
    acc.track_decommit(1024 * 1024 * 8);
    acc.track_mip_cap(1024 * 1024 * 16);
    assert(acc.get_bytes(leonida::sotm::Category::ShadowBuffers) == 1024 * 1024 * 48);
    assert(acc.get_bytes(leonida::sotm::Category::HostImports) == 1024 * 1024 * 12);
    acc.track_vk_free(0x1001);
    acc.track_vk_free(0x1001);  // idempotent double-free guard
    acc.track_vk_free(0x1002);
    assert(acc.get_bytes(leonida::sotm::Category::ShadowBuffers) == 0);
    assert(acc.get_bytes(leonida::sotm::Category::HostImports) == 0);
    std::string json_ops = acc.to_json(2.0, budget);
    assert(json_ops.find("\"shadow_buffers\":0") != std::string::npos);
    assert(json_ops.find("\"evictions\":1") != std::string::npos);
    assert(json_ops.find("\"decommits\":1") != std::string::npos);
    assert(json_ops.find("\"mip_capped\":1") != std::string::npos);
    std::printf("[test] Accounting passed. JSON: %s\n", json_ops.c_str());

    // 2. Test Page Table
    auto& pt = leonida::sotm::PageTable::instance();
    uintptr_t test_addr = 0x140000000; // Guest base
    size_t test_size = 64 * 1024 * 4; // 4 pages = 256 KiB

    pt.set_range(test_addr, test_size, leonida::sotm::PageState::HostOnly, leonida::sotm::AllocClass::UploadOnce);
    auto* p0 = pt.get_page(test_addr);
    assert(p0 != nullptr);
    assert(p0->state == leonida::sotm::PageState::HostOnly);
    assert(p0->cls == leonida::sotm::AllocClass::UploadOnce);

    // Transition to BothClean on GPU upload
    pt.mark_gpu_upload(test_addr, test_size, 42);
    p0 = pt.get_page(test_addr);
    assert(p0->state == leonida::sotm::PageState::BothClean);
    assert(p0->lastUseFrame == 42);

    // Record provenance
    uint32_t pidx = pt.record_provenance(test_addr, test_size, 101, 0x50000, 0x10000, 2);
    assert(pidx == 0);
    const auto* prov = pt.get_provenance(test_addr);
    assert(prov != nullptr);
    assert(prov->file_id == 101);
    assert(prov->offset == 0x50000);
    assert(prov->codec == 2);

    // Transition to BothDirty on CPU write
    pt.mark_cpu_write(test_addr, 64 * 1024);
    p0 = pt.get_page(test_addr);
    assert(p0->state == leonida::sotm::PageState::BothDirty);
    assert(pt.get_provenance(test_addr) == nullptr); // Invalidate provenance on write

    auto stats = pt.collect_stats();
    assert(stats.both_dirty == 1);
    assert(stats.both_clean == 3);

    // Budget pressure & adaptive mip ceiling tests
    leonida::sotm::BudgetConfig bcfg{};
    bcfg.max_vram_bytes = 5000ull << 20;
    bcfg.max_host_ram_bytes = 16000ull << 20;
    bcfg.mip_max_normal = 1024;
    leonida::VramBudget vb{};
    vb.available = true;
    vb.local_budget = 6000ull << 20;  // min(5000, 6000) = 5000 MB effective
    vb.local_usage = 2000ull << 20;
    assert(leonida::sotm::evaluate_pressure(vb, 8000ull << 20, bcfg) == leonida::sotm::PressureTier::Normal);
    vb.local_usage = 3600ull << 20;  // 72%
    assert(leonida::sotm::evaluate_pressure(vb, 8000ull << 20, bcfg) == leonida::sotm::PressureTier::Elevated);
    vb.local_usage = 4300ull << 20;  // 86%
    assert(leonida::sotm::evaluate_pressure(vb, 8000ull << 20, bcfg) == leonida::sotm::PressureTier::Critical);
    vb.local_usage = 2000ull << 20;
    assert(leonida::sotm::evaluate_pressure(vb, 15500ull << 20, bcfg) == leonida::sotm::PressureTier::OverBudget);

    // Render-target reserve (2.3): the reserve is counted as used, so the tier rises before the live usage
    // alone would move it. 2000 MB live is Normal on its own; with a 1888 MB reserve it is Elevated.
    leonida::sotm::BudgetConfig rcfg = bcfg;
    rcfg.rt_reserve_bytes = 1888ull << 20;
    vb.local_usage = 2000ull << 20;
    assert(leonida::sotm::evaluate_pressure(vb, 8000ull << 20, rcfg) == leonida::sotm::PressureTier::Elevated);
    rcfg.rt_reserve_bytes = 0;
    assert(leonida::sotm::evaluate_pressure(vb, 8000ull << 20, rcfg) == leonida::sotm::PressureTier::Normal);

    assert(leonida::sotm::choose_first_mip(4096, 4096, 13, leonida::sotm::PressureTier::Normal, 1024) == 2);
    assert(leonida::sotm::choose_first_mip(4096, 4096, 13, leonida::sotm::PressureTier::Elevated, 1024) == 3);
    assert(leonida::sotm::choose_first_mip(4096, 4096, 13, leonida::sotm::PressureTier::Critical, 1024) == 4);
    assert(leonida::sotm::choose_first_mip(4096, 4096, 13, leonida::sotm::PressureTier::OverBudget, 1024) == 5);
    assert(leonida::sotm::choose_first_mip(4096, 4096, 1, leonida::sotm::PressureTier::OverBudget, 1024) == 0);

    // Phase 3 single-owner handoff, 64-bit tag isolation, and >= 3 fault ColdShared hysteresis
    const uintptr_t p3_addr = 0x200000000ULL;
    const uintptr_t p3_alias = p3_addr + (1ULL << 36);  // differs only in bit 36 (previous collision point)
    pt.record_provenance(p3_addr, 64 * 1024, 7, 0x1000, 0x1000, 1);
    // (2.7) A page that was never uploaded may not be decommitted: can_decommit requires BothClean, and
    // record_provenance alone does not make it so. Only the recorded upload does.
    assert(!pt.can_decommit(p3_addr, p3_addr + 64 * 1024));
    pt.mark_gpu_upload(p3_addr, 64 * 1024, 1);
    assert(pt.can_decommit(p3_addr, p3_addr + 64 * 1024));
    assert(!pt.can_decommit(p3_alias, p3_alias + 64 * 1024));
    pt.mark_device_only(p3_addr, p3_addr + 64 * 1024);
    assert(pt.is_device_only(p3_addr));
    assert(!pt.is_device_only(p3_alias));
    assert(pt.recommit_on_fault(p3_addr, false));  // write fault: BothDirty, provenance kept
    assert(pt.get_page(p3_addr)->faultCount == 1);
    assert(pt.get_page(p3_addr)->cls != leonida::sotm::AllocClass::ColdShared);
    assert(pt.get_page(p3_addr)->state == leonida::sotm::PageState::BothDirty);
    assert(pt.get_provenance(p3_addr) != nullptr);  // (2.7) the fault no longer destroys the provenance
    pt.record_provenance(p3_addr, 64 * 1024, 7, 0x1000, 0x1000, 1);  // resets faultCount on fresh stream
    assert(pt.get_page(p3_addr)->faultCount == 0);
    pt.mark_gpu_upload(p3_addr, 64 * 1024, 2);
    pt.mark_device_only(p3_addr, p3_addr + 64 * 1024);
    assert(pt.recommit_on_fault(p3_addr, true));  // read fault pins permanently
    assert(pt.get_page(p3_addr)->cls == leonida::sotm::AllocClass::ColdShared);
    assert(pt.get_page(p3_addr)->state == leonida::sotm::PageState::EvictedRestreamable);
    assert(pt.get_provenance(p3_addr) != nullptr);
    assert(!pt.can_decommit(p3_addr, p3_addr + 64 * 1024));
    // (2.7) A re-stream does not defeat the ColdShared hysteresis: the class and the fault history survive it.
    pt.record_provenance(p3_addr, 64 * 1024, 7, 0x1000, 0x1000, 1);
    assert(pt.get_page(p3_addr)->cls == leonida::sotm::AllocClass::ColdShared);
    assert(pt.get_page(p3_addr)->faultCount == 3);
    assert(!pt.can_decommit(p3_addr, p3_addr + 64 * 1024));
    pt.invalidate_range(p3_addr, 64 * 1024);
    assert(!pt.is_device_only(p3_addr));

    // (item 5) Provenance recipe + VEH-safe copy + restream mark. A fresh address so the p3 hysteresis
    // above cannot interfere.
    const uintptr_t p5_addr = 0x300000000ULL;
    const uint64_t p5_options = (1ull << 0) | (1ull << 1) | (1ull << 5);  // zlib + bcpack mode 1 + swizzle 1
    pt.record_provenance(p5_addr, 64 * 1024, 9, 0x2000, 0x800, 1, p5_options, 0x400,
                         L"C:\\game\\pkg\\tex.pack");
    const auto* p5_prov = pt.get_provenance(p5_addr);
    assert(p5_prov != nullptr);
    assert(p5_prov->options == p5_options);
    assert(p5_prov->intermediate_size == 0x400);
    assert(p5_prov->dest_base == p5_addr);
    assert(p5_prov->dest_size == 64 * 1024);
    assert(p5_prov->path_idx != leonida::sotm::kInvalidIndex);
    // A second record with the same path shares the dedup'd path table entry.
    const uintptr_t p5b_addr = 0x300100000ULL;
    pt.record_provenance(p5b_addr, 64 * 1024, 9, 0x3000, 0x800, 1, p5_options, 0x400,
                         L"C:\\game\\pkg\\tex.pack");
    assert(pt.get_provenance(p5b_addr)->path_idx == p5_prov->path_idx);
    // The VEH-safe copy returns the recipe and the path in caller storage; a too-small buffer and an
    // unrecorded address both fail (zeros fallback in the handler).
    leonida::sotm::Provenance copied{};
    wchar_t path_buf[512]{};
    assert(pt.copy_provenance(p5_addr, copied, path_buf, 512));
    assert(copied.options == p5_options && copied.intermediate_size == 0x400);
    assert(std::wcscmp(path_buf, L"C:\\game\\pkg\\tex.pack") == 0);
    wchar_t tiny_buf[4]{};
    assert(!pt.copy_provenance(p5_addr, copied, tiny_buf, 4));
    assert(!pt.copy_provenance(0x310000000ULL, copied, path_buf, 512));
    // mark_restreamed flips EvictedRestreamable -> BothClean only, keeping the ColdShared pin and the
    // provenance; it is a no-op on any other state.
    pt.set_range(p5_addr, 64 * 1024, leonida::sotm::PageState::HostOnly, leonida::sotm::AllocClass::UploadOnce);
    pt.mark_gpu_upload(p5_addr, 64 * 1024, 3);
    pt.mark_device_only(p5_addr, p5_addr + 64 * 1024);
    assert(pt.recommit_on_fault(p5_addr, true));  // read fault: EvictedRestreamable + ColdShared
    assert(pt.get_page(p5_addr)->state == leonida::sotm::PageState::EvictedRestreamable);
    pt.mark_restreamed(p5_addr);
    assert(pt.get_page(p5_addr)->state == leonida::sotm::PageState::BothClean);
    assert(pt.get_page(p5_addr)->cls == leonida::sotm::AllocClass::ColdShared);
    assert(pt.get_provenance(p5_addr) != nullptr);
    pt.mark_restreamed(p5_addr);  // no-op on BothClean
    assert(pt.get_page(p5_addr)->state == leonida::sotm::PageState::BothClean);
    pt.mark_cpu_write(p5_addr, 64 * 1024);
    pt.mark_restreamed(p5_addr);  // no-op on BothDirty
    assert(pt.get_page(p5_addr)->state == leonida::sotm::PageState::BothDirty);

    std::printf("[test] Page table, handoff, and budget pressure tests passed.\n");
    std::printf("[test] All SOTM unit tests passed successfully!\n");
    return 0;
}
