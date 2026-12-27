/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>

#define DTYPE_VNODE     1
#define DTYPE_KQUEUE    4
#define DTYPE_NETPOLICY 9
#define DTYPE_CHANNEL   10
#define DTYPE_NEXUS     11
#define FP_CLOEXEC      0x01u
#define FP_CLOFORK      0x02u
#define FD_CLOFORK      0x02u

static inline int
k27_fd_clofork_enforced(unsigned int guard_attrs, int dtype)
{
    if (guard_attrs != 0) return 1;
    switch (dtype) {
    case DTYPE_KQUEUE:
    case DTYPE_NETPOLICY:
    case DTYPE_CHANNEL:
    case DTYPE_NEXUS:
        return 1;
    default:
        return 0;
    }
}

static inline unsigned int
k27_fd_apply_setfd_clofork(unsigned int fp_flags, unsigned int arg,
                           unsigned int guard_attrs, int dtype)
{
    if (arg & FD_CLOFORK) return fp_flags | FP_CLOFORK;
    if (!k27_fd_clofork_enforced(guard_attrs, dtype))
        return fp_flags & ~(unsigned int)FP_CLOFORK;
    return fp_flags;
}

int main(void)
{
    /* 普通 vnode fd 允许设置和清除 FD_CLOFORK */
    unsigned int f = k27_fd_apply_setfd_clofork(0u, FD_CLOFORK, 0u, DTYPE_VNODE);
    assert((f & FP_CLOFORK) != 0u);
    f = k27_fd_apply_setfd_clofork(f, 0u, 0u, DTYPE_VNODE);
    assert((f & FP_CLOFORK) == 0u);

    /* 受保护或强制不可继承类型（kqueue/guard）禁止通过 F_SETFD 清除 FP_CLOFORK */
    assert((k27_fd_apply_setfd_clofork(FP_CLOFORK, 0u, 0u, DTYPE_KQUEUE) & FP_CLOFORK) != 0u);
    assert((k27_fd_apply_setfd_clofork(FP_CLOFORK, 0u, 0u, DTYPE_CHANNEL) & FP_CLOFORK) != 0u);
    assert((k27_fd_apply_setfd_clofork(FP_CLOFORK, 0u, 1u, DTYPE_VNODE) & FP_CLOFORK) != 0u);

    puts("test_fd_clofork: PASS");
    return 0;
}
