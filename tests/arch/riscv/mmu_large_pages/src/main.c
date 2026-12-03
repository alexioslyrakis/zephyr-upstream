/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/ztest.h>
#include <kernel_arch_interface.h>

#define PAGE_SIZE      CONFIG_MMU_PAGE_SIZE
#define MEGAPAGE_SIZE  (PAGE_SIZE * 512U)
#define PGTABLE_LEVELS (IS_ENABLED(CONFIG_RISCV_MMU_SV48) ? 4 : 3)
#define LAST_LEVEL     (PGTABLE_LEVELS - 1)
#define MEGAPAGE_LEVEL (PGTABLE_LEVELS - 2)

/* Level at which the kernel maps an aligned 2 MiB block */
#define BLOCK_LEVEL (IS_ENABLED(CONFIG_RISCV_MMU_LARGE_PAGES) ? MEGAPAGE_LEVEL : LAST_LEVEL)

/* PTE_* bits and PTE_PPN_SHIFT come from <zephyr/arch/riscv/csr.h>. */
#define PPN_MASK GENMASK64(43, 0)

uintptr_t z_riscv_kernel_satp(void);

/* Two megapages of RAM that the kernel image mapping covers with megapages */
static uint8_t buf[2U * MEGAPAGE_SIZE] __aligned(MEGAPAGE_SIZE);

static uint64_t *root_of_satp(uintptr_t satp)
{
	return (uint64_t *)(uintptr_t)((satp & PPN_MASK) * PAGE_SIZE);
}

/*
 * Walk the page tables at @root for @va. Return the level of the leaf PTE and store it in
 * @pte, or return -1 if @va is not mapped.
 */
static int walk(uint64_t *root, uintptr_t va, uint64_t *pte)
{
	uint64_t *table = root;

	for (int level = 0; level < PGTABLE_LEVELS; level++) {
		unsigned int shift = 12U + 9U * (unsigned int)(PGTABLE_LEVELS - 1 - level);
		uint64_t entry = table[(va >> shift) & 0x1ffU];

		if ((entry & PTE_V) == 0U) {
			return -1;
		}
		if ((entry & (PTE_R | PTE_W | PTE_X)) != 0U) {
			*pte = entry;
			return level;
		}
		table = (uint64_t *)(uintptr_t)(((entry >> PTE_PPN_SHIFT) & PPN_MASK) * PAGE_SIZE);
	}

	return -1;
}

/* Physical address that the leaf @pte at @level maps @va to */
static uintptr_t leaf_phys(uint64_t pte, int level, uintptr_t va)
{
	unsigned int shift = 12U + 9U * (unsigned int)(PGTABLE_LEVELS - 1 - level);

	return (uintptr_t)(((pte >> PTE_PPN_SHIFT) & PPN_MASK) * PAGE_SIZE) +
	       (va & (BIT64(shift) - 1U));
}

static void check_mapping(uint64_t *root, uintptr_t va, int level, uintptr_t phys)
{
	uint64_t pte;

	zassert_equal(walk(root, va, &pte), level, "VA %#lx: unexpected leaf level", va);
	zassert_equal(leaf_phys(pte, level, va), phys, "VA %#lx: unexpected PA", va);
}

ZTEST(riscv_mmu_large_pages, test_kernel_ram_mapping)
{
	uint64_t *root = root_of_satp(z_riscv_kernel_satp());
	uintptr_t base = (uintptr_t)buf;

	check_mapping(root, base, BLOCK_LEVEL, base);
	check_mapping(root, base + MEGAPAGE_SIZE + 3U * PAGE_SIZE, BLOCK_LEVEL,
		      base + MEGAPAGE_SIZE + 3U * PAGE_SIZE);
}

ZTEST(riscv_mmu_large_pages, test_kernel_text_mapping)
{
	/* Makes the ROM region longer than one megapage */
	static const uint8_t rodata[MEGAPAGE_SIZE] = {1U};
	extern char __rom_region_start[];
	uint64_t *root = root_of_satp(z_riscv_kernel_satp());
	uintptr_t rom = (uintptr_t)__rom_region_start;
	uint64_t pte;

	zassert_equal(*(volatile const uint8_t *)&rodata[0], 1U);
	zassert_true(IS_ALIGNED(rom, MEGAPAGE_SIZE), "ROM region not megapage aligned");

	check_mapping(root, rom, BLOCK_LEVEL, rom);
	(void)walk(root, rom, &pte);
	zassert_equal(pte & (PTE_R | PTE_W | PTE_X | PTE_U), PTE_R | PTE_X);
}

ZTEST(riscv_mmu_large_pages, test_map_aligned_region)
{
	uint64_t *root = root_of_satp(z_riscv_kernel_satp());
	uintptr_t base = (uintptr_t)buf;
	uint8_t *va;

	k_mem_map_phys_bare(&va, base, sizeof(buf), K_MEM_PERM_RW | K_MEM_CACHE_WB);
	zassert_not_null(va);

	if (IS_ENABLED(CONFIG_RISCV_MMU_LARGE_PAGES)) {
		zassert_true(IS_ALIGNED((uintptr_t)va, MEGAPAGE_SIZE),
			     "VA %p not aligned for megapages", va);
	}
	check_mapping(root, (uintptr_t)va, BLOCK_LEVEL, base);
	check_mapping(root, (uintptr_t)va + MEGAPAGE_SIZE, BLOCK_LEVEL, base + MEGAPAGE_SIZE);

	va[100] = 0x5aU;
	va[MEGAPAGE_SIZE + 100U] = 0xa5U;
	zassert_equal(buf[100], 0x5aU);
	zassert_equal(buf[MEGAPAGE_SIZE + 100U], 0xa5U);

	k_mem_unmap_phys_bare(va, sizeof(buf));
	zassert_equal(walk(root, (uintptr_t)va, &(uint64_t){0}), -1);
	zassert_equal(walk(root, (uintptr_t)va + MEGAPAGE_SIZE, &(uint64_t){0}), -1);
}

ZTEST(riscv_mmu_large_pages, test_partial_unmap)
{
	uint64_t *root = root_of_satp(z_riscv_kernel_satp());
	uintptr_t base = (uintptr_t)buf;
	uintptr_t hole_offset = MEGAPAGE_SIZE / 2U;
	uint8_t *va;

	k_mem_map_phys_bare(&va, base, sizeof(buf), K_MEM_PERM_RW | K_MEM_CACHE_WB);
	zassert_not_null(va);

	/* Remove one page from the middle of the first block. */
	k_mem_unmap_phys_bare(va + hole_offset, PAGE_SIZE);

	zassert_equal(walk(root, (uintptr_t)va + hole_offset, &(uint64_t){0}), -1);
	check_mapping(root, (uintptr_t)va, LAST_LEVEL, base);
	check_mapping(root, (uintptr_t)va + hole_offset - PAGE_SIZE, LAST_LEVEL,
		      base + hole_offset - PAGE_SIZE);
	check_mapping(root, (uintptr_t)va + hole_offset + PAGE_SIZE, LAST_LEVEL,
		      base + hole_offset + PAGE_SIZE);
	/* The second block is not affected. */
	check_mapping(root, (uintptr_t)va + MEGAPAGE_SIZE, BLOCK_LEVEL, base + MEGAPAGE_SIZE);

	va[hole_offset + PAGE_SIZE] = 0x3cU;
	zassert_equal(buf[hole_offset + PAGE_SIZE], 0x3cU);

	k_mem_unmap_phys_bare(va, hole_offset);
	k_mem_unmap_phys_bare(va + hole_offset + PAGE_SIZE, sizeof(buf) - hole_offset - PAGE_SIZE);
	zassert_equal(walk(root, (uintptr_t)va, &(uint64_t){0}), -1);
	zassert_equal(walk(root, (uintptr_t)va + MEGAPAGE_SIZE, &(uint64_t){0}), -1);
}

ZTEST(riscv_mmu_large_pages, test_map_unaligned_region)
{
	uint64_t *root = root_of_satp(z_riscv_kernel_satp());
	uintptr_t phys = (uintptr_t)buf + PAGE_SIZE;
	uint8_t *va;

	/* The physical address is not megapage aligned: only pages can map it. */
	k_mem_map_phys_bare(&va, phys, MEGAPAGE_SIZE, K_MEM_PERM_RW | K_MEM_CACHE_WB);
	zassert_not_null(va);

	check_mapping(root, (uintptr_t)va, LAST_LEVEL, phys);
	check_mapping(root, (uintptr_t)va + MEGAPAGE_SIZE - PAGE_SIZE, LAST_LEVEL,
		      phys + MEGAPAGE_SIZE - PAGE_SIZE);

	k_mem_unmap_phys_bare(va, MEGAPAGE_SIZE);
}

ZTEST(riscv_mmu_large_pages, test_unmap_across_hole)
{
	uint64_t *root = root_of_satp(z_riscv_kernel_satp());
	uintptr_t base = (uintptr_t)buf;
	uint8_t *va;

	k_mem_map_phys_bare(&va, base, sizeof(buf), K_MEM_PERM_RW | K_MEM_CACHE_WB);
	zassert_not_null(va);
	k_mem_unmap_phys_bare(va, MEGAPAGE_SIZE);

	/*
	 * Start one page into the unmapped first block. The unmap must skip exactly to the end of
	 * that block and still remove the first page of the second block.
	 */
	zassert_ok(arch_mem_unmap(va + PAGE_SIZE, MEGAPAGE_SIZE));

	zassert_equal(walk(root, (uintptr_t)va + MEGAPAGE_SIZE, &(uint64_t){0}), -1);
	check_mapping(root, (uintptr_t)va + MEGAPAGE_SIZE + PAGE_SIZE, LAST_LEVEL,
		      base + MEGAPAGE_SIZE + PAGE_SIZE);

	k_mem_unmap_phys_bare(va + MEGAPAGE_SIZE, MEGAPAGE_SIZE);
	zassert_equal(walk(root, (uintptr_t)va + sizeof(buf) - PAGE_SIZE, &(uint64_t){0}), -1);
}

static void user_write(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	*(volatile uint32_t *)p1 = 0x12345678U;
}

ZTEST(riscv_mmu_large_pages, test_partition_in_megapage)
{
	static K_THREAD_STACK_DEFINE(user_stack, 2048);
	static struct k_thread user_thread;
	static struct k_mem_domain domain;
	uintptr_t page = (uintptr_t)buf + MEGAPAGE_SIZE + PAGE_SIZE;
	struct k_mem_partition part = {
		.start = page,
		.size = PAGE_SIZE,
		.attr = K_MEM_PARTITION_P_RW_U_RW,
	};
	struct k_mem_partition *parts[] = {&part};
	uint64_t *k_root = root_of_satp(z_riscv_kernel_satp());
	uint64_t *d_root;
	uint64_t pte;
	k_tid_t tid;

	zassert_ok(k_mem_domain_init(&domain, ARRAY_SIZE(parts), parts));
	d_root = domain.arch.ptables;

	/* The domain maps the partition with a user page, the kernel keeps its block. */
	check_mapping(d_root, page, LAST_LEVEL, page);
	(void)walk(d_root, page, &pte);
	zassert_not_equal(pte & PTE_U, 0U);
	check_mapping(d_root, page - PAGE_SIZE, LAST_LEVEL, page - PAGE_SIZE);
	(void)walk(d_root, page - PAGE_SIZE, &pte);
	zassert_equal(pte & PTE_U, 0U);
	check_mapping(k_root, page, BLOCK_LEVEL, page);

	tid = k_thread_create(&user_thread, user_stack, K_THREAD_STACK_SIZEOF(user_stack),
			      user_write, (void *)page, NULL, NULL, K_PRIO_PREEMPT(1), K_USER,
			      K_FOREVER);
	zassert_ok(k_mem_domain_add_thread(&domain, tid));
	k_thread_start(tid);
	zassert_ok(k_thread_join(tid, K_FOREVER));
	zassert_equal(*(volatile uint32_t *)page, 0x12345678U);

	/* Removing the partition restores the kernel mapping of the page. */
	zassert_ok(k_mem_domain_remove_partition(&domain, &part));
	check_mapping(d_root, page, LAST_LEVEL, page);
	(void)walk(d_root, page, &pte);
	zassert_equal(pte & PTE_U, 0U);
	zassert_not_equal(pte & PTE_W, 0U);
}

ZTEST_SUITE(riscv_mmu_large_pages, NULL, NULL, NULL, NULL, NULL);
