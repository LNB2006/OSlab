#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;//全局内核页表

static int kvmmap_table(pagetable_t, uint64, uint64, uint64, int);
static void kvmfreewalk(pagetable_t);
static void vmprintwalk(pagetable_t, int, uint64);

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[];  // trampoline.S

/*
 * create a direct-map page table for the kernel.
 */
// 实验四：把原 kvminit 的建表过程提取出来，调用一次就创建一套独立页表结构。
// 叶子映射仍指向共同的内核物理内存；“独立页表”并不意味着复制内核内容。
// 私有页表省略 CLINT：它位于 PLIC 以下，会与任务三的用户低地址映射冲突。
pagetable_t kvmcreate(void) {
  pagetable_t pagetable = (pagetable_t)kalloc();
  if (pagetable == 0) return 0;
  memset(pagetable, 0, PGSIZE);

  // uart registers
  if (kvmmap_table(pagetable, UART0, UART0, PGSIZE, PTE_R | PTE_W) < 0) goto bad;

  // virtio mmio disk interface
  if (kvmmap_table(pagetable, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W) < 0) goto bad;

  // PLIC
  if (kvmmap_table(pagetable, PLIC, PLIC, 0x400000, PTE_R | PTE_W) < 0) goto bad;

  // map kernel text executable and read-only.
  if (kvmmap_table(pagetable, KERNBASE, KERNBASE, (uint64)etext - KERNBASE, PTE_R | PTE_X) < 0)
    goto bad;

  // map kernel data and the physical RAM we'll make use of.
  if (kvmmap_table(pagetable, (uint64)etext, (uint64)etext, PHYSTOP - (uint64)etext,
                   PTE_R | PTE_W) < 0)
    goto bad;

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  if (kvmmap_table(pagetable, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X) < 0)
    goto bad;

  return pagetable;

bad:
  // 只回收本次分配的页表页，不释放已映射的内核/设备物理地址。
  kvmfreewalk(pagetable);
  return 0;
}

void kvminit() {
  if ((kernel_pagetable = kvmcreate()) == 0) panic("kvminit");

  // CLINT stays in the global kernel page table. Omitting it from private
  // kernel page tables leaves the low address range available to user pages.
  kvmmap(CLINT, CLINT, 0x10000, PTE_R | PTE_W);
}

// Switch h/w page table register to the kernel's page table,
// and enable paging.
void kvminithart() {
  w_satp(MAKE_SATP(kernel_pagetable));
  sfence_vma();
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.
pte_t *walk(pagetable_t pagetable, uint64 va, int alloc) {
  if (va >= MAXVA) panic("walk");

  for (int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if (*pte & PTE_V) {
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if (!alloc || (pagetable = (pde_t *)kalloc()) == 0) return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64 walkaddr(pagetable_t pagetable, uint64 va) {
  pte_t *pte;
  uint64 pa;

  if (va >= MAXVA) return 0;

  pte = walk(pagetable, va, 0);
  if (pte == 0) return 0;
  if ((*pte & PTE_V) == 0) return 0;
  if ((*pte & PTE_U) == 0) return 0;
  pa = PTE2PA(*pte);
  return pa;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void kvmmap(uint64 va, uint64 pa, uint64 sz, int perm) {
  if (mappages(kernel_pagetable, va, sz, pa, perm) != 0) panic("kvmmap");
}

static int kvmmap_table(pagetable_t pagetable, uint64 va, uint64 pa, uint64 sz, int perm) {
  // 原 kvmmap 固定操作全局表；这里显式传入目标表，并把分配失败交给调用者处理。
  return mappages(pagetable, va, sz, pa, perm);
}

// translate a kernel virtual address to
// a physical address. only needed for
// addresses on the stack.
// assumes va is page aligned.
uint64 kvmpa(uint64 va) {
  uint64 off = va % PGSIZE;
  pte_t *pte;
  uint64 pa;

  pte = walk(kernel_pagetable, va, 0);
  if (pte == 0) panic("kvmpa");
  if ((*pte & PTE_V) == 0) panic("kvmpa");
  pa = PTE2PA(*pte);
  return pa + off;
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa. va and size might not
// be page-aligned. Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm) {
  uint64 a, last;
  pte_t *pte;

  a = PGROUNDDOWN(va);
  last = PGROUNDDOWN(va + size - 1);
  for (;;) {
    if ((pte = walk(pagetable, a, 1)) == 0) return -1;
    if (*pte & PTE_V) panic("remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if (a == last) break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. The mappings must exist.
// Optionally free the physical memory.
void uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free) {
  uint64 a;
  pte_t *pte;

  if ((va % PGSIZE) != 0) panic("uvmunmap: not aligned");

  for (a = va; a < va + npages * PGSIZE; a += PGSIZE) {
    if ((pte = walk(pagetable, a, 0)) == 0) panic("uvmunmap: walk");
    if ((*pte & PTE_V) == 0) panic("uvmunmap: not mapped");
    if (PTE_FLAGS(*pte) == PTE_V) panic("uvmunmap: not a leaf");
    if (do_free) {
      uint64 pa = PTE2PA(*pte);
      kfree((void *)pa);
    }
    *pte = 0;
  }
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t uvmcreate() {
  pagetable_t pagetable;
  pagetable = (pagetable_t)kalloc();
  if (pagetable == 0) return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Load the user initcode into address 0 of pagetable,
// for the very first process.
// sz must be less than a page.
void uvminit(pagetable_t pagetable, uchar *src, uint sz) {
  char *mem;

  if (sz >= PGSIZE) panic("inituvm: more than a page");
  mem = kalloc();
  memset(mem, 0, PGSIZE);
  mappages(pagetable, 0, PGSIZE, (uint64)mem, PTE_W | PTE_R | PTE_X | PTE_U);
  memmove(mem, src, sz);
}

// Allocate PTEs and physical memory to grow process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64 uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz) {
  char *mem;
  uint64 a;

  if (newsz < oldsz) return oldsz;
  // newsz 是区间的右开端点：允许恰好等于 PLIC，但不能映射 PLIC 所在页。
  if (newsz > PLIC) return 0;

  oldsz = PGROUNDUP(oldsz);
  for (a = oldsz; a < newsz; a += PGSIZE) {
    mem = kalloc();
    if (mem == 0) {
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
    memset(mem, 0, PGSIZE);
    if (mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_W | PTE_X | PTE_R | PTE_U) != 0) {
      kfree(mem);
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }
  return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64 uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz) {
  if (newsz >= oldsz) return oldsz;

  if (PGROUNDUP(newsz) < PGROUNDUP(oldsz)) {
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void freewalk(pagetable_t pagetable) {
  // there are 2^9 = 512 PTEs in a page table.
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if (pte & PTE_V) {
      panic("freewalk: leaf");
    }
  }
  kfree((void *)pagetable);
}

// Recursively free only page-table pages. Leaf mappings point at shared
// kernel memory (or an already-owned kernel stack) and must not be freed here.
static void kvmfreewalk(pagetable_t pagetable) {
  // 必须先用 kvm_unmap_user 断开共享用户页表；这里只拥有私有页表结构页。
  // 非叶子 PTE 指向下级页表，要递归释放；叶子只清零，不能 kfree 其目标页。
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0)
      kvmfreewalk((pagetable_t)PTE2PA(pte));
    pagetable[i] = 0;
  }
  kfree((void *)pagetable);
}

void kvmfree(pagetable_t pagetable) {
  if (pagetable) kvmfreewalk(pagetable);
}

// Share the user's last-level page-table pages with the private kernel page
// table. PLIC's L1 index is the first index reserved for kernel mappings.
void sync_pagetable(pagetable_t user, pagetable_t kernel) {
  // 本实现用户范围小于 PLIC=192 MiB，全部位于根页表 L2 索引 0 的 1 GiB 内。
  // 两个根各自拥有独立 L1 表，下面只让部分 L1 项指向相同的 L0 页表页。
  pte_t kp = kernel[PX(2, 0)];
  if ((kp & PTE_V) == 0 || (kp & (PTE_R | PTE_W | PTE_X)) != 0) panic("sync_pagetable: kernel");

  pagetable_t kl1 = (pagetable_t)PTE2PA(kp);
  pagetable_t ul1 = 0;
  pte_t up = user[PX(2, 0)];
  if (up & PTE_V) {
    if (up & (PTE_R | PTE_W | PTE_X)) panic("sync_pagetable: user");
    ul1 = (pagetable_t)PTE2PA(up);
  }

  // 一个 L1 项覆盖 2 MiB，PLIC 的 L1 索引为 96：复制 0..95，保留设备区域。
  // 复制的是 PTE（其中装着 L0 表物理页号），不是复制用户数据或逐个复制叶子。
  // 用户表没有对应入口时写 0，同时断开 exec 等操作留下的旧引用。
  for (int i = 0; i < PX(1, PLIC); i++) kl1[i] = ul1 ? ul1[i] : 0;
  // 刷新本 hart 的地址翻译缓存；修改内存中的 PTE 不会自动清除旧 TLB 项。
  sfence_vma();
}

// Detach shared user page-table pages before freeing a private kernel page
// table, preventing the user page-table pages from being freed twice.
void kvm_unmap_user(pagetable_t kernel) {
  // 只清空“借来的入口”，不释放用户 L0 表；其所有者仍是用户页表。
  pte_t kp = kernel[PX(2, 0)];
  if ((kp & PTE_V) == 0 || (kp & (PTE_R | PTE_W | PTE_X)) != 0) return;
  pagetable_t kl1 = (pagetable_t)PTE2PA(kp);
  for (int i = 0; i < PX(1, PLIC); i++) kl1[i] = 0;
}

static void vmprintwalk(pagetable_t pagetable, int level, uint64 va) {
  // level 从 2 递减到 0；va 是祖先索引拼出的前缀，初始为 0。
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) == 0) continue;

    int depth = 3 - level;
    for (int j = 0; j < depth; j++) {
      printf("||");
      if (j + 1 < depth) printf("   ");
    }

    // PXSHIFT(level)=12+9*level，把本级 9 位索引放回原虚拟地址的位置。
    // 叶子处得到虚拟页基址；若访问页内某字节，还需加原地址低 12 位偏移。
    uint64 entryva = va | ((uint64)i << PXSHIFT(level));
    uint64 pa = PTE2PA(pte);
    // xv6 printf 不支持 %c，所以把权限字符表示成字符串，用 %s 输出。
    char *r = (pte & PTE_R) ? "r" : "-";
    char *w = (pte & PTE_W) ? "w" : "-";
    char *x = (pte & PTE_X) ? "x" : "-";
    char *u = (pte & PTE_U) ? "u" : "-";

    // 有效且 R/W/X 都为 0 是下级页表指针；否则按叶子映射打印。
    if ((pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      printf("idx: %d: pa: %p, flags: %s%s%s%s\n", i, pa, r, w, x, u);
      if (level > 0) vmprintwalk((pagetable_t)pa, level - 1, entryva);
    } else {
      printf("idx: %d: va: %p -> pa: %p, flags: %s%s%s%s\n", i, entryva, pa, r, w, x, u);
    }
  }
}

void vmprint(pagetable_t pagetable) {
  printf("page table %p\n", pagetable);
  vmprintwalk(pagetable, 2, 0);
}

// Free user memory pages,
// then free page-table pages.
void uvmfree(pagetable_t pagetable, uint64 sz) {
  if (sz > 0) uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
  freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
int uvmcopy(pagetable_t old, pagetable_t new, uint64 sz) {
  pte_t *pte;
  uint64 pa, i;
  uint flags;
  char *mem;

  for (i = 0; i < sz; i += PGSIZE) {
    if ((pte = walk(old, i, 0)) == 0) panic("uvmcopy: pte should exist");
    if ((*pte & PTE_V) == 0) panic("uvmcopy: page not present");
    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);
    if ((mem = kalloc()) == 0) goto err;
    memmove(mem, (char *)pa, PGSIZE);
    if (mappages(new, i, PGSIZE, (uint64)mem, flags) != 0) {
      kfree(mem);
      goto err;
    }
  }
  return 0;

err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void uvmclear(pagetable_t pagetable, uint64 va) {
  pte_t *pte;

  pte = walk(pagetable, va, 0);
  if (pte == 0) panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len) {
  uint64 n, va0, pa0;

  while (len > 0) {
    va0 = PGROUNDDOWN(dstva);
    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) return -1;
    n = PGSIZE - (dstva - va0);
    if (n > len) n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len) {
  // 私有内核页表已共享用户映射，PTE_U 仍保留；SUM 临时允许 S 模式读用户页。
  // 保存完整旧值，正常返回时原样恢复；SUM 不代替地址边界检查，也不允许执行用户代码。
  uint64 old = r_sstatus();
  w_sstatus(old | SSTATUS_SUM);
  int result = copyin_new(pagetable, dst, srcva, len);
  w_sstatus(old);
  return result;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max) {
  // 与 copyin 同样打开 SUM；实际逐字节读取和终止符判断在 vmcopyin.c 中完成。
  uint64 old = r_sstatus();
  w_sstatus(old | SSTATUS_SUM);
  int result = copyinstr_new(pagetable, dst, srcva, max);
  w_sstatus(old);
  return result;
}

// check if use global kpgtbl or not
int test_pagetable() {
  uint64 satp = r_satp();
  uint64 gsatp = MAKE_SATP(kernel_pagetable);
  printf("test_pagetable: %d\n", satp != gsatp);
  return satp != gsatp;
}
