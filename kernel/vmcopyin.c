#include "param.h"
#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"

//
// This file contains copyin_new() and copyinstr_new(), the
// replacements for copyin and coyinstr in vm.c.
//

static struct stats {
  int ncopyin;
  int ncopyinstr;
} stats;

int statscopyin(char *buf, int sz) {
  int n;
  n = snprintf(buf, sz, "copyin: %d\n", stats.ncopyin);
  n += snprintf(buf + n, sz, "copyinstr: %d\n", stats.ncopyinstr);
  return n;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int copyin_new(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len) {
  // 这是课程初始版已提供的函数；任务三让 copyin 包装函数实际调用到这里。
  // pagetable 参数保留接口兼容，实际寻址用当前 satp 中的私有内核页表。
  struct proc *p = myproc();

  // 检查起点、区间终点和无符号加法溢出；本版终点恰等于 p->sz 也会拒绝。
  // 这里沿用课程逻辑；它依赖当前进程布局，并不是任意页表的通用安全复制接口。
  if (srcva >= p->sz || srcva + len >= p->sz || srcva + len < srcva) return -1;
  // 直接使用用户虚拟地址：同一物理页现在可被用户表和私有内核表访问。
  memmove((void *)dst, (void *)srcva, len);
  stats.ncopyin++;  // XXX lock
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int copyinstr_new(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max) {
  // 原版已提供：最多读 max 字节且不越过 p->sz，遇到字符串末尾 '\0' 返回成功。
  struct proc *p = myproc();
  char *s = (char *)srcva;

  stats.ncopyinstr++;  // XXX lock
  for (int i = 0; i < max && srcva + i < p->sz; i++) {
    dst[i] = s[i];
    if (s[i] == '\0') return 0;
  }
  return -1;
}
